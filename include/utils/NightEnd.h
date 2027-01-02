#pragma once
//
// SDD-099 H1: a night ends on the machine's own word, not on a clock.
//
// A ResMed writes STR.edf when the mask comes off. Its record for the night
// carries the mask-off time of every session (MaskOn/MaskOff, whole minutes
// past noon, wall labels as session_start is). The night is over when the
// STR's last mask-off is the end of the night's newest session as its data
// stored it: the machine has said the night ended, and the bytes we hold reach
// that end. Until both agree the night stays open, however long it is quiet.
//
// A ResMed also rewrites its STR every 10 minutes of therapy, with a mask-off
// at the end of the data so far. So the two agree mid-night too, and the night
// is over only once its newest session has stopped growing (NightTail::closed)
// and no live view says a mask is on.
//
// A night with no such word (no STR, or one that never reaches the stored
// end) is not completed by waiting. After kNightQuiet it is PARTIAL (H4):
// its exports may run, but it is never announced as a completed night. A
// later STR that ends it completes it then.
//
// The ±2 minutes are the STR's own resolution: MaskOff is whole minutes, and
// the stored end is the session's start plus its measured duration.

#include "database/IDatabase.h"
#include "database/SqlDialect.h"
#include "parsers/CpapdashBridge.h"
#include "utils/MachineZone.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>

namespace hms_cpap {

inline constexpr std::chrono::seconds kMaskOffTolerance{120};

/// The newest session of a night, as stored: where its data ends, and whether
/// the collector has closed it (its files stopped).
struct NightTail {
    bool found  = false;
    bool closed = false;
    std::chrono::system_clock::time_point end{};
};

/// Does the STR record say the night that ends at [night_end] is over: its
/// latest mask-off is that end, within the STR's minute resolution.
inline bool strEndsNight(const STRDailyRecord& rec,
                         std::chrono::system_clock::time_point night_end) {
    if (rec.mask_pairs.empty()) return false;
    auto last_off = rec.mask_pairs.front().second;
    for (const auto& p : rec.mask_pairs) {
        if (p.second <= p.first) continue;   // a mask-on with no off yet
        last_off = std::max(last_off, p.second);
    }
    const auto gap = last_off > night_end ? last_off - night_end : night_end - last_off;
    return gap <= kMaskOffTolerance;
}

/// The stored tail of the session that started at [session_start] (a wall
/// label, as every backend stores session_start). One implementation for all
/// three engines, through executeQuery and the sql:: helpers.
inline NightTail nightTail(IDatabase& db, const std::string& device_id,
                           std::chrono::system_clock::time_point session_start) {
    const DbType dt = db.dbType();
    const std::string sql =
        "SELECT duration_seconds,"
        " CASE WHEN session_end IS NULL THEN 0 ELSE 1 END AS closed"
        " FROM cpap_sessions"
        " WHERE device_id = " + sql::param(1, dt) +
        "   AND session_start = " + sql::castTimestamp(2, dt);
    NightTail t;
    const auto rows = db.executeQuery(sql, {device_id, wall::text(session_start)});
    if (rows.empty()) return t;
    const auto& r = rows[0];
    const Json::Value& d = r["duration_seconds"];
    const long long secs = d.isNull() ? 0 : std::atoll(d.asString().c_str());
    const Json::Value& c = r["closed"];
    t.found  = true;
    t.closed = !c.isNull() && std::atoi(c.asString().c_str()) != 0;
    t.end    = session_start + std::chrono::seconds(secs);
    return t;
}

}  // namespace hms_cpap
