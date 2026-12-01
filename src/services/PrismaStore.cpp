#include "services/PrismaStore.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace hms_cpap {

namespace {
constexpr const char* kTag = "prisma Bluetooth: ";
constexpr const char* kRunHeader = "t,ML,SSRT,SSR,LFM,TBF,BF,P";

std::tm localTm(long long epoch) {
    std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return tm;
}

template <typename T>
std::string opt(const std::optional<T>& v) {
    if (!v) return "";
    std::ostringstream o;
    o << *v;
    return o.str();
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

std::optional<double> num(const std::string& s) {
    if (s.empty()) return std::nullopt;
    try {
        size_t used = 0;
        const double d = std::stod(s, &used);
        if (used != s.size()) return std::nullopt;
        return d;
    } catch (...) {
        return std::nullopt;
    }
}
}  // namespace

PrismaStore::PrismaStore(std::string data_dir) : data_dir_(std::move(data_dir)) {}

std::string PrismaStore::root() const { return (fs::path(data_dir_) / "prisma").string(); }
std::string PrismaStore::jsonPath() const { return (fs::path(root()) / "prisma.json").string(); }

std::string PrismaStore::safeSerial(const std::string& serial) {
    std::string s;
    for (char c : serial)
        if (std::isalnum(static_cast<unsigned char>(c))) s.push_back(c);
    return s.empty() ? "unknown" : s;
}

std::string PrismaStore::machineDir(const std::string& serial) const {
    return (fs::path(root()) / safeSerial(serial)).string();
}

std::string PrismaStore::stamp(long long epoch) {
    const std::tm tm = localTm(epoch);
    char b[32];
    std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tm);
    return b;
}

std::string PrismaStore::sleepDay(long long epoch) {
    const std::tm tm = localTm(epoch - 12 * 3600);
    char b[16];
    std::strftime(b, sizeof b, "%Y-%m-%d", &tm);
    return b;
}

PrismaStore::State PrismaStore::load() const {
    State st;
    std::ifstream in(jsonPath());
    if (!in) return st;
    Json::Value j;
    Json::CharReaderBuilder b;
    std::string errs;
    if (!Json::parseFromStream(b, in, &j, &errs) || !j.isObject()) {
        std::cerr << kTag << jsonPath() << " is not readable JSON (" << errs << "); starting unpaired" << std::endl;
        return st;
    }
    if (j["paired"].isObject()) {
        const Json::Value& p = j["paired"];
        Paired pr;
        pr.address = p["address"].asString();
        pr.name = p["name"].asString();
        pr.id = p["id"].asString();
        pr.paired_at = p["paired_at"].asInt64();
        pr.serial = p["serial"].asString();
        pr.key_pem = p["key_pem"].asString();
        st.paired = pr;
    }
    const Json::Value& ms = j["machines"];
    if (ms.isObject()) {
        for (const auto& serial : ms.getMemberNames()) {
            const Json::Value& m = ms[serial];
            Machine mc;
            mc.serial = serial;
            mc.device_type = m["device_type"].asString();
            mc.extended_type = m["extended_type"].asString();
            mc.model_name = m["model_name"].asString();
            mc.product_code = m["product_code"].asString();
            mc.firmware = m["firmware"].asString();
            mc.firmware_before = m["firmware_before"].asString();
            mc.firmware_changed_at = m["firmware_changed_at"].asInt64();
            mc.last_read_at = m["last_read_at"].asInt64();
            mc.last_attempt_at = m["last_attempt_at"].asInt64();
            mc.last_files = m["last_files"].asInt();
            mc.last_error = m["last_error"].asString();
            st.machines[serial] = mc;
        }
    }
    return st;
}

bool PrismaStore::save(const State& s) const {
    Json::Value j(Json::objectValue);
    if (s.paired) {
        Json::Value& p = j["paired"];
        p["address"] = s.paired->address;
        p["name"] = s.paired->name;
        p["id"] = s.paired->id;
        p["paired_at"] = static_cast<Json::Int64>(s.paired->paired_at);
        p["serial"] = s.paired->serial;
        p["key_pem"] = s.paired->key_pem;
    }
    j["machines"] = Json::Value(Json::objectValue);
    for (const auto& [serial, m] : s.machines) {
        Json::Value& o = j["machines"][serial];
        o["device_type"] = m.device_type;
        o["extended_type"] = m.extended_type;
        o["model_name"] = m.model_name;
        o["product_code"] = m.product_code;
        o["firmware"] = m.firmware;
        o["firmware_before"] = m.firmware_before;
        o["firmware_changed_at"] = static_cast<Json::Int64>(m.firmware_changed_at);
        o["last_read_at"] = static_cast<Json::Int64>(m.last_read_at);
        o["last_attempt_at"] = static_cast<Json::Int64>(m.last_attempt_at);
        o["last_files"] = m.last_files;
        o["last_error"] = m.last_error;
    }
    Json::StreamWriterBuilder w;
    w["indentation"] = " ";
    return writeAtomic(jsonPath(), Json::writeString(w, j) + "\n", true);
}

