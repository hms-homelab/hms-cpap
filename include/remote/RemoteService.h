#pragma once
//
// hms-cpap SDD-100: the remote access pieces in one place, and the answers to
// its routes (R5, R10) as status + JSON, with no Drogon, so the tests drive
// them directly. The routes themselves (src/controllers/RemoteRoutes.cpp)
// only read the request and write these answers.
//
#include "remote/Pairing.h"
#include "remote/RemoteRelay.h"

#include <json/json.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace hms_cpap::remote {

struct Answer {
    int         status = 200;
    Json::Value body;
};

class RemoteService {
public:
    RemoteService(std::string data_dir, RemoteRelay::LinkFactory factory, std::string install_id,
                  std::string version, Forwarder forward);
    ~RemoteService();

    RemoteRelay& relay() { return *relay_; }
    PhoneStore& phones() { return phones_; }
    /// R1: the switch and the token, from the config.
    void apply(bool enabled, const std::string& token);
    /// Told with get()'s body whenever it changes: a pairing asked, answered
    /// or removed, the relay's state or address, a channel opening or closing.
    /// The Settings card follows it on the watch socket. Set before start.
    void setListener(std::function<void(const Json::Value&)> l);

    /// The state, as the watch socket's `remote` frames carry it.
    /// `relay_available` (platform SDD-080 D10) is the page's last answer.
    Answer get();
    /// GET /api/remote: asks the relay first (the page opening is the event,
    /// not a timer), then get().
    Answer getForPage();

    /// Whether the relay answers (GET https://hms.cpapdash.com/v1/status is a
    /// 200 naming cpapdash-relay). Tests set their own.
    using RelayProbe = std::function<bool()>;
    void setRelayProbe(RelayProbe p) { probe_ = std::move(p); }
    /// The real probe, 5 s at most.
    static bool probeRelay(const std::string& host = "hms.cpapdash.com");
    /// POST /api/remote/pair {phone_key, name}. [through_tunnel]: R5 refuses.
    Answer pair(const Json::Value& body, bool through_tunnel);
    /// GET /api/remote/pair/{id}
    Answer pairState(const std::string& id, bool through_tunnel);
    /// POST /api/remote/pair/{id}/confirm and .../decline
    Answer answer(const std::string& id, bool confirm);
    /// DELETE /api/remote/phones/{id}
    Answer removePhone(const std::string& id);

    const std::string& installId() const { return install_id_; }
    /// The install's key, made on first need (pairing or the switch).
    const KeyPair& installKey();

private:
    static Answer refusedThroughTunnel();
    void changed();

    std::function<void(const Json::Value&)> listener_;
    RelayProbe                              probe_ = [] { return probeRelay(); };
    std::atomic<bool>                       relay_available_{true};

    std::string                  data_dir_;
    std::string                  install_id_;
    std::mutex                   key_mu_;
    std::optional<KeyPair>       key_;
    PhoneStore                   phones_;
    Pairings                     pairings_;
    Forwarder                    forward_;
    std::unique_ptr<RemoteRelay> relay_;
};

}  // namespace hms_cpap::remote
