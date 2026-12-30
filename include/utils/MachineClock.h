#pragma once
//
// SDD-054 D3: the machine's clock, learned from its own card.
//
// The DATALOG folder names, and so "tonight" and "noon", come from the
// machine's clock, which need not match the host's: travel, a clock never set,
// a wrong DST. Two things are learned from a fresh listing of a night folder:
//
//   drift  An AirSense writes FAT stamps in UTC and file NAMES in its local
//          time. When a file's stamp moved since the previous listing of the
//          folder, the machine wrote it within the last burst, so
//          stamp - host time is how far the machine's UTC is off the host's,
//          rounded to 15 minutes.
//   zone   For each file, name time - stamp is the zone minus how long after
//          the session's start the file was last written, so the largest value
//          (the CSL, closed at the start) is the zone. Rounded to 15 minutes
//          and accepted only within 120 s of a step. Only a fresh listing
//          teaches it: an old folder carries the zone it was written in.
//
// machine_now = host_now + drift + zone. Until a zone is learned the HOST's
// zone stands in (SDD-054 D3: a home install's own zone is the best
// first guess).
//
// A local folder learns the same way when its files keep the card's stamps
// (a card reader, a copy that preserves mtime); when they do not, no stamp
// moves in step with the machine and the host zone stays.
//
// Issue #95: a Sleep Bridge folder never teaches it. Its files are written by
// hms-cpap, stamped with THIS computer's wall clock, so its stamps move in
// step with the stream: read as the machine's UTC they split an Eastern
// machine into drift -5 h and zone +00:00 (the sum right, the zone wrong).
// IDataSource::stampsAreTheMachines() says which sources those are. Issue #269:
// the folder of an AirSense 11 read over Bluetooth is the same case.
//
// Stored in cpap_machine_clock, one row per device, created at runtime like
// cpap_night_quiet.
//
#include "clients/EzShareClient.h"
#include "database/IDatabase.h"
#include "database/SqlDialect.h"
#include "utils/MachineZone.h"
#include "utils/TimeCompat.h"

#include <cstdlib>
#include <ctime>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap {

struct MachineClock {
    long long drift_s{0};
    long long zone_s{0};
    bool      zone_known{false};
    // Issue #95: where the learning came from (kFromCardStamps, kFromBrpGrowth,
    // or "" for a row from before 7.0.0), the night folder it was last learned
    // in, and on how many separate nights the same offset was learned.
    std::string from;
    std::string night;
    int         nights{0};
    // Issue #269: the listing it was just learned from showed the zone itself.
    // False: the zone is the one known before, so this says nothing new about
    // it. Not stored.
    bool        zone_seen{true};
};

namespace machine_clock {

/// The machine's own FAT stamps on a card listing (SDD-054 D3).
inline const char* const kFromCardStamps = "card_stamps";
/// A BRP seen growing on a card with no stamps (SDD-069 P5).
inline const char* const kFromBrpGrowth = "brp_growth";

constexpr long long kStep = 15 * 60;
constexpr long long kZoneTolerance = 120;

inline long long roundToStep(long long v) {
    const long long half = kStep / 2;
    return (v >= 0 ? (v + half) / kStep : -((-v + half) / kStep)) * kStep;
}

/// A listing entry's stamp read in a fixed UTC frame; 0 when unusable.
inline long long stampOf(const EzShareFileEntry& e) {
    if (e.year < 1980 || e.month < 1 || e.month > 12 || e.day < 1 || e.day > 31) return 0;
    std::tm tm{};
    tm.tm_year = e.year - 1900;
    tm.tm_mon  = e.month - 1;
    tm.tm_mday = e.day;
    tm.tm_hour = e.hour;
    tm.tm_min  = e.minute;
    tm.tm_sec  = e.second;
    return static_cast<long long>(timegm_utc(&tm));
}

/// The YYYYMMDD_HHMMSS a session file is named for, read in a fixed UTC frame;
/// 0 when the name has none.
inline long long nameTimeOf(const std::string& name) {
    if (name.size() < 16 || name[8] != '_') return 0;
    for (int i = 0; i < 15; ++i)
        if (i != 8 && (name[i] < '0' || name[i] > '9')) return 0;
    std::tm tm{};
    tm.tm_year = std::atoi(name.substr(0, 4).c_str()) - 1900;
    tm.tm_mon  = std::atoi(name.substr(4, 2).c_str()) - 1;
    tm.tm_mday = std::atoi(name.substr(6, 2).c_str());
    tm.tm_hour = std::atoi(name.substr(9, 2).c_str());
    tm.tm_min  = std::atoi(name.substr(11, 2).c_str());
    tm.tm_sec  = std::atoi(name.substr(13, 2).c_str());
    return static_cast<long long>(timegm_utc(&tm));
}

}  // namespace machine_clock

