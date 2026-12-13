#include "remote/Channel.h"
#include "remote/Pairing.h"

#include <curl/curl.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <iostream>
#include <sstream>

namespace hms_cpap::remote {

namespace {

constexpr const char* kTag = "Remote: ";

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

Json::Value parseJson(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream in(s);
    if (!Json::parseFromStream(b, in, &v, &errs)) return Json::Value();
    return v;
}

std::string writeJson(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

Json::Value statusHead(int status) {
    Json::Value h(Json::objectValue);
    h["status"]  = status;
    h["headers"] = Json::Value(Json::objectValue);
    return h;
}

}  // namespace

// ---- the request marker (R9) -------------------------------------------------

const std::string& requestSecret() {
    static const std::string s = [] {
        Bytes b(32);
        if (RAND_bytes(b.data(), static_cast<int>(b.size())) != 1) throw NoiseError("rand");
        return toHex(b);
    }();
    return s;
}

bool cameThroughTunnel(const std::string& header_value) {
    const std::string& s = requestSecret();
    if (header_value.size() != s.size()) return false;
    unsigned char diff = 0;   // the same time for any wrong value
    for (size_t i = 0; i < s.size(); ++i) diff |= static_cast<unsigned char>(header_value[i] ^ s[i]);
    return diff == 0;
}

// ---- Channel -----------------------------------------------------------------

Channel::Channel(std::unique_ptr<CpapDashLink> link, ChannelDeps deps)
    : link_(std::move(link)), deps_(std::move(deps)) {}

Channel::~Channel() {
    close();
    joinAll();
}

std::string Channel::phoneId() const {
    std::lock_guard<std::mutex> lk(id_mu_);
    return phone_id_;
}

void Channel::close() { closing_.store(true); }

bool Channel::handshake(std::chrono::milliseconds wait) {
    const auto until = std::chrono::steady_clock::now() + wait;
    while (!closing_.load()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
        if (left.count() <= 0) return false;
        auto f = link_->next(std::min(left, std::chrono::milliseconds(250)));
        if (!f) continue;
        if (f->kind == CpapDashLink::Frame::Kind::Ping) continue;
        if (f->kind != CpapDashLink::Frame::Kind::Binary) return false;
        bytes_in_ += f->text.size();
        hs_ = std::make_unique<HandshakeIK>(false, bytesOf(kPrologue), deps_.install_key, generateKeyPair());
        try {
            hs_->readMessage1(bytesOf(f->text));
        } catch (const NoiseError& e) {
            // Another install's key, or not Noise at all: no session.
            std::cout << kTag << "a phone's first message did not open (" << e.what() << "), closed" << std::endl;
            return false;
        }
        const Bytes phone = hs_->remoteStatic();
        {
            std::lock_guard<std::mutex> lk(id_mu_);
            phone_id_ = keyId(phone);
        }
        if (!deps_.is_paired || !deps_.is_paired(phone)) {
            std::cout << kTag << "phone " << phoneId().substr(0, 8) << " is not paired, closed" << std::endl;
            return false;
        }
        const std::string m2 = stringOf(hs_->writeMessage2({}));
        bytes_out_ += m2.size();
        if (!link_->sendBinary(m2)) return false;
        paired_.store(true);
        if (deps_.used) deps_.used(phone);
        return true;
    }
    return false;
}

void Channel::run(std::chrono::milliseconds handshake_wait) {
    if (!handshake(handshake_wait)) {
        link_->close();
        return;
    }
    std::cout << kTag << "phone " << phoneId().substr(0, 8) << " opened a channel" << std::endl;
    while (!closing_.load()) {
        auto f = link_->next(std::chrono::milliseconds(250));
        if (!f) continue;
        if (f->kind == CpapDashLink::Frame::Kind::Ping) continue;
        if (f->kind == CpapDashLink::Frame::Kind::Closed) break;
        if (f->kind != CpapDashLink::Frame::Kind::Binary) continue;   // text on a tunnel means nothing
        bytes_in_ += f->text.size();
        Bytes plain;
        try {
            plain = hs_->receive(bytesOf(f->text));
        } catch (const NoiseError&) {
            std::cout << kTag << "phone " << phoneId().substr(0, 8) << " sent a message that did not decrypt, closed"
                      << std::endl;
            break;
        }
        auto fr = decodeFrame(stringOf(plain));
        if (!fr) {
            std::cout << kTag << "phone " << phoneId().substr(0, 8) << " sent a frame with no meaning, closed"
                      << std::endl;
            break;
        }
        handle(*fr);
    }
    closing_.store(true);
    {
        std::lock_guard<std::mutex> lk(streams_mu_);
        for (auto& [id, s] : streams_) s->cancelled.store(true);
    }
    link_->close();
    joinAll();
    std::cout << kTag << "phone " << phoneId().substr(0, 8) << " channel closed (in " << bytes_in_.load()
              << " B, out " << bytes_out_.load() << " B)" << std::endl;
}

void Channel::handle(const Frame& f) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard<std::mutex> lk(streams_mu_);
        auto it = streams_.find(f.stream);
        if (it != streams_.end()) s = it->second;
    }
    switch (f.kind) {
        case Kind::Req: {
            reap();
            // The phone's numbers are odd and rising; anything else is a
            // stream that cannot be told from another, so it is refused.
            if (f.stream % 2 == 0 || f.stream <= last_stream_) {
                sendFrame(f.stream, Kind::Res, writeJson(statusHead(400)));
                sendFrame(f.stream, Kind::End);
                return;
            }
            last_stream_ = f.stream;
            const Json::Value head = parseJson(f.bytes);
            if (!head.isObject() || !head["method"].isString() || !head["path"].isString() ||
                head["path"].asString().empty() || head["path"].asString()[0] != '/') {
                sendFrame(f.stream, Kind::Res, writeJson(statusHead(400)));
                sendFrame(f.stream, Kind::End);
                return;
            }
            size_t open = 0;
            {
                std::lock_guard<std::mutex> lk(streams_mu_);
                open = streams_.size();
            }
            if (open >= kMaxStreams) {
                sendFrame(f.stream, Kind::Res, writeJson(statusHead(429)));
                sendFrame(f.stream, Kind::End);
                return;
            }
            auto ns = std::make_shared<Stream>();
            ns->req.method   = head["method"].asString();
            ns->req.path     = head["path"].asString();
            ns->req.phone_id = phoneId();
            if (head["headers"].isObject())
                for (const auto& k : head["headers"].getMemberNames())
                    if (head["headers"][k].isString()) ns->req.headers.emplace_back(k, head["headers"][k].asString());
            std::lock_guard<std::mutex> lk(streams_mu_);
            streams_[f.stream] = ns;
            return;
        }
        case Kind::Body:
            if (!s || s->ended) return;
            if (s->req.body.size() + f.bytes.size() > Channel::kMaxRequestBody) {
                s->too_big = true;
                s->req.body.clear();
            } else if (!s->too_big) {
                s->req.body += f.bytes;
            }
            return;
        case Kind::End:
            if (!s || s->ended) return;
            s->ended = true;
            if (s->too_big) {
                sendFrame(f.stream, Kind::Res, writeJson(statusHead(413)));
                sendFrame(f.stream, Kind::End);
                finish(f.stream);
                return;
            }
            startWorker(f.stream, s);
            return;
        case Kind::Cancel:
            if (s) {
                s->cancelled.store(true);
                if (!s->ended) finish(f.stream);   // nothing runs for it yet
            }
            return;
        case Kind::Res:
            return;   // hms-cpap's kind; from the phone it means nothing
    }
}

