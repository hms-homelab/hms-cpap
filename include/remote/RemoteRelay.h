#pragma once
//
// hms-cpap SDD-100 R1, R2, R3: the switch and the relay's control socket.
//
// While "Let my paired phones reach this install from anywhere" is on and a
// CpapDash token is set, hms-cpap holds wss://hms.cpapdash.com/v1/install
// (cpapdash-relay SDD-001 D3). Each `dial` opens one tunnel socket and runs one
// Channel on it. Switched off: `{"type":"off"}`, then the control socket and
// every channel close at once. Nothing here touches capture or the stream.
//
#include "remote/Channel.h"
#include "services/CpapDashLink.h"

#include <json/json.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hms_cpap::remote {

class RemoteRelay {
public:
    using LinkFactory = std::function<std::unique_ptr<CpapDashLink>(const CpapDashEndpoint&)>;

    struct Settings {
        bool        enabled = false;
        std::string token;
    };
    struct Timing {
        std::chrono::milliseconds connect_timeout{15000};
        std::chrono::milliseconds tunnel_timeout{10000};    ///< the relay waits 10 s for a dial's answer
        std::chrono::milliseconds handshake_wait{10000};
        std::chrono::milliseconds backoff_min{1000};
        std::chrono::milliseconds backoff_max{60000};
        std::chrono::milliseconds replaced_wait{60000};
        /// 402: the account has no Remote access (yet). Asked again this
        /// often, or at once when the settings change.
        std::chrono::milliseconds no_plan_wait{3600000};
        double                    ping_every_s = 30.0;
    };

    RemoteRelay(LinkFactory factory, std::string install_id, std::string version,
                std::function<ChannelDeps()> channel_deps);
    ~RemoteRelay();

    /// The relay's host and port; tests point it at a fake.
    void setEndpoint(bool tls, std::string host, uint16_t port);
    void setTiming(const Timing& t);

    void apply(const Settings& s);
    void start();
    void stop();
    /// Told when status() changes: the state, the address, a channel opening
    /// or closing. Set before start().
    void setListener(std::function<void()> l) { listener_ = std::move(l); }

    /// R10: the card's state. `state` is one of off, no_token, connecting,
    /// connected, token_refused, other_account, replaced, no_plan.
    Json::Value status() const;
    /// R10: Remove. Closes that phone's open channels at once.
    void closePhone(const std::string& id);
    /// Open channels (paired, handshake done).
    size_t openChannels() const;

private:
    struct Tunnel {
        std::shared_ptr<Channel> channel;
        std::thread              thread;
        std::atomic<bool>        done{false};
    };

    void run();
    void openTunnel(const std::string& id, const std::string& token);
    void closeAllTunnels();
    void reapTunnels(bool all);
    void setState(const std::string& state, const std::string& message = "");
    bool changed(uint64_t gen) const;
    /// Waits up to [d] or until the settings change or stop(); true when
    /// they changed (or stop).
    bool waitOrChange(uint64_t gen, std::chrono::milliseconds d);
    CpapDashEndpoint endpoint(const std::string& path) const;

    LinkFactory                  factory_;
    std::string                  install_id_;
    std::string                  version_;
    std::function<ChannelDeps()> channel_deps_;
    std::function<void()>        listener_;
    Timing                       timing_;
    bool                         tls_ = true;
    std::string                  host_ = "hms.cpapdash.com";
    uint16_t                     port_ = 443;

    mutable std::mutex           mu_;
    std::condition_variable      cv_;
    Settings                     settings_;
    uint64_t                     gen_ = 0;
    bool                         stop_ = false;
    std::thread                  thread_;

    std::string                  state_ = "off";
    std::string                  message_;
    std::string                  name_, address_;

    mutable std::mutex           tun_mu_;
    std::list<std::unique_ptr<Tunnel>> tunnels_;
};

}  // namespace hms_cpap::remote
