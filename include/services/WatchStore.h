#pragma once
//
// SDD-098 5.1, 5.2: what a watch sent is filed first, and the night is built
// from what is filed.
//
// A night fills in late and in overlapping batches, so a batch is never
// turned straight into a recording. Two tables, the same on the three
// engines, both holding instants (unix seconds, UTC):
//
//   watch_readings      one row per reading, unique on (kind, at_utc, source)
//   watch_sleep_stages  one row per segment, unique on
//                       (start_utc, end_utc, stage, source), with its sleep day
//
// A repeat is held once. After a batch stores anything, the sleep days it
// touched are built again (rebuild): the batch is the event, and nothing here
// runs on a clock.
//
// The night's recording is an oximetry_sessions row with source apple_watch
// (WatchNight.h has its rules). Its desaturation figures are stored NULL, its
// samples are on the CPAP machine's wall clock like every oximetry row, and
// it never goes to the CpapDash oximetry outbox or to SleepHQ.
//
#include <set>
#include <string>
#include <vector>

#include "database/IDatabase.h"
#include "services/AppleHealthReader.h"
#include "services/WatchNight.h"

namespace hms_cpap::watch_store {

/// Creates the two tables when they are not there.
void ensureTables(IDatabase& db);

/// How many of a batch's rows were new, and how many were already held.
struct Filed {
    int  added = 0;
    int  held = 0;
    bool ok = true;
};

Filed fileReadings(IDatabase& db, const std::vector<apple_health::Reading>& readings);

/// Each segment is filed under its sleep day (watch_night::sleepDayOf of its
/// start).
Filed fileStages(IDatabase& db, const std::vector<apple_health::StageSegment>& stages,
                 const watch_night::WallOffset& wall_offset);

/// The sleep days a batch touches: each segment's, and each reading's.
std::set<std::string> sleepDaysOf(const apple_health::Batch& batch,
                                  const watch_night::WallOffset& wall_offset);

/// A sleep day's segments, oldest first.
std::vector<apple_health::StageSegment> stagesOfDay(IDatabase& db, const std::string& sleep_day);

/// The readings from [from_utc] to [to_utc], both included, oldest first.
std::vector<apple_health::Reading> readingsBetween(IDatabase& db, long long from_utc, long long to_utc);

/// Stores one built night as its oximetry row (replacing the row's samples
/// when it is there already), the desaturation figures NULL.
bool saveNight(IDatabase& db, const watch_night::Night& night,
               const watch_night::WallOffset& wall_offset);

/// Builds each of [sleep_days] from what is filed and stores its recordings.
/// The recordings stored, by name.
std::vector<std::string> rebuild(IDatabase& db, const std::set<std::string>& sleep_days,
                                 const watch_night::WallOffset& wall_offset);

/// Row counts, for the card and for support diagnostics.
struct Counts {
    long long readings = 0;
    long long stages = 0;
    long long nights = 0;   ///< oximetry rows with source apple_watch
};
Counts counts(IDatabase& db);

/// Removes everything the watch brought: both tables' rows and the
/// apple_watch recordings with their samples.
bool removeAll(IDatabase& db);

}  // namespace hms_cpap::watch_store
