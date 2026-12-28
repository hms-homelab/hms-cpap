#pragma once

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
};

} // namespace hms_cpap
