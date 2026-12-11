#pragma once
//
// Issue #214: an AirSense 11 night read over Bluetooth is over when the
// machine's Summary says so, not when its stream ends.
//
// The machine drops the link and takes it back within seconds while therapy
// goes on, and every drop ends a stream. So a night the stream stored is "in
// progress" (published partial) until a Summary pulled AFTER it last grew, with
// the machine not in therapy, carries its day. That Summary is the machine's
// own word that the night ended. No Summary, no end: the night stays in progress until one comes. There is no
// timer.
//
// One small table, cpap_as11_open_nights, per (device, night folder): the night
// is in it while in progress, with the newest session start in it and when it
// last grew. Times are epoch seconds, so the one table reads the same on
// SQLite, MySQL and PostgreSQL.
//
#include "database/IDatabase.h"
#include "database/SqlDialect.h"

#include <chrono>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap {

/// One night in progress.
struct As11OpenNight {
    std::string date_folder;        ///< YYYYMMDD, the night's folder
    long long   newest_start = 0;   ///< epoch s of the newest session start in it
    long long   grew_at      = 0;   ///< epoch s the stream last stored some of it
};

/// What one Summary pull said, for the nights it may end.
struct As11SummaryWord {
    long long             pulled_at  = 0;      ///< epoch s of the pull
    bool                  in_therapy = false;  ///< the machine was in therapy when asked
    std::set<std::string> days;                ///< YYYYMMDD of each day with usage it carried
};

/// Is the night over on this Summary's word? Pure. Only a Summary taken after
/// the night last grew counts (one from before cannot know what came after),
/// only with the machine out of therapy (one taken during it is of a night
/// still going), and only one that carries the night's day [str_day].
inline bool as11NightEnded(const As11OpenNight& n, const std::string& str_day, const As11SummaryWord& s) {
    return s.pulled_at >= n.grew_at && !s.in_therapy && s.days.count(str_day) > 0;
}

namespace as11_open {

inline long long epochOf(std::chrono::system_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

inline long long asLong(const Json::Value& v) {
    if (v.isNull()) return 0;
    if (v.isString()) return std::atoll(v.asCString());
    return v.asInt64();
}

inline void ensureTable(IDatabase& db) {
    db.executeQuery(
        "CREATE TABLE IF NOT EXISTS cpap_as11_open_nights ("
        " device_id VARCHAR(128) NOT NULL,"
        " date_folder VARCHAR(8) NOT NULL,"
        " newest_start BIGINT NOT NULL DEFAULT 0,"
        " grew_at BIGINT NOT NULL DEFAULT 0,"
        " PRIMARY KEY (device_id, date_folder))",
        {});
}

}  // namespace as11_open

/// The stream stored some of [date_folder]: it is in progress, from [now].
inline bool noteAs11NightOpen(IDatabase& db, const std::string& device_id, const std::string& date_folder,
                              std::chrono::system_clock::time_point session_start,
                              std::chrono::system_clock::time_point now) {
    as11_open::ensureTable(db);
    const DbType dt = db.dbType();
    const std::string ins =
        "INSERT INTO cpap_as11_open_nights (device_id, date_folder, newest_start, grew_at) VALUES (" +
        sql::param(1, dt) + ", " + sql::param(2, dt) + ", " + sql::param(3, dt) + ", " + sql::param(4, dt) + ") ";
    const std::string upsert = dt == DbType::MYSQL
        ? "ON DUPLICATE KEY UPDATE grew_at = VALUES(grew_at), "
          "newest_start = GREATEST(newest_start, VALUES(newest_start))"
        : "ON CONFLICT (device_id, date_folder) DO UPDATE SET grew_at = excluded.grew_at, "
          "newest_start = CASE WHEN excluded.newest_start > cpap_as11_open_nights.newest_start "
          "THEN excluded.newest_start ELSE cpap_as11_open_nights.newest_start END";
    return db.executeQueryChecked(ins + upsert,
                                  {device_id, date_folder, std::to_string(as11_open::epochOf(session_start)),
                                   std::to_string(as11_open::epochOf(now))})
        .ok;
}

/// The nights in progress, oldest first.
inline std::vector<As11OpenNight> as11OpenNights(IDatabase& db, const std::string& device_id) {
    as11_open::ensureTable(db);
    const DbType dt = db.dbType();
    std::vector<As11OpenNight> out;
    for (const auto& r : db.executeQuery("SELECT date_folder, newest_start, grew_at FROM cpap_as11_open_nights"
                                         " WHERE device_id = " + sql::param(1, dt) + " ORDER BY date_folder",
                                         {device_id})) {
        As11OpenNight n;
        n.date_folder  = r["date_folder"].asString();
        n.newest_start = as11_open::asLong(r["newest_start"]);
        n.grew_at      = as11_open::asLong(r["grew_at"]);
        out.push_back(std::move(n));
    }
    return out;
}

/// [date_folder] is over: no longer in progress.
inline bool closeAs11Night(IDatabase& db, const std::string& device_id, const std::string& date_folder) {
    as11_open::ensureTable(db);
    const DbType dt = db.dbType();
    return db.executeQueryChecked("DELETE FROM cpap_as11_open_nights WHERE device_id = " + sql::param(1, dt) +
                                      " AND date_folder = " + sql::param(2, dt),
                                  {device_id, date_folder})
        .ok;
}

}  // namespace hms_cpap
