#include "services/PrismaLiveStats.h"

#include <cmath>

namespace hms_cpap {

PrismaLiveStats::PrismaLiveStats(Now now) : now_(std::move(now)) {}

void PrismaLiveStats::connected(bool up) {
    std::lock_guard<std::mutex> lk(mu_);
    s_.connected = up;
    if (!up) {
        // Nothing is live without the link.
        s_.streaming = false;
        s_.therapy = "unknown";
        s_.mask_level.reset();
        s_.leak.reset();
        s_.pressure_hpa.reset();
        s_.breath_rate.reset();
        s_.soft_start_running.reset();
        s_.updated_at = 0;
    }
}

void PrismaLiveStats::therapy(prisma::Therapy t) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string name = prisma::therapyName(t);
    if (name == s_.therapy) return;
    s_.therapy = name;
    s_.streaming = false;
    s_.mask_level.reset();
    s_.leak.reset();
    s_.pressure_hpa.reset();
    s_.breath_rate.reset();
    s_.soft_start_running.reset();
    s_.updated_at = 0;
}

void PrismaLiveStats::values(const prisma::OnlineValues& v) {
    std::lock_guard<std::mutex> lk(mu_);
    if (v.mask_level) s_.mask_level = v.mask_level;
    if (v.leak) s_.leak = v.leak;
    if (v.pressure_hpa) s_.pressure_hpa = v.pressure_hpa;
    if (v.breath_rate) s_.breath_rate = v.breath_rate;
    if (v.soft_start_running) s_.soft_start_running = v.soft_start_running;
    s_.updated_at = now_();
    // The line comes only while the blower runs.
    s_.streaming = s_.therapy != "idle";
}

PrismaLiveStats::Snapshot PrismaLiveStats::snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return s_;
}

Json::Value PrismaLiveStats::toJson(bool enabled) const { return toJson(snapshot(), enabled, now_()); }

Json::Value PrismaLiveStats::toJson(const Snapshot& s, bool enabled, long long now_s) {
    Json::Value v(Json::objectValue);
    v["enabled"] = enabled;
    v["connected"] = enabled && s.connected;
    v["therapy"] = s.therapy;
    v["streaming"] = enabled && s.streaming && s.updated_at > 0;
    if (!v["streaming"].asBool()) return v;
    v["age_s"] = static_cast<Json::Int64>(now_s > s.updated_at ? now_s - s.updated_at : 0);
    auto put = [&](const char* k, const std::optional<double>& x) {
        v[k] = x ? Json::Value(std::round(*x * 100.0) / 100.0) : Json::Value(Json::nullValue);
    };
    v["mask_level"] = s.mask_level ? Json::Value(*s.mask_level) : Json::Value(Json::nullValue);
    put("leak", s.leak);
    put("pressure_hpa", s.pressure_hpa);
    put("breath_rate", s.breath_rate);
    v["soft_start_running"] =
        s.soft_start_running ? Json::Value(*s.soft_start_running) : Json::Value(Json::nullValue);
    return v;
}

}  // namespace hms_cpap
