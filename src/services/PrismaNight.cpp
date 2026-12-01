#include "services/PrismaNight.h"

#include <algorithm>
#include <cmath>

namespace hms_cpap::prisma_night {

namespace {

double round2(double v) { return std::round(v * 100.0) / 100.0; }

Json::Value figure(const std::vector<double>& v) {
    Json::Value o(Json::objectValue);
    if (v.empty()) return Json::Value(Json::nullValue);
    o["median"] = round2(*percentile(v, 50));
    o["p95"] = round2(*percentile(v, 95));
    o["max"] = round2(*std::max_element(v.begin(), v.end()));
    return o;
}

}  // namespace

std::optional<double> percentile(std::vector<double> v, double p) {
    if (v.empty()) return std::nullopt;
    std::sort(v.begin(), v.end());
    const double rank = std::ceil(p / 100.0 * static_cast<double>(v.size()));
    const size_t i = rank < 1 ? 0 : std::min(v.size() - 1, static_cast<size_t>(rank) - 1);
    return v[i];
}

Json::Value summarize(const std::string& serial, const std::string& sleep_day,
                      const std::vector<PrismaStore::Run>& runs, long long now, const Json::Value& machine_stats) {
    Json::Value night(Json::objectValue);
    night["sleep_day"] = sleep_day;
    night["serial"] = serial;
    night["source"] = kSource;
    night["summary_only"] = true;
    night["oscar_export"] = false;

    long long usage = 0;
    std::vector<double> pressure, leak, rate;
    Json::Value list(Json::arrayValue);
    for (const auto& r : runs) {
        long long end = r.end;
        std::string by = r.ended_by;
        if (end <= 0) {
            // Still running, or the link went before the run's end was heard.
            end = r.samples.empty() ? r.start : std::max(r.start, r.samples.back().t);
            if (by.empty()) by = now > 0 && end + 120 >= now ? "running" : "link_lost";
        }
        const long long secs = std::max(0LL, end - r.start);
        if (secs <= 0 && r.samples.empty()) continue;
        usage += secs;
        Json::Value o(Json::objectValue);
        o["start"] = static_cast<Json::Int64>(r.start);
        o["end"] = static_cast<Json::Int64>(end);
        o["seconds"] = static_cast<Json::Int64>(secs);
        o["ended_by"] = by;
        o["samples"] = static_cast<Json::UInt64>(r.samples.size());
        list.append(o);
        for (const auto& s : r.samples) {
            if (s.v.pressure_hpa) pressure.push_back(*s.v.pressure_hpa);
            if (s.v.leak) leak.push_back(*s.v.leak);
            if (s.v.breath_rate) rate.push_back(*s.v.breath_rate);
        }
    }
    const bool have_stats = machine_stats.isObject();
    std::string usage_from = "live_runs";
    if (usage <= 0 && have_stats && machine_stats["therapy_minutes"].isInt() &&
        machine_stats["therapy_minutes"].asInt() > 0) {
        usage = static_cast<long long>(machine_stats["therapy_minutes"].asInt()) * 60;
        usage_from = "machine_statistics";
    }
    if (usage <= 0) return Json::Value(Json::nullValue);
    night["runs"] = list;
    night["usage_from"] = usage_from;
    if (have_stats) night["machine_statistics"] = machine_stats;
    night["usage_seconds"] = static_cast<Json::Int64>(usage);
    night["usage_hours"] = round2(static_cast<double>(usage) / 3600.0);
    night["pressure_hpa"] = figure(pressure);
    Json::Value lk = figure(leak);
    if (lk.isObject()) lk["unit"] = "unconfirmed";
    night["leak"] = lk;
    night["breath_rate"] = figure(rate);
    Json::UInt64 samples = 0;
    for (const auto& r : runs) samples += r.samples.size();
    night["samples"] = samples;
    night["built_at"] = static_cast<Json::Int64>(now);
    return night;
}

}  // namespace hms_cpap::prisma_night
