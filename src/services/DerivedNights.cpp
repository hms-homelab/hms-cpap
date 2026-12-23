#include "services/DerivedNights.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

namespace hms_cpap::derived_nights {

namespace {

// Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm), so the
// arithmetic needs no time zone: these are wall-clock times, not instants.
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void civilFromDays(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

int64_t floorDiv(int64_t a, int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

std::string dateOf(int64_t s) {
    int64_t y; unsigned m, d;
    civilFromDays(floorDiv(s, 86400), y, m, d);
    char buf[16];
    std::snprintf(buf, sizeof buf, "%04lld-%02u-%02u", static_cast<long long>(y), m, d);
    return buf;
}

struct Span {
    const Session* s;
    int64_t start, end;
};

std::vector<Span> spans(const std::vector<Session>& sessions) {
    std::vector<Span> out;
    for (const auto& s : sessions) {
        const auto a = wallSeconds(s.start);
        if (!a) continue;
        auto b = s.end.empty() ? std::nullopt : wallSeconds(s.end);
        if (!b || *b < *a) b = *a + std::max<int64_t>(s.duration_s, 0);
        out.push_back({&s, *a, *b});
    }
    std::sort(out.begin(), out.end(), [](const Span& x, const Span& y) {
        return x.start != y.start ? x.start < y.start : x.s->id < y.s->id;
    });
    return out;
}

void add(Night& n, const Span& sp) {
    if (n.session_ids.empty()) n.start = wallString(sp.start);
    n.session_ids.push_back(sp.s->id);
    n.seconds += std::max<int64_t>(sp.s->duration_s, 0);
    n.ah_events += std::max<int64_t>(sp.s->ah_events, 0);
}

}  // namespace

std::optional<double> Night::ahi() const {
    if (seconds <= 0) return std::nullopt;
    return std::round(ah_events * 3600.0 / seconds * 100.0) / 100.0;
}

std::optional<int64_t> wallSeconds(const std::string& ts) {
    int y, mo, d, h = 0, mi = 0, se = 0;
    char sep = ' ';
    const int got = std::sscanf(ts.c_str(), "%4d-%2d-%2d%c%2d:%2d:%2d", &y, &mo, &d, &sep, &h, &mi, &se);
    if (got < 3 || (got > 3 && got < 6) || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60)
        return std::nullopt;
    if (got > 3 && sep != ' ' && sep != 'T') return std::nullopt;
    return daysFromCivil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + se;
}

std::string wallString(int64_t s) {
    const int64_t sod = s - floorDiv(s, 86400) * 86400;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%s %02lld:%02lld:%02lld", dateOf(s).c_str(),
                  static_cast<long long>(sod / 3600), static_cast<long long>(sod / 60 % 60),
                  static_cast<long long>(sod % 60));
    return buf;
}

std::string noonLabel(const std::string& ts) {
    const auto s = wallSeconds(ts);
    return s ? dateOf(*s - 12 * 3600) : std::string();
}

std::vector<Night> byNoon(std::vector<Session> sessions) {
    std::map<std::string, Night> nights;
    for (const auto& sp : spans(sessions)) {
        const std::string label = dateOf(sp.start - 12 * 3600);
        Night& n = nights[label];
        n.label = label;
        add(n, sp);
        if (wallString(sp.end) > n.end) n.end = wallString(sp.end);
    }
    std::vector<Night> out;
    for (auto& [label, n] : nights) out.push_back(std::move(n));
    return out;
}

std::vector<Night> byGap(std::vector<Session> sessions, int64_t gap_s) {
    std::vector<Night> out;
    int64_t night_end = 0;
    for (const auto& sp : spans(sessions)) {
        const std::string label = dateOf(sp.start - 12 * 3600);
        if (out.empty() || sp.start - night_end > gap_s) {
            out.emplace_back();
            out.back().label = label;
            night_end = sp.end;
        } else if (label != out.back().label) {
            out.back().crosses_noon = true;
        }
        add(out.back(), sp);
        night_end = std::max(night_end, sp.end);
        out.back().end = wallString(night_end);
    }
    std::map<std::string, int> per_label;
    for (const auto& n : out) per_label[n.label]++;
    for (auto& n : out) n.shared_label = per_label[n.label] > 1;
    return out;
}

}  // namespace hms_cpap::derived_nights
