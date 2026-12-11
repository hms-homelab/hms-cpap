#pragma once
//
// The secret values this install is configured with, for masking them out of
// anything that leaves it (the support log read by CpapDash support). One
// list, so a new credential added to AppConfig is added here once and is
// masked everywhere.
//
#include <string>
#include <vector>

#include "utils/AppConfig.h"

namespace hms_cpap {

/// Every token and password in `c` that is set. Empty ones are left out.
inline std::vector<std::string> configuredSecrets(const AppConfig& c) {
    std::vector<std::string> out;
    const auto add = [&](const std::string& v) {
        if (!v.empty()) out.push_back(v);
    };
    add(c.database.password);
    add(c.mqtt.password);
    add(c.llm.api_key);
    add(c.sleephq.client_secret);
    add(c.myair.password);
    add(c.myair.refresh_token);
    add(c.myair.device_token);
    add(c.cpapdash.token);
    add(c.garmin.password);
    add(c.garmin.access_token);
    add(c.garmin.refresh_token);
    add(c.apple_health.token);
    return out;
}

} // namespace hms_cpap
