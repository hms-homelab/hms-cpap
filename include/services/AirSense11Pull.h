#pragma once

#include "clients/IAirSense11Client.h"
#include "database/IDatabase.h"
#include "parsers/CpapdashBridge.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hms_cpap {

/**
 * AirSense11Pull - the machine's own daily summary, through the bridge, into
 * cpap_daily_summary.
 *
 * For an AirSense 11 whose SD slot cannot power a WiFi card there are no
 * session files to collect; what there is, over the machine's Bluetooth, is
 * its Summary: one record per therapy day with the figures STR.edf carries.
 * Every pull asks from two days before the newest day the last pull brought
 * (the machine revises the current day until it is over), the first one from
 * 2000-01-01, which the machine answers with everything it keeps. The days
 * with usage are written exactly as STR days are (saveSTRDailyRecords, a
 * full-row upsert), minus the nights an operator removed.
 *
 * Pulls are paced: one per `interval`, and a pull that brought nothing does
 * not move the window. The bridge does the Bluetooth; this only asks.
 */
class AirSense11Pull {
public:
    using Clock = std::chrono::steady_clock;

    AirSense11Pull(std::shared_ptr<IAirSense11Client> client,
                   std::shared_ptr<IDatabase> db,
                   std::string device_id,
                   std::chrono::seconds interval = std::chrono::hours(6));

    struct Result {
        bool asked = false;     ///< a pull went out this call (it was due)
        int  days = 0;          ///< day records the spool carried
        int  written = 0;       ///< days with usage written (0 on a day off, or nothing)
        std::string error;      ///< why nothing was written, when asked
        std::string newest_day; ///< the newest day the spool carried, "YYYY-MM-DD"
        /// Issue #214: each day with usage the spool carried, "YYYYMMDD".
        std::vector<std::string> used_days;
        /// Issue #214: the machine was in therapy when the summary was read.
        bool in_therapy = false;
        /// Issue #212: nights ("YYYYMMDD") whose stored pages were not read
        /// to the end; none of them is over.
        std::vector<std::string> not_recovered;
    };

    /**
     * Issue #212: the next pull reaches back at least to `day` ("YYYY-MM-DD"),
     * so a night a person asked to recover is in the Summary it brings. Only
     * ever moves the window back; a failed pull keeps it.
     */
    void reachBackTo(const std::string& day) {
        if (!day.empty() && day < from_) from_ = day;
    }

    /** One pull if it is due at `now`; the next is due `interval` later. */
    Result run(Clock::time_point now);

    /** Pull now regardless of the pace (a config change, an operator). */
    Result pullNow();

    /** What the next pull asks from. */
    std::string nextFrom() const { return from_; }

    /** Two days before the newest day in `records`, "YYYY-MM-DD"; "" when none. */
    static std::string fromAfter(const std::vector<STRDailyRecord>& records);

    /** The first pull's `from`: everything the machine keeps. */
    static constexpr const char* kFromTheBeginning = "2000-01-01";

    /**
     * Where the machine's STR.edf is ("" when there is none): the one written
     * from the Summary days and the machine's settings, read over Bluetooth.
     * With it, a day is stored with the settings its STR record carries.
     */
    void setStrPathProvider(std::function<std::string()> provider) { str_path_ = std::move(provider); }

    /**
     * The settings fields (mode, EPR, pressures, family, the bi-level and ASV
     * settings) of each day's STR record, parsed by the card's own STR parser,
     * onto the Summary's day of the same calendar date. So a Bluetooth day and
     * a card day of the same night read the same. A day whose STR record has
     * no Mode (-1: before the settings were read) keeps what it had. Returns
     * the days given settings.
     */
    static int withStrSettings(std::vector<STRDailyRecord>& days, const std::vector<STRDailyRecord>& str);

    /**
     * SDD-074 D4/D6: a Summary carries real instants; hms-cpap holds a day as
     * labels on the machine's clock. The owner's clock setting for
     * [device_id] when there is one; else the machine's own offset, read from
     * the day's start (its noon), the clock its STR and night files are named
     * on; else this computer's zone.
     */
    static void onMachineClock(std::vector<STRDailyRecord>& days, const std::string& device_id);

private:
    std::shared_ptr<IAirSense11Client> client_;
    std::shared_ptr<IDatabase>         db_;
    std::string                        device_id_;
    std::chrono::seconds               interval_;
    std::string                        from_ = kFromTheBeginning;
    bool                               pulled_once_ = false;
    Clock::time_point                  last_pull_{};
    std::function<std::string()>       str_path_;
};

} // namespace hms_cpap
