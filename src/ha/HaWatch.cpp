#include "ha/HaWatch.h"
#include "services/LiveHub.h"

#include <algorithm>
#include <ctime>
#include <iostream>
#include <regex>
#include <set>

namespace hms_cpap {

namespace {

const std::string kDiscoveryPrefix = "homeassistant/";

// True while HaWatch itself publishes through MQTT (a claim's removals, a
// release's replay). Those come back through the tap: they must reach the
// broker, but must not change HaWatch's own view, or a claim would empty
// the integration's snapshot.
thread_local bool t_self_publish = false;

struct SelfPublish {
    SelfPublish() { t_self_publish = true; }
    ~SelfPublish() { t_self_publish = false; }
};

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    w["emitUTF8"] = true;
    return Json::writeString(w, v);
}

bool parseJson(const std::string& text, Json::Value& out) {
    if (text.empty()) return false;
    Json::CharReaderBuilder b;
    std::string errs;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    return r->parse(text.data(), text.data() + text.size(), &out, &errs);
}

std::string scalarText(const Json::Value& v) {
    if (v.isString()) return v.asString();
    if (v.isNull()) return "";
    if (v.isBool()) return v.asBool() ? "True" : "False";
    if (v.isIntegral()) return v.isUInt64() ? std::to_string(v.asUInt64()) : std::to_string(v.asInt64());
    if (v.isDouble()) {
        std::string s = compact(v);
        return s;
    }
    return compact(v);
}

// homeassistant/<component>/[<node>/]<object>/config -> component
bool isConfigTopic(const std::string& topic, std::string* component) {
    if (topic.rfind(kDiscoveryPrefix, 0) != 0) return false;
    if (topic.size() < 7 || topic.compare(topic.size() - 7, 7, "/config") != 0) return false;
    const std::string rest = topic.substr(kDiscoveryPrefix.size());
    const auto slash = rest.find('/');
    if (slash == std::string::npos) return false;
    if (component) *component = rest.substr(0, slash);
    return std::count(rest.begin(), rest.end(), '/') >= 2;
}

std::string deviceIdOf(const Json::Value& config) {
    const Json::Value& ids = config["device"]["identifiers"];
    if (ids.isArray() && !ids.empty()) return scalarText(ids[0]);
    if (ids.isString()) return ids.asString();
    return "";
}

std::vector<std::string> availabilityTopicsOf(const Json::Value& config) {
    std::vector<std::string> topics;
    if (config["availability"].isArray())
        for (const auto& a : config["availability"])
            if (a["topic"].isString()) topics.push_back(a["topic"].asString());
    if (config["availability_topic"].isString()) topics.push_back(config["availability_topic"].asString());
    return topics;
}

}  // namespace

HaWatch& HaWatch::instance() {
    static HaWatch w;
    return w;
}

// ── Templates ────────────────────────────────────────────────────────────

std::string HaWatch::renderValue(const std::string& tmpl, const std::string& payload) {
    if (tmpl.empty()) return payload;
    // {{ value_json | length }}
    static const std::regex kLength(R"(^\{\{\s*value_json\s*\|\s*length\s*\}\}$)");
    // {{ value_json.key }} or {{ value_json.key[:N] }}, then an optional literal
    static const std::regex kField(R"(^\{\{\s*value_json\.([A-Za-z0-9_]+)(?:\[\s*:\s*(\d+)\s*\])?\s*\}\}(.*)$)");
    std::smatch m;
    Json::Value v;
    if (std::regex_match(tmpl, kLength)) {
        if (!parseJson(payload, v)) return payload;
        if (v.isArray() || v.isObject()) return std::to_string(v.size());
        if (v.isString()) return std::to_string(v.asString().size());
        return payload;
    }
    if (std::regex_match(tmpl, m, kField)) {
        if (!parseJson(payload, v) || !v.isObject()) return payload;
        std::string text = scalarText(v[m[1].str()]);
        if (m[2].matched) {
            const size_t n = std::stoul(m[2].str());
            if (text.size() > n) text = text.substr(0, n);
        }
        return text + m[3].str();
    }
    return payload;
}

