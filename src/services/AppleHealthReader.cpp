// SDD-098: see AppleHealthReader.h.
#include "services/AppleHealthReader.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include <nlohmann/json.hpp>

#include "utils/TimeCompat.h"

namespace hms_cpap::apple_health {

using nlohmann::json;

namespace {

bool digits(const std::string& s, std::size_t at, std::size_t n) {
    if (at + n > s.size()) return false;
    for (std::size_t i = 0; i < n; ++i)
        if (!std::isdigit(static_cast<unsigned char>(s[at + i]))) return false;
    return true;
}

int num(const std::string& s, std::size_t at, std::size_t n) {
    int v = 0;
    for (std::size_t i = 0; i < n; ++i) v = v * 10 + (s[at + i] - '0');
    return v;
}

/// "yyyy-MM-dd HH:mm:ss" at the head of [s] (a 'T' between the two is taken
/// too), as the seconds that wall time would be in UTC.
std::optional<long long> wallSeconds(const std::string& s) {
    if (s.size() < 19) return std::nullopt;
    if (!digits(s, 0, 4) || s[4] != '-' || !digits(s, 5, 2) || s[7] != '-' || !digits(s, 8, 2))
        return std::nullopt;
    if (s[10] != ' ' && s[10] != 'T') return std::nullopt;
    if (!digits(s, 11, 2) || s[13] != ':' || !digits(s, 14, 2) || s[16] != ':' || !digits(s, 17, 2))
        return std::nullopt;
    std::tm tm{};
    tm.tm_year = num(s, 0, 4) - 1900;
    tm.tm_mon  = num(s, 5, 2) - 1;
    tm.tm_mday = num(s, 8, 2);
    tm.tm_hour = num(s, 11, 2);
    tm.tm_min  = num(s, 14, 2);
    tm.tm_sec  = num(s, 17, 2);
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 ||
        tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 60)
        return std::nullopt;
    return static_cast<long long>(timegm_utc(&tm));
}

/// The offset after the seconds, in seconds east of UTC: " -0800", "+01:00",
/// "Z". nullopt when there is none or it is not one.
std::optional<long long> offsetSeconds(const std::string& s) {
    std::size_t i = 19;
    while (i < s.size() && s[i] == ' ') ++i;
    if (i >= s.size()) return std::nullopt;
    if (s[i] == 'Z' && i + 1 == s.size()) return 0;
    if (s[i] != '+' && s[i] != '-') return std::nullopt;
    const int sign = s[i] == '-' ? -1 : 1;
    ++i;
    if (!digits(s, i, 2)) return std::nullopt;
    const int hh = num(s, i, 2);
    i += 2;
    if (i < s.size() && s[i] == ':') ++i;
    if (!digits(s, i, 2)) return std::nullopt;
    const int mm = num(s, i, 2);
    i += 2;
    if (i != s.size() || hh > 14 || mm > 59) return std::nullopt;
    return sign * (hh * 3600LL + mm * 60LL);
}

std::string text(const json& entry, const char* key) {
    const auto it = entry.find(key);
    return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::optional<double> number(const json& entry, const char* key) {
    const auto it = entry.find(key);
    if (it == entry.end() || !it->is_number()) return std::nullopt;
    return it->get<double>();
}

/// The number a text starts with ("96 %" is 96, "14,5" is 14.5); nullopt when
/// it does not start with one.
std::optional<double> numberAtHead(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size() && s[i] == ' ') ++i;
    std::string digits;
    bool dot = false, any = false;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (std::isdigit(static_cast<unsigned char>(c))) { digits += c; any = true; }
        else if ((c == '.' || c == ',') && !dot && any) { digits += '.'; dot = true; }
        else break;
    }
    if (!any) return std::nullopt;
    return std::strtod(digits.c_str(), nullptr);
}

/// An entry's time under the first of [keys] it has. Counts a time that has
/// no offset.
std::optional<long long> timeOf(const json& entry, std::initializer_list<const char*> keys, Batch& b) {
    for (const char* k : keys) {
        const std::string t = text(entry, k);
        if (t.empty()) continue;
        if (const auto at = parseHealthTime(t)) return at;
        if (isHealthTimeWithoutOffset(t)) ++b.no_offset;
        return std::nullopt;
    }
    return std::nullopt;
}

bool isSummarizedSleep(const json& entry) {
    if (entry.contains("value")) return false;
    for (const char* k : {"totalSleep", "asleep", "core", "deep", "rem", "sleepStart", "inBedStart"})
        if (entry.contains(k)) return true;
    return false;
}

