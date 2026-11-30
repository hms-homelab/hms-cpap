#include "web/As11PairingApi.h"
#include "clients/ble/BleTransport.h"

#include <cctype>
#include <filesystem>
#include <system_error>

namespace hms_cpap::as11api {

const char* resultCode(as11::Result r) {
    switch (r) {
    case as11::Result::Ok:        return "ok";
    case as11::Result::WaitCode:  return "wait_code";
    case as11::Result::NotPaired: return "not_paired";
    case as11::Result::Connect:   return "connect";
    case as11::Result::RadioOff:  return "radio_off";
    case as11::Result::Verify:    return "verify";
    case as11::Result::Late:      return "late";
    case as11::Result::Protocol:  return "protocol";
    case as11::Result::Spool:     return "spool";
    }
    return "protocol";
}

std::string normaliseCode(const std::string& typed) {
    std::string out;
    for (char c : typed) {
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        if (!std::isdigit(static_cast<unsigned char>(c))) return {};
        out += c;
    }
    if (out.size() < 4 || out.size() > 8) return {};
    return out;
}

namespace {

// Not available: a build without Bluetooth, or airsense11_ble switched off
// (or switched on but not yet saved, so no client exists).
bool unavailable(const IAirSense11Pairing* p, bool compiled, bool enabled, Reply* r) {
    if (compiled && enabled && p) return false;
    r->status = 503;
    r->body["ok"] = false;
    r->body["state"] = "failed";
    r->body["result"] = !compiled ? "not_compiled" : "disabled";
    r->body["error"] = !compiled ? "this build has no Bluetooth support"
                                 : "AirSense 11 over Bluetooth is off: turn it on and save first";
    return true;
}

void failed(Reply* r, as11::Result res, const std::string& why) {
    r->body["ok"] = false;
    r->body["state"] = "failed";
    r->body["result"] = resultCode(res);
    if (!why.empty()) r->body["error"] = why;
}

} // namespace

Reply status(const IAirSense11Pairing* p, bool compiled, bool enabled) {
    Reply r;
    r.body["compiled"] = compiled;
    // Which OS Bluetooth is under it, so the page can word its advice:
    // "bluez", "corebluetooth", "winrt", or "" without Bluetooth.
    r.body["backend"] = compiled ? ble::backendName() : "";
    r.body["enabled"] = enabled;
    r.body["available"] = compiled && enabled && p != nullptr;
    r.body["paired"] = p ? p->paired() : false;
    r.body["pairing"] = p ? p->pairPending() : false;
    // The link as it is now (SDD-062): connected, the machine's own therapy
    // state while connected (null when not), streaming, the last contact.
    const auto pr = p ? p->presence() : IAirSense11Pairing::Presence{};
    r.body["connected"] = pr.connected;
    r.body["therapy"] = pr.connected ? Json::Value(pr.therapy) : Json::Value(Json::nullValue);
    r.body["streaming"] = pr.streaming;
    r.body["last_contact"] = static_cast<Json::Int64>(pr.last_contact);
    // #67: in sight but will not link, after the forget and the reset.
    r.body["bluetooth_stuck"] = pr.bluetooth_stuck;
    // #108: the machine the pairing belongs to (null until one is known),
    // whether it said it no longer knows the pairing, and the other ResMed
    // machines seen nearby, which are never connected to.
    const auto m = p ? p->machines() : IAirSense11Pairing::Machines{};
    if (m.address.empty() && m.serial.empty()) {
        r.body["paired_machine"] = Json::Value(Json::nullValue);
    } else {
        Json::Value pm(Json::objectValue);
        pm["address"] = m.address;
        pm["serial"] = m.serial;
        r.body["paired_machine"] = pm;
    }
    r.body["pairing_lost"] = m.pairing_lost;
    Json::Value others(Json::arrayValue);
    for (const auto& o : m.others) {
        Json::Value v(Json::objectValue);
        v["name"] = o.name;
        v["address"] = o.address;
        v["last_seen"] = static_cast<Json::Int64>(o.last_seen);
        v["refused"] = o.refused;
        others.append(v);
    }
    r.body["others_nearby"] = others;
    return r;
}

Reply resetBluetooth(IAirSense11Pairing* p, bool compiled, bool enabled) {
    Reply r;
    if (unavailable(p, compiled, enabled, &r)) return r;
    const auto out = p->resetBluetooth();
    using S = IAirSense11Pairing::BluetoothReset::State;
    r.body["ok"] = out.state == S::Done;
    r.body["forgot"] = out.forgot;
    r.body["adapter_reset"] = out.adapter_reset;
    Json::Value others(Json::arrayValue);
    for (const auto& o : out.others_connected) others.append(o);
    r.body["others_connected"] = others;
    if (out.state == S::Busy) r.status = 409;
    else if (out.state == S::Failed) r.status = 500;
    if (!out.detail.empty()) r.body["error"] = out.detail;
    // The page shows a translated line for this, never `error`.
    if (!out.reason.empty()) r.body["reason"] = out.reason;
    return r;
}

Reply forget(IAirSense11Pairing* p, const std::string& credentials_path, bool pull_due, bool machine_too) {
    Reply r;
    if ((p && p->busy()) || pull_due) {
        r.status = 409;
        r.body["ok"] = false;
        r.body["error"] = "a pairing or a pull is talking to the machine: try again when it ends";
        return r;
    }
    std::error_code ec;
    const bool had = std::filesystem::exists(credentials_path, ec);
    if (had && !std::filesystem::remove(credentials_path, ec)) {
        r.status = 500;
        r.body["ok"] = false;
        r.body["error"] = "the pairing could not be removed: " + ec.message();
        return r;
    }
    // #67: the OS's object for the machine goes with it.
    if (p) p->forgetMachine();
    // #108: "Pair a different machine": the saved machine goes too, so the
    // next pairing takes the machine it reaches.
    if (p && machine_too) p->forgetPairedMachine();
    r.body["ok"] = true;
    r.body["removed"] = had;
    r.body["machine_forgotten"] = machine_too;
    return r;
}

Reply start(IAirSense11Pairing* p, bool compiled, bool enabled) {
    Reply r;
    if (unavailable(p, compiled, enabled, &r)) return r;
    const auto res = p->pairStart();
    if (res == as11::Result::WaitCode) {
        r.body["ok"] = true;
        r.body["state"] = "wait_code";
        r.body["result"] = resultCode(res);
        return r;
    }
    failed(&r, res, p->lastError());
    return r;
}

Reply confirm(IAirSense11Pairing* p, bool compiled, bool enabled, const std::string& code) {
    Reply r;
    if (unavailable(p, compiled, enabled, &r)) return r;
    if (!p->pairPending()) {
        r.status = 409;
        r.body["ok"] = false;
        r.body["state"] = "failed";
        r.body["result"] = "no_pairing";
        r.body["error"] = "no pairing in progress: start pairing first";
        return r;
    }
    const std::string c = normaliseCode(code);
    if (c.empty()) {
        // The exchange stays open: a typo is not a reason to make the person
        // start again inside the machine's short window.
        r.status = 400;
        r.body["ok"] = false;
        r.body["state"] = "failed";
        r.body["result"] = "bad_code";
        r.body["error"] = "the code is the digits on the machine's screen";
        return r;
    }
    const auto res = p->pairConfirm(c);
    if (res == as11::Result::Ok) {
        r.body["ok"] = true;
        r.body["state"] = "paired";
        r.body["result"] = resultCode(res);
        return r;
    }
    failed(&r, res, p->lastError());
    return r;
}

Reply cancel(IAirSense11Pairing* p) {
    Reply r;
    if (p) p->pairCancel();
    r.body["ok"] = true;
    r.body["state"] = "cancelled";
    return r;
}

} // namespace hms_cpap::as11api
