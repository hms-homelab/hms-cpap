#include "health/HealthFeed.h"

#include "services/CpapDashStream.h"
#include "services/O2RingSource.h"
#include "utils/AppConfig.h"
#include "utils/DataDirMove.h"

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef PSAPI_VERSION
    #define PSAPI_VERSION 2   // GetProcessMemoryInfo from kernel32, no psapi.lib
  #endif
  #include <windows.h>
  #include <psapi.h>
#elif defined(__APPLE__)
  #include <mach/mach.h>
#else
  #include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace hms_cpap::health::feed {

namespace {

std::string readSmallFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::string trimmed(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

// The Sleep Bridge whose card the install reads: the bridge folder the local
// folder is, or else the first bridge folder holding a card (sourceKind's rule).
std::string bridgeBehind(const std::string& data_dir, const std::string& local_dir) {
    std::error_code ec;
    const fs::path base = fs::path(data_dir) / "sleepbridge";
    if (!local_dir.empty()) {
        const fs::path b = fs::weakly_canonical(base, ec);
        const fs::path l = fs::weakly_canonical(fs::path(local_dir), ec);
        const auto rel = l.lexically_relative(b);
        if (!ec && !rel.empty() && *rel.begin() != ".." && rel != ".") return rel.begin()->string();
    }
    std::vector<std::string> senders;
    if (fs::is_directory(base, ec)) {
        for (const auto& e : fs::directory_iterator(base, ec)) {
            const auto name = e.path().filename().string();
            if (!e.is_directory(ec) || name.empty() || name[0] == '.') continue;
            if (fs::exists(e.path() / "DATALOG", ec) || fs::exists(e.path() / "STR.edf", ec) ||
                fs::exists(e.path() / "P-SERIES", ec))
                senders.push_back(name);
        }
    }
    std::sort(senders.begin(), senders.end());
    return senders.empty() ? std::string() : senders.front();
}

// The MQTT client's callbacks, as its log says them (hms-shared mqtt_client.cpp:
// "MQTT: connected (...)", "MQTT: connection lost: ...", and connect()'s
// "connected to", "connection failed", "connection pending").
class MqttWatch : public spdlog::sinks::base_sink<std::mutex> {
public:
    explicit MqttWatch(Health& h) : h_(h) {}

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        const std::string line(msg.payload.data(), msg.payload.size());
        if (const auto c = mqttLine(line)) h_.mqttConnected(*c);
    }
    void flush_() override {}

private:
    Health& h_;
};

}  // namespace

long long parseCgroupLimit(const std::string& text) {
    const std::string t = trimmed(text);
    if (t.empty() || t == "max") return -1;
    try {
        const long long v = std::stoll(t);
        // cgroup v1 says "no limit" as a page-rounded LLONG_MAX.
        if (v <= 0 || v >= (1LL << 60)) return -1;
        return v;
    } catch (...) {
        return -1;
    }
}

long long residentBytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return static_cast<long long>(pmc.WorkingSetSize);
    return -1;
#elif defined(__APPLE__)
    mach_task_basic_info info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) ==
        KERN_SUCCESS)
        return static_cast<long long>(info.resident_size);
    return -1;
#else
    // statm: size resident shared ... in pages.
    std::istringstream in(readSmallFile("/proc/self/statm"));
    long long size = 0, resident = 0;
    if (!(in >> size >> resident)) return -1;
    const long page = sysconf(_SC_PAGESIZE);
    return page > 0 ? resident * page : -1;
#endif
}

long long memoryLimitBytes() {
#if defined(__linux__)
    // cgroup v2: this process's own group ("0::/<path>"), then the
    // container's root; v1 last.
    std::istringstream groups(readSmallFile("/proc/self/cgroup"));
    std::string line;
    while (std::getline(groups, line)) {
        if (line.rfind("0::", 0) != 0) continue;
        const std::string path = trimmed(line.substr(3));
        if (path.empty() || path == "/") break;
        const std::string own = readSmallFile("/sys/fs/cgroup" + path + "/memory.max");
        if (!own.empty()) return parseCgroupLimit(own);
        break;
    }
    const std::string root = readSmallFile("/sys/fs/cgroup/memory.max");
    if (!root.empty()) return parseCgroupLimit(root);
    return parseCgroupLimit(readSmallFile("/sys/fs/cgroup/memory/memory.limit_in_bytes"));
#else
    return -1;
#endif
}

Readers readersFor(const std::string& data_dir, std::function<std::optional<Night>()> night) {
    Readers r;
    r.space = [data_dir]() -> std::optional<Readers::Space> {
        std::error_code ec;
        const auto s = fs::space(data_dir, ec);
        if (ec) return std::nullopt;
        Readers::Space out;
        out.free_bytes  = static_cast<long long>(s.available);
        out.total_bytes = static_cast<long long>(s.capacity);
        return out;
    };
    r.memory = []() -> std::optional<Readers::Memory> {
        Readers::Memory m;
        m.resident_bytes = residentBytes();
        m.limit_bytes    = memoryLimitBytes();
        return m;
    };
    r.night = std::move(night);
    return r;
}

