// SDD-098 5.2: see WatchNight.h.
#include "services/WatchNight.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <map>

#include <openssl/evp.h>

#include "utils/TimeCompat.h"

namespace hms_cpap::watch_night {

using apple_health::Reading;
using apple_health::StageSegment;

namespace {

/// The first eight hex characters of the SHA-256 of [text].
std::string hash8(const std::string& text) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int  n = 0;
    EVP_MD_CTX*   ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(ctx, text.data(), text.size());
    EVP_DigestFinal_ex(ctx, md, &n);
    EVP_MD_CTX_free(ctx);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < 4 && i < n; ++i) {
        out.push_back(hex[md[i] >> 4]);
        out.push_back(hex[md[i] & 0xF]);
    }
    return out;
}

}  // namespace

std::string sleepDayOf(long long utc_s, const WallOffset& wall_offset) {
    const long long wall = utc_s + (wall_offset ? wall_offset(utc_s) : 0);
    const std::time_t t = static_cast<std::time_t>(wall - 12 * 3600);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[11];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    return buf;
}

bool isWatchSource(const std::string& source) {
    return source.find("Watch") != std::string::npos;
}

std::string watchNightFilename(const std::string& sleep_day, const std::string& source) {
    return "apple_watch_" + sleep_day + "_" + hash8(source);
}

std::optional<std::pair<long long, long long>> nightWindow(const std::vector<StageSegment>& stages) {
    if (stages.empty()) return std::nullopt;
    long long lo = stages.front().start_utc, hi = stages.front().end_utc;
    for (const auto& s : stages) {
        lo = std::min(lo, s.start_utc);
        hi = std::max(hi, s.end_utc);
    }
    return std::make_pair(lo, hi);
}

namespace {

struct Point {
    long long at = 0;
    int       value = 0;
};

Night buildOne(const std::string& sleep_day, const std::string& source,
               std::pair<long long, long long> window,
               std::vector<Point> spo2, std::vector<Point> hr) {
    const auto by_time = [](const Point& a, const Point& b) { return a.at < b.at; };
    std::sort(spo2.begin(), spo2.end(), by_time);
    std::sort(hr.begin(), hr.end(), by_time);
    // One reading per instant: the later one in the batch order was sorted
    // after the earlier, and the first is kept.
    const auto same_instant = [](const Point& a, const Point& b) { return a.at == b.at; };
    spo2.erase(std::unique(spo2.begin(), spo2.end(), same_instant), spo2.end());
    hr.erase(std::unique(hr.begin(), hr.end(), same_instant), hr.end());

    Night n;
    n.sleep_day    = sleep_day;
    n.source       = source;
    n.filename     = watchNightFilename(sleep_day, source);
    n.window_start = window.first;
    n.window_end   = window.second;

    std::vector<bool> taken(hr.size(), false);
    for (const auto& s : spo2) {
        Sample out;
        out.utc_s = s.at;
        out.spo2  = s.value;
        // The heart rate nearest to this instant, within two minutes.
        const auto after = std::lower_bound(hr.begin(), hr.end(), Point{s.at, 0}, by_time);
        long long best = -1;
        long long best_gap = kPulsePairSeconds + 1;
        for (auto it : {after, after == hr.begin() ? hr.end() : after - 1}) {
            if (it == hr.end()) continue;
            const long long gap = std::llabs(it->at - s.at);
            if (gap < best_gap) {
                best_gap = gap;
                best = it - hr.begin();
            }
        }
        if (best >= 0 && best_gap <= kPulsePairSeconds) {
            out.pulse = hr[static_cast<std::size_t>(best)].value;
            taken[static_cast<std::size_t>(best)] = true;
        }
        n.samples.push_back(out);
    }
    for (std::size_t i = 0; i < hr.size(); ++i) {
        if (taken[i]) continue;
        Sample out;
        out.utc_s = hr[i].at;
        out.pulse = hr[i].value;
        n.samples.push_back(out);
    }
    std::sort(n.samples.begin(), n.samples.end(),
              [](const Sample& a, const Sample& b) { return a.utc_s < b.utc_s; });

    long long spo2_sum = 0, pulse_sum = 0;
    for (const auto& s : n.samples) {
        if (s.spo2 >= 0) {
            spo2_sum += s.spo2;
            n.min_spo2 = n.spo2_count ? std::min(n.min_spo2, s.spo2) : s.spo2;
            ++n.spo2_count;
        }
    }
    // The pulse figures are of every heart-rate reading in the window, each
    // once, whether an SpO2 reading took it or not.
    for (const auto& p : hr) {
        pulse_sum += p.value;
        n.min_pulse = n.pulse_count ? std::min(n.min_pulse, p.value) : p.value;
        n.max_pulse = n.pulse_count ? std::max(n.max_pulse, p.value) : p.value;
        ++n.pulse_count;
    }
    if (n.spo2_count) n.avg_spo2 = static_cast<double>(spo2_sum) / n.spo2_count;
    if (n.pulse_count) n.avg_pulse = static_cast<double>(pulse_sum) / n.pulse_count;
    return n;
}

}  // namespace

