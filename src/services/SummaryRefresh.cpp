#include "services/SummaryRefresh.h"

#include "database/SqlDialect.h"

namespace hms_cpap::summary_refresh {

bool oximetryLandedAfterSummary(IDatabase& db, const std::string& cpap_device_id,
                                const std::string& oximetry_device_id, const std::string& sleep_day,
                                const std::string& source) {
    const auto t = db.dbType();
    // Both times are the database's own clock. created_at is whole seconds on
    // SQLite and MySQL, so one in the same second counts as after: the cost is
    // a summary written twice, not one left without its oximetry. With no
    // summary MAX is NULL, and nothing matches.
    const auto rows = db.executeQuery(
        "SELECT 1 AS landed FROM oximetry_sessions WHERE device_id = " + sql::param(1, t) +
            " AND " + sql::sleepDay("start_time", t) + " = " + sql::castDate(2, t) +
            " AND duration_seconds > 60"
            " AND NOT " + sql::isLiveOxiFilename("filename") +
            " AND NOT " + sql::isWatchOxiSource("source") +
            " AND created_at >= (SELECT MAX(created_at) FROM cpap_summaries WHERE device_id = " +
            sql::param(3, t) + " AND period = 'daily' AND range_start = " + sql::castDate(4, t) +
            " AND source = " + sql::param(5, t) + ")"
            " LIMIT 1",
        {oximetry_device_id, sleep_day, cpap_device_id, sleep_day, source});
    return rows.isArray() && !rows.empty();
}

}  // namespace hms_cpap::summary_refresh
