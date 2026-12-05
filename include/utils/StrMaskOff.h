#pragma once
//
// SDD-093: a ResMed's mask-off, read from its STR.
//
// A ResMed rewrites STR.edf at mask-on, every ~10 minutes during therapy (a
// checkpoint, on the session's grid, about 1 s after a BRP write) and at
// mask-off, 1 to 35 s after the last BRP write. At mask-off the day's last
// MaskOff is the BRP's start plus its records. A checkpoint's MaskOff is the
// BRP's end at that moment too, so what tells them apart is when it arrives
// (after the last BRP write) and where it falls (off the 10-minute grid).
//
// Times here are machine wall-clock labels (SDD-074 D4), UTC epoch seconds of
// the machine's own clock read as if it were UTC: an STR minute and a BRP's
// file name are both labels, so they compare as they are. The caller turns
// the answer into an instant through the machine-clock correction (D4).
//
// Pure apart from readStrLastPair, so every case is a unit test.
//
#include <optional>
#include <string>

namespace hms_cpap::str_mask {

constexpr long long kMatchS      = 60;    // D1, D2: equal to the BRP's end within a minute
constexpr long long kGridS       = 600;   // a checkpoint every ~10 minutes
constexpr long long kGridSlackS  = 60;    // the grid drifts a minute
constexpr long long kFallbackS   = 90;    // D1: no BRP write for 90 s, an STR after it
constexpr int       kAirSense10Slots = 10;   // MaskOn slots per day; 20 on an AirSense 11

struct Pair {
    long long on_s{0};
    long long off_s{0};
};

struct StrRead {
    std::optional<Pair> last;   // the newest session's pair
    int slots{0};               // MaskOn slots per day in the header
};

/// The newest MaskOn/MaskOff pair in an STR.edf, as labels, and its slots per
/// day. A pair whose on equals its off (the mask-on rewrite) is not one.
StrRead readStrLastPair(const std::string& path);

/// D5: the measurements are an AirSense 10's (10 slots a day). Any other STR
/// keeps today's rules until its own bench check.
inline bool ruleApplies(const StrRead& r) { return r.slots == kAirSense10Slots; }

/// The pair belongs to the session whose BRP starts at brp_start_s, and its
/// off is that BRP's end (start + records), within a minute.
bool matchesBrpEnd(const Pair& last, long long brp_start_s, long long brp_end_s);

/// A checkpoint's place: off_s is a whole number of ~10 minutes (±1) after
/// grid_from_s, the session's last checkpoint seen (or its MaskOn).
bool onGrid(long long off_s, long long grid_from_s);

/// D1, D2: the machine's MaskOff when the STR says the mask is off, else
/// nothing. str_after_brp: the STR was written after the last BRP write.
/// grid_from_s: where the checkpoint grid stands (the Sleep Bridge, which
/// sees every rewrite); none where only one STR is read (ez Share, local),
/// whose BRP has already been seen unchanged.
std::optional<long long> strSaysOff(const Pair& last, long long brp_start_s, long long brp_end_s,
                                    bool str_after_brp, std::optional<long long> grid_from_s);

}  // namespace hms_cpap::str_mask
