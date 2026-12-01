#include "services/PrismaStatistics.h"

#include <cstdint>
#include <cstdio>
#include <memory>

namespace hms_cpap::prisma_stats {

namespace {

bool parse(const std::string& s, Json::Value* out) {
    Json::CharReaderBuilder b;
    std::string errs;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    return r->parse(s.data(), s.data() + s.size(), out, &errs);
}

/// A member that may come as a JSON object or as a JSON string holding one.
Json::Value objectOf(const Json::Value& v) {
    if (v.isObject()) return v;
    if (v.isString()) {
        Json::Value j;
        if (parse(v.asString(), &j) && j.isObject()) return j;
    }
    return Json::Value(Json::nullValue);
}

std::optional<int> intOf(const Json::Value& o, const char* k) {
    if (!o.isObject() || !o.isMember(k)) return std::nullopt;
    const Json::Value& v = o[k];
    if (v.isInt() || v.isUInt()) return v.asInt();
    if (v.isInt64() && v.asInt64() >= INT32_MIN && v.asInt64() <= INT32_MAX) return static_cast<int>(v.asInt64());
    return std::nullopt;
}

std::vector<long long> binsOf(const Json::Value& o, const char* k) {
    std::vector<long long> out;
    if (!o.isObject() || !o[k].isArray()) return out;
    for (const auto& x : o[k])
        if (x.isNumeric()) out.push_back(x.asInt64());
    return out;
}

/// Days since 1970-01-01 to a civil date (Howard Hinnant's algorithm).
void civil(long long z, int* y, unsigned* m, unsigned* d) {
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long yy = static_cast<long long>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = static_cast<int>(yy + (*m <= 2 ? 1 : 0));
}

Json::Value opt(const std::optional<int>& v) { return v ? Json::Value(*v) : Json::Value(Json::nullValue); }

Json::Value bins(const std::vector<long long>& v) {
    Json::Value a(Json::arrayValue);
    for (auto x : v) a.append(static_cast<Json::Int64>(x));
    return a;
}

}  // namespace

std::string sleepDayOfWall(long long wall_epoch) {
    const long long t = wall_epoch - 12 * 3600;
    long long days = t / 86400;
    if (t % 86400 < 0) --days;
    int y;
    unsigned m, d;
    civil(days, &y, &m, &d);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", y, m, d);
    return buf;
}

std::optional<Bundle> decode(const std::string& payload) {
    std::string s = payload;
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ' || s.back() == '\n' || s.back() == '\r')) s.pop_back();
    Json::Value top;
    if (!parse(s, &top) || !top.isObject()) return std::nullopt;
    const Json::Value st = objectOf(top["statistics"]);
    if (!st.isObject()) return std::nullopt;
    Bundle b;
    b.version = st["version"].isString() ? st["version"].asString() : "";
    const Json::Value& use = st["use"];
    b.use_therapy_minutes = intOf(use, "1");
    b.use_powered_minutes = intOf(use, "4");
    if (st["days"].isArray()) {
        for (const auto& entry : st["days"]) {
            const Json::Value day = entry.isObject() && entry.isMember("day") ? objectOf(entry["day"]) : objectOf(entry);
            if (!day.isObject()) continue;
            Day d;
            if (day["5"].isNumeric()) d.start_wall = day["5"].asInt64();
            if (d.start_wall > 0) d.sleep_day = sleepDayOfWall(d.start_wall);
            d.therapy_minutes = intOf(day, "6");
            if (!d.therapy_minutes) d.therapy_minutes = intOf(day, "47");
            d.powered_minutes = intOf(day, "50");
            d.f16 = intOf(day, "16");
            d.f17 = intOf(day, "17");
            d.f18 = intOf(day, "18");
            d.f19 = intOf(day, "19");
            d.f20 = intOf(day, "20");
            d.histogram_10 = binsOf(day, "10");
            d.histogram_21 = binsOf(day, "21");
            d.raw = day;
            d.raw.removeMember("cfg");
            b.days.push_back(std::move(d));
        }
    }
    return b;
}

Json::Value toJson(const Day& d) {
    Json::Value o(Json::objectValue);
    o["provisional"] = true;
    o["mapping"] = "SDD-085 amendment A, from night 20261130";
    o["start_wall"] = static_cast<Json::Int64>(d.start_wall);
    o["therapy_minutes"] = opt(d.therapy_minutes);   // field 6 / 47
    o["powered_minutes"] = opt(d.powered_minutes);   // field 50
    // Night 20261130, card beside Bluetooth: 18 = the card's RERA count (10 = 10
    // for the whole night, and it was the field that counted the 3:00 RERA by
    // the 03:32 pull). 16 = 6 = the card's unnamed RespEventID 1008 count. 17
    // (1, card hypopneas 3), 19 (27, no card counterpart) and 20 (0) unresolved.
    Json::Value ev(Json::objectValue);
    ev["f18_rera"] = opt(d.f18);
    ev["f16_id1008_candidate"] = opt(d.f16);
    ev["f17_unresolved"] = opt(d.f17);
    ev["f19_unresolved"] = opt(d.f19);
    ev["f20_unresolved"] = opt(d.f20);
    o["event_counts"] = ev;
    o["matched"] = "therapy_minutes and f18_rera matched the card on night 20261130; the rest unproven";
    // Seconds per bin: bin 0 grew by 84 over 1.5 minutes at the minimum pressure.
    o["pressure_histogram_seconds_f10"] = bins(d.histogram_10);
    o["histogram_f21"] = bins(d.histogram_21);
    o["raw"] = d.raw;
    return o;
}

}  // namespace hms_cpap::prisma_stats
