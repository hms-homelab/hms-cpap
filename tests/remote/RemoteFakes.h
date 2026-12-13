// hms-cpap SDD-100: in-memory stand-ins for the relay's sockets, and a phone.
//
// A Pipe is two CpapDashLink ends joined in memory: what one end sends, the
// other's next() returns. FakeRelay hands RemoteRelay a scripted control
// link and a pipe end for every tunnel it opens, keeping the other end for
// the test's phone. TestPhone is the paired phone's side of the channel: a
// Noise initiator speaking SDD-100 R8's frames.
#pragma once

#include "remote/Frames.h"
#include "remote/Noise.h"
#include "services/CpapDashLink.h"

#include <json/json.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace remotefake {

using hms_cpap::CpapDashEndpoint;
using hms_cpap::CpapDashLink;
using Frame = hms_cpap::CpapDashLink::Frame;

struct Queue {
    std::mutex              mu;
    std::condition_variable cv;
    std::deque<Frame>       q;
    bool                    closed = false;

    void push(Frame f) {
        {
            std::lock_guard<std::mutex> lk(mu);
            q.push_back(std::move(f));
        }
        cv.notify_all();
    }
    std::optional<Frame> pop(std::chrono::milliseconds wait) {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, wait, [&] { return !q.empty(); });
        if (q.empty()) return std::nullopt;
        Frame f = std::move(q.front());
        q.pop_front();
        return f;
    }
};

/// One end of a pipe.
class End : public CpapDashLink {
public:
    End(std::shared_ptr<Queue> in, std::shared_ptr<Queue> out) : in_(std::move(in)), out_(std::move(out)) {}

    Connect connect_result;   ///< what connect() answers (ok by default)
    std::string token, install_id;
    std::chrono::milliseconds timeout{0};

    Connect connect(const std::string& t, const std::string& i, const std::string&,
                    std::chrono::milliseconds to) override {
        token      = t;
        install_id = i;
        timeout    = to;
        return connect_result;
    }
    bool sendText(const std::string& s) override { return send(Frame::Kind::Text, s); }
    bool sendBinary(const std::string& s) override { return send(Frame::Kind::Binary, s); }
    std::optional<Frame> next(std::chrono::milliseconds wait) override { return in_->pop(wait); }
    void close() override {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) return;
        closed_ = true;
        Frame f;
        f.kind = Frame::Kind::Closed;
        f.close_code = 1000;
        out_->push(f);
    }
    /// Closes with a WebSocket close code, as the relay does (relay SDD-001).
    void closeWith(int code, const std::string& reason) {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) return;
        closed_ = true;
        Frame f;
        f.kind         = Frame::Kind::Closed;
        f.close_code   = code;
        f.close_reason = reason;
        out_->push(f);
    }
    bool closed() {
        std::lock_guard<std::mutex> lk(mu_);
        return closed_;
    }

private:
    bool send(Frame::Kind k, const std::string& s) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (closed_) return false;
        }
        Frame f;
        f.kind = k;
        f.text = s;
        out_->push(f);
        return true;
    }
    std::shared_ptr<Queue> in_, out_;
    std::mutex             mu_;
    bool                   closed_ = false;
};

struct Pipe {
    std::shared_ptr<Queue> ab = std::make_shared<Queue>(), ba = std::make_shared<Queue>();
    std::unique_ptr<End> a() { return std::make_unique<End>(ba, ab); }   // reads what b sends
    std::unique_ptr<End> b() { return std::make_unique<End>(ab, ba); }
};

/// The relay as RemoteRelay sees it, in memory.
class FakeRelay {
public:
    struct Opened {
        CpapDashEndpoint ep;
        End*             install_end = nullptr;   // owned by RemoteRelay
        std::shared_ptr<End> relay_end;            // the relay's side
    };

    /// What the next control connect() answers.
    CpapDashLink::Connect next_control;

    std::unique_ptr<CpapDashLink> make(const CpapDashEndpoint& ep) {
        Pipe p;
        auto mine = std::shared_ptr<End>(p.b().release());
        auto theirs = p.a();
        std::lock_guard<std::mutex> lk(mu_);
        if (ep.path == "/v1/install") {
            CpapDashLink::Connect c = next_control;
            if (!c.ok && c.error.empty() && c.http_status == 0) c.ok = true;
            theirs->connect_result = c;
        } else {
            theirs->connect_result.ok = true;
        }
        Opened o;
        o.ep          = ep;
        o.install_end = theirs.get();
        o.relay_end   = mine;
        opened_.push_back(o);
        cv_.notify_all();
        return theirs;
    }

    std::function<std::unique_ptr<CpapDashLink>(const CpapDashEndpoint&)> factory() {
        return [this](const CpapDashEndpoint& ep) { return make(ep); };
    }

