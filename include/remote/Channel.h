#pragma once
//
// hms-cpap SDD-100 R6, R8, R9: one phone's tunnel.
//
// The tunnel socket is already open (RemoteRelay opened it on the relay's
// dial). The channel reads the phone's Noise message 1, closes at once when
// the phone's key is not paired, answers message 2, and then carries the
// phone's requests: up to kMaxStreams at once, each handed to the forwarder
// (hms-cpap's own listener, R9) and answered as res, body frames and end.
//
#include "remote/Frames.h"
#include "remote/Noise.h"
#include "services/CpapDashLink.h"

#include <json/json.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hms_cpap::remote {

/// One request as the phone sent it, the body whole.
struct Request {
    std::string method;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string phone_id;
};

/// Where the forwarder writes the answer. Each returns false when the
/// channel is gone or the stream was cancelled, and the forwarder stops.
struct ResponseSink {
    std::function<bool(int status, const Json::Value& headers)> head;
    std::function<bool(const std::string& chunk)>               body;
};

/// Answers one request. Returns without calling head() when it could not be
/// answered at all; the channel then sends 502.
using Forwarder = std::function<void(const Request&, ResponseSink&, const std::atomic<bool>& cancelled)>;

struct ChannelDeps {
    KeyPair                              install_key;
    std::function<bool(const Bytes&)>    is_paired;
    std::function<void(const Bytes&)>    used;   ///< a paired phone opened a channel
    Forwarder                            forward;
};

class Channel {
public:
    /// A body larger than this gets 413.
    static constexpr size_t kMaxRequestBody = 64u * 1024u * 1024u;

    Channel(std::unique_ptr<CpapDashLink> link, ChannelDeps deps);
    ~Channel();

    /// Runs until the phone or the relay closes the tunnel, the phone is not
    /// paired, the handshake does not come within [handshake_wait], or
    /// close() is called. Blocks.
    void run(std::chrono::milliseconds handshake_wait);
    /// From any thread: ends run() soon after.
    void close();

    /// The phone's key id once message 1 was read, else empty.
    std::string phoneId() const;
    bool paired() const { return paired_.load(); }
    uint64_t bytesIn() const { return bytes_in_.load(); }
    uint64_t bytesOut() const { return bytes_out_.load(); }

private:
    struct Stream {
        Request                 req;
        bool                    ended = false;
        bool                    too_big = false;
        std::atomic<bool>       cancelled{false};
        std::atomic<bool>       finished{false};   ///< its worker has returned
        std::thread             worker;
    };

    bool handshake(std::chrono::milliseconds wait);
    void handle(const Frame& f);
    void startWorker(uint32_t id, const std::shared_ptr<Stream>& s);
    bool sendFrame(uint32_t stream, Kind kind, const std::string& bytes = {});
    void finish(uint32_t id);
    void reap();      // joins the workers that have returned
    void joinAll();

    std::unique_ptr<CpapDashLink> link_;
    ChannelDeps                   deps_;
    std::unique_ptr<HandshakeIK>  hs_;
    std::atomic<bool>             closing_{false};
    std::atomic<bool>             paired_{false};
    std::atomic<uint64_t>         bytes_in_{0}, bytes_out_{0};

    mutable std::mutex            id_mu_;
    std::string                   phone_id_;

    std::mutex                    send_mu_;   // the send cipher's nonce, and the socket
    std::mutex                    streams_mu_;
    std::map<uint32_t, std::shared_ptr<Stream>> streams_;
    std::vector<std::shared_ptr<Stream>>        done_;   // workers to join
    uint32_t                      last_stream_ = 0;
};

/// R9: a forwarder to http://127.0.0.1:[port], every request marked with
/// X-Hms-Remote: [secret] and X-Hms-Remote-Phone: <key id>.
Forwarder makeLocalForwarder(uint16_t port, std::string secret);

/// R9: the per-process value of X-Hms-Remote. Made once, never logged, never
/// leaves the process.
const std::string& requestSecret();
/// True when a request carried the right X-Hms-Remote, so it came through a
/// tunnel. A request from the home network that sends the header with any
/// other value counts as local.
bool cameThroughTunnel(const std::string& header_value);

}  // namespace hms_cpap::remote
