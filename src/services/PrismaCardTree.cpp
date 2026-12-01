#include "services/PrismaCardTree.h"

#include "clients/PrismaProtocol.h"
#include "services/PrismaStatistics.h"

#include <json/json.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace hms_cpap::prisma_tree {

namespace fs = std::filesystem;
using cpapdash::parser::PrismaCardWriter;

namespace {

const char* kTag = "prisma files: ";

/// The kept answers named `<stamp>-<name>.txt`, newest first.
std::vector<fs::path> rawAnswers(const PrismaStore& store, const std::string& serial, const std::string& name) {
    std::vector<fs::path> out;
    const fs::path dir = fs::path(store.machineDir(serial)) / "raw";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    const std::string suffix = "-" + name + ".txt";
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string f = e.path().filename().string();
        if (f.size() > suffix.size() && f.compare(f.size() - suffix.size(), suffix.size(), suffix) == 0)
            out.push_back(e.path());
    }
    std::sort(out.begin(), out.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename().string() > b.filename().string();
    });
    return out;
}

std::string readTrimmed(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    const prisma::Bytes b{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return prisma::trimPadding(b);
}

/// "20261130-204522" (PrismaStore::stamp, host local time) to an epoch.
std::optional<long long> stampEpoch(const std::string& file) {
    if (file.size() < 15 || file[8] != '-') return std::nullopt;
    std::tm tm{};
    try {
        tm.tm_year = std::stoi(file.substr(0, 4)) - 1900;
        tm.tm_mon = std::stoi(file.substr(4, 2)) - 1;
        tm.tm_mday = std::stoi(file.substr(6, 2));
        tm.tm_hour = std::stoi(file.substr(9, 2));
        tm.tm_min = std::stoi(file.substr(11, 2));
        tm.tm_sec = std::stoi(file.substr(13, 2));
    } catch (...) {
        return std::nullopt;
    }
    tm.tm_isdst = -1;
    const std::time_t t = std::mktime(&tm);
    if (t == static_cast<std::time_t>(-1)) return std::nullopt;
    return static_cast<long long>(t);
}

/// One string member of a JSON object, exactly as the JSON decodes it.
std::string member(const std::string& json, const char* key) {
    Json::Value j;
    Json::CharReaderBuilder b;
    std::string errs;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    if (!r->parse(json.data(), json.data() + json.size(), &j, &errs) || !j.isObject()) return "";
    return j[key].isString() ? j[key].asString() : "";
}

std::string compact(const std::string& iso_day) {
    std::string d;
    for (char c : iso_day)
        if (c != '-') d.push_back(c);
    return d;
}

}  // namespace

std::string treeRoot(const std::string& archive_dir) {
    return archive_dir.empty() ? std::string() : (fs::path(archive_dir) / "prisma").string();
}

int64_t hostOffsetMs() {
    const std::time_t now = std::time(nullptr);
    std::tm local{}, utc{};
#ifdef _WIN32
    localtime_s(&local, &now);
    gmtime_s(&utc, &now);
#else
    localtime_r(&now, &local);
    gmtime_r(&now, &utc);
#endif
    utc.tm_isdst = local.tm_isdst;
    return static_cast<int64_t>(std::difftime(std::mktime(&local), std::mktime(&utc))) * 1000;
}

std::optional<int64_t> clockShiftMs(const PrismaStore& store, const std::string& serial) {
    for (const auto& p : rawAnswers(store, serial, "base_datetime_set")) {
        const auto at = stampEpoch(p.filename().string());
        if (!at) continue;
        if (auto s = PrismaCardWriter::machineClockShiftMs(readTrimmed(p), *at * 1000)) return s;
    }
    return std::nullopt;
}

std::string bundleFor(const PrismaStore& store, const std::string& serial, const std::string& sleep_day) {
    for (const auto& p : rawAnswers(store, serial, "sd2cloud_set")) {
        const std::string text = readTrimmed(p);
        const auto b = prisma_stats::decode(text);
        if (!b) continue;
        for (const auto& d : b->days)
            if (d.sleep_day == sleep_day) return text;
    }
    return "";
}

std::string newestConfiguration(const PrismaStore& store, const std::string& serial) {
    for (const auto& p : rawAnswers(store, serial, "configuration_set")) {
        std::string t = readTrimmed(p);
        if (!t.empty()) return t;
    }
    return "";
}

cpapdash::parser::PrismaBleNight nightFrom(const PrismaStore& store, const std::string& serial,
                                           const std::string& sleep_day, int64_t fallback_shift_ms,
                                           std::string* why) {
    cpapdash::parser::PrismaBleNight n;
    n.serial = serial;
    const auto shift = clockShiftMs(store, serial);
    if (!shift && why) *why = "no base_datetime read: the host's clock stands in for the machine's";
    const int64_t s = shift.value_or(fallback_shift_ms);

    // The bundle's configuration and statistics strings, byte for byte; the
    // bundle itself is never written (parser SDD-015 §12: no .pscloud).
    const std::string bundle = bundleFor(store, serial, sleep_day);
    if (!bundle.empty()) {
        n.configuration = member(bundle, "configuration");
        n.statistics = member(bundle, "statistics");
    }
    if (n.configuration.empty()) n.configuration = newestConfiguration(store, serial);

    for (const auto& r : store.runs(serial, sleep_day)) {
        cpapdash::parser::PrismaBleRun run;
        run.start_machine_ms = r.start * 1000 + s;
        run.end_machine_ms = r.end > 0 ? r.end * 1000 + s : 0;
        for (const auto& smp : r.samples) {
            cpapdash::parser::PrismaBleSecond sec;
            sec.machine_ms = smp.t * 1000 + s;
            const auto& v = smp.v;
            if (v.pressure_hpa) sec.p = static_cast<int>(*v.pressure_hpa * 100.0 + 0.5);
            if (v.breath_rate) sec.bf = static_cast<int>(*v.breath_rate + 0.5);
            if (v.leak) sec.lfm = static_cast<int>(*v.leak + 0.5);
            sec.ml = v.mask_level;
            if (v.soft_start_running) sec.ssr = *v.soft_start_running ? 1 : 0;
            sec.ssrt = v.soft_start_remaining;
            sec.tbf = v.breath_phase;
            run.seconds.push_back(sec);
        }
        n.runs.push_back(std::move(run));
    }
    return n;
}

