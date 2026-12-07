#include "services/CpapDashLink.h"

#ifdef BUILD_WITH_WEB

#include <curl/curl.h>
#include <drogon/HttpRequest.h>
#include <drogon/WebSocketClient.h>
#include <trantor/net/EventLoopThread.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>

namespace hms_cpap {

namespace {

using Frame = CpapDashLink::Frame;

const char* reqResultText(drogon::ReqResult r) {
    switch (r) {
        case drogon::ReqResult::Ok:                 return "ok";
        case drogon::ReqResult::BadResponse:        return "the server refused the connection";
        case drogon::ReqResult::NetworkFailure:     return "network failure";
        case drogon::ReqResult::BadServerAddress:   return "the server could not be reached";
        case drogon::ReqResult::Timeout:            return "timed out";
        case drogon::ReqResult::HandshakeError:     return "TLS handshake failed";
        case drogon::ReqResult::InvalidCertificate: return "the server certificate is not valid";
        case drogon::ReqResult::EncryptionFailure:  return "encryption failure";
    }
    return "unknown error";
}

// What the loop thread hands the uploader's thread. Shared with the handlers,
// so a frame arriving while the link is torn down has somewhere to go.
struct Inbox {
    std::mutex              mu;
    std::condition_variable cv;
    std::deque<Frame>       q;

    void push(Frame f) {
        {
            std::lock_guard<std::mutex> lk(mu);
            q.push_back(std::move(f));
        }
        cv.notify_all();
    }
};

size_t discardBody(char*, size_t size, size_t n, void*) { return size * n; }

// A refused upgrade's body, kept up to 4 KB (SDD-081: who the helper is).
size_t keepBody(char* p, size_t size, size_t n, void* user) {
    auto* s = static_cast<std::string*>(user);
    if (s->size() < 4096) s->append(p, std::min(size * n, 4096 - s->size()));
    return size * n;
}

// One loop for every link, for the life of the process, never ended. Ending a
// trantor loop from another thread closes its wake-up descriptor and then
// writes 8 bytes to that number once more (its timer queue's destructor), and
// leaves its timer descriptor open (trantor 1.5.29, Linux). A loop per
// connection did both at every failed or dropped connection: the 8 bytes land
// in whatever file another thread opened in between, as a Bluetooth night's
// stream file, and one descriptor stayed open each time.
trantor::EventLoop* linkLoop() {
    static trantor::EventLoopThread* const thread = [] {
        auto* t = new trantor::EventLoopThread("cpapdash-link");
        t->run();
        return t;
    }();
    return thread->getLoop();
}

class DrogonLink final : public CpapDashLink {
public:
    explicit DrogonLink(CpapDashEndpoint ep) : ep_(std::move(ep)), inbox_(std::make_shared<Inbox>()) {}
    ~DrogonLink() override { close(); }

    Connect connect(const std::string& token, const std::string& install_id,
                    const std::string& user_agent, std::chrono::milliseconds timeout) override {
        Connect out;
        close();
        const std::string base = std::string(ep_.tls ? "wss://" : "ws://") + ep_.host + ":" +
                                 std::to_string(ep_.port);
        client_ = drogon::WebSocketClient::newWebSocketClient(base, linkLoop());
        // False once this socket is closed: the loop outlives it, so what
        // still arrives for it then is dropped.
        live_ = std::make_shared<std::atomic<bool>>(true);

        auto req = drogon::HttpRequest::newHttpRequest();
        req->setPath(ep_.path);
        if (!token.empty()) req->addHeader("Authorization", "Bearer " + token);
        if (!install_id.empty()) req->addHeader("X-Hms-Install", install_id);
        req->addHeader("User-Agent", user_agent);
        for (const auto& [k, v] : ep_.headers) req->addHeader(k, v);

        auto inbox = inbox_;
        auto live  = live_;
        client_->setMessageHandler([inbox, live](std::string&& msg, const drogon::WebSocketClientPtr&,
                                                 const drogon::WebSocketMessageType& type) {
            if (!live->load()) return;
            if (type == drogon::WebSocketMessageType::Text) {
                Frame f;
                f.kind = Frame::Kind::Text;
                f.text = std::move(msg);
                inbox->push(std::move(f));
            } else if (type == drogon::WebSocketMessageType::Binary) {
                Frame f;
                f.kind = Frame::Kind::Binary;
                f.text = std::move(msg);
                inbox->push(std::move(f));
            } else if (type == drogon::WebSocketMessageType::Ping) {
                // Drogon has already answered it with a pong.
                Frame f;
                f.kind = Frame::Kind::Ping;
                inbox->push(std::move(f));
            } else if (type == drogon::WebSocketMessageType::Close) {
                // RFC 6455: a 2-byte code, then the reason. The gateway's close
                // on a revoked token carries the reason Settings shows (D7).
                Frame f;
                f.kind = Frame::Kind::Closed;
                if (msg.size() >= 2) {
                    f.close_code = (static_cast<unsigned char>(msg[0]) << 8) |
                                   static_cast<unsigned char>(msg[1]);
                    f.close_reason = msg.substr(2);
                }
                inbox->push(std::move(f));
            }
        });
        // Drogon tries a lost or failed connection again by itself a second
        // later unless its client is stopped by then. The uploader decides
        // when to try again, so the client is stopped where it ends.
        client_->setConnectionClosedHandler([inbox, live](const drogon::WebSocketClientPtr& c) {
            c->stop();
            if (!live->load()) return;
            Frame f;
            f.kind = Frame::Kind::Closed;
            inbox->push(std::move(f));
        });

        auto done = std::make_shared<std::promise<drogon::ReqResult>>();
        auto fut  = done->get_future();
        client_->connectToServer(req, [done](drogon::ReqResult r, const drogon::HttpResponsePtr&,
                                             const drogon::WebSocketClientPtr& c) {
            if (r != drogon::ReqResult::Ok) c->stop();
            try {
                done->set_value(r);
            } catch (...) {
                // A second answer for the same attempt: the first one stands.
            }
        });
        if (fut.wait_for(timeout) != std::future_status::ready) {
            out.error = "timed out";
            close();
            return out;
        }
        const auto r = fut.get();
        if (r == drogon::ReqResult::Ok) {
            // Pings from this side too: the gateway closes a socket that
            // has heard nothing from hms-cpap for 90 s (Drogon already
            // answers the server's pings with pongs).
            if (auto conn = client_->getConnection(); conn && ep_.ping_every_s > 0)
                conn->setPingMessage("", std::chrono::duration<double>(ep_.ping_every_s));
            out.ok = true;
            return out;
        }
        out.error = reqResultText(r);
        // Drogon does not hand over a refused upgrade's response, so the
        // same request is asked once more over plain HTTP to learn its
        // status: a 401 is the token, which Settings says (SDD-059 D9).
        if (r == drogon::ReqResult::BadResponse)
            out.http_status = probe(token, install_id, user_agent, &out.http_body);
        close();
        return out;
    }