void PrismaStore::noteIdentity(State& s, const prisma::Identity& id) {
    if (id.serial.empty()) return;
    auto& m = s.machines[id.serial];
    m.serial = id.serial;
    if (!id.device_type.empty()) m.device_type = id.device_type;
    if (!id.extended_type.empty()) m.extended_type = id.extended_type;
    if (!id.model_name.empty()) m.model_name = id.model_name;
    if (!id.product_code.empty()) m.product_code = id.product_code;
}

bool PrismaStore::noteFirmware(const std::string& serial, const std::string& firmware, long long now) const {
    if (serial.empty() || firmware.empty()) return false;
    auto st = load();
    auto& m = st.machines[serial];
    m.serial = serial;
    if (m.firmware == firmware) return true;
    if (!m.firmware.empty()) {
        std::cout << kTag << serial << " now reports firmware " << firmware << " (was " << m.firmware << ")"
                  << std::endl;
        m.firmware_before = m.firmware;
        m.firmware_changed_at = now;
    }
    m.firmware = firmware;
    return save(st);
}

bool PrismaStore::writeAtomic(const std::string& path, const std::string& bytes, bool private_file) const {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const fs::path tmp = fs::path(path).string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::cerr << kTag << "cannot write " << tmp.string() << std::endl;
            return false;
        }
        // The private file is closed to others before anything goes in it.
        if (private_file)
            fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            std::cerr << kTag << "write failed: " << tmp.string() << std::endl;
            return false;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        // Windows will not rename over an existing file.
        fs::remove(path, ec);
        fs::rename(tmp, path, ec);
    }
    if (ec) {
        std::cerr << kTag << "cannot replace " << path << ": " << ec.message() << std::endl;
        return false;
    }
    return true;
}

std::string PrismaStore::writeRaw(const std::string& serial, const std::string& name, const prisma::Bytes& payload,
                                  long long at) const {
    std::string safe_name;
    for (char c : name)
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') safe_name.push_back(c);
    const std::string file = stamp(at) + "-" + safe_name + ".txt";
    const fs::path full = fs::path(machineDir(serial)) / "raw" / file;
    if (!writeAtomic(full.string(), std::string(payload.begin(), payload.end()), false)) return "";
    return (fs::path("prisma") / safeSerial(serial) / "raw" / file).generic_string();
}

// ── live runs ──────────────────────────────────────────────────────────────

std::string PrismaStore::runPath(const std::string& serial, long long start) const {
    return (fs::path(machineDir(serial)) / "live" / (stamp(start) + ".csv")).string();
}

bool PrismaStore::appendLine(const std::string& path, const std::string& line) const {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::app | std::ios::binary);
    if (!out) return false;
    out << line << "\n";
    return static_cast<bool>(out);
}

bool PrismaStore::runStarted(const std::string& serial, long long start) const {
    const std::string p = runPath(serial, start);
    std::error_code ec;
    if (fs::exists(p, ec)) return true;
    return appendLine(p, "# start," + std::to_string(start)) && appendLine(p, kRunHeader);
}

bool PrismaStore::runSample(const std::string& serial, long long start, const Sample& s) const {
    const auto& v = s.v;
    std::string soft;
    if (v.soft_start_running) soft = *v.soft_start_running ? "1" : "0";
    std::ostringstream line;
    line << s.t << "," << opt(v.mask_level) << "," << opt(v.soft_start_remaining) << "," << soft << ","
         << opt(v.leak) << "," << opt(v.breath_phase) << "," << opt(v.breath_rate) << ","
         << (v.pressure_hpa ? std::to_string(static_cast<long long>(*v.pressure_hpa * 100.0 + 0.5)) : "");
    return appendLine(runPath(serial, start), line.str());
}

