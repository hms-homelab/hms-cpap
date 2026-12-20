#pragma once
//
// hms-cpap SDD-105: "Disconnect from CpapDash". The install asks CpapDash to
// unlink it, then stops dialling with the token it held, so the cloud cannot
// link it back on its own.
//
// POST /ingest/v1/hms/unlink with the token and the install id, the same
// values the socket opens with. The order of operations is the point of this
// class (SDD-105, "Order of operations"):
//   1. refuse through a paired phone's tunnel, one press at a time;
//   2. quiet the stream and the relay in memory, so nothing can dial between
//      the cloud's answer and the clear; the stream is paused, its switch is
//      not flipped, so a "not done" does not wipe its list of sent files;
//   3. call the cloud;
//   4. not done (no answer, or any status but 200, 401, 404): put the services
//      back as the config says, change nothing, answer 502;
//   5. done: clear the token, the nights switch, the mirror and the relay, then
//      save; a save that fails twice is retried by the next press, with no
//      second call to the cloud, unless a token was set since: then the
//      pending save is dropped and the press runs in full for the new token.
//
// No Drogon and no AppConfig here: the config, the running services and the
// cloud call are injected, so the whole order runs in the unit tests.
//
#include "services/CpapDashLink.h"

#include <json/json.h>

#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace hms_cpap {

class CpapDashDisconnect {
public:
    /// The config's cpapdash block, the fields this service reads and writes.
    struct Settings {
        bool        enabled = false;
        std::string api_url;
        std::string token;
        bool        auto_sync = false;
        bool        stream = false;
        bool        support_logs = false;
        bool        remote = false;
    };

    /// The HTTP request the cloud call makes.
    struct Request {
        std::string                                      url;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string                                      body;
        std::chrono::milliseconds                        timeout{15000};
    };

    /// What came back. status 0 means no answer at all (DNS, connect, TLS,
    /// timeout); reason then holds the transport's words.
    struct Reply {
        int         status = 0;
        std::string body;
        std::string reason;
    };

    using Transport = std::function<Reply(const Request&)>;

    /// The seams to the rest of hms-cpap. Each one is a plain call, so the
    /// tests record the order they are made in.
    struct Hooks {
        /// The config's block as it is now.
        std::function<Settings()> load;
        /// Writes the block into the config in memory. Nothing is saved here.
        std::function<void(const Settings&)> store;
        /// Saves the config to disk. True when it was saved.
        std::function<bool()> persist;
        /// Applies the block to the running services (mirror, stream, relay).
        /// Nothing is saved here.
        std::function<void(const Settings&)> apply;
        /// Holds the card stream's connection closed (true) or lets it dial
        /// again (false), without touching its switch, so the list of files
        /// already sent survives a Disconnect the cloud does not confirm.
        std::function<void(bool)> pause_stream;
        /// Tells the open Settings pages to reload (SDD-092).
        std::function<void()> announce;
    };

    /// An answer for the route: a status and its JSON body.
    struct Answer {
        int         status = 200;
        Json::Value body;
    };

    /// [ep] gives the host and port the socket uses (the stream's endpoint,
    /// SDD-105 Q6). [transport] defaults to libcurl; tests pass their own.
    CpapDashDisconnect(CpapDashEndpoint ep, std::string install_id, std::string version, Hooks hooks,
                       Transport transport = {}, std::chrono::milliseconds timeout = std::chrono::milliseconds(15000));

    /// POST /api/cpapdash/disconnect. [through_tunnel]: the request came through
    /// a paired phone's relay, which SDD-105 Q2 refuses.
    Answer disconnect(bool through_tunnel);

private:
    struct Done {
        int         http_status = 0;
        std::string cloud;   ///< unlinked | not_linked | token_unknown | not_found
    };

    struct Outcome {
        bool        done = false;
        bool        unreachable = false;
        int         status = 0;
        std::string cloud;
        std::string reason;  ///< for the log: the transport's words, or "HTTP n"
    };

    Request makeRequest(const std::string& token) const;
    static Outcome classify(const Reply& r);
    Answer finish(const Done& d, int save_attempts);

    CpapDashEndpoint ep_;
    std::string      install_id_;
    std::string      version_;
    Hooks            hooks_;
    Transport        transport_;
    std::chrono::milliseconds timeout_;

    /// One press at a time: a second press while one runs gets 409 busy.
    std::mutex run_mu_;
    /// The cloud has unlinked this install, but the save did not happen. The
    /// next press retries only the save (SDD-105 step 6).
    bool save_pending_ = false;
    Done pending_;
};

}  // namespace hms_cpap