    bool sendText(const std::string& frame) override {
        auto c = client_;
        if (!c) return false;
        auto conn = c->getConnection();
        if (!conn || !conn->connected()) return false;
        conn->send(frame, drogon::WebSocketMessageType::Text);
        return true;
    }

    bool sendBinary(const std::string& frame) override {
        auto c = client_;
        if (!c) return false;
        auto conn = c->getConnection();
        if (!conn || !conn->connected()) return false;
        conn->send(frame, drogon::WebSocketMessageType::Binary);
        return true;
    }

    std::optional<Frame> next(std::chrono::milliseconds wait) override {
        std::unique_lock<std::mutex> lk(inbox_->mu);
        if (inbox_->q.empty()) inbox_->cv.wait_for(lk, wait, [&] { return !inbox_->q.empty(); });
        if (inbox_->q.empty()) return std::nullopt;
        Frame f = std::move(inbox_->q.front());
        inbox_->q.pop_front();
        return f;
    }

    void close() override {
        if (live_) live_->store(false);
        live_.reset();
        if (client_) {
            // The client is stopped and dropped on the loop.
            auto stopped = std::make_shared<std::promise<void>>();
            auto f       = stopped->get_future();
            linkLoop()->queueInLoop([c = std::move(client_), stopped]() mutable {
                if (c) {
                    if (auto conn = c->getConnection(); conn && conn->connected()) conn->shutdown();
                    c->stop();
                }
                c.reset();
                stopped->set_value();
            });
            f.wait_for(std::chrono::seconds(3));
        }
        client_.reset();
        // Frames of a socket now closed must not reach the next one.
        std::lock_guard<std::mutex> lk(inbox_->mu);
        inbox_->q.clear();
    }

private:
    int probe(const std::string& token, const std::string& install_id, const std::string& user_agent,
              std::string* body) {
        CURL* c = curl_easy_init();
        if (!c) return 0;
        const std::string url = std::string(ep_.tls ? "https://" : "http://") + ep_.host + ":" +
                                std::to_string(ep_.port) + ep_.path;
        struct curl_slist* h = nullptr;
        const std::string auth    = "Authorization: Bearer " + token;
        const std::string install = "X-Hms-Install: " + install_id;
        const std::string ua      = "User-Agent: " + user_agent;
        if (!token.empty()) h = curl_slist_append(h, auth.c_str());
        if (!install_id.empty()) h = curl_slist_append(h, install.c_str());
        h = curl_slist_append(h, ua.c_str());
        std::vector<std::string> more;
        for (const auto& [k, v] : ep_.headers) more.push_back(k + ": " + v);
        for (const auto& m : more) h = curl_slist_append(h, m.c_str());
        h = curl_slist_append(h, "Connection: Upgrade");
        h = curl_slist_append(h, "Upgrade: websocket");
        h = curl_slist_append(h, "Sec-WebSocket-Version: 13");
        h = curl_slist_append(h, "Sec-WebSocket-Key: aG1zLWNwYXAgcHJvYmUgIQ==");
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
        curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        if (body) {
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, keepBody);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, body);
        } else {
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, discardBody);
        }
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        curl_slist_free_all(h);
        curl_easy_cleanup(c);
        return static_cast<int>(status);
    }

    CpapDashEndpoint                          ep_;
    std::shared_ptr<Inbox>                    inbox_;
    std::shared_ptr<std::atomic<bool>>        live_;
    drogon::WebSocketClientPtr                client_;
};

}  // namespace

std::unique_ptr<CpapDashLink> makeCpapDashLink(const CpapDashEndpoint& ep) {
    return std::make_unique<DrogonLink>(ep);
}

}  // namespace hms_cpap

#else  // BUILD_WITH_WEB

namespace hms_cpap {
std::unique_ptr<CpapDashLink> makeCpapDashLink(const CpapDashEndpoint&) { return nullptr; }
}  // namespace hms_cpap

#endif  // BUILD_WITH_WEB
