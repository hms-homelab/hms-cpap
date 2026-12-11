#pragma once
//
// SDD-098 7.3: what the pages show of a watch's night, as one answer.
//
//   nightView   one sleep day: the stages as drawn (WatchNight.h, drawNight)
//               with their figures, and the watch's readings in the night's
//               window: SpO2 average and lowest, heart rate average and range,
//               breathing rate average and range with its points.
//   latestView  the same for the newest sleep day the watch has anything on
//               (the dashboard's "Last night from your watch").
//   trendView   the figures per night over the last [days] nights' dates,
//               oldest first, with no segments and no points.
//
// The server does the arithmetic; the pages print it. Every time in an answer
// is on the CPAP machine's wall clock ("YYYY-MM-DD HH:MM:SS"), the axis the
// night's charts are on.
//
// "readings.superseded" is true when the night has an oximeter recording or
// a ring's live readings: the page then shows those, and not the watch's.
// Nothing here is an ODI, a desaturation count or a time below a level.
//
#include <json/json.h>

#include <string>

#include "database/IDatabase.h"
#include "services/WatchNight.h"

namespace hms_cpap::watch_view {

/// {"sleep_day", "stages": {...}|null, "readings": {...}|null}.
Json::Value nightView(IDatabase& db, const std::string& sleep_day,
                      const watch_night::WallOffset& wall_offset);

/// nightView of the newest sleep day with a segment or a recording; null
/// when the watch has brought nothing.
Json::Value latestView(IDatabase& db, const watch_night::WallOffset& wall_offset);

/// {"days", "nights": [{"sleep_day", figures...}]}, [days] from 1 to 400.
Json::Value trendView(IDatabase& db, int days, const watch_night::WallOffset& wall_offset);

}  // namespace hms_cpap::watch_view