void readSleep(const json& data, Batch& b) {
    for (const auto& e : data) {
        if (!e.is_object()) { ++b.sleep.skipped; continue; }
        if (isSummarizedSleep(e)) { ++b.summarized_sleep; continue; }
        const std::string value = text(e, "value");
        const char* stage = stageOf(value);
        if (!stage) { ++b.sleep.skipped; continue; }
        const auto start = timeOf(e, {"start", "startDate"}, b);
        const auto end   = timeOf(e, {"end", "endDate"}, b);
        if (!start || !end || *end <= *start) { ++b.sleep.skipped; continue; }
        b.stages.push_back({*start, *end, stage, text(e, "source")});
        ++b.sleep.kept;
        if (stage == kStageAsleep) ++b.no_stage;
    }
}

void readValues(const json& data, const char* kind, const char* field, double lo, double hi,
                KindCount& count, Batch& b) {
    for (const auto& e : data) {
        if (!e.is_object()) { ++count.skipped; continue; }
        const auto at = timeOf(e, {"date"}, b);
        auto v = number(e, field);
        // A Shortcut (it names itself in "client") writes a value as the text
        // Shortcuts shows for it: "96", "96 %", "0.96", "14,5". The number at
        // its head is the value. The app's own numbers are never read this way.
        if (!v && !b.client.empty()) v = numberAtHead(text(e, field));
        // Health keeps blood oxygen as a fraction; a Shortcut may hand it on so.
        if (v && !b.client.empty() && lo == kSpo2Min && hi == kSpo2Max && *v > 0 && *v <= 1) *v *= 100.0;
        if (!at || !v || *v < lo || *v > hi) { ++count.skipped; continue; }
        b.readings.push_back({kind, *at, *v, text(e, "source")});
        ++count.kept;
    }
}

/// [body] with every raw line break, carriage return and tab that sits inside
/// a JSON string written as its escape. Nothing outside a string changes.
std::string escapeControlsInStrings(const std::string& body) {
    std::string out;
    out.reserve(body.size() + 64);
    bool in_string = false, escaped = false;
    for (const char c : body) {
        if (in_string) {
            if (escaped) { escaped = false; out += c; continue; }
            if (c == '\\') { escaped = true; out += c; continue; }
            if (c == '"') { in_string = false; out += c; continue; }
            if (c == '\n') { out += "\\n"; continue; }
            if (c == '\r') { out += "\\r"; continue; }
            if (c == '\t') { out += "\\t"; continue; }
            out += c;
        } else {
            if (c == '"') in_string = true;
            out += c;
        }
    }
    return out;
}

