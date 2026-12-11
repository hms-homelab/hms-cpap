// SDD-098 7.3: see WatchView.h.
#include "services/WatchView.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <map>

#include "database/SqlDialect.h"
#include "services/WatchStore.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"

namespace hms_cpap::watch_view {

using apple_health::Reading;
using apple_health::StageSegment;

namespace {

std::string wallText(long long utc_s, const watch_night::WallOffset& off) {
    const std::time_t t = static_cast<std::time_t>(utc_s + (off ? off(utc_s) : 0));
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[20];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

double round1(double v) { return std::round(v * 10.0) / 10.0; }

Json::Value stagesJson(const watch_night::DrawnNight& d, const watch_night::WallOffset& off,
                       bool with_segments) {
    Json::Value s(Json::objectValue);
    s["source"] = d.source;
    Json::Value others(Json::arrayValue);
    for (const auto& o : d.other_sources) others.append(o);
    s["other_sources"] = others;
    s["staged"]     = d.staged;
    s["start"]      = wallText(d.start_utc, off);
    s["end"]        = wallText(d.end_utc, off);
    s["in_bed_min"] = d.in_bed_min;
    s["span_min"]   = d.span_min;
    // Awake stretches with no sleep stage beside them (WatchNight.h): the
    // minutes awake are still what the watch said.
    if (!d.staged && d.awake_min > 0) s["awake_min"] = d.awake_min;
    if (d.staged) {
        s["awake_min"]  = d.awake_min;
        s["core_min"]   = d.core_min;
        s["deep_min"]   = d.deep_min;
        s["rem_min"]    = d.rem_min;
        s["asleep_min"] = d.asleep_min;
        if (d.unstaged_min > 0) s["unstaged_min"] = d.unstaged_min;
        Json::Value pct(Json::objectValue);
        pct["awake"] = d.awake_pct;
        pct["core"]  = d.core_pct;
        pct["deep"]  = d.deep_pct;
        pct["rem"]   = d.rem_pct;
        if (d.unstaged_min > 0) pct["asleep"] = d.unstaged_pct;
        s["pct"] = pct;
        s["efficiency_pct"]     = d.efficiency_pct;
        if (d.has_share) s["deep_rem_share_pct"] = d.deep_rem_share_pct;
    }
    if (with_segments) {
        Json::Value segs(Json::arrayValue);
        for (const auto& g : d.segments) {
            Json::Value v(Json::objectValue);
            v["stage"] = g.stage;
            v["start"] = wallText(g.start_utc, off);
            v["end"]   = wallText(g.end_utc, off);
            segs.append(v);
        }
        s["segments"] = segs;
    }
    return s;
}

struct Stat {
    int    n = 0;
    double sum = 0, lo = 0, hi = 0;
    void add(double v) {
        lo = n ? std::min(lo, v) : v;
        hi = n ? std::max(hi, v) : v;
        sum += v;
        ++n;
    }
    double avg() const { return n ? sum / n : 0; }
};

/// Whether the night has an oximetry row that is not a watch's: a recording,
/// or a ring's live readings.
bool nightHasOximeter(IDatabase& db, const std::string& sleep_day) {
    const DbType dt = db.dbType();
    const auto rows = db.executeQuery(
        "SELECT COUNT(*) AS n FROM oximetry_sessions os WHERE os.device_id = " + sql::param(1, dt) +
        " AND " + sql::sleepDay("os.start_time", dt) + " = " + sql::castDate(2, dt) +
        " AND NOT " + sql::isWatchOxiSource("os.source"),
        {kOximetryDeviceId, sleep_day});
    if (rows.empty()) return false;
    const Json::Value& n = rows[0]["n"];
    return (n.isString() ? std::atoll(n.asCString()) : n.asInt64()) > 0;
}

/// The watch's readings in the night's window. Null when there are none.
Json::Value readingsJson(IDatabase& db, const std::string& sleep_day,
                         const std::vector<StageSegment>& stages,
                         const watch_night::WallOffset& off, bool with_points) {
    const auto window = watch_night::nightWindow(stages);
    if (!window) return Json::Value(Json::nullValue);
    // One watch: the one with the most readings in the window.
    std::map<std::string, std::vector<Reading>> by_source;
    for (auto& r : watch_store::readingsBetween(db, window->first, window->second))
        if (watch_night::isWatchSource(r.source)) by_source[r.source].push_back(std::move(r));
    if (by_source.empty()) return Json::Value(Json::nullValue);
    const auto most = std::max_element(
        by_source.begin(), by_source.end(),
        [](const auto& a, const auto& b) { return a.second.size() < b.second.size(); });

    Stat spo2, hr, resp;
    Json::Value resp_points(Json::arrayValue);
    long long first = 0, last = 0;
    bool any = false;
    for (const auto& r : most->second) {
        if (r.kind == apple_health::kKindSpo2) spo2.add(std::round(r.value));
        else if (r.kind == apple_health::kKindHeartRate) hr.add(std::round(r.value));
        else if (r.kind == apple_health::kKindRespRate) {
            resp.add(r.value);
            if (with_points) {
                Json::Value p(Json::arrayValue);
                p.append(wallText(r.at_utc, off));
                p.append(round1(r.value));
                resp_points.append(p);
            }
        } else {
            continue;
        }
        first = any ? std::min(first, r.at_utc) : r.at_utc;
        last  = any ? std::max(last, r.at_utc) : r.at_utc;
        any = true;
    }
    if (!any) return Json::Value(Json::nullValue);

    Json::Value v(Json::objectValue);
    v["source"]     = most->first;
    v["superseded"] = nightHasOximeter(db, sleep_day);
    v["first"]      = wallText(first, off);
    v["last"]       = wallText(last, off);
    if (spo2.n) {
        v["spo2_count"] = spo2.n;
        v["spo2_avg"]   = round1(spo2.avg());
        v["spo2_min"]   = spo2.lo;
    }
    if (hr.n) {
        v["hr_count"] = hr.n;
        v["hr_avg"]   = round1(hr.avg());
        v["hr_min"]   = hr.lo;
        v["hr_max"]   = hr.hi;
    }
    if (resp.n) {
        v["resp_count"] = resp.n;
        v["resp_avg"]   = round1(resp.avg());
        v["resp_min"]   = round1(resp.lo);
        v["resp_max"]   = round1(resp.hi);
        if (with_points) v["resp"] = resp_points;
    }
    return v;
}

Json::Value view(IDatabase& db, const std::string& sleep_day,
                 const watch_night::WallOffset& off, bool detail) {
    Json::Value v(Json::objectValue);
    v["sleep_day"] = sleep_day;
    const auto stages = watch_store::stagesOfDay(db, sleep_day);
    const auto drawn  = watch_night::drawNight(stages);
    v["stages"]   = drawn ? stagesJson(*drawn, off, detail) : Json::Value(Json::nullValue);
    v["readings"] = readingsJson(db, sleep_day, stages, off, detail);
    return v;
}

}  // namespace

Json::Value nightView(IDatabase& db, const std::string& sleep_day,
                      const watch_night::WallOffset& wall_offset) {
    return view(db, sleep_day, wall_offset, true);
}

Json::Value latestView(IDatabase& db, const watch_night::WallOffset& wall_offset) {
    watch_store::ensureTables(db);
    const auto rows = db.executeQuery("SELECT MAX(sleep_day) AS d FROM watch_sleep_stages", {});
    if (rows.empty() || !rows[0]["d"].isString() || rows[0]["d"].asString().empty())
        return Json::Value(Json::nullValue);
    return view(db, rows[0]["d"].asString(), wall_offset, true);
}

Json::Value trendView(IDatabase& db, int days, const watch_night::WallOffset& wall_offset) {
    days = std::max(1, std::min(400, days));
    watch_store::ensureTables(db);
    Json::Value out(Json::objectValue);
    out["days"] = days;
    Json::Value nights(Json::arrayValue);
    // The newest [days] sleep days the watch has segments on, oldest first.
    std::vector<std::string> wanted;
    for (const auto& r : db.executeQuery(
             "SELECT DISTINCT sleep_day FROM watch_sleep_stages ORDER BY sleep_day DESC LIMIT " +
                 std::to_string(days), {}))
        wanted.push_back(r["sleep_day"].asString());
    std::reverse(wanted.begin(), wanted.end());
    for (const auto& day : wanted) nights.append(view(db, day, wall_offset, false));
    out["nights"] = nights;
    return out;
}

}  // namespace hms_cpap::watch_view