bool cardNightExists(const std::vector<std::string>& roots, const std::string& serial,
                     const std::string& sleep_day) {
    const std::string folder = PrismaCardWriter::serialFolder(serial);
    const std::string day = compact(sleep_day);
    for (const auto& root : roots) {
        if (root.empty()) continue;
        const fs::path night = fs::path(root) / folder / day;
        std::error_code ec;
        if (!fs::is_directory(night, ec)) continue;
        for (const auto& run : fs::directory_iterator(night, ec)) {
            const std::string nnnn = run.path().filename().string();
            if (!run.is_directory(ec) || nnnn.empty() || nnnn[0] == '9') continue;
            for (const auto& f : fs::directory_iterator(run.path(), ec)) {
                const std::string n = f.path().filename().string();
                if (n.rfind("signal_", 0) == 0 && f.path().extension() == ".wmedf") return true;
            }
        }
    }
    return false;
}

bool bluetoothOnlyNight(const std::string& archive_dir, const std::string& date_folder) {
    if (archive_dir.empty() || date_folder.size() != 8) return false;
    std::error_code ec;
    const fs::path datalog = fs::path(archive_dir) / "DATALOG" / date_folder;
    if (fs::is_directory(datalog, ec) && !fs::is_empty(datalog, ec)) return false;
    const fs::path root = fs::path(treeRoot(archive_dir));
    if (!fs::is_directory(root, ec)) return false;
    bool written = false;
    for (const auto& machine : fs::directory_iterator(root, ec)) {
        if (!machine.is_directory(ec)) continue;
        const fs::path night = machine.path() / date_folder;
        if (!fs::is_directory(night, ec)) continue;
        for (const auto& run : fs::directory_iterator(night, ec)) {
            const std::string n = run.path().filename().string();
            if (!run.is_directory(ec) || n.empty()) continue;
            if (n[0] != '9') return false;   // a card's run: not Bluetooth-only
            written = true;
        }
    }
    return written;
}

const char* outcomeName(Outcome o) {
    switch (o) {
        case Outcome::Written: return "written";
        case Outcome::TherapyOn: return "therapy_on";
        case Outcome::CardWins: return "card_wins";
        case Outcome::NoRoot: return "no_root";
        case Outcome::NothingToWrite: return "nothing_to_write";
        case Outcome::Failed: return "failed";
    }
    return "failed";
}

Result writeNight(const PrismaStore& store, const std::string& serial, const std::string& sleep_day,
                  const std::string& root, bool therapy_on, bool card_wins, int64_t fallback_shift_ms) {
    Result res;
    if (therapy_on) { res.outcome = Outcome::TherapyOn; return res; }
    if (card_wins) { res.outcome = Outcome::CardWins; return res; }
    if (root.empty()) { res.outcome = Outcome::NoRoot; return res; }

    std::string why;
    auto night = nightFrom(store, serial, sleep_day, fallback_shift_ms, &why);
    if (!why.empty()) res.warnings.push_back(why);
    // The night's sleep day is hms-cpap's (the host clock); the folder follows it.
    night.sleep_day = compact(sleep_day);
    const auto tree = PrismaCardWriter::smartFromBle(night);
    for (const auto& w : tree.warnings) res.warnings.push_back(w);
    if (!tree.ok()) {
        res.outcome = night.configuration.empty() ? Outcome::NothingToWrite : Outcome::Failed;
        res.error = tree.error;
        return res;
    }
    bool any_run = false;
    for (const auto& [rel, _] : tree.files)
        if (rel.find('/') != std::string::npos) any_run = true;
    if (!any_run && night.statistics.empty()) {
        res.outcome = Outcome::NothingToWrite;
        return res;
    }

    // A rewrite replaces the night's earlier written runs: only the writer's
    // own 9xxx folders, never a card's.
    const fs::path night_dir = fs::path(root) / PrismaCardWriter::serialFolder(serial) / compact(sleep_day);
    std::error_code ec;
    if (fs::is_directory(night_dir, ec))
        for (const auto& d : fs::directory_iterator(night_dir, ec)) {
            const std::string n = d.path().filename().string();
            if (d.is_directory(ec) && !n.empty() && n[0] == '9') fs::remove_all(d.path(), ec);
        }
    std::string err;
    if (!PrismaCardWriter::write(tree, root, &err)) {
        res.outcome = Outcome::Failed;
        res.error = err;
        std::cerr << kTag << err << std::endl;
        return res;
    }
    res.outcome = Outcome::Written;
    res.night_dir = night_dir.string();
    for (const auto& [rel, _] : tree.files) res.files.push_back(rel);
    return res;
}

}  // namespace hms_cpap::prisma_tree
