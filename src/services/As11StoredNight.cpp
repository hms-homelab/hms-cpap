#include "services/As11StoredNight.h"

#include "clients/As11Stream.h"   // as11::isoToMs

#include <algorithm>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace cpapdash::parser;

namespace hms_cpap {

namespace {

std::vector<uint8_t> readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Written whole beside its place, made durable, then moved in: a page on disk
// is always a whole page.
bool writeDurable(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && std::fflush(f) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && ::fsync(fileno(f)) == 0;
#endif
    ok = std::fclose(f) == 0 && ok;
    if (ok) fs::rename(tmp, path, ec);
    if (!ok || ec) { fs::remove(tmp, ec); return false; }
    return true;
}

fs::path pagePath(const std::string& root, const std::string& night, const std::string& spool, int n) {
    return fs::path(storedNightDir(root, night)) / (spool + "." + std::to_string(n) + ".page");
}

int64_t msOf(std::chrono::system_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}

}  // namespace

const std::vector<std::string>& storedSpools() {
    static const std::vector<std::string> all = {
        kStoredEventsSpool, "RespiratoryFlow6p25Hz", "MaskPressure6p25Hz", "Leak0p5Hz",
        "InspiratoryPressure0p5Hz"};
    return all;
}

std::string storedNightDir(const std::string& root, const std::string& night) {
    return (fs::path(root) / "stored" / night).string();
}

bool keepStoredPage(const std::string& root, const std::string& night, const std::string& spool,
                    int n, const std::vector<uint8_t>& bytes) {
    const fs::path p = pagePath(root, night, spool, n);
    std::error_code ec;
    if (fs::exists(p, ec) && readAll(p) == bytes) return true;
    return writeDurable(p, bytes);
}

std::vector<std::vector<uint8_t>> keptStoredPages(const std::string& root, const std::string& night,
                                                  const std::string& spool) {
    std::vector<std::vector<uint8_t>> pages;
    for (int n = 0;; n++) {
        const fs::path p = pagePath(root, night, spool, n);
        std::error_code ec;
        if (!fs::exists(p, ec)) break;
        pages.push_back(readAll(p));
    }
    return pages;
}

bool storedNightDone(const std::string& root, const std::string& night, int64_t last_mask_off_ms) {
    std::error_code ec;
    const fs::path p = fs::path(storedNightDir(root, night)) / "done";
    if (!fs::exists(p, ec)) return false;
    const auto bytes = readAll(p);
    if (bytes.empty()) return true;   // a marker from before #212: done
    const std::string text(bytes.begin(), bytes.end());
    char* end = nullptr;
    const long long pulled_to = std::strtoll(text.c_str(), &end, 10);
    if (end == text.c_str()) return true;   // not a number: as an old marker
    return last_mask_off_ms <= pulled_to;
}

bool markStoredNightDone(const std::string& root, const std::string& night, int64_t last_mask_off_ms) {
    const std::string text = std::to_string(last_mask_off_ms);
    return writeDurable(fs::path(storedNightDir(root, night)) / "done",
                        std::vector<uint8_t>(text.begin(), text.end()));
}

bool clearStoredNightDone(const std::string& root, const std::string& night) {
    std::error_code ec;
    const fs::path p = fs::path(storedNightDir(root, night)) / "done";
    fs::remove(p, ec);
    return !fs::exists(p, ec);
}

std::vector<StoredSpan> maskOnSpans(const AirSense11Day& day) {
    std::vector<StoredSpan> out;
    for (const auto& s : day.sessions) {
        if (s.minutes <= 0) continue;
        const int64_t start = msOf(s.start);
        out.push_back({start, start + static_cast<int64_t>(s.minutes) * 60 * 1000});
    }
    std::sort(out.begin(), out.end(),
              [](const StoredSpan& a, const StoredSpan& b) { return a.start_ms < b.start_ms; });
    return out;
}

std::vector<StoredSpan> gapsToFill(std::vector<StoredSpan> mask_on, std::vector<StoredSpan> covered,
                                   int64_t min_ms) {
    auto byStart = [](const StoredSpan& a, const StoredSpan& b) { return a.start_ms < b.start_ms; };
    std::sort(mask_on.begin(), mask_on.end(), byStart);
    std::sort(covered.begin(), covered.end(), byStart);
    std::vector<StoredSpan> gaps;
    for (const auto& on : mask_on) {
        int64_t at = on.start_ms;
        for (const auto& c : covered) {
            if (c.end_ms <= at || c.start_ms >= on.end_ms) continue;
            if (c.start_ms > at) gaps.push_back({at, c.start_ms});
            at = std::max(at, c.end_ms);
            if (at >= on.end_ms) break;
        }
        if (at < on.end_ms) gaps.push_back({at, on.end_ms});
    }
    gaps.erase(std::remove_if(gaps.begin(), gaps.end(),
                              [min_ms](const StoredSpan& g) { return g.length() < min_ms; }),
               gaps.end());
    return gaps;
}

std::vector<StoredRun> storedRuns(const std::vector<AirSense11PageChunk>& a,
                                  const std::vector<AirSense11PageChunk>& b,
                                  const std::vector<StoredSpan>& gaps) {
    // Both signals by instant, inside the gaps only.
    auto inGap = [&gaps](int64_t t) {
        for (const auto& g : gaps)
            if (g.start_ms <= t && t < g.end_ms) return &g;
        return static_cast<const StoredSpan*>(nullptr);
    };
    std::map<int64_t, double> va, vb;
    int64_t interval = 0;
    for (const auto& c : a)
        for (size_t i = 0; i < c.raw.size(); i++)
            if (inGap(c.timeOf(i))) { va[c.timeOf(i)] = c.value(i); interval = c.interval_ms; }
    for (const auto& c : b)
        for (size_t i = 0; i < c.raw.size(); i++)
            if (inGap(c.timeOf(i))) vb[c.timeOf(i)] = c.value(i);

    std::vector<StoredRun> runs;
    if (interval <= 0) return runs;
    const StoredSpan* gap = nullptr;
    for (const auto& [t, x] : va) {
        // The machine can stamp the two signals of one instant a few ms apart:
        // the nearest sample less than half a step away, in the same gap, is
        // the same instant.
        const StoredSpan* g = inGap(t);
        auto y = vb.lower_bound(t);
        if (y != vb.begin() && (y == vb.end() || t - std::prev(y)->first < y->first - t)) --y;
        if (y == vb.end() || 2 * std::abs(y->first - t) >= interval || inGap(y->first) != g) continue;
        const bool extends = !runs.empty() && g == gap &&
                             t == runs.back().start_ms + static_cast<int64_t>(runs.back().a.size()) * interval;
        if (!extends) {
            runs.push_back({t, interval, {}, {}});
            gap = g;
        }
        runs.back().a.push_back(x);
        runs.back().b.push_back(y->second);
        vb.erase(y);   // one instant, one pair
    }
    return runs;
}

std::vector<AirSense11PageChunk> storedChunks(const std::vector<std::vector<uint8_t>>& pages,
                                              int* skipped) {
    std::vector<AirSense11PageChunk> out;
    std::set<int64_t> seen;
    int bad = 0;
    for (const auto& p : pages) {
        auto page = AirSense11PagesParser::parseSignalPage(p.data(), p.size());
        bad += page.skipped;
        for (auto& c : page.chunks)
            if (seen.insert(c.start_ms).second) out.push_back(std::move(c));
    }
    std::sort(out.begin(), out.end(), [](const AirSense11PageChunk& x, const AirSense11PageChunk& y) {
        return x.start_ms < y.start_ms;
    });
    if (skipped) *skipped = bad;
    return out;
}

std::vector<AirSense11PageEvent> storedEvents(const std::vector<std::vector<uint8_t>>& pages) {
    std::vector<AirSense11PageEvent> out;
    std::set<std::pair<int, int64_t>> seen;
    for (const auto& p : pages)
        for (const auto& e : AirSense11PagesParser::parseEventsPage(p.data(), p.size()))
            if (seen.insert({e.type, e.onset_ms}).second) out.push_back(e);
    std::sort(out.begin(), out.end(), [](const AirSense11PageEvent& x, const AirSense11PageEvent& y) {
        return x.onset_ms < y.onset_ms;
    });
    return out;
}

std::string storedEventName(int type) {
    switch (type) {
    case 2: return "HypopneaEnd";   // #257: the machine's hypopnea, unclassified apnea below
    case 3: return "CentralApneaEnd";
    case 4: return "ObstructiveApneaEnd";
    case 5: return "ApneaEnd";      // #257: an apnea the machine did not classify
    default: return "";
    }
}

std::string storedFromDateTime(int64_t utc_ms) {
    const std::time_t s = static_cast<std::time_t>(utc_ms / 1000);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &s);
#else
    gmtime_r(&s, &tm);
#endif
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(utc_ms % 1000));
    return buf;
}

