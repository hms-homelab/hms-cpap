#pragma once

// SDD-107: where this host reads the O2 ring from. The rules are values, with
// no I/O, so the unit suite drives them whole. BurstCollectorService applies
// the result; the Settings page shows it.

#include <atomic>
#include <string>
#include <vector>

namespace hms_cpap {

/// One Mule & Miner this host knows, as the ring choice reads it (SDD-107 D2).
struct MuleUnitFacts {
    std::string serial;
    std::string machine;        // the AirSense 11's serial, from its blocks; empty until one came
    std::string ip;             // the live session's peer: where the unit's control server answers
    bool        connected{false};   // a session is open now
    bool        ring_on{false};     // its state says the O2 ring is on (state.o2_enabled)
    bool        night_open{false};  // streaming, or a night still landing
};

/// The O2 ring source resolved for this host (SDD-107 D1, D2). `source` is
/// "ble" (direct Bluetooth), "url" (an address set in Settings), "mule" (the
/// connected Mule & Miner's own control server) or "none".
struct O2RingSource {
    std::string source{"none"};
    std::string url;        // the base URL for "url" and "mule"
    std::string serial;     // the Mule & Miner, for "mule"
    std::string reason;     // in words, for the Settings page and the log

    bool operator==(const O2RingSource& o) const {
        return source == o.source && url == o.url && serial == o.serial;
    }
    bool operator!=(const O2RingSource& o) const { return !(*this == o); }
};

/// What Settings asks of the O2 ring (SDD-107 D7). `policy` is "auto" (the
/// default, and what a configuration with no o2ring.source means), "off", or
/// "set". The other fields are Settings' own; `url` is the address after the
/// environment's fallback has been applied.
struct O2RingChoice {
    std::string policy{"auto"};
    bool        enabled{false};   // o2ring.enabled
    std::string mode{"http"};     // o2ring.mode: "http" or "ble"
    std::string url;              // o2ring.mule_url, or the environment's; "" for none
};

/// The choice the o2ring.* settings make, with the address already resolved.
inline O2RingChoice o2RingChoiceOf(const std::string& policy, bool enabled, const std::string& mode,
                                   const std::string& url) {
    return O2RingChoice{policy, enabled, mode, url};
}

/// Whether Settings names a ring to read, the way a configuration always has:
/// under "set" always; under "auto" when the checkbox is on or an address is
/// given (both turn a named ring on, as before); never under "off".
bool o2RingNamedInSettings(const O2RingChoice& choice);

/// The ring source for this host.
///   choice        what Settings asks (see O2RingChoice)
///   ble_compiled  this build has Bluetooth
///   mules         every Mule & Miner this host knows
/// "off" gives none, whatever else is connected. A source named in Settings
/// always wins and is never replaced by a Mule & Miner (D1). Under "auto" with
/// nothing named, the one connected Mule & Miner whose ring is on is the source,
/// read on its own address (D2). Two with the ring on: none, and the reason
/// says to pick one. Under "set" with no address, there is no default: none.
O2RingSource resolveO2RingSource(const O2RingChoice& choice, bool ble_compiled,
                                 const std::vector<MuleUnitFacts>& mules);

/// When the default (Mule & Miner) source asks for its ring files (SDD-107 D3).
/// The ring is not asked while the Mule & Miner streams a night, since that
/// would take the miner's radio from the AirSense 11. Once a night has landed
/// the ring is asked on each poll until an ask stores a file, or kTries asks
/// have been made. landed() may be called from any thread; the rest from the
/// ring's thread (O2RingWorker).
class MuleNightAsk {
public:
    static constexpr int kTries = 12;

    /// A night landed on the default source: its files are owed.
    void landed() { tries_.store(kTries); }

    /// Whether to ask now: not while the night streams, and while files are owed.
    bool due(bool streaming) const { return !streaming && tries_.load() > 0; }

    /// What the ask found: a stored file clears the debt; a miss uses one try.
    void asked(bool saved) {
        if (saved) {
            tries_.store(0);
        } else if (tries_.load() > 0) {
            tries_.fetch_sub(1);
        }
    }

    int tries() const { return tries_.load(); }

private:
    std::atomic<int> tries_{0};
};

} // namespace hms_cpap
