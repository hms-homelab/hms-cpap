#pragma once
//
// Issue #216: what the report says about a range's oximetry. Kept apart from
// the generators (which need the PDF and chart tools) so the suite runs it on
// the three engines.
//
#include <map>
#include <string>

namespace hms_cpap {
class IDatabase;
}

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

}  // namespace hms_cpap::report_oximetry
