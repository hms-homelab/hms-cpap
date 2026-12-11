// SDD-098 5.1, 5.2: see WatchStore.h.
#include "services/WatchStore.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <tuple>

#include <cpapdash/parser/VLDParser.h>

#include "database/SqlDialect.h"
#include "utils/OximetryDevice.h"

namespace hms_cpap::watch_store {

using apple_health::Reading;
using apple_health::StageSegment;

namespace {

constexpr std::size_t kChunk = 100;   // rows per INSERT

long long asLong(const Json::Value& v) {
    if (v.isNumeric()) return v.asInt64();
    if (v.isString()) return std::atoll(v.asCString());
    return 0;
}

double asDouble(const Json::Value& v) {
    if (v.isNumeric()) return v.asDouble();
    if (v.isString()) return std::atof(v.asCString());
    return 0;
}

long long rowCount(IDatabase& db, const std::string& table) {
    const auto rows = db.executeQuery("SELECT COUNT(*) AS n FROM " + table, {});
    return rows.empty() ? 0 : asLong(rows[0]["n"]);
}

/// INSERT that leaves a row already held alone, on each engine.
std::string insertNew(DbType dt, const std::string& table_and_columns, const std::string& values) {
    if (dt == DbType::MYSQL) return "INSERT IGNORE INTO " + table_and_columns + " VALUES " + values;
    return "INSERT INTO " + table_and_columns + " VALUES " + values + " ON CONFLICT DO NOTHING";
}

std::chrono::system_clock::time_point wallTime(long long utc_s, const watch_night::WallOffset& off) {
    return std::chrono::system_clock::from_time_t(
        static_cast<std::time_t>(utc_s + (off ? off(utc_s) : 0)));
}

}  // namespace

void ensureTables(IDatabase& db) {
    db.executeQuery(
        "CREATE TABLE IF NOT EXISTS watch_readings ("
        " kind VARCHAR(16) NOT NULL,"
        " at_utc BIGINT NOT NULL,"
        " value DOUBLE PRECISION NOT NULL,"
        " source VARCHAR(191) NOT NULL,"
        " PRIMARY KEY (kind, at_utc, source))",
        {});
    db.executeQuery(
        "CREATE TABLE IF NOT EXISTS watch_sleep_stages ("
        " start_utc BIGINT NOT NULL,"
        " end_utc BIGINT NOT NULL,"
        " stage VARCHAR(8) NOT NULL,"
        " source VARCHAR(191) NOT NULL,"
        " sleep_day VARCHAR(10) NOT NULL,"
        " PRIMARY KEY (start_utc, end_utc, stage, source))",
        {});
}

namespace {

/// Values the same reading can carry through two ways in (Health Auto
/// Export's number, a Shortcut's text, a fraction made a percent): equal to
/// within this, they are one value.
constexpr double kSameValue = 0.01;

/// [batch] less what is already held, whatever source it came under, and
/// less its own repeats (Albin, 2026-12-10: "treat identical reading as
/// one"). Health Auto Export names the watch ("<name>'s Apple Watch"), a
/// Shortcut cannot ("Apple Watch"): without this the same night sent both
/// ways is kept twice.
std::vector<Reading> notYetHeld(IDatabase& db, const std::vector<Reading>& batch) {
    long long lo = batch.front().at_utc, hi = lo;
    for (const auto& r : batch) { lo = std::min(lo, r.at_utc); hi = std::max(hi, r.at_utc); }
    std::map<std::pair<std::string, long long>, std::vector<double>> held;
    for (const auto& row : db.executeQuery(
             "SELECT kind, at_utc, value FROM watch_readings WHERE at_utc >= " + std::to_string(lo) +
                 " AND at_utc <= " + std::to_string(hi), {}))
        held[{row["kind"].asString(), asLong(row["at_utc"])}].push_back(asDouble(row["value"]));
    std::vector<Reading> out;
    for (const auto& r : batch) {
        auto& values = held[{r.kind, r.at_utc}];
        const bool seen = std::any_of(values.begin(), values.end(),
                                      [&r](double v) { return std::abs(v - r.value) < kSameValue; });
        if (seen) continue;
        values.push_back(r.value);
        out.push_back(r);
    }
    return out;
}

/// The same for stage segments: one (start, end, stage) is one segment,
/// whatever source it came under.
std::vector<StageSegment> notYetHeld(IDatabase& db, const std::vector<StageSegment>& batch) {
    long long lo = batch.front().start_utc, hi = lo;
    for (const auto& s : batch) { lo = std::min(lo, s.start_utc); hi = std::max(hi, s.start_utc); }
    std::set<std::tuple<long long, long long, std::string>> held;
    for (const auto& row : db.executeQuery(
             "SELECT start_utc, end_utc, stage FROM watch_sleep_stages WHERE start_utc >= " +
                 std::to_string(lo) + " AND start_utc <= " + std::to_string(hi), {}))
        held.insert({asLong(row["start_utc"]), asLong(row["end_utc"]), row["stage"].asString()});
    std::vector<StageSegment> out;
    for (const auto& s : batch)
        if (held.insert({s.start_utc, s.end_utc, s.stage}).second) out.push_back(s);
    return out;
}

}  // namespace

Filed fileReadings(IDatabase& db, const std::vector<Reading>& batch) {
    Filed out;
    if (batch.empty()) return out;
    ensureTables(db);
    const std::vector<Reading> readings = notYetHeld(db, batch);
    out.held = static_cast<int>(batch.size() - readings.size());
    if (readings.empty()) return out;
    const DbType dt = db.dbType();
    const long long before = rowCount(db, "watch_readings");
    for (std::size_t at = 0; at < readings.size(); at += kChunk) {
        std::string values;
        std::vector<std::string> params;
        const std::size_t end = std::min(readings.size(), at + kChunk);
        for (std::size_t i = at; i < end; ++i) {
            const Reading& r = readings[i];
            params.push_back(r.kind);
            params.push_back(r.source.substr(0, 191));
            if (!values.empty()) values += ", ";
            values += "(" + sql::param(static_cast<int>(params.size()) - 1, dt) + ", " +
                      std::to_string(r.at_utc) + ", " + std::to_string(r.value) + ", " +
                      sql::param(static_cast<int>(params.size()), dt) + ")";
        }
        if (!db.executeQueryChecked(
                   insertNew(dt, "watch_readings (kind, at_utc, value, source)", values), params).ok)
            out.ok = false;
    }
    out.added = static_cast<int>(rowCount(db, "watch_readings") - before);
    out.held += static_cast<int>(readings.size()) - out.added;
    return out;
}

Filed fileStages(IDatabase& db, const std::vector<StageSegment>& batch,
                 const watch_night::WallOffset& wall_offset) {
    Filed out;
    if (batch.empty()) return out;
    ensureTables(db);
    const std::vector<StageSegment> stages = notYetHeld(db, batch);
    out.held = static_cast<int>(batch.size() - stages.size());
    if (stages.empty()) return out;
    const DbType dt = db.dbType();
    const long long before = rowCount(db, "watch_sleep_stages");
    for (std::size_t at = 0; at < stages.size(); at += kChunk) {
        std::string values;
        std::vector<std::string> params;
        const std::size_t end = std::min(stages.size(), at + kChunk);
        for (std::size_t i = at; i < end; ++i) {
            const StageSegment& s = stages[i];
            params.push_back(s.stage);
            params.push_back(s.source.substr(0, 191));
            params.push_back(watch_night::sleepDayOf(s.start_utc, wall_offset));
            const int n = static_cast<int>(params.size());
            if (!values.empty()) values += ", ";
            values += "(" + std::to_string(s.start_utc) + ", " + std::to_string(s.end_utc) + ", " +
                      sql::param(n - 2, dt) + ", " + sql::param(n - 1, dt) + ", " +
                      sql::param(n, dt) + ")";
        }
        if (!db.executeQueryChecked(
                   insertNew(dt, "watch_sleep_stages (start_utc, end_utc, stage, source, sleep_day)",
                             values), params).ok)
            out.ok = false;
    }
    out.added = static_cast<int>(rowCount(db, "watch_sleep_stages") - before);
    out.held += static_cast<int>(stages.size()) - out.added;
    return out;
}

std::set<std::string> sleepDaysOf(const apple_health::Batch& batch,
                                  const watch_night::WallOffset& wall_offset) {
    std::set<std::string> days;
    for (const auto& s : batch.stages) days.insert(watch_night::sleepDayOf(s.start_utc, wall_offset));
    for (const auto& r : batch.readings) days.insert(watch_night::sleepDayOf(r.at_utc, wall_offset));
    return days;
}

std::vector<StageSegment> stagesOfDay(IDatabase& db, const std::string& sleep_day) {
    ensureTables(db);
    std::vector<StageSegment> out;
    for (const auto& r : db.executeQuery(
             "SELECT start_utc, end_utc, stage, source FROM watch_sleep_stages"
             " WHERE sleep_day = " + sql::param(1, db.dbType()) + " ORDER BY start_utc, end_utc",
             {sleep_day}))
        out.push_back({asLong(r["start_utc"]), asLong(r["end_utc"]), r["stage"].asString(),
                       r["source"].asString()});
    return out;
}

std::vector<Reading> readingsBetween(IDatabase& db, long long from_utc, long long to_utc) {
    ensureTables(db);
    std::vector<Reading> out;
    for (const auto& r : db.executeQuery(
             "SELECT kind, at_utc, value, source FROM watch_readings"
             " WHERE at_utc >= " + std::to_string(from_utc) +
             " AND at_utc <= " + std::to_string(to_utc) + " ORDER BY at_utc",
             {}))
        out.push_back({r["kind"].asString(), asLong(r["at_utc"]), asDouble(r["value"]),
                       r["source"].asString()});
    return out;
}

bool saveNight(IDatabase& db, const watch_night::Night& night,
               const watch_night::WallOffset& wall_offset) {
    if (night.samples.empty()) return false;
    cpapdash::parser::OximetrySession s;
    s.filename = night.filename;
    for (const auto& in : night.samples) {
        cpapdash::parser::OximetrySample o{};
        o.timestamp    = wallTime(in.utc_s, wall_offset);
        o.spo2         = in.spo2 < 0 ? kWatchNoSpo2 : static_cast<uint8_t>(in.spo2);
        o.heart_rate   = in.pulse < 0 ? kWatchNoPulse : static_cast<uint8_t>(in.pulse);
        o.invalid_flag = 0;
        s.samples.push_back(o);
    }
    s.start_time       = s.samples.front().timestamp;
    s.end_time         = s.samples.back().timestamp;
    s.duration_seconds = static_cast<int>(night.samples.back().utc_s - night.samples.front().utc_s);
    s.sample_interval  = 0;   // spot readings: there is no interval
    s.metrics.avg_spo2      = night.avg_spo2;
    s.metrics.min_spo2      = night.spo2_count ? night.min_spo2 : 0;
    s.metrics.avg_hr        = night.avg_pulse;
    s.metrics.min_hr        = night.pulse_count ? night.min_pulse : 0;
    s.metrics.max_hr        = night.max_pulse;
    s.metrics.valid_samples = static_cast<int>(night.samples.size());
    s.metrics.total_samples = static_cast<int>(night.samples.size());

    IDatabase::OximetryOrigin origin;
    origin.source      = kOximetrySourceAppleWatch;
    origin.device_name = night.source;
    if (!db.saveOximetrySessionFrom(kOximetryDeviceId, s, origin)) return false;
    // Not an oximeter recording: it has no desaturation figures, and a 0
    // would read as one.
    return db.executeQueryChecked(
        "UPDATE oximetry_sessions SET odi_3pct = NULL, desat_count = NULL,"
        " time_below_90 = NULL, time_below_88 = NULL, spo2_baseline = NULL"
        " WHERE filename = " + sql::param(1, db.dbType()),
        {night.filename}).ok;
}

std::vector<std::string> rebuild(IDatabase& db, const std::set<std::string>& sleep_days,
                                 const watch_night::WallOffset& wall_offset) {
    std::vector<std::string> stored;
    for (const auto& day : sleep_days) {
        const auto stages = stagesOfDay(db, day);
        const auto window = watch_night::nightWindow(stages);
        if (!window) continue;   // no sleep record yet: the readings wait
        const auto readings = readingsBetween(db, window->first, window->second);
        for (const auto& night : watch_night::buildNights(day, stages, readings))
            if (saveNight(db, night, wall_offset)) stored.push_back(night.filename);
    }
    return stored;
}

Counts counts(IDatabase& db) {
    ensureTables(db);
    Counts c;
    c.readings = rowCount(db, "watch_readings");
    c.stages   = rowCount(db, "watch_sleep_stages");
    const auto rows = db.executeQuery(
        "SELECT COUNT(*) AS n FROM oximetry_sessions WHERE source = " + sql::param(1, db.dbType()),
        {kOximetrySourceAppleWatch});
    c.nights = rows.empty() ? 0 : asLong(rows[0]["n"]);
    return c;
}

bool removeAll(IDatabase& db) {
    ensureTables(db);
    const std::string p = sql::param(1, db.dbType());
    bool ok = true;
    ok &= db.executeQueryChecked(
        "DELETE FROM oximetry_samples WHERE oximetry_session_id IN"
        " (SELECT id FROM oximetry_sessions WHERE source = " + p + ")",
        {kOximetrySourceAppleWatch}).ok;
    ok &= db.executeQueryChecked("DELETE FROM oximetry_sessions WHERE source = " + p,
                                 {kOximetrySourceAppleWatch}).ok;
    ok &= db.executeQueryChecked("DELETE FROM watch_readings", {}).ok;
    ok &= db.executeQueryChecked("DELETE FROM watch_sleep_stages", {}).ok;
    return ok;
}

}  // namespace hms_cpap::watch_store