void Channel::startWorker(uint32_t id, const std::shared_ptr<Stream>& s) {
    s->worker = std::thread([this, id, s] {
        bool head_sent = false;
        ResponseSink sink;
        sink.head = [&](int status, const Json::Value& headers) {
            if (s->cancelled.load() || closing_.load()) return false;
            Json::Value h(Json::objectValue);
            h["status"]  = status;
            h["headers"] = headers.isObject() ? headers : Json::Value(Json::objectValue);
            head_sent    = true;
            return sendFrame(id, Kind::Res, writeJson(h));
        };
        sink.body = [&](const std::string& chunk) {
            if (s->cancelled.load() || closing_.load()) return false;
            for (size_t off = 0; off < chunk.size(); off += kMaxBody)
                if (!sendFrame(id, Kind::Body, chunk.substr(off, kMaxBody))) return false;
            return true;
        };
        if (deps_.forward) deps_.forward(s->req, sink, s->cancelled);
        if (!s->cancelled.load() && !closing_.load()) {
            if (!head_sent) sendFrame(id, Kind::Res, writeJson(statusHead(502)));
            sendFrame(id, Kind::End);
        }
        finish(id);
        s->finished.store(true);
    });
}

void Channel::reap() {
    std::vector<std::shared_ptr<Stream>> ready;
    {
        std::lock_guard<std::mutex> lk(streams_mu_);
        for (auto it = done_.begin(); it != done_.end();) {
            if (!(*it)->worker.joinable() || (*it)->finished.load()) {
                ready.push_back(*it);
                it = done_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& s : ready)
        if (s->worker.joinable()) s->worker.join();
}

void Channel::finish(uint32_t id) {
    std::lock_guard<std::mutex> lk(streams_mu_);
    auto it = streams_.find(id);
    if (it == streams_.end()) return;
    done_.push_back(it->second);
    streams_.erase(it);
}

void Channel::joinAll() {
    std::vector<std::shared_ptr<Stream>> all;
    {
        std::lock_guard<std::mutex> lk(streams_mu_);
        for (auto& [id, s] : streams_) {
            s->cancelled.store(true);
            all.push_back(s);
        }
        for (auto& s : done_) all.push_back(s);
    }
    for (auto& s : all)
        if (s->worker.joinable() && s->worker.get_id() != std::this_thread::get_id()) s->worker.join();
    std::lock_guard<std::mutex> lk(streams_mu_);
    done_.clear();
}

bool Channel::sendFrame(uint32_t stream, Kind kind, const std::string& bytes) {
    std::lock_guard<std::mutex> lk(send_mu_);
    if (!hs_ || closing_.load()) return false;
    std::string ct;
    try {
        ct = stringOf(hs_->send(bytesOf(encodeFrame(stream, kind, bytes))));
    } catch (const NoiseError&) {
        return false;
    }
    bytes_out_ += ct.size();
    return link_->sendBinary(ct);
}

// ---- the local forwarder (R9) --------------------------------------------------

namespace {

struct CurlCall {
    ResponseSink*            sink;
    const std::atomic<bool>* cancelled;
    CURL*                    curl;
    Json::Value              headers{Json::objectValue};
    long                     status = 0;
    bool                     head_sent = false;
    bool                     stopped = false;

    bool sendHead() {
        if (head_sent) return true;
        head_sent = true;
        if (!sink->head(static_cast<int>(status), headers)) stopped = true;
        return !stopped;
    }
};

size_t onHeader(char* p, size_t size, size_t n, void* user) {
    auto* c = static_cast<CurlCall*>(user);
    const size_t len = size * n;
    std::string line(p, len);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.rfind("HTTP/", 0) == 0) {
        // A new status line: a 1xx block before the real one starts over.
        c->headers = Json::Value(Json::objectValue);
        return len;
    }
    if (line.empty()) {
        long code = 0;
        curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &code);
        if (code >= 200) {
            c->status = code;
            if (!c->sendHead()) return 0;
        }
        return len;
    }
    const auto colon = line.find(':');
    if (colon == std::string::npos) return len;
    std::string k = line.substr(0, colon);
    std::string v = line.substr(colon + 1);
    v.erase(0, v.find_first_not_of(" \t"));
    const std::string lk = lower(k);
    // The channel frames the body; these describe the hop, not the answer.
    if (lk == "transfer-encoding" || lk == "connection" || lk == "keep-alive" || lk == "content-length") return len;
    c->headers[k] = c->headers.isMember(k) ? c->headers[k].asString() + ", " + v : v;
    return len;
}

size_t onBody(char* p, size_t size, size_t n, void* user) {
    auto* c = static_cast<CurlCall*>(user);
    const size_t len = size * n;
    if (!c->head_sent) {
        curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &c->status);
        if (!c->sendHead()) return 0;
    }
    if (!c->sink->body(std::string(p, len))) {
        c->stopped = true;
        return 0;
    }
    return len;
}

int onProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* c = static_cast<CurlCall*>(user);
    return (c->cancelled->load() || c->stopped) ? 1 : 0;
}

}  // namespace

Forwarder makeLocalForwarder(uint16_t port, std::string secret) {
    return [port, secret = std::move(secret)](const Request& req, ResponseSink& sink,
                                              const std::atomic<bool>& cancelled) {
        CURL* curl = curl_easy_init();
        if (!curl) return;
        const std::string url = "http://127.0.0.1:" + std::to_string(port) + req.path;
        struct curl_slist* hl = nullptr;
        for (const auto& [k, v] : req.headers) {
            const std::string lk = lower(k);
            // The hop is ours: these are set here or by curl.
            if (lk == "host" || lk == "connection" || lk == "content-length" || lk == "transfer-encoding" ||
                lk == "expect" || lk == "x-hms-remote" || lk == "x-hms-remote-phone")
                continue;
            hl = curl_slist_append(hl, (k + ": " + v).c_str());
        }
        hl = curl_slist_append(hl, ("X-Hms-Remote: " + secret).c_str());
        hl = curl_slist_append(hl, ("X-Hms-Remote-Phone: " + req.phone_id).c_str());
        hl = curl_slist_append(hl, "Expect:");

        CurlCall call{&sink, &cancelled, curl};
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, req.method.c_str());
        if (req.method == "HEAD") curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH") {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
        }
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hl);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, onHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &call);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, onBody);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &call);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, onProgress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &call);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
        // No total timeout: /api/live never ends. Cancel or a closed channel
        // ends it (the progress callback runs about once a second).
        curl_easy_setopt(curl, CURLOPT_PROXY, "");
        const CURLcode rc = curl_easy_perform(curl);
        if (rc == CURLE_OK && !call.head_sent) {
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &call.status);
            if (call.status >= 100) call.sendHead();
        }
        curl_slist_free_all(hl);
        curl_easy_cleanup(curl);
    };
}

}  // namespace hms_cpap::remote