/// The lines of a text, without the carriage returns and the empty last one.
std::vector<std::string> linesOf(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : s) {
        if (c == '\n') { out.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

/// A Shortcut handles a kind as whole lists, one action each, since walking
/// the samples one by one takes it minutes. So it sends columns, each a text
/// with one line per sample, in the same order:
///
///   {"name": "heart_rate", "source": "...", "values": "58\n61\n...",
///    "dates": "<ISO>\n<ISO>\n..."}                       (readings)
///   {"name": "sleep_analysis", "source": "...", "values": "Core\nREM\n...",
///    "starts": "...", "ends": "..."}                      (sleep)
///
/// This makes the entries the per-entry readers take. Columns of different
/// lengths cannot be paired with any certainty: every line then becomes an
/// entry with no time, which the readers skip and count.
json columnsToData(const json& m, const std::string& name) {
    const bool sleep = name == "sleep_analysis";
    const auto values = linesOf(text(m, "values"));
    const auto first  = linesOf(text(m, sleep ? "starts" : "dates"));
    const auto second = sleep ? linesOf(text(m, "ends")) : std::vector<std::string>();
    const std::string source = text(m, "source");
    const bool paired = values.size() == first.size() && (!sleep || values.size() == second.size());
    const char* field = name == "heart_rate" ? "Avg" : "qty";
    json data = json::array();
    const std::size_t n = std::max(values.size(), std::max(first.size(), second.size()));
    for (std::size_t i = 0; i < n; ++i) {
        json e = json::object();
        if (paired) {
            e["source"] = source;
            if (sleep) {
                e["value"] = values[i];
                e["start"] = first[i];
                e["end"]   = second[i];
            } else {
                e[field]  = values[i];
                e["date"] = first[i];
            }
        }
        data.push_back(e);
    }
    return data;
}

}  // namespace

const char* stageOf(const std::string& value) {
    // Health Auto Export names a stage in the phone's language. German, from a
    // German iPhone: Kern, Tief, Wach, Im Bett, Schlafend ("REM" is the same
    // word), as a German user's export shows them.
    if (value == "Core"  || value == "Kern") return kStageCore;
    if (value == "Deep"  || value == "Tief") return kStageDeep;
    if (value == "REM")    return kStageRem;
    if (value == "Awake" || value == "Wach") return kStageAwake;
    if (value == "In Bed" || value == "Im Bett") return kStageInBed;
    if (value == "Asleep" || value == "Unspecified" || value == "Schlafend") return kStageAsleep;
    return nullptr;
}

std::optional<long long> parseHealthTime(const std::string& t) {
    const auto wall = wallSeconds(t);
    if (!wall) return std::nullopt;
    const auto off = offsetSeconds(t);
    if (!off) return std::nullopt;
    return *wall - *off;
}

bool isHealthTimeWithoutOffset(const std::string& t) {
    if (!wallSeconds(t)) return false;
    std::size_t i = 19;
    while (i < t.size() && t[i] == ' ') ++i;
    return i == t.size();
}

std::optional<Batch> readHealthAutoExport(const std::string& body, std::string* why) {
    const auto fail = [why](const char* words) -> std::optional<Batch> {
        if (why) *why = words;
        return std::nullopt;
    };
    json j = json::parse(body, nullptr, false);
    // A Shortcut builds its body as text, and a list it puts inside a string
    // comes with real line breaks, which JSON does not allow there. Read
    // again with the line breaks and tabs inside strings written the JSON way.
    if (j.is_discarded()) j = json::parse(escapeControlsInStrings(body), nullptr, false);
    if (j.is_discarded() || !j.is_object()) return fail("The body is not JSON");
    const auto data = j.find("data");
    if (data == j.end() || !data->is_object())
        return fail("This is not a Health Auto Export body: it has no \"data\" object");
    Batch b;
    {
        const std::string client = text(j, "client");
        bool plain = !client.empty() && client.size() <= 64;
        for (const char c : client)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '/' && c != '-')
                plain = false;
        if (plain) b.client = client;
    }
    const auto metrics = data->find("metrics");
    if (metrics == data->end()) return b;   // an export of other kinds only: nothing of ours
    if (!metrics->is_array())
        return fail("This is not a Health Auto Export body: \"metrics\" is not a list");
    const auto other = [&b](const std::string& name) {
        ++b.other_metrics;
        std::string plain;
        for (const char c : name)
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') plain += c;
        if (plain.empty() || plain.size() > 48 || b.other_metric_names.size() >= 20) return;
        for (const auto& have : b.other_metric_names)
            if (have == plain) return;
        b.other_metric_names.push_back(plain);
    };
    for (const auto& m_in : *metrics) {
        if (!m_in.is_object()) continue;
        const std::string name = text(m_in, "name");
        // A Shortcut sends each kind as columns (columnsToData): its entries
        // are made here, and read below as any other's.
        json expanded;
        if (!b.client.empty() && !m_in.contains("data") && m_in.contains("values")) {
            expanded = m_in;
            expanded["data"] = columnsToData(m_in, name);
        }
        const json& m = expanded.is_object() ? expanded : m_in;
        const auto d = m.find("data");
        if (d == m.end() || !d->is_array()) {
            if (name != "sleep_analysis" && name != "blood_oxygen_saturation" &&
                name != "heart_rate" && name != "respiratory_rate")
                other(name);
            continue;
        }
        if (name == "sleep_analysis") {
            readSleep(*d, b);
        } else if (name == "blood_oxygen_saturation") {
            readValues(*d, kKindSpo2, "qty", kSpo2Min, kSpo2Max, b.spo2, b);
        } else if (name == "heart_rate") {
            readValues(*d, kKindHeartRate, "Avg", kHeartRateMin, kHeartRateMax, b.heart_rate, b);
        } else if (name == "respiratory_rate") {
            // Above 0: the smallest double over it, so 0 itself is refused.
            readValues(*d, kKindRespRate, "qty", 1e-9, 1e9, b.resp_rate, b);
        } else {
            other(name);
        }
    }
    return b;
}

}  // namespace hms_cpap::apple_health
