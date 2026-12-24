#include "services/OximetryRingNight.h"

#include "database/IDatabase.h"
#include "database/SqlDialect.h"
#include "utils/MachineZone.h"
#include "utils/OximetryDevice.h"

#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace hms_cpap {

namespace {

// A number the engine may hand back as text (SQLite stringifies every column)
// or as a number, or NULL.
double numberOf(const Json::Value& v) {
    if (v.isNull()) return 0;
    if (v.isString()) return std::atof(v.asCString());
    return v.asDouble();
}

}  // namespace

std::vector<RingReading> ringReadingsOfNight(IDatabase& db, const std::string& night) {
    const std::string day = sql::nightOfFolder(night);   // "2026-10-16", or "" when not a night
    if (day.empty()) return {};
    const DbType dt = db.dbType();
    // The night chart's selection (QueryService::getSessionOximetry), with the
    // live stand-in and a watch's readings left out: a ring's recording only.
    const std::string q =
        "SELECT s.timestamp" + std::string(dt == DbType::POSTGRESQL ? "::text" : "") + " AS ts,"
        " s.spo2, s.heart_rate, os.sample_interval"
        " FROM oximetry_sessions os"
        " JOIN oximetry_samples s ON s.oximetry_session_id = os.id"
        " WHERE os.device_id = " + sql::param(1, dt) +
        " AND " + sql::sleepDay("os.start_time", dt) + " = " + sql::castDate(2, dt) +
        " AND s." + std::string(dt == DbType::SQLITE ? "valid = 1" : "valid = true") +
        " AND NOT " + sql::isLiveOxiFilename("os.filename") +
        " AND NOT " + sql::isWatchOxiSource("os.source") +
        " AND " + sql::oxiNotSuperseded("os", dt) +
        " ORDER BY s.timestamp";

    const auto outcome = db.executeQueryChecked(q, {kOximetryDeviceId, day});
    if (!outcome.ok) throw std::runtime_error(outcome.error);

    std::vector<RingReading> out;
    out.reserve(outcome.rows.size());
    for (const auto& row : outcome.rows) {
        // The stored text is the sample's label, its wall-clock fields as UTC
        // (SQLiteDatabase::fmtOximetryTimestamp), so timegm-style labelling
        // gives back the label it went in as.
        std::tm tm{};
        std::istringstream ss(row["ts"].asString());
        ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
        if (ss.fail()) continue;
        RingReading r;
        r.label_ms = static_cast<int64_t>(wall::labelOf(tm)) * 1000;
        r.spo2 = static_cast<int>(numberOf(row["spo2"]));
        r.heart_rate = static_cast<int>(numberOf(row["heart_rate"]));
        const double interval = numberOf(row["sample_interval"]);
        r.span_ms = interval > 0 ? static_cast<int64_t>(interval * 1000.0) : 1000;
        out.push_back(r);
    }
    return out;
}

}  // namespace hms_cpap