bool PrismaStore::runEnded(const std::string& serial, long long start, long long end, const std::string& by) const {
    return appendLine(runPath(serial, start), "# end," + std::to_string(end) + "," + by);
}

std::vector<PrismaStore::Run> PrismaStore::runs(const std::string& serial, const std::string& sleep_day) const {
    std::vector<Run> out;
    const fs::path dir = fs::path(machineDir(serial)) / "live";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".csv") continue;
        std::ifstream in(e.path());
        Run r;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("# start,", 0) == 0) {
                r.start = static_cast<long long>(num(line.substr(8)).value_or(0));
                continue;
            }
            if (line.rfind("# end,", 0) == 0) {
                const auto f = split(line.substr(6), ',');
                r.end = static_cast<long long>(num(f[0]).value_or(0));
                r.ended_by = f.size() > 1 ? f[1] : "";
                continue;
            }
            if (line.empty() || line == kRunHeader) continue;
            const auto f = split(line, ',');
            if (f.size() != 8) continue;
            Sample s;
            s.t = static_cast<long long>(num(f[0]).value_or(0));
            if (auto x = num(f[1])) s.v.mask_level = static_cast<int>(*x);
            if (auto x = num(f[2])) s.v.soft_start_remaining = static_cast<int>(*x);
            if (auto x = num(f[3])) s.v.soft_start_running = *x != 0;
            s.v.leak = num(f[4]);
            if (auto x = num(f[5])) s.v.breath_phase = static_cast<int>(*x);
            s.v.breath_rate = num(f[6]);
            if (auto x = num(f[7])) s.v.pressure_hpa = *x / 100.0;
            if (s.t > 0) r.samples.push_back(s);
        }
        if (r.start > 0 && sleepDay(r.start) == sleep_day) out.push_back(std::move(r));
    }
    std::sort(out.begin(), out.end(), [](const Run& a, const Run& b) { return a.start < b.start; });
    return out;
}

// ── nights ─────────────────────────────────────────────────────────────────

bool PrismaStore::writeNight(const std::string& serial, const Json::Value& night) const {
    const std::string day = night["sleep_day"].asString();
    if (day.size() != 10) return false;
    Json::StreamWriterBuilder w;
    w["indentation"] = " ";
    return writeAtomic((fs::path(machineDir(serial)) / "nights" / (day + ".json")).string(),
                       Json::writeString(w, night) + "\n", false);
}

bool PrismaStore::writeStatistics(const std::string& serial, const std::string& sleep_day,
                                  const Json::Value& day) const {
    if (sleep_day.size() != 10) return false;
    Json::StreamWriterBuilder w;
    w["indentation"] = " ";
    return writeAtomic((fs::path(machineDir(serial)) / "stats" / (sleep_day + ".json")).string(),
                       Json::writeString(w, day) + "\n", false);
}

Json::Value PrismaStore::statistics(const std::string& serial, const std::string& sleep_day) const {
    if (sleep_day.size() != 10) return Json::Value(Json::nullValue);
    std::ifstream in(fs::path(machineDir(serial)) / "stats" / (sleep_day + ".json"));
    if (!in) return Json::Value(Json::nullValue);
    Json::Value j;
    Json::CharReaderBuilder b;
    std::string errs;
    if (!Json::parseFromStream(b, in, &j, &errs) || !j.isObject()) return Json::Value(Json::nullValue);
    return j;
}

std::vector<std::string> PrismaStore::serials() const {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::is_directory(root(), ec)) return out;
    for (const auto& e : fs::directory_iterator(root(), ec))
        if (e.is_directory()) out.push_back(e.path().filename().string());
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<Json::Value> PrismaStore::nights(int limit) const {
    std::vector<std::pair<std::string, fs::path>> files;
    for (const auto& serial : serials()) {
        const fs::path dir = fs::path(root()) / serial / "nights";
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.is_regular_file() && e.path().extension() == ".json")
                files.emplace_back(e.path().stem().string(), e.path());
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<Json::Value> out;
    for (const auto& [day, path] : files) {
        if (limit >= 0 && static_cast<int>(out.size()) >= limit) break;
        std::ifstream in(path);
        Json::Value j;
        Json::CharReaderBuilder b;
        std::string errs;
        if (Json::parseFromStream(b, in, &j, &errs) && j.isObject()) out.push_back(j);
    }
    return out;
}

}  // namespace hms_cpap
