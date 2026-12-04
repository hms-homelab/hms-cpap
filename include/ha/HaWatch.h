#pragma once
//
// SDD-090: the CpapDash Home Assistant integration's view of this install.
//
// Every MQTT publish in the process passes through onPublish() (hms_shared's
// publish tap), with or without a broker. HaWatch reads the Home Assistant
// discovery configs and the states that follow them, so it always holds the
// same entities MQTT discovery announces, by the same unique ids, and turns
// each change into a frame for the integration's watch socket
// (controllers/HaWatchSocket.h, /api/ha/watch).
//
// A machine the integration owns (claim()) is kept off the broker: its
// discovery configs are removed there and its states stop going out. MQTT is
// unchanged for every machine the integration does not own. Ownership changes
// only on an explicit event (claim, release), never on a timer and never
// because the integration went quiet; presence (hello, ping) is recorded for
// display only.
//
#include <json/json.h>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hms_cpap {

class HaWatch {
public:
    /// Sends one frame to every watch socket.
    using FrameSink = std::function<void(const std::string& frame)>;
    /// Publishes through MQTT (it passes the tap again, which forwards it).
    using RawPublish = std::function<void(const std::string& topic, const std::string& payload, bool retain)>;

    struct Owner {
        std::string device_id;   // the machine (MQTT device identifier)
        std::string ha_id;       // the Home Assistant instance that owns it
        std::string name;        // what that Home Assistant calls itself
        int64_t since = 0;       // unix seconds
        // Presence, not persisted.
        bool connected = false;
        int64_t last_ping = 0;   // unix seconds, 0 = never
        int64_t rtt_ms = -1;
        std::string version;     // the integration's version
    };

    enum class ClaimResult { Ok, OwnedByOther };

    static HaWatch& instance();

    /// The MQTT publish tap. True: send on to the broker as usual.
    bool onPublish(const std::string& topic, const std::string& payload, int qos, bool retain);

    /// The snapshot frame: server, devices, entities (with their states), actions.
    std::string snapshotFrame() const;
    void setServer(const Json::Value& server);   // {id, name, version}
    void setActions(const Json::Value& actions); // array of {id, name, device, method, path, body?}

    void setFrameSink(FrameSink sink);
    void setRawPublish(RawPublish publish);

    // ── Ownership (explicit events only) ────────────────────────────────
    ClaimResult claim(const std::vector<std::string>& device_ids, const std::string& ha_id,
                      const std::string& name, std::string* other_owner = nullptr);
    /// Gives these machines back to MQTT (all of this ha_id's when empty).
    void release(const std::string& ha_id, const std::vector<std::string>& device_ids = {});
    bool owned(const std::string& device_id) const;
    std::vector<Owner> owners() const;
    /// Loads the persisted owners at start (presence fields ignored).
    void loadOwners(const std::vector<Owner>& owners);
    /// Called after every claim or release, to persist the list.
    void setOnOwnersChanged(std::function<void(const std::vector<Owner>&)> fn);

    // ── Presence (information only) ─────────────────────────────────────
    void hello(const std::string& ha_id, const std::string& version, int64_t now);
    void ping(const std::string& ha_id, int64_t now, int64_t rtt_ms = -1);
    void disconnected(const std::string& ha_id);
    /// For /health/details and the Devices page.
    Json::Value presenceJson(int64_t now) const;

    /// The resolved state of one entity (tests, debugging).
    Json::Value entityJson(const std::string& uid) const;
    size_t entityCount() const;

    /// Clears everything (tests).
    void reset();

    /// The few value templates hms-cpap's discovery configs use, evaluated
    /// here so the integration gets plain values. Unknown templates pass the
    /// payload through.
    static std::string renderValue(const std::string& tmpl, const std::string& payload);
    static Json::Value renderAttributes(const std::string& tmpl, const std::string& payload);

private:
    struct Entity {
        std::string uid, component, config_topic, device;
        Json::Value config;              // the discovery config as published
        std::string state;               // rendered
        Json::Value attrs = Json::Value(Json::objectValue);
        bool has_state = false;
        std::vector<std::string> availability_topics;
        bool available = true;
    };

    HaWatch() = default;
    Json::Value entityDesc(const Entity& e) const;
    Json::Value devicesJson() const;
    void applyConfig(const std::string& config_topic, const std::string& payload,
                     std::vector<std::string>& frames);
    void applyValue(const std::string& topic, const std::string& payload,
                    std::vector<std::string>& frames);
    bool topicOwned(const std::string& topic) const;   // under mu_
    void emit(const std::vector<std::string>& frames);
    std::vector<Owner> ownersLocked() const;

    mutable std::recursive_mutex mu_;
    std::map<std::string, Entity> entities_;                 // uid -> entity
    std::map<std::string, std::string> config_topic_uid_;    // config topic -> uid
    std::map<std::string, Json::Value> device_blocks_;       // device id -> MQTT device block
    std::map<std::string, std::string> last_payload_;        // any topic -> last payload (values before their config)
    std::map<std::string, std::string> last_retained_;       // retained values, replayed on release
    std::map<std::string, Owner> owners_;                    // device id -> owner
    struct Presence { bool connected = false; int64_t last_ping = 0; int64_t rtt_ms = -1; std::string version; };
    std::map<std::string, Presence> presence_;               // ha_id -> presence, owner or not yet
    Owner withPresence(const Owner& o) const;                // under mu_
    Json::Value server_ = Json::Value(Json::objectValue);
    Json::Value actions_ = Json::Value(Json::arrayValue);
    FrameSink sink_;
    RawPublish raw_publish_;
    std::function<void(const std::vector<Owner>&)> on_owners_changed_;
};

}  // namespace hms_cpap