std::optional<Night> nightOfSessionsRow(const Json::Value& row) {
    if (!row.isObject()) return std::nullopt;
    std::string day = row.get("sleep_day", "").asString().substr(0, 10);
    if (day.size() != 10 || day[4] != '-' || day[7] != '-') return std::nullopt;
    Night n;
    n.day = day;
    const std::string state = row.get("night_state", "").asString();
    n.state = state == "live" || state == "partial" ? state : "complete";
    return n;
}

SourceFacts sourceFacts(const AppConfig& c, const std::string& data_dir, bool bluetooth_compiled) {
    SourceFacts f;
    const bool bluetooth = c.airsense11_ble.enabled || c.ds2_ble.enabled || c.airsense11.enabled;
    const std::string local = c.transport == "local" ? c.local_dir : std::string();
    // The hello's word, by the hello's own rule.
    f.kind      = cdstream::sourceKind(bluetooth, c.sleep_bridge.enabled, data_dir, local);
    f.transport = c.transport;
    f.format    = c.format;
    if (f.kind == "ble") {
        if (c.airsense11_ble.enabled) {
            f.via = Via{"as11_ble", c.airsense11_ble.paired_serial.empty() ? std::string("as11_ble")
                                                                            : c.airsense11_ble.paired_serial};
            f.bluetooth_compiled = bluetooth_compiled;
        } else if (c.ds2_ble.enabled) {
            f.via = Via{"ds2_ble", "ds2_ble"};
            f.bluetooth_compiled = bluetooth_compiled;
        } else {
            // The machine's Bluetooth read through a Mule & Miner: no
            // Bluetooth here.
            f.via = Via{"mule", "mule"};
        }
    } else if (f.kind == "bridge") {
        const std::string sender = bridgeBehind(data_dir, local);
        if (!sender.empty()) f.via = Via{"sleepbridge", sender};
    }
    return f;
}

std::vector<DeviceSpec> configuredDevices(const AppConfig& c, bool bluetooth_compiled) {
    std::vector<DeviceSpec> out;
    if (c.transport == "ezshare" || c.transport == "flashair") out.push_back({c.transport, "card", false});
    if (o2RingNamedInSettings(o2RingChoiceOf(c.o2ring.source, c.o2ring.enabled, c.o2ring.mode, c.o2ring.mule_url)))
        out.push_back({"o2ring", "o2ring", c.o2ring.mode == "ble" && !bluetooth_compiled});
    if (c.airsense11_ble.enabled)
        out.push_back({"as11_ble",
                       c.airsense11_ble.paired_serial.empty() ? std::string("as11_ble") : c.airsense11_ble.paired_serial,
                       !bluetooth_compiled});
    if (c.ds2_ble.enabled) out.push_back({"ds2_ble", "ds2_ble", !bluetooth_compiled});
    if (c.prisma_ble.enabled) out.push_back({"prisma_ble", "prisma_ble", !bluetooth_compiled});   // SDD-085
    if (c.garmin.enabled) out.push_back({"garmin", "garmin", false});
    return out;
}

void configure(Health& h, const AppConfig& c, const std::string& data_dir, bool bluetooth_compiled) {
    h.sourceIs(sourceFacts(c, data_dir, bluetooth_compiled));
    h.mqttUse(c.mqtt.enabled);
    // cpapdash-sleephq SDD-005 D2: this install uploads its nights to SleepHQ
    // itself exactly when the export would (SleepHqExportService: connected,
    // with automatic upload on), so CpapDash leaves those nights to it.
    h.sleephqSends(c.sleephq.enabled && !c.sleephq.client_id.empty() &&
                   c.sleephq.auto_on_session);
    h.configuredDevices(configuredDevices(c, bluetooth_compiled));
    h.storageFallback(datamove::fallbackFromEnv(data_dir).has_value());
    h.storageEvent();
}

std::string installKind(bool add_on, bool containerised, bool desktop_supervised) {
    if (add_on) return "ha_addon";
    if (containerised) return "docker";
    if (desktop_supervised) return "desktop";
    return "native";
}

std::optional<bool> mqttLine(const std::string& line) {
    if (line.rfind("MQTT: connected (", 0) == 0 || line.rfind("MQTT: connected to ", 0) == 0) return true;
    if (line.rfind("MQTT: connection lost", 0) == 0 || line.rfind("MQTT: connection failed", 0) == 0 ||
        line.rfind("MQTT: connection pending", 0) == 0)
        return false;
    return std::nullopt;
}

void watchMqtt() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto logger = spdlog::default_logger();
        if (logger) logger->sinks().push_back(std::make_shared<MqttWatch>(model()));
    });
}

}  // namespace hms_cpap::health::feed