Json::Value HaWatch::renderAttributes(const std::string& tmpl, const std::string& payload) {
    Json::Value v;
    const bool parsed = parseJson(payload, v);
    // {{ {'key': value_json} | tojson }}
    static const std::regex kWrap(R"(^\{\{\s*\{\s*'([A-Za-z0-9_]+)'\s*:\s*value_json\s*\}\s*\|\s*tojson\s*\}\}$)");
    std::smatch m;
    if (!tmpl.empty() && std::regex_match(tmpl, m, kWrap)) {
        Json::Value out(Json::objectValue);
        out[m[1].str()] = parsed ? v : Json::Value(payload);
        return out;
    }
    if (parsed && v.isObject()) return v;
    return Json::Value(Json::objectValue);
}

// ── The tap ──────────────────────────────────────────────────────────────

bool HaWatch::onPublish(const std::string& topic, const std::string& payload, int, bool retain) {
    std::vector<std::string> frames;
    bool to_broker = true;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        if (t_self_publish) return true;   // HaWatch's own removal or replay: broker only
        std::string component;
        if (isConfigTopic(topic, &component)) {
            Json::Value cfg;
            const bool removal = payload.empty();
            const bool owned_device = !removal && parseJson(payload, cfg) && owners_.count(deviceIdOf(cfg));
            applyConfig(topic, payload, frames);
            // A removal always reaches the broker: it is how an owned machine
            // leaves Home Assistant's MQTT integration.
            to_broker = removal || !owned_device;
        } else {
            last_payload_[topic] = payload;
            if (retain) {
                if (payload.empty()) last_retained_.erase(topic);
                else last_retained_[topic] = payload;
            }
            applyValue(topic, payload, frames);
            to_broker = !topicOwned(topic);
        }
    }
    emit(frames);
    return to_broker;
}

void HaWatch::applyConfig(const std::string& config_topic, const std::string& payload,
                          std::vector<std::string>& frames) {
    std::string component;
    isConfigTopic(config_topic, &component);
    auto known = config_topic_uid_.find(config_topic);

    if (payload.empty()) {
        // Removed: the entity leaves the snapshot.
        if (known == config_topic_uid_.end()) return;
        entities_.erase(known->second);
        config_topic_uid_.erase(known);
        frames.push_back(snapshotFrame());
        return;
    }

    Json::Value cfg;
    if (!parseJson(payload, cfg) || !cfg.isObject() || !cfg["unique_id"].isString()) return;
    const std::string uid = cfg["unique_id"].asString();
    auto it = entities_.find(uid);
    if (it != entities_.end() && it->second.config == cfg && it->second.config_topic == config_topic)
        return;   // an identical re-announce changes nothing

    Entity e = (it != entities_.end()) ? it->second : Entity{};
    e.uid = uid;
    e.component = component;
    e.config_topic = config_topic;
    e.config = cfg;
    e.device = deviceIdOf(cfg);
    e.availability_topics = availabilityTopicsOf(cfg);
    if (!e.device.empty() && cfg["device"].isObject()) device_blocks_[e.device] = cfg["device"];
    if (known != config_topic_uid_.end() && known->second != uid) entities_.erase(known->second);
    config_topic_uid_[config_topic] = uid;

    // A value may have arrived before its config: pick it up now.
    const std::string st = cfg["state_topic"].asString();
    if (!st.empty()) {
        auto v = last_payload_.find(st);
        if (v != last_payload_.end()) {
            e.state = renderValue(cfg["value_template"].asString(), v->second);
            e.has_state = true;
        }
    }
    const std::string at = cfg["json_attributes_topic"].asString();
    if (!at.empty()) {
        auto v = last_payload_.find(at);
        if (v != last_payload_.end())
            e.attrs = renderAttributes(cfg["json_attributes_template"].asString(), v->second);
    }
    if (!e.availability_topics.empty()) {
        const std::string on = cfg.get("payload_available", "online").asString();
        bool all = true;
        for (const auto& t : e.availability_topics) {
            auto v = last_payload_.find(t);
            if (v == last_payload_.end() || v->second != on) { all = false; break; }
        }
        e.available = all;
    }
    entities_[uid] = std::move(e);
    frames.push_back(snapshotFrame());
}

