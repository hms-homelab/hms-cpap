#pragma once

#include "services/PrismaStore.h"

#include <json/json.h>

#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::prisma_night {

/**
 * SDD-085 D4: a night read over the prisma's Bluetooth is a SUMMARY-ONLY
 * night. The machine sends no waveforms and no events over Bluetooth, only a
 * line of values about once a second while the blower runs, so a night is
 * what those lines and the machine's therapy on/off hold, and nothing more:
 *
 *   - usage: each therapy run, from therapy on to therapy off (or to the last
 *     value heard, when the link dropped first);
 *   - pressure (hPa), leak (the machine's mean leak figure, unit not
 *     confirmed) and breath rate: median, 95th percentile, maximum.
 *
 * No AHI, no events, no waveforms: the card stays the full source. The night
 * is labelled summary_only and kept beside the raw values. Parser SDD-015
 * (W10) writes the same runs as reduced card files for OSCAR (not SleepHQ)
 * (services/PrismaCardTree.h). Pure: runs in, JSON out.
 */

inline constexpr const char* kSource = "ble-prisma";

/// Nearest-rank percentile of `v` (0..100); nullopt when empty.
std::optional<double> percentile(std::vector<double> v, double p);

/// The night of `sleep_day` from its runs. `now` closes a run still open
/// (its last value heard). Null when no run has a second of therapy.
///
/// Amendment A: `machine_stats` (prisma_stats::toJson, or null) is the
/// machine's own day, pulled at the therapy stop. It is carried as
/// "machine_statistics", provisional, and never turned into an AHI. With no
/// run heard live (the link was not up during therapy), its therapy minutes
/// make the usage (usage_from "machine_statistics").
Json::Value summarize(const std::string& serial, const std::string& sleep_day,
                      const std::vector<PrismaStore::Run>& runs, long long now,
                      const Json::Value& machine_stats = Json::Value(Json::nullValue));

}  // namespace hms_cpap::prisma_night