std::optional<DrawnNight> drawNight(const std::vector<StageSegment>& stages) {
    if (stages.empty()) return std::nullopt;
    std::vector<StageSegment> by_start = stages;
    std::stable_sort(by_start.begin(), by_start.end(),
                     [](const StageSegment& a, const StageSegment& b) { return a.start_utc < b.start_utc; });
    const auto is_stage = [](const StageSegment& s) { return s.stage != apple_health::kStageInBed; };
    // Asleep: a stage, or asleep with the stage not said. A source that says
    // only when the person was awake has no asleep time to work figures out
    // of: it is drawn, and gets no percent, efficiency or share, which would
    // all read as zero.
    const auto is_sleep = [](const StageSegment& s) {
        return s.stage == apple_health::kStageCore || s.stage == apple_health::kStageDeep ||
               s.stage == apple_health::kStageRem || s.stage == apple_health::kStageAsleep;
    };

    DrawnNight d;
    auto pick = std::find_if(by_start.begin(), by_start.end(), is_sleep);
    if (pick == by_start.end()) pick = std::find_if(by_start.begin(), by_start.end(), is_stage);
    d.source = (pick != by_start.end() ? *pick : by_start.front()).source;
    bool drawn_by_stages = false;
    for (const auto& s : by_start) {
        if (s.source == d.source) {
            if (is_sleep(s)) d.staged = true;
            if (is_stage(s)) drawn_by_stages = true;
        } else if (std::find(d.other_sources.begin(), d.other_sources.end(), s.source) ==
                   d.other_sources.end()) {
            d.other_sources.push_back(s.source);
        }
    }
    double in_bed = 0, awake = 0, core = 0, deep = 0, rem = 0, unstaged = 0;   // seconds
    for (const auto& s : by_start) {
        if (s.source != d.source) continue;
        const double len = static_cast<double>(s.end_utc - s.start_utc);
        if (s.stage == apple_health::kStageInBed) {
            in_bed += len;
            if (drawn_by_stages) continue;   // drawn by its stages
        } else if (s.stage == apple_health::kStageAwake) awake += len;
        else if (s.stage == apple_health::kStageCore) core += len;
        else if (s.stage == apple_health::kStageDeep) deep += len;
        else if (s.stage == apple_health::kStageRem) rem += len;
        else if (s.stage == apple_health::kStageAsleep) unstaged += len;
        if (d.segments.empty()) {
            d.start_utc = s.start_utc;
            d.end_utc   = s.end_utc;
        } else {
            d.end_utc = std::max(d.end_utc, s.end_utc);
        }
        d.segments.push_back(s);
    }
    const auto minutes = [](double seconds) { return static_cast<int>(std::lround(seconds / 60.0)); };
    const auto pct = [](double part, double whole) {
        return whole > 0 ? std::round(part * 1000.0 / whole) / 10.0 : 0.0;
    };
    d.in_bed_min = minutes(in_bed);
    d.awake_min  = minutes(awake);
    d.core_min   = minutes(core);
    d.deep_min   = minutes(deep);
    d.rem_min    = minutes(rem);
    d.unstaged_min = minutes(unstaged);
    d.span_min   = minutes(static_cast<double>(d.end_utc - d.start_utc));
    if (d.staged) {
        const double asleep = core + deep + rem + unstaged;
        const double recorded = asleep + awake;
        d.asleep_min = minutes(asleep);
        d.awake_pct  = pct(awake, recorded);
        d.core_pct   = pct(core, recorded);
        d.deep_pct   = pct(deep, recorded);
        d.rem_pct    = pct(rem, recorded);
        d.unstaged_pct = pct(unstaged, recorded);
        d.efficiency_pct = pct(asleep, static_cast<double>(d.end_utc - d.start_utc));
        // Of the sleep whose stage is known: asleep with no stage says nothing
        // about deep or REM, so it is not counted against them. A night with
        // no staged sleep has no share.
        const double staged_sleep = core + deep + rem;
        d.has_share = staged_sleep > 0;
        d.deep_rem_share_pct = pct(deep + rem, staged_sleep);
    }
    return d;
}

std::vector<Night> buildNights(const std::string& sleep_day,
                               const std::vector<StageSegment>& stages,
                               const std::vector<Reading>& readings) {
    std::vector<Night> out;
    const auto window = nightWindow(stages);
    if (!window) return out;

    struct Of {
        std::vector<Point> spo2, hr;
    };
    std::map<std::string, Of> by_source;
    for (const auto& r : readings) {
        if (r.at_utc < window->first || r.at_utc > window->second) continue;
        if (!isWatchSource(r.source)) continue;
        const int v = static_cast<int>(std::lround(r.value));
        if (r.kind == apple_health::kKindSpo2) by_source[r.source].spo2.push_back({r.at_utc, v});
        else if (r.kind == apple_health::kKindHeartRate) by_source[r.source].hr.push_back({r.at_utc, v});
    }
    for (auto& [source, of] : by_source) {
        if (of.spo2.empty() && of.hr.empty()) continue;
        out.push_back(buildOne(sleep_day, source, *window, std::move(of.spo2), std::move(of.hr)));
    }
    return out;
}

}  // namespace hms_cpap::watch_night
