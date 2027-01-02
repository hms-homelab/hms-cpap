#pragma once
//
// A night's AI summary is written when the machine says the night is over, and
// a ring's recording can land after it: the ring lists its file only once it is
// off the finger, and it is read on a later poll than the one that closed the
// night. The summary then says nothing of the night's oximetry.
//
#include "database/IDatabase.h"

#include <string>

namespace hms_cpap::summary_refresh {

/// The night [sleep_day] (YYYY-MM-DD) of [cpap_device_id] has a daily summary
/// from [source] (IDatabase::saveSummary), and an oximetry recording stored
/// after its newest one. The source is the writer that would be asked again:
/// another one's summary, finished since, says nothing of this one's. False for a night
/// with no summary yet: whatever writes the first one reads the recording too.
/// A ring's live readings and a watch's spot readings are not a recording.
bool oximetryLandedAfterSummary(IDatabase& db, const std::string& cpap_device_id,
                                const std::string& oximetry_device_id, const std::string& sleep_day,
                                const std::string& source);

/// How many recordings of the night [sleep_day] are stored, by the same rule. A
/// summary takes seconds to write and the ring is read on another thread: a
/// recording stored meanwhile is older than the summary without being in it, so
/// only a count from before and after tells.
int ringRecordings(IDatabase& db, const std::string& oximetry_device_id, const std::string& sleep_day);

}  // namespace hms_cpap::summary_refresh
