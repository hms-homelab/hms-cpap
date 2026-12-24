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

O2RingSource resolveO2RingSource(bool ble_set, bool ble_compiled, const std::string& mule_url,
                                 const std::vector<MuleUnitFacts>& mules) {
    // D1: a source set in Settings wins, and no Mule & Miner replaces it.
    if (ble_set && ble_compiled) return {"ble", "", "", "direct Bluetooth, set in Settings"};
    if (!mule_url.empty()) return {"url", mule_url, "", "the address set in Settings"};
    if (ble_set)
        return {"none", "", "",
                "direct Bluetooth is set in Settings, but this build has no Bluetooth support"};

    // D2: with neither set, the connected Mule & Miner whose ring is on.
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