namespace {

// The latest time a page holds: its last sample or its last event; 0 when it
// holds none.
int64_t pageReaches(const std::string& spool, const std::vector<uint8_t>& page) {
    int64_t t = 0;
    if (spool == kStoredEventsSpool) {
        for (const auto& e : AirSense11PagesParser::parseEventsPage(page.data(), page.size()))
            t = std::max(t, e.onset_ms);
    } else {
        for (const auto& c : AirSense11PagesParser::parseSignalPage(page.data(), page.size()).chunks)
            t = std::max(t, c.end_ms);
    }
    return t;
}

}  // namespace

StoredPullResult pullStoredNight(const std::string& root, const std::string& night,
                                 const std::vector<StoredSpan>& mask_on, const StoredPagePull& pull) {
    StoredPullResult r;
    if (mask_on.empty() || !pull) {
        r.why = "no mask-on time for the night";
        return r;
    }
    int64_t first = mask_on.front().start_ms, last = mask_on.front().end_ms;
    for (const auto& s : mask_on) {
        first = std::min(first, s.start_ms);
        last = std::max(last, s.end_ms);
    }
    for (const auto& spool : storedSpools()) {
        std::string from = storedFromDateTime(first);
        for (int n = 0;;) {
            std::vector<uint8_t> page;
            std::string next, why;
            if (!pull(spool, from, &page, &next, &why)) {
                r.why = spool + ": " + why;
                return r;
            }
            if (!page.empty()) {
                if (!keepStoredPage(root, night, spool, n, page)) {
                    r.why = spool + ": page " + std::to_string(n) + " could not be kept";
                    return r;
                }
                n++;
                r.pages++;
            }
            // Past the night: by the cursor, or by what the page holds.
            if (next.empty() || next == from) break;
            const int64_t at = as11::isoToMs(next);
            if ((at != 0 && at >= last) || pageReaches(spool, page) >= last) break;
            from = next;
        }
    }
    r.complete = true;
    return r;
}

}  // namespace hms_cpap
