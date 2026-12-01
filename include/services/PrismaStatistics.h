#pragma once

#include <json/json.h>

#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::prisma_stats {

/**
 * SDD-085 amendment A: the per-day statistics a prisma hands over Bluetooth
 * after a night, inside its sd2cloud bundle (a JSON object whose
 * "statistics" member is itself a JSON string: version, date, use{}, days[]).
 *
 * The bundle is always kept raw (D1). This decode names what one night on
 * one machine (2026-12-01, card beside Bluetooth) lined up with, and NOTHING
 * here is proven beyond that: every named field is PROVISIONAL, carried with
 * its raw field number, and no index (AHI or any other) is computed from it.
 *
 *   day field   provisional reading
 *   5           the day's start, local wall time written as an epoch
 *   6 (= 47)    therapy minutes (use.1 agreed)
 *   50          powered / mask minutes (use.4 agreed)
 *   18          RERA count: matched the card for the whole night (10 = 10)
 *               and counted the night's first RERA by the 03:32 pull
 *   16          6 = the card's unnamed RespEventID 1008 count (candidate)
 *   17, 19, 20  unresolved: 17 = 1 against 3 card hypopneas, 19 = 27 with no
 *               card counterpart, 20 = 0
 *
 * therapy minutes (6) matched the card's 165 minutes exactly.
 *   10          a 20-bin pressure histogram in SECONDS per bin (bin 0, the
 *               minimum pressure, grew by 84 over 1.5 minutes of therapy)
 *   21          a 33-bin histogram, meaning unknown
 *   15          unknown (49152 -> 114688 over the same 1.5 minutes)
 *
 * Over those 1.5 minutes 6/47 and use.1 went 32 -> 35 and 50 and use.4
 * 37 -> 40 (minutes, rounding), and 17/18 stayed 1/1 with no new event.
 * Everything but therapy minutes and 18 stays provisional until more nights.
 */

struct Day {
    long long start_wall = 0;                 // field 5, local wall time as epoch
    std::string sleep_day;                    // "YYYY-MM-DD" of start_wall - 12 h
    std::optional<int> therapy_minutes;       // field 6 (47 when 6 is missing)
    std::optional<int> powered_minutes;       // field 50
    std::optional<int> f16, f17, f18, f19, f20;
    std::vector<long long> histogram_10;      // 20 bins
    std::vector<long long> histogram_21;      // 33 bins
    Json::Value raw;                          // the day as it came, "cfg" left out
};

struct Bundle {
    std::string version;                      // statistics.version
    std::optional<int> use_therapy_minutes;   // use.1
    std::optional<int> use_powered_minutes;   // use.4
    std::vector<Day> days;
};

/// The sd2cloud payload (NUL padding allowed) into its statistics. nullopt
/// when it is not the bundle or carries no statistics.
std::optional<Bundle> decode(const std::string& sd2cloud_payload);

/// "YYYY-MM-DD" of a local-wall epoch minus 12 hours (the night rule).
std::string sleepDayOfWall(long long wall_epoch);

/// One day as the night file carries it: "machine_statistics", every field
/// named as provisional, beside its raw number. No AHI.
Json::Value toJson(const Day& d);

}  // namespace hms_cpap::prisma_stats
