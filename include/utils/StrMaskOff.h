#pragma once
//
// SDD-093: a ResMed's mask-off, read from its STR.
//
// A ResMed (AirSense 10 and 11 alike) rewrites STR.edf at mask-on, every ~10
// minutes of therapy and at mask-off, each time with the day's last MaskOff at
// the end of the BRP so far. So no STR by itself says the mask came off. The
// rule, for every ResMed and every path: while the BRP grows the mask is on.
// Once it has not grown for kBrpStoppedS and the STR's MaskOff is its end, the
// mask is off, at that MaskOff.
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

constexpr long long kMatchS      = 60;   // D1, D2: equal to the BRP's end within a minute
constexpr long long kBrpStoppedS = 100;  // a BRP gets a record a minute while the mask is on; the
                                         // longest gap measured in therapy is 94 s (AirSense 11)

struct Pair {
    long long on_s{0};
    long long off_s{0};
};

struct StrRead {
    std::optional<Pair> last;   // the newest session's pair
};

/// The newest MaskOn/MaskOff pair in an STR.edf, as labels. A pair whose on
/// equals its off (the mask-on rewrite) is not one.
StrRead readStrLastPair(const std::string& path);

/// The pair belongs to the session whose BRP starts at brp_start_s, and its
/// off is that BRP's end (start + records), within a minute.
bool matchesBrpEnd(const Pair& last, long long brp_start_s, long long brp_end_s);

/// The machine's MaskOff when the mask is off: the pair is this BRP's and the
/// BRP has not grown for brp_still_s, kBrpStoppedS or more. Else nothing.
std::optional<long long> strSaysOff(const Pair& last, long long brp_start_s, long long brp_end_s,
                                    long long brp_still_s);

}  // namespace hms_cpap::str_mask
