#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hms_cpap {

// Event-derived evidence, not a direct card-present / writable-media reading.
enum class SdCardEventState { Unknown, Inserted, Removed };

// Both activity spools must have reached SPOOL_COMPLETE_NO_MORE_DATA. The
// caller verifies every page's fragment sequence and hash before setting these
// flags. A first page ending MORE_DATA_PENDING is NOT complete history.
struct SdCardActivityHistory {
    std::vector<std::vector<uint8_t>> pages;
    bool complete = false;
    bool integrity_verified = false;
};

struct SdCardEventEvidence {
    SdCardEventState state = SdCardEventState::Unknown;
    int64_t event_ms = 0;  // machine's event clock, not the host's arrival time
    std::string event;
    std::string reason;
};

// Decode SystemActivityEvents-FrequentActivityEvents and
// SystemActivityEvents-SporadicActivityEvents, and compare their SD events by
// the SAME clock. No radio, RPC, persistence, clinical metrics or notifications.
//
// The observation window is at most 14 days; its upper bound is the query's
// start time. Up to five minutes of machine/host clock skew are tolerated.
// Empty, malformed, unverified, incomplete, conflicting or error evidence stays
// Unknown. A newer power/reset/history-loss event invalidates older SD evidence.
// Callers must establish connection, Standby, freshness and transfer deadlines;
// this helper does not turn historical evidence into live physical presence.
SdCardEventEvidence inspectSdCardActivity(const SdCardActivityHistory& frequent,
                                        const SdCardActivityHistory& sporadic,
                                        int64_t from_ms, int64_t through_ms);

}  // namespace hms_cpap
