#pragma once
//
// Issue #216: what the report says about a range's oximetry. Kept apart from
// the generators (which need the PDF and chart tools) so the suite runs it on
// the three engines.
//
#include "database/IDatabase.h"        // IDatabase::OxiRangeSummary
#include "services/GnuplotService.h"   // ChartPoint, a plain struct

#include <map>
#include <string>
#include <vector>

namespace hms_cpap::report_oximetry {

/// Who took the oximetry of the sleep days start..end ("YYYY-MM-DD"), as the
/// report names it: device names (the source's own name when a recording has
/// none: "O2 Ring", "Garmin", "uploaded file"), each once, in the order they
/// first appear, joined by " + ". Empty when there is none. A watch's spot
/// readings are not an oximeter recording and are left out.
std::string namesIn(IDatabase& db, const std::string& start, const std::string& end);

/// Each sleep day's oximetry SpO2 in start..end ("YYYY-MM-DD" to the
/// duration-weighted average), for the nights the machine itself records no
/// SpO2.
std::map<std::string, double> nightlyIn(IDatabase& db, const std::string& start, const std::string& end);

/// The report's Oximetry Summary for the sleep days start..end, from the same
/// recordings and grouping as nightlyIn, so page 1 agrees with the chart and
/// the per-night table (issue #216): `nights` is the number of sleep days
/// with oximetry (a night recorded in two pieces counts once), Average SpO2
/// the mean of the per-night figures, Minimum the lowest reading; ODI and
/// heart rate weighted by recording length within a night and time below 90%
/// summed per night, each then averaged over the nights.
IDatabase::OxiRangeSummary summaryIn(IDatabase& db, const std::string& start, const std::string& end);

/// The SpO2 chart's points from nightlyIn's figures, the per-night table's own
/// source, so chart and table always agree: one point per sleep day, in date
/// order, labelled MM-DD as the other charts are. A night with no oximetry has
/// no point, so it can never show a neighbour's reading.
inline std::vector<ChartPoint> spo2ChartPoints(const std::map<std::string, double>& nightly) {
    std::vector<ChartPoint> out;
    for (const auto& [night, spo2] : nightly) {   // a std::map: date order
        if (spo2 <= 0) continue;
        out.push_back({night.size() >= 10 ? night.substr(5, 5) : night, spo2});
    }
    return out;
}

}  // namespace hms_cpap::report_oximetry
