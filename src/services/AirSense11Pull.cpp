#include "services/AirSense11Pull.h"

#include "services/As11NightWriter.h"   // machineOffsetFromDayStart
#include "services/NightLanded.h"
#include "services/RemovedNights.h"
#include "utils/MachineClocks.h"
#include "utils/ActiveTherapy.h"

#include <cpapdash/parser/AirSense11Summary.h>
#include <cpapdash/parser/WallClock.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <map>

namespace hms_cpap {

AirSense11Pull::AirSense11Pull(std::shared_ptr<IAirSense11Client> client,
                               std::shared_ptr<IDatabase> db,
                               std::string device_id,
                               std::chrono::seconds interval)
    : client_(std::move(client)),
      db_(std::move(db)),
      device_id_(std::move(device_id)),
      interval_(interval) {}

std::string AirSense11Pull::fromAfter(const std::vector<STRDailyRecord>& records) {
    if (records.empty()) return "";
    auto newest = records.front().record_date;
    for (const auto& r : records)
        if (r.record_date > newest) newest = r.record_date;
    // record_date is a label (SDD-074 D4).
    const std::tm tm = wall::fieldsOf(wall::seconds(newest - std::chrono::hours(48)));
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return buf;
}

namespace {

// The calendar date a record is filed under, as the database keys it.
std::string dateOf(const std::chrono::system_clock::time_point& tp) {
    const std::tm tm = wall::fieldsOf(wall::seconds(tp));
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return buf;
}

} // namespace

void AirSense11Pull::onMachineClock(std::vector<STRDailyRecord>& days, const std::string& device_id) {
    const MachineZone setting = machine_clocks::zoneFor(device_id);
    for (auto& r : days) {
        MachineZone zone = setting;
        if (zone.isHost()) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                r.record_date.time_since_epoch()).count();
            if (const auto off = machineOffsetFromDayStart(ms)) zone = MachineZone::fixed(*off * 60);
        }
        auto label = [&](std::chrono::system_clock::time_point tp) {
            return wall::point(zone.toWall(wall::seconds(tp)));
        };
        r.record_date = label(r.record_date);
        for (auto& p : r.mask_pairs) p = {label(p.first), label(p.second)};
    }
}

int AirSense11Pull::withStrSettings(std::vector<STRDailyRecord>& days, const std::vector<STRDailyRecord>& str) {
    std::map<std::string, const STRDailyRecord*> by_date;
    for (const auto& s : str) by_date[dateOf(s.record_date)] = &s;
    int given = 0;
    for (auto& d : days) {
        auto it = by_date.find(dateOf(d.record_date));
        if (it == by_date.end() || it->second->mode < 0) continue;   // no settings on that day
        const STRDailyRecord& s = *it->second;
        d.mode = s.mode;
        d.epr_level = s.epr_level;
        d.pressure_setting = s.pressure_setting;
        d.max_pressure = s.max_pressure;
        d.min_pressure = s.min_pressure;
        d.family = s.family;
        d.bl_max_ipap = s.bl_max_ipap;
        d.bl_min_epap = s.bl_min_epap;
        d.bl_ps = s.bl_ps;
        d.bl_ipap = s.bl_ipap;
        d.bl_epap = s.bl_epap;
        d.asv_start_press = s.asv_start_press;
        d.asv_epap = s.asv_epap;
        d.asv_max_ps = s.asv_max_ps;
        d.asv_min_ps = s.asv_min_ps;
        d.asvauto_min_epap = s.asvauto_min_epap;
        d.asvauto_max_epap = s.asvauto_max_epap;
        given++;
    }
    return given;
}

AirSense11Pull::Result AirSense11Pull::run(Clock::time_point now) {
    if (pulled_once_ && now - last_pull_ < interval_) return {};
    last_pull_   = now;
    pulled_once_ = true;
    return pullNow();
}

AirSense11Pull::Result AirSense11Pull::pullNow() {
    using cpapdash::parser::AirSense11SummaryParser;
    Result r;
    r.asked = true;
    if (!client_ || !db_) { r.error = "no client or database"; return r; }

    const auto bytes = client_->fetchSummary(from_);
    if (bytes.empty()) { r.error = "no summary from the bridge"; return r; }
    r.in_therapy = client_->inTherapyAtLastSummary();
    r.not_recovered = client_->nightsNotRecovered();
    if (!AirSense11SummaryParser::looksLike(bytes.data(), bytes.size())) {
        r.error = "the bridge answered something that is not a summary";
        return r;
    }
    const auto days = AirSense11SummaryParser::parse(bytes.data(), bytes.size());
    r.days = static_cast<int>(days.size());
    // All the days, so a window that ends on days off still moves forward.
    std::vector<STRDailyRecord> all;
    for (const auto& d : days) all.push_back(AirSense11SummaryParser::toStrRecord(d, device_id_));
    onMachineClock(all, device_id_);
    if (!all.empty()) {
        auto newest = all.front().record_date;
        for (const auto& rec : all) newest = std::max(newest, rec.record_date);
        r.newest_day = dateOf(newest);
    }
    auto used = AirSense11SummaryParser::toStrRecords(days, device_id_);
    onMachineClock(used, device_id_);
    used = withoutRemovedNights(std::move(used), removedNightSet(*db_, device_id_));
    for (const auto& u : used) {
        std::string d = dateOf(u.record_date);
        d.erase(std::remove(d.begin(), d.end(), '-'), d.end());
        r.used_days.push_back(d);
    }
    // The Summary carries no settings; the machine's STR.edf does from the day
    // they were read (written just now, from this Summary and those settings).
    if (str_path_ && !used.empty()) {
        const std::string path = str_path_();
        if (!path.empty()) {
            cpapdash::parser::WallClockLabels labels;   // SDD-074 D4
            auto str = EDFParser::parseSTRFile(path, device_id_);
            // SDD-086 P3, P4: each day's active therapy's pressures only.
            const std::string root = std::filesystem::path(path).parent_path().string();
            keepActiveTherapyAt(str, root, readIdentification(root));
            if (const int n = withStrSettings(used, str); n > 0)
                std::cout << "AirSense11: settings on " << n << " day(s), from the machine's STR" << std::endl;
        }
    }
    if (!used.empty()) {
        // Issue #74: a night read only as its daily summary is announced.
        if (!night_landed::saveStrDaysAndAnnounce(*db_, used)) {
            r.error = "saveSTRDailyRecords failed";
            return r;
        }
        r.written = static_cast<int>(used.size());
    }
    const auto next = fromAfter(all);
    if (!next.empty()) from_ = next;
    std::cout << "AirSense11: summary from " << from_ << ": " << r.days << " day(s), "
              << r.written << " with usage written" << std::endl;
    return r;
}

} // namespace hms_cpap
