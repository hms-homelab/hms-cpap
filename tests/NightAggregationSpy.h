#pragma once
// A SQLite database that counts how its daily summary was asked for.
//
// Nothing automatic may re-derive every night of the history: a path that
// stores or changes sessions re-derives those sessions' nights and no other.
// The services' own suites run on this database and read the two counters to
// prove it: `whole` stays 0, and `nights` holds one entry per night touched.
// `str_saves` is the same proof for the STR: how many day records each write
// carried.
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"

#include <chrono>
#include <string>
#include <vector>

namespace hms_cpap::test {

class NightAggregationSpy : public SQLiteDatabase {
public:
    using SQLiteDatabase::SQLiteDatabase;

    int whole = 0;                                               ///< whole-history passes asked for
    std::vector<std::chrono::system_clock::time_point> nights;   ///< one-night passes, as asked
    std::vector<std::size_t> str_saves;                          ///< STR day records per write
    bool fail_str_save = false;                                  ///< the next STR writes fail

    bool saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) override {
        str_saves.push_back(records.size());
        if (fail_str_save) return false;
        return SQLiteDatabase::saveSTRDailyRecords(records);
    }
    bool aggregateDailySummaryFromSessions(const std::string& device_id) override {
        ++whole;
        return SQLiteDatabase::aggregateDailySummaryFromSessions(device_id);
    }
    bool aggregateDailySummaryForNight(const std::string& device_id,
                                       const std::chrono::system_clock::time_point& session_start) override {
        nights.push_back(session_start);
        return SQLiteDatabase::aggregateDailySummaryForNight(device_id, session_start);
    }
};

/// A stored session with metrics on a night no import in the test touches,
/// and no daily row: a whole-history pass would write one, a one-night pass
/// for another night must not.
inline bool seedUntouchedNight(IDatabase& db, const std::string& device_id,
                               std::chrono::system_clock::time_point start) {
    CPAPSession s;
    s.device_id = device_id;
    s.device_name = "untouched";
    s.session_start = start;
    s.duration_seconds = 3600;
    s.metrics = SessionMetrics{};
    return db.saveSession(s);
}

/// The nights that have a daily row, oldest first ("YYYY-MM-DD").
inline std::vector<std::string> dailyRowNights(IDatabase& db, const std::string& device_id) {
    std::vector<std::string> out;
    for (const auto& row : db.executeQuery(
             "SELECT record_date FROM cpap_daily_summary WHERE device_id = " + sql::param(1, db.dbType()) +
                 " ORDER BY record_date",
             {device_id}))
        out.push_back(row.get("record_date", "").asString().substr(0, 10));
    return out;
}

}  // namespace hms_cpap::test
