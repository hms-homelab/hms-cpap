#pragma once

#include "clients/IO2RingClient.h"
#include "database/IDatabase.h"
#include "services/O2RingFileWatch.h"
#include "services/O2RingSource.h"
#include "services/OximetryService.h"
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hms_cpap {

/**
 * The O2 ring, on a thread of its own.
 *
 * A ring says nothing when it comes off the finger: it has to be asked. It
 * then sleeps, and an O2Ring-S that is asked only for live readings has been
 * seen to go about a minute after its recording ended. Polled from the burst
 * cycle, it was missed whenever something else in the cycle ran long (an
 * AirSense 11's stored pages, a card). So nothing else runs on this thread.
 *
 * It does not coordinate with the AirSense 11: each has its own connection,
 * and the Bluetooth stack shares the adapter between them.
 *
 * Each poll reads the ring's state: on the finger, a live reading is saved;
 * once a session ends its file is owed (O2RingFileWatch) and is downloaded.
 */
class O2RingWorker {
public:
    using Clock = std::chrono::steady_clock;

    /// How often a ring that answers over this host's Bluetooth is asked: two
    /// asks inside the minute it stays awake.
    static constexpr std::chrono::seconds kConnectedInterval{30};

    /// The ring's source as it is at one poll.
    struct Source {
        std::shared_ptr<OximetryService> service;   // null: no ring
        bool direct = false;          // this host's Bluetooth, not a mule's HTTP
        bool mule = false;            // read by the default Mule & Miner (SDD-107)
        bool mule_streaming = false;  // its night is open: files are not asked for (D3)
        bool night_landed = false;    // a night landed on it since the last poll
    };

    /// Called on this worker's thread. Any may be empty but `source`.
    struct Hooks {
        std::function<Source()> source;
        std::function<void(const IO2RingClient::LiveReading&)> live;   // every poll
        std::function<void(const std::string& night)> night_stored;    // each night saved
        std::function<void()> saved;         // a recording was stored
        std::function<void()> night_ended;   // SDD-064 D5
        std::function<std::chrono::seconds()> cycle;   // the burst interval
    };

    O2RingWorker(Hooks hooks, std::shared_ptr<IDatabase> db, std::string cpap_device_id);
    ~O2RingWorker();
    O2RingWorker(const O2RingWorker&) = delete;
    O2RingWorker& operator=(const O2RingWorker&) = delete;

    void start();
    /// Tells the loop to end, without waiting for it.
    void requestStop();
    /// Returns once a poll under way has finished.
    void stop();
    /// Poll now rather than at the next turn ("Sync now"). Any thread.
    void wake();

    /// One poll, on the caller's thread; what the loop runs. Returns how long
    /// after its start the next one is due. Never throws.
    std::chrono::seconds poll(Clock::time_point now = Clock::now());

    /// A ring answering over direct Bluetooth is asked every kConnectedInterval,
    /// or every cycle when that is shorter. Any other is asked once a cycle: a
    /// ring not found costs a scan, and a mule's radio is shared with its card or
    /// its AirSense 11.
    static std::chrono::seconds interval(bool direct, bool answered, std::chrono::seconds cycle);

private:
    void loop();
    bool pollRing(const Source& src, Clock::time_point now);   // true: it answered

    Hooks hooks_;
    std::shared_ptr<IDatabase> db_;
    std::string device_id_;
    O2RingFileWatch watch_;
    MuleNightAsk mule_ask_;
    int run_ = -2;               // the ring's run status as last logged

    std::thread thread_;
    std::mutex mtx_;
    std::condition_variable cv_;
    bool stopping_ = false;      // mtx_
    bool wake_ = false;          // mtx_
};

} // namespace hms_cpap
