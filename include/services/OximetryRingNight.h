#pragma once

#include "services/As11NightWriter.h"

#include <string>
#include <vector>

namespace hms_cpap {

class IDatabase;

/// SDD-107 D5: the O2 ring's valid readings of one sleep night ("YYYYMMDD"), as
/// the database holds them. The selection is the night chart's: the ring's own
/// recordings of that sleep day (sql::oxiNotSuperseded), not the live stand-in
/// the ring writes while it is still recording, and not a watch's readings.
/// Readings come back in time order, on the machine's wall clock as a label.
/// Throws std::runtime_error when the query fails.
std::vector<RingReading> ringReadingsOfNight(IDatabase& db, const std::string& night);

} // namespace hms_cpap