void HaWatch::applyValue(const std::string& topic, const std::string& payload,
                         std::vector<std::string>& frames) {
    for (auto& [uid, e] : entities_) {
        const Json::Value& cfg = e.config;
        bool changed = false;
        Json::Value frame(Json::objectValue);
        if (cfg["state_topic"].asString() == topic) {
            const std::string rendered = renderValue(cfg["value_template"].asString(), payload);
            if (!e.has_state || rendered != e.state) {
                e.state = rendered;
                e.has_state = true;
                changed = true;
            }
        }
        if (cfg["json_attributes_topic"].asString() == topic) {
            Json::Value attrs = renderAttributes(cfg["json_attributes_template"].asString(), payload);
            if (attrs != e.attrs) {
                e.attrs = attrs;
                changed = true;
            }
        }
        if (changed) {
            frame["t"] = "state";
            frame["uid"] = uid;
            frame["state"] = e.state;
            if (!e.attrs.empty()) frame["attrs"] = e.attrs;
            frames.push_back(compact(frame));
        }
        if (std::find(e.availability_topics.begin(), e.availability_topics.end(), topic)
            != e.availability_topics.end()) {
            const std::string on = cfg.get("payload_available", "online").asString();
            bool all = true;
            for (const auto& t : e.availability_topics) {
                const std::string v = (t == topic) ? payload
                    : (last_payload_.count(t) ? last_payload_.at(t) : std::string());
                if (v != on) { all = false; break; }
            }
            if (all != e.available) {
                e.available = all;
                Json::Value a(Json::objectValue);
                a["t"] = "available";
                a["uid"] = uid;
                a["available"] = all;
                frames.push_back(compact(a));
            }
        }
    }
}

bool HaWatch::topicOwned(const std::string& topic) const {
    if (owners_.empty()) return false;
    for (const auto& [uid, e] : entities_) {
        if (!owners_.count(e.device)) continue;
        const Json::Value& cfg = e.config;
        if (cfg["state_topic"].asString() == topic || cfg["json_attributes_topic"].asString() == topic)
            return true;
        if (std::find(e.availability_topics.begin(), e.availability_topics.end(), topic)
            != e.availability_topics.end())
            return true;
    }
    return false;
}

// ── Frames ───────────────────────────────────────────────────────────────

Json::Value HaWatch::entityDesc(const Entity& e) const {
    const Json::Value& c = e.config;
    Json::Value d(Json::objectValue);
    d["uid"] = e.uid;
    d["component"] = e.component;
    d["name"] = c["name"].isString() ? c["name"] : Json::Value(e.uid);
    d["device"] = e.device;
    if (c["unit_of_measurement"].isString()) d["unit"] = c["unit_of_measurement"];
    if (c["device_class"].isString()) d["device_class"] = c["device_class"];
    if (c["state_class"].isString()) d["state_class"] = c["state_class"];
    if (c["icon"].isString()) d["icon"] = c["icon"];
    if (c["entity_category"].isString()) d["entity_category"] = c["entity_category"];
    if (c["suggested_display_precision"].isInt()) d["precision"] = c["suggested_display_precision"];
    if (e.component == "binary_sensor") {
        d["on"] = c.get("payload_on", "ON");
        d["off"] = c.get("payload_off", "OFF");
    }
    d["state"] = e.has_state ? Json::Value(e.state) : Json::Value(Json::nullValue);
    if (!e.attrs.empty()) d["attrs"] = e.attrs;
    d["available"] = e.available;
    return d;
}

Json::Value HaWatch::devicesJson() const {
    Json::Value out(Json::arrayValue);
    for (const auto& [id, block] : device_blocks_) {
        Json::Value d(Json::objectValue);
        d["id"] = id;
        for (const char* k : {"name", "manufacturer", "model", "sw_version", "hw_version"})
            if (block[k].isString()) d[k] = block[k];
        if (block["serial_number"].isString()) d["serial"] = block["serial_number"];
        if (block["via_device"].isString()) d["via"] = block["via_device"];
        out.append(d);
    }
    return out;
}