/// The host's own offset from UTC at [now], in seconds.
inline long long hostZoneOffset(long long now) {
    const std::time_t t = static_cast<std::time_t>(now);
    std::tm local{};
    localtime_r(&t, &local);
    return static_cast<long long>(timegm_utc(&local)) - now;
}

/// machine_now - host_now: the drift plus the learned zone, or the host's zone.
inline long long machineOffset(const MachineClock& c, long long now) {
    return c.drift_s + (c.zone_known ? c.zone_s : hostZoneOffset(now));
}

/// SDD-074 D7: the same, with the owner's clock setting in place of the zone
/// part when one is set; the learned drift is still added.
inline long long machineOffset(const MachineClock& c, const MachineZone& setting, long long now) {
    if (setting.isHost()) return machineOffset(c, now);
    return c.drift_s + setting.offsetAt(now);
}

/// Issue #95: the full offset a learning says, machine_now - UTC.
inline long long learnedOffset(const MachineClock& c) { return c.drift_s + c.zone_s; }

namespace machine_clock {
/// Issue #95: a learned clock is believed (offered as "Use this", and since
/// SDD-101 read with when there is no setting) only when the machine's own
/// card stamps said it on this many separate nights.
constexpr int kNightsTrusted = 2;
}  // namespace machine_clock

/// SDD-101 D2: the offset the machine's own card stamps have shown on
/// kNightsTrusted separate nights; nullopt for anything less sure.
inline std::optional<long long> trustedLearnedOffset(const MachineClock& c) {
    if (!c.zone_known || c.from != machine_clock::kFromCardStamps || c.nights < machine_clock::kNightsTrusted)
        return std::nullopt;
    return learnedOffset(c);
}

/// Issue #95: [learned] as learned from [from] in night folder [night], with
/// the count of separate nights the same full offset was learned on carried
/// over from [prev]. A different offset, or a different source, starts at one.
/// Issue #269: only a listing that showed the zone counts. One that carried it
/// over used to agree with itself, and the second "night" made it trusted.
inline MachineClock noteLearning(const MachineClock& prev, MachineClock learned, const std::string& from,
                                 const std::string& night) {
    learned.from  = from;
    learned.night = night;
    const bool same = prev.zone_known && learned.zone_known && prev.from == from &&
                      learnedOffset(prev) == learnedOffset(learned);
    if (!learned.zone_seen) {
        learned.nights = same ? prev.nights : 0;
        learned.night  = same ? prev.night : std::string();
    } else if (!same) {
        learned.nights = 1;
    } else {
        learned.nights = (prev.night == night || night.empty()) ? prev.nights : prev.nights + 1;
    }
    return learned;
}

/// A learning that came from stamps this computer wrote, never the machine's:
/// on a source whose stamps are ours, one from before 7.0.0 (no source
/// recorded, issue #95), or a card_stamps one where such a folder still taught
/// the clock through 9.2.2 ([taught_before], issue #269).
inline bool learnedFromOurOwnStamps(const MachineClock& c, bool machine_stamps, bool taught_before) {
    if (machine_stamps || !c.zone_known) return false;
    return c.from.empty() || (taught_before && c.from == machine_clock::kFromCardStamps);
}

/// The stamps of one listing, by file name, for the next listing to compare.
inline std::map<std::string, long long> stampsOf(const std::vector<EzShareFileEntry>& files) {
    std::map<std::string, long long> out;
    for (const auto& f : files)
        if (!f.is_dir) out[f.name] = machine_clock::stampOf(f);
    return out;
}

/// Learn from a listing of a night folder taken at [host_now], given the
/// previous listing's stamps. Returns the updated clock, or nullopt when the
/// listing is not fresh (no stamp moved) and so teaches nothing.
inline std::optional<MachineClock> learnMachineClock(
    const MachineClock& prev, const std::map<std::string, long long>& prev_stamps,
    const std::vector<EzShareFileEntry>& files, long long host_now) {

    long long newest_moved = 0;
    for (const auto& f : files) {
        if (f.is_dir) continue;
        const long long s = machine_clock::stampOf(f);
        const auto it = prev_stamps.find(f.name);
        if (s == 0 || it == prev_stamps.end() || it->second == s) continue;
        if (s > newest_moved) newest_moved = s;
    }
    if (newest_moved == 0) return std::nullopt;

    MachineClock next = prev;
    next.drift_s = machine_clock::roundToStep(newest_moved - host_now);
    next.zone_seen = false;

    bool any = false;
    long long best = 0;
    for (const auto& f : files) {
        if (f.is_dir) continue;
        const long long n = machine_clock::nameTimeOf(f.name);
        const long long s = machine_clock::stampOf(f);
        if (n == 0 || s == 0) continue;
        const long long v = n - s;
        if (!any || v > best) best = v;
        any = true;
    }
    if (any) {
        const long long z = machine_clock::roundToStep(best);
        if (std::llabs(best - z) <= machine_clock::kZoneTolerance) {
            next.zone_s = z;
            next.zone_known = true;
            next.zone_seen = true;
        }
    }
    return next;
}

