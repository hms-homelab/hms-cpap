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

IDatabase::OxiRangeSummary summaryIn(IDatabase& db, const std::string& start,
                                     const std::string& end) {
    IDatabase::OxiRangeSummary s;
    const DbType dt = db.dbType();
    const std::string day = sql::sleepDay("start_time", dt);
    // One row per sleep day, from the same recordings as nightlyIn: a night
    // recorded in two pieces (a Garmin before and after midnight) is ONE night.
    const auto rows = db.executeQuery(
        "SELECT " + day + " AS night,"
        " SUM(avg_spo2 * duration_seconds) / NULLIF(SUM(duration_seconds), 0) AS spo2,"
        " MIN(NULLIF(min_spo2, 0)) AS min_spo2,"
        " SUM(COALESCE(odi_3pct, 0) * duration_seconds) / NULLIF(SUM(duration_seconds), 0) AS odi,"
        " SUM(COALESCE(time_below_90, 0)) AS below_90,"
        " SUM(COALESCE(avg_hr, 0) * duration_seconds)"
        "   / NULLIF(SUM(CASE WHEN avg_hr > 0 THEN duration_seconds ELSE 0 END), 0) AS hr"
        " FROM oximetry_sessions WHERE device_id = " + sql::param(1, dt) +
        " AND avg_spo2 > 0 AND duration_seconds > 60"
        " AND COALESCE(source, '') <> 'apple_watch'"
        " AND " + day + " >= " + sql::castDate(2, dt) + " AND " + day + " <= " + sql::castDate(3, dt) +
        " GROUP BY " + day,
        {kOximetryDeviceId, start, end});
    double spo2 = 0, odi = 0, below = 0, hr = 0;
    int hr_nights = 0;
    for (const auto& r : rows) {
        const double v = number(r["spo2"]);
        if (v <= 0) continue;
        ++s.nights;
        spo2 += v;
        odi += number(r["odi"]);
        below += number(r["below_90"]);
        const double h = number(r["hr"]);
        if (h > 0) { hr += h; ++hr_nights; }
        const double lo = number(r["min_spo2"]);
        if (lo > 0 && (s.min_spo2 <= 0 || lo < s.min_spo2)) s.min_spo2 = lo;
    }
    if (s.nights == 0) return s;
    s.found        = true;
    s.avg_spo2     = spo2 / s.nights;   // the mean of the per-night table's figures
    s.avg_odi      = odi / s.nights;
    s.avg_below_90 = below / s.nights;
    s.avg_hr       = hr_nights > 0 ? hr / hr_nights : 0;
    return s;
}

}  // namespace hms_cpap::report_oximetry