std::string HaWatch::snapshotFrame() const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    Json::Value f(Json::objectValue);
    f["t"] = "snapshot";
    f["server"] = server_;
    f["devices"] = devicesJson();
    Json::Value ents(Json::arrayValue);
    for (const auto& [uid, e] : entities_) ents.append(entityDesc(e));
    f["entities"] = ents;
    f["actions"] = actions_;
    return compact(f);
}

void HaWatch::setServer(const Json::Value& server) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    server_ = server;
}

void HaWatch::setActions(const Json::Value& actions) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    actions_ = actions.isArray() ? actions : Json::Value(Json::arrayValue);
}

void HaWatch::setFrameSink(FrameSink sink) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    sink_ = std::move(sink);
}

void HaWatch::setRawPublish(RawPublish publish) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    raw_publish_ = std::move(publish);
}

void HaWatch::emit(const std::vector<std::string>& frames) {
    if (frames.empty()) return;
    FrameSink sink;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        sink = sink_;
    }
    if (!sink) return;
    for (const auto& f : frames) sink(f);
}

// ── Ownership ────────────────────────────────────────────────────────────

HaWatch::ClaimResult HaWatch::claim(const std::vector<std::string>& device_ids, const std::string& ha_id,
                                    const std::string& name, std::string* other_owner) {
    std::vector<std::pair<std::string, std::string>> removals;   // config topic -> ""
    std::function<void(const std::vector<Owner>&)> persist;
    std::vector<Owner> snapshot;
    RawPublish raw;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        for (const auto& id : device_ids) {
            auto o = owners_.find(id);
            if (o != owners_.end() && o->second.ha_id != ha_id) {
                if (other_owner) *other_owner = o->second.name.empty() ? o->second.ha_id : o->second.name;
                return ClaimResult::OwnedByOther;
            }
        }
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        bool changed = false;
        for (const auto& id : device_ids) {
            auto& o = owners_[id];
            if (o.ha_id.empty()) { o.since = now; changed = true; }
            o.device_id = id;
            o.ha_id = ha_id;
            if (o.name != name) { o.name = name; changed = true; }
        }
        for (const auto& [uid, e] : entities_)
            if (std::find(device_ids.begin(), device_ids.end(), e.device) != device_ids.end())
                removals.emplace_back(e.config_topic, "");
        persist = changed ? on_owners_changed_ : nullptr;
        snapshot = ownersLocked();
        raw = raw_publish_;
    }
    // Outside the lock: these publishes come back through onPublish, marked
    // as HaWatch's own so they reach the broker and leave this view alone.
    if (raw) {
        SelfPublish self;
        for (const auto& [topic, payload] : removals) raw(topic, payload, true);
    }
    if (persist) persist(snapshot);
    return ClaimResult::Ok;
}

void HaWatch::release(const std::string& ha_id, const std::vector<std::string>& device_ids) {
    std::vector<std::pair<std::string, std::string>> replay;
    std::function<void(const std::vector<Owner>&)> persist;
    std::vector<Owner> snapshot;
    RawPublish raw;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        std::set<std::string> freed;
        for (auto it = owners_.begin(); it != owners_.end();) {
            const bool match = it->second.ha_id == ha_id &&
                (device_ids.empty() ||
                 std::find(device_ids.begin(), device_ids.end(), it->first) != device_ids.end());
            if (match) { freed.insert(it->first); it = owners_.erase(it); }
            else ++it;
        }
        if (freed.empty()) return;
        // MQTT gets the machine back as it is now: its configs, then its last
        // retained values.
        for (const auto& [uid, e] : entities_) {
            if (!freed.count(e.device)) continue;
            replay.emplace_back(e.config_topic, compact(e.config));
        }
        for (const auto& [uid, e] : entities_) {
            if (!freed.count(e.device)) continue;
            for (const std::string t : {e.config["state_topic"].asString(),
                                        e.config["json_attributes_topic"].asString()}) {
                auto v = last_retained_.find(t);
                if (!t.empty() && v != last_retained_.end()) replay.emplace_back(t, v->second);
            }
        }
        persist = on_owners_changed_;
        snapshot = ownersLocked();
        raw = raw_publish_;
    }
    if (raw) {
        SelfPublish self;
        std::set<std::string> sent;
        for (const auto& [topic, payload] : replay)
            if (sent.insert(topic).second) raw(topic, payload, true);
    }
    if (persist) persist(snapshot);
}

