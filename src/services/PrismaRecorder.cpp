#include "services/PrismaRecorder.h"

#include "services/PrismaNight.h"
#include "services/PrismaStatistics.h"

#include <iostream>

namespace hms_cpap {

namespace {
constexpr const char* kTag = "prisma: ";
}

PrismaRecorder::PrismaRecorder(PrismaStore& store, std::shared_ptr<PrismaLiveStats> live, Now now)
    : store_(store), live_(std::move(live)), now_(std::move(now)) {}

void PrismaRecorder::setNightListener(std::function<void(const Json::Value&)> f) {
    std::lock_guard<std::mutex> lk(cb_mtx_);
    on_night_ = std::move(f);
}

PrismaRecorder::Heard PrismaRecorder::hear(const prisma::Message& m, const std::string& serial) {
    Heard h;
    h.therapy = therapy_;
    if (serial.empty()) return h;   // nothing is recorded before the machine said who it is
    const long long now = now_();

    if (m.name == "onlinevalues_set") {
        const auto v = prisma::parseOnlineValues(m.text());
        if (!v) return h;
        if (live_) live_->values(*v);
        // The line comes only while the blower runs; a link made mid-run
        // has not heard therapy start.
        if (therapy_ != prisma::Therapy::Idle) {
            if (!run_start_) openRun(serial, now);
            run_last_ = now;
            store_.runSample(serial, run_start_, PrismaStore::Sample{now, *v});
        }
        return h;
    }
    if (m.name == "therapy_set") {
        const auto t = prisma::parseTherapy(m.text());
        if (t == prisma::Therapy::Unknown || t == therapy_) return h;
        // Amendment A: the stop is the read's moment (the machine goes to
        // standby and drops Bluetooth soon after).
        h.stopped = t == prisma::Therapy::Idle && therapy_ == prisma::Therapy::On;
        therapy_ = t;
        h.therapy = t;
        h.therapy_changed = true;
        if (live_) live_->therapy(t);
        if (t == prisma::Therapy::On && !run_start_) openRun(serial, now);
        if (t == prisma::Therapy::Idle && run_start_) closeRun(serial, now, "therapy_off");
        return h;
    }
    if (m.name == "configuration_set") {
        const std::string fw = prisma::firmwareOf(prisma::trimPadding(m.payload));
        if (!fw.empty()) store_.noteFirmware(serial, fw, now);
    }
    return h;
}

void PrismaRecorder::linkUp() { therapy_ = prisma::Therapy::Unknown; }

void PrismaRecorder::linkLost(const std::string& serial) {
    if (run_start_) closeRun(serial, run_last_ ? run_last_ : now_(), "link_lost");
    therapy_ = prisma::Therapy::Unknown;
}

void PrismaRecorder::openRun(const std::string& serial, long long at) {
    run_start_ = at;
    run_last_ = at;
    store_.runStarted(serial, at);
    std::cout << kTag << "therapy run started" << std::endl;
}

void PrismaRecorder::closeRun(const std::string& serial, long long at, const std::string& by) {
    if (!run_start_) return;
    const long long start = run_start_;
    store_.runEnded(serial, start, at, by);
    run_start_ = 0;
    run_last_ = 0;
    std::cout << kTag << "therapy run ended (" << by << "), " << (at - start) << " s" << std::endl;
    rebuildNight(serial, PrismaStore::sleepDay(start));
}

void PrismaRecorder::rebuildNight(const std::string& serial, const std::string& sleep_day) {
    const auto night = prisma_night::summarize(serial, sleep_day, store_.runs(serial, sleep_day), now_(),
                                               store_.statistics(serial, sleep_day));
    if (night.isNull()) return;
    if (!store_.writeNight(serial, night)) {
        std::cerr << kTag << "could not write the night of " << sleep_day << std::endl;
        return;
    }
    std::function<void(const Json::Value&)> cb;
    {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        cb = on_night_;
    }
    if (cb) cb(night);
}

bool PrismaRecorder::storeAnswer(const std::string& serial, const prisma::Message& m, long long at,
                                 std::vector<std::string>& errors) {
    if (store_.writeRaw(serial, m.name, m.payload, at).empty()) return false;
    if (m.name == "sd2cloud_set") {
        // Amendment A: the machine's own days, provisional, beside the raw
        // bundle; each day's night is written again with them.
        if (const auto b = prisma_stats::decode(prisma::trimPadding(m.payload))) {
            for (const auto& d : b->days) {
                if (d.sleep_day.empty()) continue;
                if (!store_.writeStatistics(serial, d.sleep_day, prisma_stats::toJson(d))) continue;
                rebuildNight(serial, d.sleep_day);
            }
        } else {
            errors.push_back("the bundle's statistics could not be read");
        }
    }
    if (m.name == "configuration_set") {
        const std::string fw = prisma::firmwareOf(prisma::trimPadding(m.payload));
        if (!fw.empty()) store_.noteFirmware(serial, fw, at);
    }
    return true;
}

}  // namespace hms_cpap
