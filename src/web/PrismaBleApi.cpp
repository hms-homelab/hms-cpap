#include "web/PrismaBleApi.h"

#include <algorithm>

namespace hms_cpap::prismaapi {

namespace {

constexpr int kNightsShown = 7;

Reply refuse(int status, const std::string& result) {
    Reply r;
    r.status = status;
    r.body["ok"] = false;
    r.body["result"] = result;
    return r;
}

Reply unavailable(bool compiled) { return refuse(409, compiled ? "disabled" : "not_compiled"); }

}  // namespace

Reply status(const PrismaBleReader* r, bool compiled, bool enabled, const Trigger& trigger) {
    Reply out;
    Json::Value& b = out.body;
    b["compiled"] = compiled;
    b["enabled"] = enabled;
    b["backend"] = ble::backendName();
    b["trigger"] = trigger.sources.empty() ? "manual" : "night_end";
    Json::Value srcs(Json::arrayValue);
    for (const auto& s : trigger.sources) srcs.append(s);
    b["night_sources"] = srcs;
    b["read_mode"] = trigger.read_mode;
    b["read_at"] = trigger.read_at;
    b["next_read_at"] = static_cast<Json::Int64>(trigger.next_read_at);
    b["machine"] = Json::nullValue;
    b["last_read"] = Json::nullValue;
    b["nights"] = Json::Value(Json::arrayValue);
    Json::Value pairing(Json::objectValue);
    pairing["state"] = "idle";
    pairing["seconds_left"] = 0;
    pairing["machine_name"] = "";
    pairing["error"] = "";
    Json::Value link(Json::objectValue);
    link["state"] = "off";
    link["detail"] = "";
    link["connected_since"] = 0;
    link["last_heard"] = 0;
    link["therapy"] = "unknown";
    if (!r) {
        b["paired"] = false;
        b["pairing_running"] = false;
        b["read_pending"] = false;
        b["pairing"] = pairing;
        b["link"] = link;
        return out;
    }
    const auto st = r->store().load();
    b["paired"] = r->paired();
    b["pairing_running"] = r->pairing();
    b["read_pending"] = r->readPending();
    const auto ps = r->pairStatus();
    pairing["state"] = PrismaBleReader::stateCode(ps.state);
    pairing["seconds_left"] = ps.seconds_left;
    pairing["machine_name"] = ps.machine_name;
    pairing["error"] = ps.error;
    b["pairing"] = pairing;
    const auto ls = r->linkStatus();
    link["state"] = PrismaBleReader::linkCode(ls.state);
    link["detail"] = ls.detail;
    link["connected_since"] = static_cast<Json::Int64>(ls.connected_since);
    link["last_heard"] = static_cast<Json::Int64>(ls.last_heard);
    link["therapy"] = ls.therapy;
    b["link"] = link;
    if (st.paired) {
        Json::Value m(Json::objectValue);
        m["name"] = st.paired->name;
        m["address"] = st.paired->address;
        m["serial"] = st.paired->serial;
        m["paired_at"] = static_cast<Json::Int64>(st.paired->paired_at);
        auto it = st.machines.find(st.paired->serial);
        const bool known = it != st.machines.end();
        m["device_type"] = known ? it->second.device_type : "";
        m["extended_type"] = known ? it->second.extended_type : "";
        m["model_name"] = known ? it->second.model_name : "";
        m["product_code"] = known ? it->second.product_code : "";
        m["firmware"] = known ? it->second.firmware : "";
        m["firmware_before"] = known ? it->second.firmware_before : "";
        m["firmware_changed_at"] = static_cast<Json::Int64>(known ? it->second.firmware_changed_at : 0);
        b["machine"] = m;
        if (known && it->second.last_attempt_at > 0) {
            Json::Value lr(Json::objectValue);
            lr["at"] = static_cast<Json::Int64>(it->second.last_read_at);
            lr["attempt_at"] = static_cast<Json::Int64>(it->second.last_attempt_at);
            lr["files"] = it->second.last_files;
            lr["error"] = it->second.last_error;
            b["last_read"] = lr;
        }
    }
    for (const auto& n : r->store().nights(kNightsShown)) b["nights"].append(n);
    return out;
}

Reply pairStart(PrismaBleReader* r, bool compiled, bool enabled, const Json::Value& body) {
    if (!compiled || !enabled || !r) return unavailable(compiled);
    // D3: the page's one tick, "the prisma app on my phone stops connecting".
    if (!body.isObject() || !body["understood"].isBool() || !body["understood"].asBool())
        return refuse(400, "needs_understood");
    if (!r->pairStart()) {
        auto out = refuse(409, "busy");
        out.body["state"] = "busy";
        return out;
    }
    Reply out;
    out.body["ok"] = true;
    out.body["state"] = PrismaBleReader::stateCode(r->pairStatus().state);
    return out;
}

Reply pairCode(PrismaBleReader* r, const Json::Value& body) {
    const std::string code = body.isObject() && body["code"].isString() ? body["code"].asString() : "";
    if (!r || code.size() != 4 || !std::all_of(code.begin(), code.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return refuse(400, "bad_code");
    if (!r->pairCode(code)) {
        auto out = refuse(409, "no_code_asked");
        out.body["state"] = PrismaBleReader::stateCode(r->pairStatus().state);
        return out;
    }
    Reply out;
    out.body["ok"] = true;
    out.body["state"] = "registering";
    return out;
}

Reply pairCancel(PrismaBleReader* r) {
    Reply out;
    if (r) r->pairCancel();
    out.body["ok"] = true;
    out.body["state"] = "cancelled";
    return out;
}

Reply read(PrismaBleReader* r, bool compiled, bool enabled) {
    if (!compiled || !enabled || !r) return unavailable(compiled);
    if (!r->paired()) return refuse(409, "not_paired");
    if (r->pairing() || !r->requestRead("asked from the Devices page")) return refuse(409, "busy");
    Reply out;
    out.status = 202;
    out.body["ok"] = true;
    out.body["result"] = "asked";
    return out;
}

Reply forget(PrismaBleReader* r) {
    Reply out;
    out.body["ok"] = true;
    out.body["unpaired_os"] = r ? r->forget() : false;
    return out;
}

Json::Value live(const PrismaBleReader* r, bool enabled) {
    if (r && r->live()) return r->live()->toJson(enabled);
    Json::Value v(Json::objectValue);
    v["enabled"] = false;
    v["connected"] = false;
    v["therapy"] = "unknown";
    v["streaming"] = false;
    return v;
}

}  // namespace hms_cpap::prismaapi
