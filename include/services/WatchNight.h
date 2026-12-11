#pragma once
//
// SDD-098 5.2: one sleep day's watch readings, built into the night's
// recording.
//
//   - The night's WINDOW is from the first to the last stored sleep stage
//     segment of that sleep day, any source, In Bed included. A reading
//     outside it (the evening, after getting up) is not part of the night. A
//     sleep day with no segment has no window, and so no recording yet.
//   - One recording per (sleep day, source), named
//     apple_watch_<sleep_day>_<8 hex of the source>, so the same night built
//     again is the same row, and two watches are two rows.
//   - One sample per SpO2 reading, with the heart rate nearest to it within
//     two minutes as its pulse, else no pulse. A heart-rate reading no SpO2
//     reading took is a sample with a pulse and no SpO2.
//   - No minimum count: a watch reads SpO2 a handful of times a night.
//   - *** NOT AN OXIMETER RECORDING. *** Average and lowest SpO2 and the pulse
//     figures are worked out; ODI, the desaturation count, the time below
//     90/88 and the baseline are not, for this source, anywhere.
//
// Everything here is on instants (unix seconds, UTC). The sleep day is read
// on the CPAP machine's wall clock through [wall_offset], which gives, for a
// UTC second, that clock's offset from it in seconds.
//
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "services/AppleHealthReader.h"

namespace hms_cpap::watch_night {

using WallOffset = std::function<long long(long long utc_s)>;

inline constexpr int kPulsePairSeconds = 120;

/// The sleep day ("YYYY-MM-DD") of an instant: the date twelve hours before
/// it, on the machine's wall clock.
std::string sleepDayOf(long long utc_s, const WallOffset& wall_offset);

/// Whether a reading's source is a watch: its name holds "Watch". Only a
/// watch's readings make a recording; a phone's or a sleep app's stay filed.
/// (Stage segments from every source count toward the window.)
bool isWatchSource(const std::string& source);

/// apple_watch_<sleep_day>_<8 hex of the source>.
std::string watchNightFilename(const std::string& sleep_day, const std::string& source);

/// First start to last end of [stages]; nullopt when there are none.
std::optional<std::pair<long long, long long>> nightWindow(
    const std::vector<apple_health::StageSegment>& stages);

struct Sample {
    long long utc_s = 0;
    int       spo2 = -1;    ///< -1: no SpO2 at this instant
    int       pulse = -1;   ///< -1: no pulse at this instant
};

struct Night {
    std::string sleep_day;
    std::string source;
    std::string filename;
    long long   window_start = 0;
    long long   window_end = 0;
    std::vector<Sample> samples;   ///< oldest first

    int    spo2_count = 0;
    double avg_spo2 = 0;
    int    min_spo2 = 0;
    int    pulse_count = 0;
    double avg_pulse = 0;
    int    min_pulse = 0;
    int    max_pulse = 0;
};

/// The recordings of one sleep day: [stages] are that day's segments (they
/// give the window), [readings] any readings (those outside the window are
/// left out, and so are those whose source is not a watch). One Night per
/// watch that has an SpO2 or a heart-rate reading in the window, by source
/// name. Empty when there is no window.
std::vector<Night> buildNights(const std::string& sleep_day,
                               const std::vector<apple_health::StageSegment>& stages,
                               const std::vector<apple_health::Reading>& readings);

// ── The night's stages, as drawn (SDD-098 7.3) ──────────────────────────────
//
// Every source's segments are stored; one source is drawn: the first, by
// start time, that has sleep (core, deep, REM or asleep); failing that the
// first that says when the person was awake; otherwise the first by start
// time. A source with stages is drawn by them (its in-bed rows would only
// repeat the span); a source with in bed alone is drawn by that.
//
// `staged` is true when the drawn source has sleep: a stage, or asleep with
// the stage not said (Albin, 2026-12-10: plain asleep is read). Without it
// (in bed only, or awake stretches alone) there is no asleep time, and no
// percent, efficiency or share: they would read as zero, which is not what
// the watch said. Asleep with no stage counts in the asleep time and the
// efficiency, and not in the deep and REM share, which is of the sleep whose
// stage was said.
//
//   asleep       core + deep + REM
//   percent      of the recorded time: awake + core + deep + REM
//   efficiency   asleep over the time from the first to the last record
//   share        deep + REM over asleep

struct DrawnNight {
    std::string source;                       ///< the source drawn
    std::vector<std::string> other_sources;   ///< the rest, by name
    bool      staged = false;
    long long start_utc = 0;                  ///< first record of the drawn source
    long long end_utc = 0;                    ///< its last record's end
    std::vector<apple_health::StageSegment> segments;   ///< the drawn ones, oldest first
    int in_bed_min = 0, awake_min = 0, core_min = 0, deep_min = 0, rem_min = 0;
    int unstaged_min = 0;          ///< asleep, the stage not said
    int asleep_min = 0;            ///< core + deep + REM + asleep with no stage
    int span_min = 0;
    double awake_pct = 0, core_pct = 0, deep_pct = 0, rem_pct = 0, unstaged_pct = 0;
    double efficiency_pct = 0;
    bool   has_share = false;      ///< some sleep has its stage said
    double deep_rem_share_pct = 0; ///< deep + REM over the sleep whose stage is said
};

/// nullopt when [stages] is empty.
std::optional<DrawnNight> drawNight(const std::vector<apple_health::StageSegment>& stages);

}  // namespace hms_cpap::watch_night
