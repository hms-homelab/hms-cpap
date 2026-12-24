#include "services/O2RingSource.h"

namespace hms_cpap {

namespace {

// The base URL of a Mule & Miner's control server from the address its
// connection came from. An IPv4-mapped peer ("::ffff:a.b.c.d") is the IPv4
// address; any other IPv6 address goes in brackets.
std::string baseUrlOf(const std::string& ip) {
    const std::string mapped = "::ffff:";
    if (ip.rfind(mapped, 0) == 0) return "http://" + ip.substr(mapped.size());
    if (ip.find(':') != std::string::npos) return "http://[" + ip + "]";
    return "http://" + ip;
}

}  // namespace

bool o2RingNamedInSettings(const O2RingChoice& c) {
    if (c.policy == "off") return false;
    if (c.policy == "set") return true;
    return c.enabled || !c.url.empty();
}

O2RingSource resolveO2RingSource(const O2RingChoice& c, bool ble_compiled,
                                 const std::vector<MuleUnitFacts>& mules) {
    // SDD-107 D7: "off" is no ring, and no Mule & Miner's either.
    if (c.policy == "off") return {"none", "", "", "O2 Ring Oximetry is off in Settings"};
    // Under "set" the choice is the source. Under "auto" the configuration's
    // own rules name it, as they always have: Bluetooth needs the checkbox or
    // an address, and an address alone is a source.
    const bool set = c.policy == "set";
    const bool url_set = !c.url.empty();
    const bool ble_set = c.mode == "ble" && (set || c.enabled || url_set);

    // D1: a source named in Settings wins, and no Mule & Miner replaces it.
    if (ble_set && ble_compiled) return {"ble", "", "", "direct Bluetooth, set in Settings"};
    if (url_set) return {"url", c.url, "", "the address set in Settings"};
    if (ble_set)
        return {"none", "", "",
                "direct Bluetooth is set in Settings, but this build has no Bluetooth support"};
    if (set)
        return {"none", "", "", "no Mule & Miner address is set in Settings"};

    // D2: with nothing named, the connected Mule & Miner whose ring is on.
    std::vector<const MuleUnitFacts*> on;
    for (const auto& m : mules)
        if (m.connected && m.ring_on && !m.ip.empty()) on.push_back(&m);
    if (on.size() == 1)
        return {"mule", baseUrlOf(on.front()->ip), on.front()->serial,
                "read by the Mule & Miner that is connected with its O2 ring on"};
    if (on.empty())
        return {"none", "", "", "no connected Mule & Miner has its O2 ring on"};
    return {"none", "", "",
            "two connected Mule & Miners have their O2 ring on; set an address in Settings to choose one"};
}

}  // namespace hms_cpap
