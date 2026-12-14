#pragma once

#include "clients/PrismaProtocol.h"
#include "services/PrismaLiveStats.h"
#include "services/PrismaStore.h"

#include <json/json.h>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hms_cpap {

/**
 * SDD-085: what hms-cpap makes of a prisma's messages, whoever holds the
 * link. The direct reader (PrismaBleReader, this host's Bluetooth) and a
 * Mule & Miner (MulePrisma: the miner holds the link, the frames come through
 * the mule byte for byte) hand the same messages here, so a night read either
 * way lands the same, in the same PrismaStore:
 *
 *   hear()        the machine's own messages while the link is held: the
 *                 1 Hz onlinevalues_set feeds the live figures and the
 *                 therapy run's samples, therapy_set opens and closes the run
 *                 (its close writes the summary-only night), and a
 *                 configuration_set notes the firmware;
 *   storeAnswer() one after-night answer, kept raw; the bundle's per-day
 *                 statistics become each day's night, the configuration its
 *                 firmware.
 *
 * Not thread-safe: one caller at a time (the reader's thread, or MulePrisma's
 * lock).
 */
class PrismaRecorder {
public:
    using Now = std::function<long long()>;

    /// `live` may be null: nothing is shown then.
    PrismaRecorder(PrismaStore& store, std::shared_ptr<PrismaLiveStats> live, Now now);

    struct Heard {
        bool therapy_changed = false;   // a therapy_set changed the therapy state
        prisma::Therapy therapy = prisma::Therapy::Unknown;   // the state now
        bool stopped = false;           // therapy went on -> idle: the read's moment
    };
    /// One message from the machine for `serial` (nothing is recorded for an
    /// empty serial: the machine has not said who it is yet).
    Heard hear(const prisma::Message& m, const std::string& serial);

    /// The link is up again: the therapy state is unknown until it is said.
    void linkUp();
    /// The link went: a run still open ends here ("link_lost").
    void linkLost(const std::string& serial);
    prisma::Therapy therapy() const { return therapy_; }

    /// One after-night answer, stored as it came; what it says is applied
    /// (statistics, nights, firmware). An unreadable bundle adds to `errors`.
    /// False when it could not be stored.
    bool storeAnswer(const std::string& serial, const prisma::Message& m, long long at,
                     std::vector<std::string>& errors);

    /// Called each time a night was (re)written.
    void setNightListener(std::function<void(const Json::Value&)> f);

    /// The night of `sleep_day` written again from its runs and statistics.
    void rebuildNight(const std::string& serial, const std::string& sleep_day);

private:
    void openRun(const std::string& serial, long long at);
    void closeRun(const std::string& serial, long long at, const std::string& by);

    PrismaStore& store_;
    std::shared_ptr<PrismaLiveStats> live_;
    Now now_;
    std::mutex cb_mtx_;
    std::function<void(const Json::Value&)> on_night_;

    prisma::Therapy therapy_ = prisma::Therapy::Unknown;
    long long run_start_ = 0;
    long long run_last_ = 0;
};

}  // namespace hms_cpap