bool HaWatch::owned(const std::string& device_id) const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return owners_.count(device_id) > 0;
}

std::vector<HaWatch::Owner> HaWatch::ownersLocked() const {
    std::vector<Owner> out;
    for (const auto& [id, o] : owners_) out.push_back(withPresence(o));
    return out;
}

std::vector<HaWatch::Owner> HaWatch::owners() const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return ownersLocked();
}

void HaWatch::loadOwners(const std::vector<Owner>& owners) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    owners_.clear();
    for (const auto& o : owners) {
        if (o.device_id.empty() || o.ha_id.empty()) continue;
        Owner kept = o;
        kept.connected = false;
        kept.last_ping = 0;
        kept.rtt_ms = -1;
        owners_[o.device_id] = kept;
    }
}

void HaWatch::setOnOwnersChanged(std::function<void(const std::vector<Owner>&)> fn) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    on_owners_changed_ = std::move(fn);
}

// ── Presence ─────────────────────────────────────────────────────────────

// Presence is kept per Home Assistant, owner or not: the integration says
// hello before it claims anything.
void HaWatch::hello(const std::string& ha_id, const std::string& version, int64_t now) {
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        auto& p = presence_[ha_id];
        p.connected = true;
        p.version = version;
        p.last_ping = now;
    }
    liveChanged("owner");   // SDD-092: the owner notice says who is connected
}

void HaWatch::ping(const std::string& ha_id, int64_t now, int64_t rtt_ms) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto& p = presence_[ha_id];
    p.connected = true;
    p.last_ping = now;
    if (rtt_ms >= 0) p.rtt_ms = rtt_ms;
}

void HaWatch::disconnected(const std::string& ha_id) {
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        auto it = presence_.find(ha_id);
        if (it != presence_.end()) it->second.connected = false;
    }
    liveChanged("owner");   // SDD-092
}

HaWatch::Owner HaWatch::withPresence(const Owner& o) const {
    Owner out = o;
    auto it = presence_.find(o.ha_id);
    if (it != presence_.end()) {
        out.connected = it->second.connected;
        out.last_ping = it->second.last_ping;
        out.rtt_ms = it->second.rtt_ms;
        out.version = it->second.version;
    }
    return out;
}

Json::Value HaWatch::presenceJson(int64_t now) const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    Json::Value out(Json::arrayValue);
    for (const auto& [id, owner] : owners_) {
        const Owner o = withPresence(owner);
        Json::Value p(Json::objectValue);
        p["device_id"] = id;
        p["ha_id"] = o.ha_id;
        p["name"] = o.name;
        p["since"] = Json::Int64(o.since);
        p["connected"] = o.connected;
        p["version"] = o.version;
        if (o.last_ping > 0) {
            p["last_ping"] = Json::Int64(o.last_ping);
            p["age_s"] = Json::Int64(std::max<int64_t>(0, now - o.last_ping));
        } else {
            p["last_ping"] = Json::Value(Json::nullValue);
        }
        if (o.rtt_ms >= 0) p["rtt_ms"] = Json::Int64(o.rtt_ms);
        out.append(p);
    }
    return out;
}

// ── Introspection ────────────────────────────────────────────────────────

Json::Value HaWatch::entityJson(const std::string& uid) const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = entities_.find(uid);
    return it == entities_.end() ? Json::Value(Json::nullValue) : entityDesc(it->second);
}

size_t HaWatch::entityCount() const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return entities_.size();
}

void HaWatch::reset() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    entities_.clear();
    config_topic_uid_.clear();
    device_blocks_.clear();
    last_payload_.clear();
    last_retained_.clear();
    owners_.clear();
    presence_.clear();
    server_ = Json::Value(Json::objectValue);
    actions_ = Json::Value(Json::arrayValue);
    sink_ = nullptr;
    raw_publish_ = nullptr;
    on_owners_changed_ = nullptr;
}

}  // namespace hms_cpap