// ── storage ──────────────────────────────────────────────────────────────────

namespace machine_clock {

inline void ensureTable(IDatabase& db) {
    // SDD-074 D1: clock_setting is the owner's "Machine clock" ("" = same as
    // this computer, "+10:00", or a zone name). The O2 ring's "Ring clock" is
    // the row of its own device id.
    db.executeQuery(
        "CREATE TABLE IF NOT EXISTS cpap_machine_clock ("
        " device_id VARCHAR(128) NOT NULL PRIMARY KEY,"
        " drift_s BIGINT NOT NULL DEFAULT 0,"
        " zone_s BIGINT NOT NULL DEFAULT 0,"
        " zone_known INTEGER NOT NULL DEFAULT 0,"
        " updated_at BIGINT NOT NULL DEFAULT 0,"
        " clock_setting VARCHAR(64) NOT NULL DEFAULT '',"
        " learned_from VARCHAR(16) NOT NULL DEFAULT '',"
        " learned_night VARCHAR(8) NOT NULL DEFAULT '',"
        " learned_nights INTEGER NOT NULL DEFAULT 0)",
        {});
    // A table from before SDD-074 gains the column, empty for every row.
    if (!db.executeQueryChecked("SELECT clock_setting FROM cpap_machine_clock WHERE 1 = 0", {}).ok)
        db.executeQuery(
            "ALTER TABLE cpap_machine_clock ADD COLUMN clock_setting VARCHAR(64) NOT NULL DEFAULT ''", {});
    // Issue #95: a table from before 7.0.0 gains where each learning came
    // from, "" (not known) for every existing row, and its nights.
    if (!db.executeQueryChecked("SELECT learned_from FROM cpap_machine_clock WHERE 1 = 0", {}).ok) {
        db.executeQuery(
            "ALTER TABLE cpap_machine_clock ADD COLUMN learned_from VARCHAR(16) NOT NULL DEFAULT ''", {});
        db.executeQuery(
            "ALTER TABLE cpap_machine_clock ADD COLUMN learned_night VARCHAR(8) NOT NULL DEFAULT ''", {});
        db.executeQuery(
            "ALTER TABLE cpap_machine_clock ADD COLUMN learned_nights INTEGER NOT NULL DEFAULT 0", {});
    }
}

inline std::string asText(const Json::Value& v) { return v.isNull() ? std::string() : v.asString(); }

inline long long asLong(const Json::Value& v) {
    if (v.isNull()) return 0;
    if (v.isString()) return std::atoll(v.asCString());
    return v.asInt64();
}

}  // namespace machine_clock

inline MachineClock loadMachineClock(IDatabase& db, const std::string& device_id) {
    machine_clock::ensureTable(db);
    MachineClock c;
    const auto rows = db.executeQuery(
        "SELECT drift_s, zone_s, zone_known, learned_from, learned_night, learned_nights "
        "FROM cpap_machine_clock WHERE device_id = " +
            sql::param(1, db.dbType()),
        {device_id});
    if (rows.isArray() && !rows.empty()) {
        c.drift_s    = machine_clock::asLong(rows[0]["drift_s"]);
        c.zone_s     = machine_clock::asLong(rows[0]["zone_s"]);
        c.zone_known = machine_clock::asLong(rows[0]["zone_known"]) != 0;
        c.from       = machine_clock::asText(rows[0]["learned_from"]);
        c.night      = machine_clock::asText(rows[0]["learned_night"]);
        c.nights     = static_cast<int>(machine_clock::asLong(rows[0]["learned_nights"]));
    }
    return c;
}