    /// Waits for the [n]th (1-based) socket opened on [path].
    std::optional<Opened> waitOpened(const std::string& path, size_t n, int ms = 5000) {
        std::unique_lock<std::mutex> lk(mu_);
        std::optional<Opened> out;
        cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] {
            size_t seen = 0;
            for (const auto& o : opened_)
                if (o.ep.path == path && ++seen == n) {
                    out = o;
                    return true;
                }
            return false;
        });
        return out;
    }
    size_t count(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto& o : opened_) n += o.ep.path == path;
        return n;
    }

private:
    std::mutex              mu_;
    std::condition_variable cv_;
    std::vector<Opened>     opened_;
};

inline std::string json(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

inline Json::Value parse(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream in(s);
    Json::parseFromStream(b, in, &v, &errs);
    return v;
}

/// The paired phone, on its end of a tunnel.
class TestPhone {
public:
    struct Response {
        int         status = 0;
        Json::Value headers;
        std::string body;
        bool        ended = false;
        int         body_frames = 0;
    };

    TestPhone(CpapDashLink& link, hms_cpap::remote::KeyPair me, hms_cpap::remote::Bytes install_pub)
        : link_(link),
          hs_(true, hms_cpap::remote::bytesOf(hms_cpap::remote::kPrologue), std::move(me),
              hms_cpap::remote::generateKeyPair(), std::move(install_pub)) {}

    /// Message 1, then waits for message 2. False when the install closed.
    bool open(int ms = 5000) {
        link_.sendBinary(hms_cpap::remote::stringOf(hs_.writeMessage1({})));
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) {
            auto f = link_.next(std::chrono::milliseconds(100));
            if (!f) continue;
            if (f->kind == Frame::Kind::Closed) return false;
            if (f->kind != Frame::Kind::Binary) continue;
            hs_.readMessage2(hms_cpap::remote::bytesOf(f->text));
            return true;
        }
        return false;
    }

    void send(uint32_t stream, hms_cpap::remote::Kind kind, const std::string& bytes = {}) {
        link_.sendBinary(hms_cpap::remote::stringOf(
            hs_.send(hms_cpap::remote::bytesOf(hms_cpap::remote::encodeFrame(stream, kind, bytes)))));
    }

    void request(uint32_t stream, const std::string& method, const std::string& path,
                 const std::string& body = {}, Json::Value headers = Json::Value(Json::objectValue)) {
        Json::Value h(Json::objectValue);
        h["method"]  = method;
        h["path"]    = path;
        h["headers"] = headers;
        send(stream, hms_cpap::remote::Kind::Req, json(h));
        for (size_t off = 0; off < body.size(); off += hms_cpap::remote::kMaxBody)
            send(stream, hms_cpap::remote::Kind::Body, body.substr(off, hms_cpap::remote::kMaxBody));
        send(stream, hms_cpap::remote::Kind::End);
    }

    /// Reads frames until [stream] ended or [ms] passed. Frames of other
    /// streams are kept for their own wait.
    Response wait(uint32_t stream, int ms = 5000, std::function<bool(const Response&)> enough = nullptr) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            Response& r = got_[stream];
            if (r.ended || (enough && enough(r))) return r;
            if (closed_ || std::chrono::steady_clock::now() >= until) return r;
            pump(std::chrono::milliseconds(50));
        }
    }

    bool closed() const { return closed_; }

    /// Reads whatever arrived for up to [wait].
    void pump(std::chrono::milliseconds wait) {
        auto f = link_.next(wait);
        if (!f) return;
        if (f->kind == Frame::Kind::Closed) {
            closed_ = true;
            return;
        }
        if (f->kind != Frame::Kind::Binary) return;
        auto fr = hms_cpap::remote::decodeFrame(
            hms_cpap::remote::stringOf(hs_.receive(hms_cpap::remote::bytesOf(f->text))));
        if (!fr) return;
        Response& r = got_[fr->stream];
        switch (fr->kind) {
            case hms_cpap::remote::Kind::Res: {
                const Json::Value h = parse(fr->bytes);
                r.status  = h["status"].asInt();
                r.headers = h["headers"];
                break;
            }
            case hms_cpap::remote::Kind::Body:
                r.body += fr->bytes;
                ++r.body_frames;
                break;
            case hms_cpap::remote::Kind::End:
                r.ended = true;
                break;
            default:
                break;
        }
    }

private:
    CpapDashLink&                     link_;
    hms_cpap::remote::HandshakeIK     hs_;
    std::map<uint32_t, Response>      got_;
    bool                              closed_ = false;
};

}  // namespace remotefake
