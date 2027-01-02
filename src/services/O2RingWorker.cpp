#include "services/O2RingWorker.h"

#include "services/OximetryOutbox.h"
#include "utils/MachineClocks.h"
#include "utils/OximetryDevice.h"
#include <algorithm>
#include <cpapdash/parser/WallClock.h>
#include <iostream>

namespace hms_cpap {

O2RingWorker::O2RingWorker(Hooks hooks, std::shared_ptr<IDatabase> db, std::string cpap_device_id)
    : hooks_(std::move(hooks)), db_(std::move(db)), device_id_(std::move(cpap_device_id)) {}

O2RingWorker::~O2RingWorker() { stop(); }

void O2RingWorker::start() {
    if (thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stopping_ = false;
        wake_ = false;
    }
    thread_ = std::thread([this] { loop(); });
}

void O2RingWorker::requestStop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stopping_ = true;
    }
    cv_.notify_all();
}

void O2RingWorker::stop() {
    requestStop();
    if (thread_.joinable()) thread_.join();
}

void O2RingWorker::wake() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        wake_ = true;
    }
    cv_.notify_all();
}

std::chrono::seconds O2RingWorker::interval(bool direct, bool answered, std::chrono::seconds cycle) {
    cycle = std::max(cycle, std::chrono::seconds(1));
    return direct && answered ? std::min(kConnectedInterval, cycle) : cycle;
}

void O2RingWorker::loop() {
    for (;;) {
        const auto started = Clock::now();
        const auto wait = poll(started);
        // From the poll's start, so the time it took does not add to the
        // interval; a poll that overran it (a scan, a download) still leaves
        // the ring a second.
        const auto due = std::max(started + wait, Clock::now() + std::chrono::seconds(1));
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait_until(lk, due, [this] { return stopping_ || wake_; });
        if (stopping_) return;
        wake_ = false;
    }
}

std::chrono::seconds O2RingWorker::poll(Clock::time_point now) {
    // SDD-074 D4: this thread's minutes are labels, as the burst's are.
    cpapdash::parser::WallClockLabels labels;
    bool direct = false, answered = false;
    // Nothing may escape: this is a std::thread body.
    try {
        const Source src = hooks_.source();
        direct = src.direct;
        if (src.night_landed) mule_ask_.landed();
        if (src.service) answered = pollRing(src, now);
    } catch (const std::exception& e) {
        std::cerr << "O2Ring: Failed (non-fatal): " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "O2Ring: Failed (non-fatal)" << std::endl;
    }
    return interval(direct, answered, hooks_.cycle ? hooks_.cycle() : kConnectedInterval);
}

// Three outcomes from pollLive():
//   1. active             -> on the finger: a live reading, no file yet
//   2. answered, inactive -> off the finger (SpO2 255): files may be there
//   3. no answer          -> out of reach or asleep, all zeros
// O2RingFileWatch keeps its state through 3, so the end of a session is not
// lost: the file is asked for once the ring answers again.
bool O2RingWorker::pollRing(const Source& src, Clock::time_point now) {
    const auto live = src.service->pollLive();
    if (hooks_.live) hooks_.live(live);
    const bool answered = live.answered();

    if (live.active && live.valid) {
        // SDD-074: stamped on the CPAP machine's clock, which the night's
        // oximetry is lined up on (the host's when it has no setting), in the
        // ring-file shape, so the sample sits where the ring's own file for
        // the night will put it, whatever zone the database is in.
        const auto read_at = std::chrono::system_clock::now();
        const auto wall = machine_clocks::nowWall(device_id_, read_at);
        if (db_ && db_->saveLiveOximetrySample(kOximetryDeviceId, wall, live.spo2, live.hr, live.motion)) {
            // SDD-079 D4: one line on the live spool, stamped with the
            // instant it was read, never the wall-clock shape.
            oximetry_outbox::liveSample(read_at, wall, live.spo2, live.hr, live.motion);
        }
    }
    // The ring's own run status, logged whenever it changes, so the seconds
    // around a session's end say when its file becomes ready.
    if (answered && live.run != run_) {
        std::cout << "O2Ring: run status " << live.run << " (was " << run_
                  << "), active=" << live.active << std::endl;
        run_ = live.run;
    }

    // The end of a session owes its file. The ring may not list it for a few
    // seconds, so each poll where it answers off the finger asks again, until
    // a new file is saved or the tries are spent. A ring back after a long
    // time out of reach is asked as well (O2RingFileWatch::kLongAbsence).
    // SDD-107 D3: while the default Mule & Miner streams its night, the ring
    // is not asked for files. The watch still keeps its state; a landed night
    // asks on its own.
    const bool streaming = src.mule && src.mule_streaming;
    const bool watch_due = watch_.shouldCollect(live.active, answered, now) && !streaming;
    const bool landed_due = src.mule && mule_ask_.due(streaming);
    if (!watch_due && !landed_due) return answered;

    if (watch_due)
        std::cout << "O2Ring: checking for new files (try " << watch_.tries()
                  << " of " << O2RingFileWatch::kMaxTries
                  << (watch_.afterAbsence() ? ", back after a long time out of reach" : "")
                  << ", run status " << live.run << ")" << std::endl;
    else
        std::cout << "O2Ring: checking for the files of a night its Mule & Miner just landed"
                  << std::endl;
    const bool saved = src.service->collectAndPublish();
    if (watch_due) watch_.collected(saved);
    if (landed_due) mule_ask_.asked(saved);
    // The ring's night is published when its file lands: the average SpO2 and
    // heart rate, ODI and desaturation count.
    for (const auto& night : src.service->takeSavedNights())
        if (hooks_.night_stored) hooks_.night_stored(night);
    if (saved && hooks_.saved) hooks_.saved();
    // SDD-064 D5: the ring's night ended too. Back from a long absence, only a
    // night actually found says so.
    if (watch_due && (watch_.afterAbsence() ? saved : watch_.firstTry()) && hooks_.night_ended)
        hooks_.night_ended();
    return answered;
}

} // namespace hms_cpap
