#include "utils/StrMaskOff.h"

#include "parsers/CpapdashBridge.h"

#include <cpapdash/parser/WallClock.h>

#include <chrono>
#include <cstdlib>

namespace hms_cpap::str_mask {

StrRead readStrLastPair(const std::string& path) {
    StrRead out;
    {
        EDFFile edf;
        if (!edf.open(path)) return out;
        const int idx = edf.findSignalExact("MaskOn");
        if (idx >= 0) out.slots = edf.signals[idx].samples_per_record;
    }
    std::vector<STRDailyRecord> records;
    {
        cpapdash::parser::WallClockLabels labels;   // SDD-074 D4: minutes as labels
        records = EDFParser::parseSTRFile(path, "str-mask");
    }
    for (const auto& r : records) {
        for (const auto& p : r.mask_pairs) {
            const long long on  = std::chrono::duration_cast<std::chrono::seconds>(p.first.time_since_epoch()).count();
            const long long off = std::chrono::duration_cast<std::chrono::seconds>(p.second.time_since_epoch()).count();
            if (off <= on) continue;
            if (!out.last || on > out.last->on_s || (on == out.last->on_s && off > out.last->off_s))
                out.last = Pair{on, off};
        }
    }
    return out;
}

bool matchesBrpEnd(const Pair& last, long long brp_start_s, long long brp_end_s) {
    if (brp_end_s <= brp_start_s) return false;
    // An older session's pair: it ended before this BRP began.
    if (last.off_s < brp_start_s + kMatchS) return false;
    return std::llabs(last.off_s - brp_end_s) <= kMatchS;
}

bool onGrid(long long off_s, long long grid_from_s) {
    const long long elapsed = off_s - grid_from_s;
    if (elapsed < 0) return false;
    const long long r = elapsed % kGridS;
    return r <= kGridSlackS || r >= kGridS - kGridSlackS;
}

std::optional<long long> strSaysOff(const Pair& last, long long brp_start_s, long long brp_end_s,
                                    bool str_after_brp, std::optional<long long> grid_from_s) {
    if (!str_after_brp) return std::nullopt;
    if (!matchesBrpEnd(last, brp_start_s, brp_end_s)) return std::nullopt;
    if (grid_from_s && onGrid(last.off_s, *grid_from_s)) return std::nullopt;   // a checkpoint
    return last.off_s;
}

}  // namespace hms_cpap::str_mask
