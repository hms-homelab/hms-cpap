#pragma once
//
// SDD-098: what an iPhone sends about a night, read into readings and sleep
// stage segments.
//
// One format today: the JSON the Health Auto Export app POSTs from a REST API
// automation, {"data": {"metrics": [{"name", "units", "data": [...]}]}}.
//
// *** AN ALLOW-LIST. *** Four metrics are read: sleep_analysis,
// blood_oxygen_saturation, heart_rate, respiratory_rate. Every other metric
// and every other key under "data" (workouts, ECG, medications, symptoms,
// cycle tracking, state of mind, heart-rate notifications) is skipped without
// being read into anything. The result carries counts for what was skipped,
// never its content, and nothing here logs a value or a source name (a source
// can be a person's name).
//
// Rules (SDD-098 4.2):
//   - sleep_analysis, one entry per segment: Core, Deep, REM, Awake and In Bed
//     are kept with their start, end and source. Asleep and Unspecified (one
//     value in Apple Health: asleep, no stage) are kept as `asleep` (Albin,
//     2026-12-10: "yes plain asleep"): asleep time whose stage the watch did
//     not say. A segment whose end is not after its start is dropped;
//   - sleep_analysis with "Summarize Data" on is one entry per night with
//     totals and no segments: nothing is kept, and the count says so;
//   - blood_oxygen_saturation: qty kept from 50 to 100;
//   - heart_rate: Avg kept from 30 to 220;
//   - respiratory_rate: qty kept when above 0;
//   - every time is "yyyy-MM-dd HH:mm:ss Z". A time without its offset is not
//     guessed at: the entry is skipped and counted;
//   - an entry that is not well formed is skipped, never filled in.
//
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::apple_health {

// The stages kept, as stored.
inline constexpr const char* kStageInBed  = "in_bed";
inline constexpr const char* kStageAwake  = "awake";
inline constexpr const char* kStageCore   = "core";
inline constexpr const char* kStageDeep   = "deep";
inline constexpr const char* kStageRem    = "rem";
/// Asleep, the stage not said ("Asleep" or "Unspecified" in Health).
inline constexpr const char* kStageAsleep = "asleep";

/// The stored stage for a sleep entry's "value" ("Core", "REM", "In Bed",
/// "Asleep", ...); nullptr for one this does not know.
const char* stageOf(const std::string& value);

// The three kinds of reading, as stored.
inline constexpr const char* kKindSpo2      = "spo2";
inline constexpr const char* kKindHeartRate = "heart_rate";
inline constexpr const char* kKindRespRate  = "resp_rate";

inline constexpr double kSpo2Min = 50, kSpo2Max = 100;
inline constexpr double kHeartRateMin = 30, kHeartRateMax = 220;

struct Reading {
    std::string kind;        ///< kKindSpo2, kKindHeartRate, kKindRespRate
    long long   at_utc = 0;  ///< the instant, unix seconds
    double      value = 0;
    std::string source;
};

struct StageSegment {
    long long   start_utc = 0;   ///< unix seconds
    long long   end_utc = 0;     ///< after start_utc
    std::string stage;           ///< one of the five
    std::string source;
};

/// What one kind brought: entries kept, and entries skipped.
struct KindCount {
    int kept = 0;
    int skipped = 0;
};

struct Batch {
    std::vector<Reading>      readings;
    std::vector<StageSegment> stages;

    KindCount sleep, spo2, heart_rate, resp_rate;
    int no_stage = 0;          ///< of the kept sleep, entries that said Asleep or Unspecified
    int summarized_sleep = 0;  ///< per-night sleep entries ("Summarize Data" on)
    int no_offset = 0;         ///< entries whose time carried no offset
    int other_metrics = 0;     ///< metrics not on the allow-list, by count
    /// Their names (the app's own, like "step_count"), each once, at most 20,
    /// kept to [a-z0-9_] and 48 characters. A name says which kind was sent,
    /// never a value; it is what tells a person (or us) that the app calls a
    /// metric something this does not read.
    std::vector<std::string> other_metric_names;

    /// Who built the body: "" for the Health Auto Export app, or what a
    /// Shortcut says of itself in "client" ("hms-cpap-shortcut/1"), kept to
    /// 64 characters of [A-Za-z0-9._/-]. Anything else reads as "".
    std::string client;
};

/// "2024-02-06 14:30:00 -0800" as unix seconds; nullopt for anything else,
/// a time with no offset included.
std::optional<long long> parseHealthTime(const std::string& text);

/// True when [text] is a date and time of that shape with no offset.
bool isHealthTimeWithoutOffset(const std::string& text);

/// One Health Auto Export body. nullopt (with [why], words a person can be
/// shown) when the body is not that format.
std::optional<Batch> readHealthAutoExport(const std::string& body, std::string* why = nullptr);

}  // namespace hms_cpap::apple_health
