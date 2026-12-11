// Issue #216: see OximetrySources.h.
#include "services/reports/figures/OximetrySources.h"

#include "database/IDatabase.h"
#include "database/SqlDialect.h"
#include "utils/OximetryDevice.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace hms_cpap::report_oximetry {

namespace {

double number(const Json::Value& v) {
    if (v.isNumeric()) return v.asDouble();
    if (v.isString()) return std::atof(v.asCString());
    return 0.0;
}

}  // namespace

std::string namesIn(IDatabase& db, const std::string& start, const std::string& end) {
    const DbType dt = db.dbType();
    const std::string day = sql::sleepDay("start_time", dt);
    const auto rows = db.executeQuery(
        "SELECT COALESCE(source, 'o2ring') AS source, COALESCE(device_name, '') AS device_name,"
        " MIN(start_time) AS first_start FROM oximetry_sessions"
        " WHERE device_id = " + sql::param(1, dt) +
        " AND " + day + " >= " + sql::castDate(2, dt) + " AND " + day + " <= " + sql::castDate(3, dt) +
        " AND COALESCE(source, '') <> 'apple_watch'"
        " GROUP BY COALESCE(source, 'o2ring'), COALESCE(device_name, '') ORDER BY first_start",
        {kOximetryDeviceId, start, end});
    std::vector<std::string> names;
    for (const auto& r : rows) {
        std::string name = r["device_name"].asString();
        const std::string source = r["source"].asString();
        if (name.empty()) name = source == "garmin" ? "Garmin" : source == "upload" ? "uploaded file" : "O2 Ring";
        if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    }
    std::string out;
    for (const auto& n : names) out += (out.empty() ? "" : " + ") + n;
    return out;
}

std::map<std::string, double> nightlyIn(IDatabase& db, const std::string& start, const std::string& end) {
    std::map<std::string, double> out;
    const DbType dt = db.dbType();
    const std::string day = sql::sleepDay("start_time", dt);
    const auto rows = db.executeQuery(
        "SELECT " + day + " AS night,"
        " SUM(avg_spo2 * duration_seconds) / NULLIF(SUM(duration_seconds), 0) AS spo2"
        " FROM oximetry_sessions WHERE device_id = " + sql::param(1, dt) +
        " AND avg_spo2 > 0 AND duration_seconds > 60"
        " AND COALESCE(source, '') <> 'apple_watch'"
        " AND " + day + " >= " + sql::castDate(2, dt) + " AND " + day + " <= " + sql::castDate(3, dt) +
        " GROUP BY " + day,
        {kOximetryDeviceId, start, end});
    for (const auto& r : rows) {
        const std::string night = r["night"].asString().substr(0, 10);
        const double v = number(r["spo2"]);
        if (night.size() == 10 && v > 0) out[night] = v;
    }
    return out;
}

}  // namespace hms_cpap::report_oximetry
