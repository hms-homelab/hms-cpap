#pragma once

#include <optional>
#include <string>
#include <vector>
#include <cstdint>

namespace hms_cpap {

class IO2RingClient {
public:
    virtual ~IO2RingClient() = default;

    struct LiveReading {
        int spo2 = 0;
        int hr = 0;
        int motion = 0;
        int vibration = 0;
        /// The ring's own run status byte (an O2Ring-S live reply; 3 is ended).
        /// -1 where the client does not report one.
        int run = -1;
        bool active = false;
        bool valid = false;

        /// The ring answered: a reading, or the idle 255 an O2Ring-S sends off
        /// the finger. A timeout is all zeros, which is no answer.
        bool answered() const { return spo2 != 0 || active; }
    };

    virtual bool isConnected() = 0;
    virtual std::vector<std::string> listFiles() = 0;
    virtual std::vector<uint8_t> downloadFile(const std::string& filename) = 0;
    virtual LiveReading getLive() = 0;
    virtual int getBattery() const = 0;
    /// Seconds the ring's clock was last found behind (negative: ahead) and
    /// left so for want of a Ring clock setting. 0: nothing to say.
    virtual long long clockOffUncorrected() const { return 0; }
    /// Checks the ring's clock again on the connection it has, and corrects it
    /// if needed. Asked once a recording has been stored. Nothing for a client
    /// that does not set the clock.
    virtual void checkClock() {}
    /// True when the last file list said the ring's clock needs correcting, so
    /// it is corrected even though that list brought no new recording.
    virtual bool clockCorrectionOwed() const { return false; }

    /// More than this off, a ring's clock is corrected.
    static constexpr int kClockToleranceS = 60;
    /// The ring reports no zone. Unless the Ring clock setting names a time
    /// zone, only a difference up to this is corrected: zones differ by 15
    /// minutes or more (nearly always 30 or more).
    static constexpr int kDefaultZoneLimitS = 14 * 60;

    /// The ring's clock as last read, and what became of the last correction,
    /// for the Devices page. read_at 0: not read since this start.
    struct ClockFacts {
        std::string model, firmware;
        long long   read_at = 0;
        bool        set = false;            // the ring has a date at all
        std::string time;                   // "2026-12-28T07:15:02", "" when not set
        std::optional<long long> ahead_s;   // of the Ring clock's time; negative: behind
        long long   last_set_at = 0;
        std::string last_set_before, last_set_after;
        long long   last_refused_at = 0;
        std::string last_refused;           // "recording", "no_time", "no reply", ...
    };
    virtual ClockFacts clockFacts() const { return {}; }
};

} // namespace hms_cpap