inline bool saveMachineClock(IDatabase& db, const std::string& device_id,
                             const MachineClock& c, long long now) {
    machine_clock::ensureTable(db);
    const DbType dt = db.dbType();
    const std::string ins =
        "INSERT INTO cpap_machine_clock (device_id, drift_s, zone_s, zone_known, updated_at, "
        "learned_from, learned_night, learned_nights) "
        "VALUES (" + sql::param(1, dt) + ", " + sql::param(2, dt) + ", " + sql::param(3, dt) +
        ", " + sql::param(4, dt) + ", " + sql::param(5, dt) + ", " + sql::param(6, dt) + ", " +
        sql::param(7, dt) + ", " + sql::param(8, dt) + ") ";
    const std::string upsert = dt == DbType::MYSQL
        ? "ON DUPLICATE KEY UPDATE drift_s = VALUES(drift_s), zone_s = VALUES(zone_s), "
          "zone_known = VALUES(zone_known), updated_at = VALUES(updated_at), "
          "learned_from = VALUES(learned_from), learned_night = VALUES(learned_night), "
          "learned_nights = VALUES(learned_nights)"
        : "ON CONFLICT (device_id) DO UPDATE SET drift_s = excluded.drift_s, "
          "zone_s = excluded.zone_s, zone_known = excluded.zone_known, "
          "updated_at = excluded.updated_at, learned_from = excluded.learned_from, "
          "learned_night = excluded.learned_night, learned_nights = excluded.learned_nights";
    return db.executeQueryChecked(ins + upsert,
                                  {device_id, std::to_string(c.drift_s), std::to_string(c.zone_s),
                                   c.zone_known ? "1" : "0", std::to_string(now), c.from, c.night,
                                   std::to_string(c.nights)})
        .ok;
}

/// Issue #95: forget what was learned for [device_id] (drift, zone, where and
/// when), keeping the owner's clock setting. True when a learning was there.
inline bool forgetMachineClockLearning(IDatabase& db, const std::string& device_id) {
    machine_clock::ensureTable(db);
    const std::string p = sql::param(1, db.dbType());
    const auto rows = db.executeQuery(
        "SELECT zone_known, drift_s FROM cpap_machine_clock WHERE device_id = " + p, {device_id});
    if (!rows.isArray() || rows.empty()) return false;
    if (machine_clock::asLong(rows[0]["zone_known"]) == 0 && machine_clock::asLong(rows[0]["drift_s"]) == 0)
        return false;
    return db.executeQueryChecked(
                 "UPDATE cpap_machine_clock SET drift_s = 0, zone_s = 0, zone_known = 0, updated_at = 0, "
                 "learned_from = '', learned_night = '', learned_nights = 0 WHERE device_id = " + p,
                 {device_id})
        .ok;
}

// ── SDD-074: the owner's clock setting, per device ───────────────────────────

/// Every device's stored clock setting, by device id (rows with "" left out).
inline std::map<std::string, std::string> loadClockSettings(IDatabase& db) {
    machine_clock::ensureTable(db);
    std::map<std::string, std::string> out;
    const auto rows = db.executeQuery("SELECT device_id, clock_setting FROM cpap_machine_clock", {});
    if (rows.isArray())
        for (const auto& r : rows) {
            const std::string s = r["clock_setting"].isNull() ? "" : r["clock_setting"].asString();
            if (!s.empty()) out[r["device_id"].asString()] = s;
        }
    return out;
}

/// Store one device's clock setting, keeping what SDD-054 learned (and when:
/// updated_at stays the learning's).
inline bool saveClockSetting(IDatabase& db, const std::string& device_id, const std::string& setting) {
    machine_clock::ensureTable(db);
    const DbType dt = db.dbType();
    const std::string ins =
        "INSERT INTO cpap_machine_clock (device_id, clock_setting) VALUES (" + sql::param(1, dt) + ", " +
        sql::param(2, dt) + ") ";
    const std::string upsert = dt == DbType::MYSQL
        ? "ON DUPLICATE KEY UPDATE clock_setting = VALUES(clock_setting)"
        : "ON CONFLICT (device_id) DO UPDATE SET clock_setting = excluded.clock_setting";
    return db.executeQueryChecked(ins + upsert, {device_id, setting}).ok;
}

/// When the clock was learned (the row's updated_at), 0 when never.
inline long long machineClockLearnedAt(IDatabase& db, const std::string& device_id) {
    machine_clock::ensureTable(db);
    const auto rows = db.executeQuery(
        "SELECT updated_at, zone_known FROM cpap_machine_clock WHERE device_id = " +
            sql::param(1, db.dbType()),
        {device_id});
    if (!rows.isArray() || rows.empty() || machine_clock::asLong(rows[0]["zone_known"]) == 0) return 0;
    return machine_clock::asLong(rows[0]["updated_at"]);
}

}  // namespace hms_cpap
