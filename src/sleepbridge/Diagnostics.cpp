#include "sleepbridge/Diagnostics.h"

#include "sleepbridge/Wire.h"

#include "miniz.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <vector>

namespace hms_cpap::sleepbridge {

namespace fs = std::filesystem;

namespace {

const char* const kStatesPrefix = "states-";
const char* const kStatesSuffix = ".jsonl";

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, v);
}

std::string pretty(const Json::Value& v) {
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "  ";
    return Json::writeString(wb, v);
}

std::tm utc(std::time_t at) {
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &at);
#else
    gmtime_r(&at, &tm);
#endif
    return tm;
}

/// "states-<YYYYMMDD>.jsonl" -> the day; nullopt for any other name.
std::optional<std::string> statesDay(const std::string& name) {
    const std::string pre = kStatesPrefix, suf = kStatesSuffix;
    if (name.size() != pre.size() + 8 + suf.size()) return std::nullopt;
    if (name.compare(0, pre.size(), pre) != 0) return std::nullopt;
    if (name.compare(name.size() - suf.size(), suf.size(), suf) != 0) return std::nullopt;
    const std::string day = name.substr(pre.size(), 8);
    if (day.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return day;
}

// "<first>-<last>.cys"
std::optional<std::pair<int64_t, int64_t>> cysRange(const std::string& name) {
    if (name.size() < 7 || name.compare(name.size() - 4, 4, ".cys") != 0) return std::nullopt;
    const std::string stem = name.substr(0, name.size() - 4);
    const auto dash = stem.find('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 == stem.size()) return std::nullopt;
    const std::string a = stem.substr(0, dash), b = stem.substr(dash + 1);
    if (a.size() > 18 || b.size() > 18) return std::nullopt;
    if (a.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    if (b.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return std::make_pair(static_cast<int64_t>(std::stoll(a)), static_cast<int64_t>(std::stoll(b)));
}

/// A file's last write, in milliseconds since 1970.
int64_t writtenAtMs(const fs::path& p) {
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return 0;
    const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::duration_cast<std::chrono::milliseconds>(sys.time_since_epoch()).count();
}

bool slurp(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

/// The last `most` bytes of a file, from the start of a line.
std::string tail(const fs::path& p, size_t most) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    f.seekg(0, std::ios::end);
    const auto size = static_cast<std::streamoff>(f.tellg());
    if (size <= 0) return {};
    const auto from = size > static_cast<std::streamoff>(most) ? size - static_cast<std::streamoff>(most) : 0;
    f.seekg(from);
    std::string out(static_cast<size_t>(size - from), '\0');
    f.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(f.gcount()));
    if (from > 0) {
        const auto nl = out.find('\n');
        if (nl != std::string::npos) out.erase(0, nl + 1);
    }
    return out;
}

std::string readme(const DiagRequest& rq, int state_days, int batches) {
    std::ostringstream o;
    o << "Sleep Bridge diagnostics\n"
      << "========================\n\n"
      << "Bridge:    " << rq.sender << "\n"
      << "hms-cpap:  " << rq.app_version << "\n"
      << "Made:      " << rq.now << " (seconds since 1970, UTC)\n\n"
      << "bridge.json     the bridge as hms-cpap lists it now\n"
      << "states/         what the bridge said about itself, one line per hello,\n"
      << "                per 30 s state, per disconnect and per rebuild ("
      << state_days << " day(s))\n"
      << "batches.jsonl   every batch stored in the last " << rq.days << " day(s) (" << batches
      << "): its\n"
      << "                sequences, when it was stored, and the sectors it carries\n"
      << "                as [first address, count]. Addresses only.\n"
      << "held.json ...   the receiver's own notes (cut.json: the session files\n"
      << "                written in pieces because a record was bad, and how many\n"
      << "                records were left out)\n"
      << "hms-cpap.log    the end of hms-cpap's log, when it keeps one\n\n";
    if (rq.sectors)
        o << "sectors/        the batches themselves. THIS IS THE THERAPY DATA the machine\n"
          << "                wrote to its card. Share this file only with someone you\n"
          << "                would hand the card to.\n";
    else
        o << "This file carries no therapy data: counters, sector addresses, the card's\n"
          << "id and file names.\n";
    return o.str();
}

bool addText(mz_zip_archive& zip, const std::string& name, const std::string& text) {
    return mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(), MZ_DEFAULT_LEVEL) != 0;
}

}  // namespace

std::string diagDay(std::time_t at) {
    const std::tm tm = utc(at);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

bool StateLog::note(const std::string& batches_dir, const std::string& what, const Json::Value& body,
                    std::time_t at) {
    Json::Value line(Json::objectValue);
    line["at"]   = static_cast<Json::Int64>(at);
    line["t"]    = what;
    line["body"] = body;
    const std::string text = compact(line) + "\n";
    const std::string day  = diagDay(at);
    const fs::path    dir  = fs::path(batches_dir) / "diag";

    std::lock_guard<std::mutex> lk(mu_);
    std::error_code ec;
    auto& last = day_[batches_dir];
    if (last != day) {
        fs::create_directories(dir, ec);
        // A new day's file: the days past the keep go. The names sort as dates.
        std::vector<std::string> days;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (const auto d = statesDay(e.path().filename().string())) days.push_back(*d);
        if (std::find(days.begin(), days.end(), day) == days.end()) days.push_back(day);
        std::sort(days.begin(), days.end());
        const size_t keep = static_cast<size_t>(std::max(1, keep_days_));
        for (size_t i = 0; i + keep < days.size(); i++)
            fs::remove(dir / (kStatesPrefix + days[i] + kStatesSuffix), ec);
        last = day;
    }
    std::ofstream f(dir / (kStatesPrefix + day + kStatesSuffix), std::ios::binary | std::ios::app);
    if (!f) {
        last.clear();   // the folder may be gone: look again next time
        return false;
    }
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(f);
}

Json::Value batchOutline(const std::string& body, std::string* why) {
    const auto* p = reinterpret_cast<const uint8_t*>(body.data());
    size_t      n = body.size();
    std::string expanded;
    if (isFillBatch(p, n)) {
        const BatchError e = expandFillBatch(p, n, expanded);
        if (e != BatchError::None) {
            if (why) *why = batchErrorText(e);
            return Json::Value();
        }
        p = reinterpret_cast<const uint8_t*>(expanded.data());
        n = expanded.size();
    }
    Batch b;
    const BatchError e = parseBatch(p, n, b);
    if (e != BatchError::None) {
        if (why) *why = batchErrorText(e);
        return Json::Value();
    }
    if (b.records.empty()) {
        if (why) *why = "no records";
        return Json::Value();
    }
    Json::Value v(Json::objectValue);
    v["kind"]  = b.reads ? "reads" : "writes";
    v["first"] = static_cast<Json::UInt64>(b.first_sequence);
    v["n"]     = static_cast<Json::UInt64>(b.records.size());
    v["epoch"] = b.geometry_epoch;
    Json::Value runs(Json::arrayValue);
    uint32_t start = b.records[0].lba, count = 1;
    auto close = [&] {
        Json::Value r(Json::arrayValue);
        r.append(start);
        r.append(count);
        runs.append(r);
    };
    for (size_t i = 1; i < b.records.size(); i++) {
        if (b.records[i].lba == start + count) {
            ++count;
            continue;
        }
        close();
        start = b.records[i].lba;
        count = 1;
    }
    close();
    v["runs"] = runs;
    return v;
}

DiagFile writeDiagnostics(const DiagRequest& rq) {
    DiagFile out;
    const fs::path bdir = rq.batches_dir;
    std::error_code ec;
    if (!fs::is_directory(bdir, ec)) {
        out.error = "no such bridge";
        return out;
    }
    const int days = std::max(1, std::min(kDiagMaxDays, rq.days));
    const int64_t since_ms = (static_cast<int64_t>(rq.now) - static_cast<int64_t>(days) * 86400) * 1000;

    const fs::path exp = bdir / "diag" / "export";
    fs::remove_all(exp, ec);
    fs::create_directories(exp, ec);

    const std::tm tm = utc(rq.now);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    out.name = "sleepbridge-diagnostics-" + rq.sender + "-" + stamp + ".zip";
    const fs::path zpath = exp / out.name;
    const std::string tmp = zpath.string() + ".part";

    mz_zip_archive zip{};
    if (!mz_zip_writer_init_file_v2(&zip, tmp.c_str(), 0, MZ_ZIP_FLAG_WRITE_ZIP64)) {
        out.error = "the file could not be written";
        return out;
    }
    bool ok = true;

    // The series, every day kept.
    std::vector<std::string> states;
    for (const auto& e : fs::directory_iterator(bdir / "diag", ec))
        if (e.is_regular_file(ec) && statesDay(e.path().filename().string()))
            states.push_back(e.path().filename().string());
    std::sort(states.begin(), states.end());
    for (const auto& name : states)
        ok = ok && mz_zip_writer_add_file(&zip, ("states/" + name).c_str(), (bdir / "diag" / name).string().c_str(),
                                          nullptr, 0, MZ_DEFAULT_LEVEL);
    out.state_days = static_cast<int>(states.size());

    // The batches of the days asked for, in sequence order.
    struct Cys {
        int64_t     first, last, at_ms;
        fs::path    path;
        std::string name;
    };
    std::vector<Cys> cys;
    for (const auto& e : fs::directory_iterator(bdir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        const std::string name = e.path().filename().string();
        const auto rg = cysRange(name);
        if (!rg) continue;
        const int64_t at = writtenAtMs(e.path());
        if (at < since_ms) continue;
        cys.push_back({rg->first, rg->second, at, e.path(), name});
    }
    std::sort(cys.begin(), cys.end(), [](const Cys& a, const Cys& b) { return a.first < b.first; });
    std::string lines;
    for (const auto& c : cys) {
        std::string body, why;
        Json::Value v = slurp(c.path, body) ? batchOutline(body, &why) : Json::Value();
        if (!v.isObject()) {
            v          = Json::Value(Json::objectValue);
            v["first"] = static_cast<Json::Int64>(c.first);
            v["error"] = why.empty() ? "unreadable" : why;
        }
        v["file"]  = c.name;
        v["at_ms"] = static_cast<Json::Int64>(c.at_ms);
        lines += compact(v) + "\n";
        if (rq.sectors)
            ok = ok && mz_zip_writer_add_file(&zip, ("sectors/" + c.name).c_str(), c.path.string().c_str(),
                                              nullptr, 0, MZ_DEFAULT_LEVEL);
    }
    out.batches = static_cast<int>(cys.size());
    ok = ok && addText(zip, "batches.jsonl", lines);

    // The receiver's own notes, as they are.
    for (const char* name : {"bridge.json", "held.json", "cut.json", "gaps.jsonl", "cursor.json", "geometry.json",
                             "forgotten.json"}) {
        if (!fs::is_regular_file(bdir / name, ec)) continue;
        const std::string as = std::string(name) == "bridge.json" ? "first-seen.json" : name;
        ok = ok && mz_zip_writer_add_file(&zip, as.c_str(), (bdir / name).string().c_str(), nullptr, 0,
                                          MZ_DEFAULT_LEVEL);
    }
    // SDD-097: the bridge's own log, pulled when a file lost a record.
    std::vector<std::string> bridge_logs;
    for (const auto& e : fs::directory_iterator(bdir, ec)) {
        const std::string n = e.path().filename().string();
        if (e.is_regular_file(ec) && n.rfind("bridge-log-", 0) == 0 && e.path().extension() == ".txt")
            bridge_logs.push_back(n);
    }
    std::sort(bridge_logs.begin(), bridge_logs.end());
    for (const auto& name : bridge_logs)
        ok = ok && mz_zip_writer_add_file(&zip, name.c_str(), (bdir / name).string().c_str(), nullptr, 0,
                                          MZ_DEFAULT_LEVEL);
    std::vector<std::string> cards;
    for (const auto& e : fs::directory_iterator(bdir / "cards", ec))
        if (e.is_regular_file(ec) && e.path().extension() == ".json") cards.push_back(e.path().filename().string());
    std::sort(cards.begin(), cards.end());
    for (const auto& name : cards)
        ok = ok && mz_zip_writer_add_file(&zip, ("cards/" + name).c_str(), (bdir / "cards" / name).string().c_str(),
                                          nullptr, 0, MZ_DEFAULT_LEVEL);

    if (!rq.app_log.empty()) {
        std::string log = tail(rq.app_log, kDiagLogTail);
        if (rq.log_filter) log = rq.log_filter(log);
        if (!log.empty()) ok = ok && addText(zip, "hms-cpap.log", log);
    }

    Json::Value b(Json::objectValue);
    b["sender"]         = rq.sender;
    b["hms_cpap"]       = rq.app_version;
    b["made_at"]        = static_cast<Json::Int64>(rq.now);
    b["days"]           = days;
    b["sectors"]        = rq.sectors;
    b["state_days"]     = out.state_days;
    b["batches_listed"] = out.batches;
    b["bridge"]         = rq.bridge;
    ok = ok && addText(zip, "bridge.json", pretty(b));
    ok = ok && addText(zip, "README.txt", readme(rq, out.state_days, out.batches));

    ok = ok && mz_zip_writer_finalize_archive(&zip);
    mz_zip_writer_end(&zip);
    if (ok) fs::rename(tmp, zpath, ec);
    if (!ok || ec) {
        fs::remove(tmp, ec);
        out.error = "the file could not be written";
        return out;
    }
    out.ok   = true;
    out.path = zpath.string();
    return out;
}

}  // namespace hms_cpap::sleepbridge
