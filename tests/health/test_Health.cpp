// SDD-084: how hms-cpap is, and how each device it reads is, in one model.
//
// The model on a clock the test moves: each event moves only its part, the
// roll-up, `since` only on a change, the reasons a fixed list. Its three
// projections: the cloud's a subset of the details', the 13.1 fixture, nothing
// of section 4.3 in any of them, GET /health compact with today's keys and the
// version the Pi updater greps, 200 with the database stopped. The engines
// telling it (a failure branch and the next success), and both routes
// answering while a test holds the engine's own mutex for 10 s, on SQLite,
// MySQL and PostgreSQL. The services telling it (a Sleep Bridge's and a Mule &
// Miner's hello and close, a card file written, a failed write), and the MQTT
// client's callbacks.
//
// Every value is made up: no real night, no real device, no real account.

#include <gtest/gtest.h>

#include "TestBroker.h"
#include "database/SQLiteDatabase.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/DatabaseService.h"
#endif
#include "health/Health.h"
#include "health/HealthFeed.h"
#include "mqtt_client.h"
#include "mule/MuleService.h"
#include "services/As11NightWriter.h"
#include "services/CardFileFeed.h"
#include "services/CpapDashStream.h"
#include "services/SetupService.h"
#include "sleepbridge/BatchStore.h"
#include "sleepbridge/Conversation.h"
#include "sleepbridge/SleepBridgeService.h"
#include "sleepbridge/SleepBridgeTestUtil.h"
#include "utils/AppConfig.h"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace hms_cpap;
using health::Status;
namespace fs = std::filesystem;

namespace {

constexpr long long kGiB = 1LL << 30;
constexpr long long kMiB = 1LL << 20;

// Days since 1970-01-01 of a civil date (proleptic Gregorian).
long long daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097LL + static_cast<long long>(doe) - 719468;
}

long long utc(int y, unsigned mo, unsigned d, int h, int mi, int s) {
    return daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
}

const long long kT0 = utc(2026, 11, 18, 3, 0, 0);

// A clock the test moves.
struct Clock {
    std::atomic<long long> t{kT0};
    health::Health::Clock fn() {
        return [this] { return t.load(); };
    }
};

Json::Value parse(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::istringstream in(s);
    std::string errs;
    EXPECT_TRUE(Json::parseFromStream(rb, in, &v, &errs)) << errs << " in " << s;
    return v;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

// How many keys named [key] [v] holds, at any depth.
int keysNamed(const Json::Value& v, const std::string& key) {
    int n = 0;
    if (v.isObject()) {
        for (const auto& k : v.getMemberNames()) {
            if (k == key) ++n;
            n += keysNamed(v[k], key);
        }
    } else if (v.isArray()) {
        for (const auto& e : v) n += keysNamed(e, key);
    }
    return n;
}

fs::path scratch(const std::string& name) {
    const fs::path p = fs::temp_directory_path() /
                       ("health_" + name + "_" +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(p);
    return p;
}

// The process's model, as a start finds it, for a test that drives a real
// engine or service (they tell this one).
health::Health& freshModel() {
    auto& m = health::model();
    m.reset();
    m.clearListeners();
    m.setClock({});
    return m;
}

const std::vector<std::string> kPartNames = {"database", "storage", "memory", "mqtt", "cloud", "source", "devices"};

const health::Part& partOf(const health::Snapshot& s, const std::string& name) {
    if (name == "database") return s.database;
    if (name == "storage") return s.storage;
    if (name == "memory") return s.memory;
    if (name == "mqtt") return s.mqtt;
    if (name == "cloud") return s.cloud;
    if (name == "source") return s.source;
    return s.devices;
}

// A copy: a snapshot is a value, gone at the end of the statement that took it.
std::optional<health::Device> deviceOf(const health::Snapshot& s, const std::string& kind) {
    for (const auto& d : s.device_list)
        if (d.kind == kind) return d;
    return std::nullopt;
}

}  // namespace

// ── the model ────────────────────────────────────────────────────────────────

TEST(Health, AStartKnowsNothingYetAndRollsUpOk) {
    Clock c;
    health::Health h(c.fn());
    h.start({"7.4.0", "linux-x64", "native"});
    const auto s = h.snapshot();
    for (const auto& p : {"database", "storage", "memory", "mqtt", "cloud", "source"})
        EXPECT_EQ(partOf(s, p).status, Status::Unknown) << p;
    EXPECT_EQ(s.devices.status, Status::Ok) << "no device, nothing away";
    EXPECT_EQ(health::rollUp(s), Status::Ok) << "unknown is not degraded";
    EXPECT_EQ(s.started_at, kT0);
    EXPECT_TRUE(s.device_list.empty());
    EXPECT_FALSE(s.night.has_value());
}

TEST(Health, EachEventMovesOnlyItsPart) {
    struct Case {
        const char* name;
        std::function<void(health::Health&)> prepare;
        std::function<void(health::Health&)> event;
        std::string part;
    };
    const std::vector<Case> cases = {
        {"a query answered", {}, [](health::Health& h) { h.databaseAnswered(); }, "database"},
        {"a query failed", {}, [](health::Health& h) { h.databaseFailed(); }, "database"},
        {"the space read", {}, [](health::Health& h) { h.storageSpace(10 * kGiB, 100 * kGiB); }, "storage"},
        {"a write failed", {}, [](health::Health& h) { h.storageWrite(false); }, "storage"},
        {"the fallback folder", {}, [](health::Health& h) { h.storageFallback(true); }, "storage"},
        {"the memory read", {}, [](health::Health& h) { h.memoryUse(100 * kMiB, -1); }, "memory"},
        {"MQTT off", {}, [](health::Health& h) { h.mqttUse(false); }, "mqtt"},
        {"MQTT connected", [](health::Health& h) { h.mqttUse(true); },
         [](health::Health& h) { h.mqttConnected(true); }, "mqtt"},
        {"the stream connected", {}, [](health::Health& h) { h.cloudState("connected", 0); }, "cloud"},
        {"the card answered", [](health::Health& h) { h.sourceIs({"ezshare", "ezshare", "resmed", {}, true}); },
         [](health::Health& h) { h.cardAnswered(true, "OK"); }, "source"},
        {"SDD-010's check", [](health::Health& h) { h.sourceIs({"ezshare", "local", "resmed", {}, true}); },
         [](health::Health& h) { h.folderChecked(false); }, "source"},
        {"a bridge away", {}, [](health::Health& h) { h.deviceAway("sleepbridge", "TAP-S3-00000001"); }, "devices"},
        {"a night", {}, [](health::Health& h) { h.night(health::Night{"2026-11-17", "live"}); }, ""},
        {"the update check", {}, [](health::Health& h) { h.latestRelease("7.4.1"); }, ""},
    };
    for (const auto& k : cases) {
        Clock c;
        health::Health h(c.fn());
        h.start({"7.4.0", "linux-x64", "native"});
        if (k.prepare) k.prepare(h);
        const auto before = h.snapshot();
        c.t += 5;
        k.event(h);
        const auto after = h.snapshot();
        for (const auto& p : kPartNames) {
            const bool moved = partOf(before, p).status != partOf(after, p).status ||
                               partOf(before, p).reason != partOf(after, p).reason;
            EXPECT_EQ(moved, p == k.part) << k.name << ": " << p;
        }
    }
}

TEST(Health, TheRollUpIsFailOverDegradedOverOk) {
    Clock c;
    health::Health h(c.fn());
    h.start({"7.4.0", "linux-x64", "native"});
    h.databaseAnswered();
    h.storageSpace(50 * kGiB, 100 * kGiB);
    h.memoryUse(100 * kMiB, -1);
    h.mqttUse(false);
    h.cloudState("off", 0);
    EXPECT_EQ(health::rollUp(h.snapshot()), Status::Ok) << "off counts for nothing";
    h.mqttUse(true);
    h.mqttConnected(false);
    EXPECT_EQ(health::rollUp(h.snapshot()), Status::Degraded);
    h.databaseFailed();
    EXPECT_EQ(health::rollUp(h.snapshot()), Status::Fail) << "fail over degraded";
    h.databaseAnswered();
    h.storageSpace(100 * kMiB, 100 * kGiB);
    EXPECT_EQ(health::rollUp(h.snapshot()), Status::Fail) << "storage can fail too";
    h.storageSpace(50 * kGiB, 100 * kGiB);
    h.mqttConnected(true);
    EXPECT_EQ(health::rollUp(h.snapshot()), Status::Ok);
    // The cloud's own roll-up leaves the cloud part out: the cloud knows its socket.
    h.cloudState("unreachable", 0);
    EXPECT_EQ(health::rollUp(h.snapshot()), Status::Degraded);
    EXPECT_EQ(health::cloudRollUp(h.snapshot()), Status::Ok);
    // A device away counts in both.
    h.deviceAway("mule", "FE-C3-00000001");
    EXPECT_EQ(health::cloudRollUp(h.snapshot()), Status::Degraded);
}

TEST(Health, SinceMovesOnlyOnAStatusChange) {
    Clock c;
    health::Health h(c.fn());
    h.start({"7.4.0", "linux-x64", "native"});
    const long long t1 = c.t;
    h.databaseAnswered();
    c.t += 10;
    h.databaseAnswered();
    EXPECT_EQ(h.snapshot().database.since, t1) << "the same status: since stays";
    c.t += 10;
    const long long t3 = c.t;
    h.databaseFailed();
    c.t += 10;
    h.databaseFailed();
    EXPECT_EQ(h.snapshot().database.since, t3);
    EXPECT_EQ(h.snapshot().database.reason, "not_answering");

    // Storage: a new reason under the same status is not a new since.
    c.t += 10;
    const long long t5 = c.t;
    h.storageSpace(1 * kGiB, 100 * kGiB);
    EXPECT_EQ(h.snapshot().storage.status, Status::Degraded);
    EXPECT_EQ(h.snapshot().storage.reason, "low_space");
    c.t += 10;
    h.storageFallback(true);
    c.t += 10;
    h.storageSpace(10 * kGiB, 100 * kGiB);
    EXPECT_EQ(h.snapshot().storage.reason, "data_dir_fallback");
    EXPECT_EQ(h.snapshot().storage.since, t5);

    // A device: since and last_heard move with its presence only.
    c.t += 10;
    const long long t8 = c.t;
    h.deviceHeard("sleepbridge", "TAP-S3-00000001", "1.0.0");
    c.t += 10;
    h.deviceHeard("sleepbridge", "TAP-S3-00000001", "1.0.0");
    auto d = *deviceOf(h.snapshot(), "sleepbridge");
    EXPECT_EQ(d.since, t8);
    EXPECT_EQ(d.last_heard, 0);
    c.t += 10;
    const long long t10 = c.t;
    h.deviceAway("sleepbridge", "TAP-S3-00000001");
    c.t += 10;
    h.deviceAway("sleepbridge", "TAP-S3-00000001");
    d = *deviceOf(h.snapshot(), "sleepbridge");
    EXPECT_EQ(d.since, t10);
    EXPECT_EQ(d.last_heard, t10) << "the moment it went";
}

TEST(Health, StorageTakesD15sNumbers) {
    Clock c;
    health::Health h(c.fn());
    h.storageSpace(150 * kMiB, 100 * kGiB);
    EXPECT_EQ(h.snapshot().storage.status, Status::Fail);
    EXPECT_EQ(h.snapshot().storage.reason, "no_space") << "under 200 MB";
    h.storageSpace(1 * kGiB, 100 * kGiB);
    EXPECT_EQ(h.snapshot().storage.reason, "low_space") << "under 2 GB";
    h.storageSpace(3 * kGiB, 100 * kGiB);
    EXPECT_EQ(h.snapshot().storage.status, Status::Degraded) << "under 5%";
    EXPECT_EQ(h.snapshot().storage.reason, "low_space");
    h.storageSpace(6 * kGiB, 100 * kGiB);
    EXPECT_EQ(h.snapshot().storage.status, Status::Ok);
    EXPECT_EQ(h.snapshot().free_mb, 6 * 1024);
    h.storageWrite(false);
    EXPECT_EQ(h.snapshot().storage.status, Status::Fail);
    EXPECT_EQ(h.snapshot().storage.reason, "not_writable");
    h.storageWrite(true);
    EXPECT_EQ(h.snapshot().storage.status, Status::Ok) << "until a write succeeds";
    h.storageFallback(true);
    EXPECT_EQ(h.snapshot().storage.status, Status::Degraded);
    EXPECT_EQ(h.snapshot().storage.reason, "data_dir_fallback");
}

TEST(Health, MemoryIsDegradedOver85PercentOfAKnownLimitAndNeverFails) {
    Clock c;
    health::Health h(c.fn());
    h.memoryUse(900 * kMiB, 1000 * kMiB);
    EXPECT_EQ(h.snapshot().memory.status, Status::Degraded);
    EXPECT_EQ(h.snapshot().memory.reason, "near_limit");
    EXPECT_EQ(h.snapshot().limit_mb, 1000);
    h.memoryUse(800 * kMiB, 1000 * kMiB);
    EXPECT_EQ(h.snapshot().memory.status, Status::Ok);
    h.memoryUse(64 * kGiB, -1);
    EXPECT_EQ(h.snapshot().memory.status, Status::Ok) << "no limit known: never near it";
    EXPECT_EQ(h.snapshot().limit_mb, -1);
}

TEST(Health, MqttIsOffUntilOnThenFollowsTheClientsCallbacks) {
    Clock c;
    health::Health h(c.fn());
    h.mqttUse(false);
    EXPECT_EQ(h.snapshot().mqtt.status, Status::Off);
    h.mqttConnected(false);
    EXPECT_EQ(h.snapshot().mqtt.status, Status::Off) << "a client's word while off is not MQTT's";
    h.mqttUse(true);
    EXPECT_EQ(h.snapshot().mqtt.status, Status::Unknown);
    h.mqttConnected(true);
    EXPECT_EQ(h.snapshot().mqtt.status, Status::Ok);
    h.mqttConnected(false);
    EXPECT_EQ(h.snapshot().mqtt.status, Status::Degraded);
    EXPECT_EQ(h.snapshot().mqtt.reason, "not_connected");
}

TEST(Health, TheCloudPartIsTheStreamsStateAndTellsNobody) {
    Clock c;
    health::Health h(c.fn());
    int told = 0;
    h.listen([&] { ++told; });
    h.cloudState("connected", 3);
    EXPECT_EQ(h.snapshot().cloud.status, Status::Ok);
    EXPECT_EQ(h.snapshot().cloud_queued, 3);
    for (const char* w : {"unreachable", "refused", "revoked", "closed"}) {
        h.cloudState(w, 0);
        EXPECT_EQ(h.snapshot().cloud.status, Status::Degraded) << w;
        EXPECT_EQ(h.snapshot().cloud.reason, w);
    }
    h.cloudState("connecting", 0);
    EXPECT_EQ(h.snapshot().cloud.status, Status::Degraded) << "on its way: the part stays";
    EXPECT_EQ(h.snapshot().cloud_state, "connecting");
    for (const char* w : {"off", "no_token", "unavailable"}) {
        h.cloudState(w, 0);
        EXPECT_EQ(h.snapshot().cloud.status, Status::Off) << w;
    }
    EXPECT_EQ(told, 0) << "the cloud is not told what it knows of its own socket";
}

TEST(Health, TheSourceSaysWhatIsWrongWithIt) {
    Clock c;
    health::Health h(c.fn());
    h.sourceIs({"ezshare", "ezshare", "resmed", {}, true});
    EXPECT_EQ(h.snapshot().source.status, Status::Unknown) << "until a collection says";
    h.cardAnswered(true, "OK");
    EXPECT_EQ(h.snapshot().source.status, Status::Ok);
    const std::vector<std::pair<std::string, std::string>> words = {
        {"Not answering", "not_answering"},
        {"Not answering for 1 h", "not_answering_1h"},
        {"Not answering for 12 h", "not_answering_12h"}};
    for (const auto& [said, reason] : words) {
        h.cardAnswered(false, said);
        EXPECT_EQ(h.snapshot().source.status, Status::Degraded) << said;
        EXPECT_EQ(h.snapshot().source.reason, reason);
    }
    // A local folder: SDD-010's check.
    h.sourceIs({"ezshare", "local", "resmed", {}, true});
    EXPECT_EQ(h.snapshot().source.status, Status::Unknown) << "another source forgets the old one's words";
    h.folderChecked(false);
    EXPECT_EQ(h.snapshot().source.reason, "folder_problem");
    h.folderChecked(true);
    EXPECT_EQ(h.snapshot().source.status, Status::Ok);
    // A machine read over Bluetooth.
    h.sourceIs({"ble", "ezshare", "resmed", health::Via{"as11_ble", "as11_ble"}, false});
    EXPECT_EQ(h.snapshot().source.reason, "not_compiled");
    h.sourceIs({"ble", "ezshare", "resmed", health::Via{"as11_ble", "as11_ble"}, true});
    EXPECT_EQ(h.snapshot().source.status, Status::Unknown);
    h.bluetoothPaired(false);
    EXPECT_EQ(h.snapshot().source.reason, "not_paired");
    h.bluetoothPaired(true);
    EXPECT_EQ(h.snapshot().source.status, Status::Ok);
}

TEST(Health, AnAlwaysOnDeviceAwayIsDegradedAndAnOnDemandOneIsNot) {
    Clock c;
    health::Health h(c.fn());
    for (const char* kind : {"sleepbridge", "mule"}) {
        h.deviceAway(kind, std::string(kind) + "-1");
        const auto d = deviceOf(h.snapshot(), kind);
        ASSERT_TRUE(d);
        EXPECT_EQ(d->status(), Status::Degraded) << kind;
        EXPECT_EQ(d->reason(), "away");
    }
    h.sourceIs({"ezshare", "ezshare", "resmed", {}, true});
    h.cardAnswered(false, "Not answering");
    const auto card = deviceOf(h.snapshot(), "ezshare");
    ASSERT_TRUE(card);
    EXPECT_EQ(card->id, "card");
    EXPECT_EQ(card->reason(), "away");
    for (const char* kind : {"o2ring", "as11_ble", "ds2_ble"}) {
        h.deviceAway(kind, kind);
        const auto d = deviceOf(h.snapshot(), kind);
        ASSERT_TRUE(d);
        EXPECT_EQ(d->present, "no");
        EXPECT_EQ(d->status(), Status::Ok) << kind << " is read on demand";
    }
    h.configuredDevices({{"ezshare", "card", false}, {"garmin", "garmin", false}});
    h.garminSignedIn(false);
    EXPECT_EQ(deviceOf(h.snapshot(), "garmin")->reason(), "signed_out");
    h.garminSignedIn(true);
    EXPECT_EQ(deviceOf(h.snapshot(), "garmin")->status(), Status::Ok);
    EXPECT_EQ(deviceOf(h.snapshot(), "garmin")->present, "yes");
    EXPECT_FALSE(deviceOf(h.snapshot(), "o2ring")) << "a kind no longer configured goes";
    EXPECT_TRUE(deviceOf(h.snapshot(), "mule")) << "a unit stays";
    h.deviceHeard("mule", "mule-1", "1.2.3");
    h.deviceUpdateEnded("mule", "mule-1", false);
    EXPECT_EQ(deviceOf(h.snapshot(), "mule")->reason(), "update_failed");
    h.deviceUpdateEnded("mule", "mule-1", true);
    EXPECT_EQ(deviceOf(h.snapshot(), "mule")->status(), Status::Ok);
    h.configuredDevices({{"as11_ble", "as11_ble", true}});
    EXPECT_EQ(deviceOf(h.snapshot(), "as11_ble")->reason(), "not_compiled");
    h.deviceForgotten("mule", "mule-1");
    EXPECT_FALSE(deviceOf(h.snapshot(), "mule"));
    EXPECT_EQ(h.snapshot().devices.status, Status::Degraded) << "the bridge is still away";
}

// A Sleep Bridge's capture counters (a prisma LINE's end-of-night write
// overflowed TAP-S3-00000048's ring, 2026-12-14): carried to the cloud, and the
// cloud told only when one of them moved.
TEST(Health, ASleepBridgesCaptureCountersReachTheCloudOnlyWhenTheyMove) {
    Clock c;
    health::Health h(c.fn());
    int told = 0;
    h.listen([&] { ++told; });
    h.deviceHeard("sleepbridge", "TAP-S3-00000048", "1.1.0-rate1");
    const Json::Value before = cloudJson(h.snapshot());
    EXPECT_FALSE(before["devices"][0].isMember("capture")) << "not until the bridge says them";

    const int at_start = told;
    h.deviceCapture("sleepbridge", "TAP-S3-00000048", 0, 0, 0);
    EXPECT_EQ(told, at_start + 1) << "the first counters are news";
    h.deviceCapture("sleepbridge", "TAP-S3-00000048", 0, 0, 0);
    EXPECT_EQ(told, at_start + 1) << "the same numbers every 30 s tell nobody";
    h.deviceCapture("sleepbridge", "TAP-S3-00000048", 1082, 980, 247);
    EXPECT_EQ(told, at_start + 2) << "an overflow does";

    const Json::Value cap = cloudJson(h.snapshot())["devices"][0]["capture"];
    EXPECT_EQ(cap["overflows"].asInt64(), 1082);
    EXPECT_EQ(cap["overflows_in_write"].asInt64(), 980);
    EXPECT_EQ(cap["torn_dropped"].asInt64(), 247);
}

TEST(Health, ADeviceKeepsTheSerialItGave) {
    Clock c;
    health::Health h(c.fn());
    h.configuredDevices({{"as11_ble", "as11_ble", false}});
    EXPECT_EQ(deviceOf(h.snapshot(), "as11_ble")->id, "as11_ble");
    h.deviceHeard("as11_ble", "23000000001");
    EXPECT_EQ(deviceOf(h.snapshot(), "as11_ble")->id, "23000000001");
    h.configuredDevices({{"as11_ble", "as11_ble", false}});
    EXPECT_EQ(deviceOf(h.snapshot(), "as11_ble")->id, "23000000001") << "the settings do not know it";
    h.deviceAway("as11_ble", "as11_ble");
    const auto d = deviceOf(h.snapshot(), "as11_ble");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->id, "23000000001");
    EXPECT_EQ(d->present, "no");
    EXPECT_EQ(h.snapshot().device_list.size(), 1u);
}

TEST(Health, ListenersAreToldOnlyWhenWhatTheCloudCarriesChanges) {
    Clock c;
    health::Health h(c.fn());
    int told = 0;
    h.listen([&] { ++told; });
    h.storageSpace(10 * kGiB, 100 * kGiB);
    EXPECT_EQ(told, 1);
    const long long changed = h.snapshot().changed_at;
    c.t += 60;
    h.storageSpace(10 * kGiB - 5 * kMiB, 100 * kGiB);
    h.memoryUse(100 * kMiB, -1);
    EXPECT_EQ(told, 2) << "the memory's first reading is a change; free megabytes are not";
    h.memoryUse(120 * kMiB, -1);
    h.uiReady(true);
    h.cloudState("unreachable", 0);
    h.databaseAnswered();
    EXPECT_EQ(told, 3);
    h.databaseAnswered();
    EXPECT_EQ(told, 3);
    h.deviceHeard("sleepbridge", "TAP-S3-00000001", "1.0.0");
    h.deviceHeard("sleepbridge", "TAP-S3-00000001", "1.0.0");
    EXPECT_EQ(told, 4);
    h.deviceHeard("sleepbridge", "TAP-S3-00000001", "1.0.1");
    EXPECT_EQ(told, 5) << "a firmware change";
    EXPECT_GT(h.snapshot().changed_at, changed);
}

// cpapdash-sleephq SDD-005 D2: the cloud learns whether this install uploads
// its nights to SleepHQ itself, so CpapDash does not send them a second time.
// Absent until the settings have said; a change is told, a repeat is not.
TEST(Health, TheCloudCarriesWhetherThisInstallSendsSleepHq) {
    Clock c;
    health::Health h(c.fn());
    int told = 0;
    h.listen([&] { ++told; });
    EXPECT_FALSE(health::cloudJson(h.snapshot()).isMember("exports")) << "not told yet";

    h.sleephqSends(true);
    EXPECT_EQ(told, 1);
    EXPECT_TRUE(health::cloudJson(h.snapshot())["exports"]["sleephq"].asBool());
    EXPECT_TRUE(health::detailsJson(h.snapshot())["exports"]["sleephq"].asBool());
    h.sleephqSends(true);
    EXPECT_EQ(told, 1) << "the same word is not a change";

    h.sleephqSends(false);
    EXPECT_EQ(told, 2);
    const Json::Value cloud = health::cloudJson(h.snapshot());
    ASSERT_TRUE(cloud["exports"].isMember("sleephq")) << "false is a word, not absence";
    EXPECT_FALSE(cloud["exports"]["sleephq"].asBool());
}

TEST(Health, EveryReasonIsAWordOfTheFixedList) {
    const std::set<std::string> parts_ok = {"not_answering",  "not_writable",     "no_space",
                                            "low_space",      "data_dir_fallback", "near_limit",
                                            "not_connected",  "not_answering_1h", "not_answering_12h",
                                            "folder_problem", "not_compiled",     "not_paired"};
    const std::set<std::string> devices_ok = {"away", "signed_out", "not_compiled", "update_failed"};
    const std::set<std::string> cloud_ok = {"unreachable", "refused", "revoked", "closed"};
    std::set<std::string> seen;
    Clock c;
    health::Health h(c.fn());
    auto collect = [&] {
        const auto s = h.snapshot();
        for (const auto* out : {&s}) {
            const Json::Value cloud = health::cloudJson(*out);
            const Json::Value details = health::detailsJson(*out);
            for (const auto& p : cloud["components"].getMemberNames())
                if (cloud["components"][p].isMember("reason")) {
                    const std::string r = cloud["components"][p]["reason"].asString();
                    EXPECT_TRUE(parts_ok.count(r)) << p << ": " << r;
                    seen.insert(r);
                }
            for (const auto& p : details["components"].getMemberNames())
                if (details["components"][p].isMember("reason")) {
                    const std::string r = details["components"][p]["reason"].asString();
                    EXPECT_TRUE(p == "cloud" ? cloud_ok.count(r) : parts_ok.count(r)) << p << ": " << r;
                }
            for (const auto& d : details["devices"])
                if (d.isMember("reason")) {
                    EXPECT_TRUE(devices_ok.count(d["reason"].asString())) << d["reason"].asString();
                    seen.insert(d["reason"].asString());
                }
        }
    };
    h.databaseFailed(); collect();
    h.storageWrite(false); collect();
    h.storageWrite(true); h.storageSpace(100 * kMiB, 100 * kGiB); collect();
    h.storageSpace(1 * kGiB, 100 * kGiB); collect();
    h.storageSpace(50 * kGiB, 100 * kGiB); h.storageFallback(true); collect();
    h.memoryUse(95 * kMiB, 100 * kMiB); collect();
    h.mqttUse(true); h.mqttConnected(false); collect();
    h.cloudState("revoked", 0); collect();
    h.sourceIs({"ezshare", "ezshare", "resmed", {}, true});
    for (const char* w : {"Not answering", "Not answering for 1 h", "Not answering for 12 h"}) {
        h.cardAnswered(false, w);
        collect();
    }
    h.sourceIs({"ezshare", "local", "resmed", {}, true}); h.folderChecked(false); collect();
    h.sourceIs({"ble", "ezshare", "resmed", {}, false}); collect();
    h.sourceIs({"ble", "ezshare", "resmed", {}, true}); h.bluetoothPaired(false); collect();
    h.configuredDevices({{"garmin", "garmin", false}, {"ds2_ble", "ds2_ble", true}});
    h.garminSignedIn(false); collect();
    h.deviceHeard("mule", "FE-C3-00000001"); h.deviceUpdateEnded("mule", "FE-C3-00000001", false); collect();
    h.deviceAway("sleepbridge", "TAP-S3-00000001"); collect();
    for (const auto& r : parts_ok) EXPECT_TRUE(seen.count(r)) << "never seen: " << r;
    for (const auto& r : devices_ok) EXPECT_TRUE(seen.count(r)) << "never seen: " << r;
}

// ── the projections ──────────────────────────────────────────────────────────

namespace {

fs::path fixturePath() { return fs::path(HMS_CPAP_SOURCE_DIR) / "tests/fixtures/cpapdash-stream/state-health.json"; }

// The names 13.1's example install goes by (its bridge's serial and firmware,
// its machine), as the fixture says them.
struct FixtureNames {
    std::string bridge, firmware, model, serial;
};

FixtureNames fixtureNames() {
    const Json::Value v = parse(readFile(fixturePath()));
    const Json::Value& h = v["state"]["health"];
    return {h["devices"][0]["id"].asString(), h["devices"][0]["firmware"].asString(),
            h["components"]["source"]["machine"]["model"].asString(),
            h["components"]["source"]["machine"]["serial"].asString()};
}

// SDD-084 13.1's example install, told its events at their times.
void setToTheFixturesFacts(Clock& c, health::Health& h) {
    const FixtureNames n = fixtureNames();
    c.t = utc(2026, 11, 29, 2, 41, 7);
    h.start({"7.4.0", "linux-arm64", "ha_addon"});
    h.latestRelease("7.4.0");
    c.t = utc(2026, 11, 29, 2, 41, 8);
    h.databaseEngine("postgresql");
    h.databaseAnswered();
    h.storageSpace(19046 * kMiB, 64 * kGiB);
    h.memoryUse(182 * kMiB, -1);
    h.sourceIs({"bridge", "local", "resmed", health::Via{"sleepbridge", n.bridge}, true});
    h.folderChecked(true);
    h.sourceMachine({"ResMed", n.model, n.serial});
    h.night(health::Night{"2026-11-28", "live"});
    c.t = utc(2026, 11, 29, 2, 41, 10);
    h.mqttUse(true);
    h.mqttConnected(true);
    c.t = utc(2026, 11, 29, 2, 41, 12);
    h.cloudState("connected", 0);
    c.t = utc(2026, 11, 29, 2, 58, 40);
    h.deviceHeard("sleepbridge", n.bridge, n.firmware);
    c.t = utc(2026, 11, 29, 7, 10, 2);
    h.deviceAway("sleepbridge", n.bridge);
}

}  // namespace

TEST(HealthProjection, TheSharedFixtureIsTheFrameOfAModelSetToItsFacts) {
    const std::string bytes = readFile(fixturePath());
    ASSERT_FALSE(bytes.empty()) << fixturePath();
    EXPECT_EQ(bytes.find('\n'), bytes.size() - 1) << "one line, then one newline: ingest carries the same bytes";
    Clock c;
    health::Health h(c.fn());
    setToTheFixturesFacts(c, h);
    const std::string frame = cdstream::stateFrame("bridge", "", health::cloudJson(h.snapshot()));
    EXPECT_EQ(parse(frame), parse(bytes));
}

TEST(HealthProjection, TheCloudHealthIsASubsetOfTheDetails) {
    Clock c;
    health::Health h(c.fn());
    setToTheFixturesFacts(c, h);
    h.configuredDevices({{"o2ring", "o2ring", false}, {"garmin", "garmin", false}});
    h.deviceHeard("o2ring", "o2ring");
    h.garminSignedIn(false);
    h.deviceHeard("mule", "FE-C3-00000001", "6.4.0");
    const auto s = h.snapshot();
    const Json::Value cloud = health::cloudJson(s);
    const Json::Value details = health::detailsJson(s);
    EXPECT_EQ(cloud["status"], details["status"]) << "with the stream connected";
    for (const char* k : {"started_at", "platform", "install", "latest"})
        EXPECT_EQ(cloud["instance"][k], details["instance"][k]) << k;
    EXPECT_FALSE(cloud["components"].isMember("cloud"));
    EXPECT_TRUE(details["components"].isMember("cloud"));
    for (const auto& p : cloud["components"].getMemberNames()) {
        const Json::Value& cp = cloud["components"][p];
        const Json::Value& dp = details["components"][p];
        for (const auto& k : cp.getMemberNames()) {
            if (cp[k].isObject()) {
                for (const auto& kk : cp[k].getMemberNames())
                    EXPECT_EQ(cp[k][kk], dp[k][kk]) << p << "." << k << "." << kk;
            } else {
                EXPECT_EQ(cp[k], dp[k]) << p << "." << k;
            }
        }
    }
    EXPECT_EQ(cloud["night"], details["night"]);
    EXPECT_EQ(cloud["devices"], details["devices"]);
    EXPECT_EQ(details["devices"].size(), 4u);
    // What the cloud does not carry: the figures that move every minute.
    EXPECT_FALSE(cloud["components"]["storage"].isMember("free_mb"));
    EXPECT_FALSE(cloud["components"]["memory"].isMember("rss_mb"));
    EXPECT_FALSE(cloud["instance"].isMember("uptime_s"));
    EXPECT_TRUE(details["components"]["storage"].isMember("free_mb"));
    EXPECT_FALSE(cloud["components"]["source"]["machine"].isMember("manufacturer"));
    EXPECT_EQ(details["components"]["source"]["machine"]["manufacturer"].asString(), "ResMed");
}

TEST(HealthProjection, TheCloudCarriesAtMost16DevicesIn8KiB) {
    Clock c;
    health::Health h(c.fn());
    setToTheFixturesFacts(c, h);
    for (int i = 0; i < 40; ++i) {
        char id[32];
        std::snprintf(id, sizeof(id), "FE-C3-%08d", i);
        h.deviceHeard("mule", id, std::string(60, 'f'));
    }
    const Json::Value cloud = health::cloudJson(h.snapshot());
    EXPECT_LE(cloud["devices"].size(), health::kCloudMaxDevices);
    EXPECT_LE(health::compact(cloud).size(), health::kCloudMaxBytes);
    for (const auto& d : cloud["devices"]) EXPECT_LE(d["firmware"].asString().size(), 32u);
    EXPECT_EQ(health::detailsJson(h.snapshot())["devices"].size(), 41u) << "the details list them all";
}

TEST(HealthProjection, NothingOfSection43AppearsInAnyOutput) {
    // A config holding a token, URLs, a path, Bluetooth and IP addresses,
    // names a person typed, an email and passwords.
    AppConfig cfg;
    cfg.cpapdash.stream = true;
    cfg.cpapdash.token = "cpd_hms_7e1c0ffee5ecret00token00000000";
    cfg.transport = "ezshare";
    cfg.ezshare_url = "http://192.168.77.42/dir?vol=mmc";
    cfg.local_dir = "/Users/somebody/Library/Private Card";
    cfg.device_name = "Grandmas Bedroom Machine";
    cfg.airsense11_ble.enabled = true;
    cfg.airsense11_ble.address = "AA:BB:CC:DD:EE:FF";
    cfg.airsense11_ble.paired_serial = "23000000001";
    cfg.mqtt.enabled = true;
    cfg.mqtt.broker = "broker.house.lan";
    cfg.mqtt.password = "hunter2-mqtt";
    cfg.garmin.enabled = true;
    cfg.garmin.email = "someone@example.com";
    cfg.garmin.password = "garmin-pass-9";
    cfg.o2ring.enabled = true;
    cfg.o2ring.mule_url = "http://10.20.30.40:8080";
    cfg.llm.api_key = "sk-llm-key-123456";
    const fs::path dir = scratch("privacy");
    Clock c;
    health::Health h(c.fn());
    h.start({"7.4.0", "darwin-arm64", "desktop"});
    health::feed::configure(h, cfg, dir.string(), true);
    h.databaseEngine("sqlite");
    h.databaseAnswered();
    h.deviceHeard("mule", "FE-C3-00000001", "6.4.0");
    h.deviceHeard("as11_ble", "23000000001", "SX585-0300");
    h.sourceMachine({"ResMed", "AirSense 11 AutoSet", "23000000001"});
    h.cloudState("connected", 0);
    health::Liveness l{true, true, cfg.source, cfg.database.type};
    const std::string health_body = health::healthAnswer(h, l).body;
    const std::string details_body = health::detailsAnswer(h).body;
    const std::string frame = cdstream::stateFrame(
        cdstream::sourceKind(true, cfg.sleep_bridge.enabled, dir.string(), cfg.local_dir), "",
        health::cloudJson(h.snapshot()));
    for (const std::string* out : {&health_body, &details_body, &frame}) {
        for (const std::string& secret :
             {cfg.cpapdash.token, std::string("192.168.77.42"), cfg.ezshare_url, cfg.local_dir,
              std::string("/Users/"), dir.string(), cfg.device_name, cfg.airsense11_ble.address,
              std::string("AA:BB"), cfg.mqtt.broker, cfg.mqtt.password, cfg.garmin.email, cfg.garmin.password,
              cfg.o2ring.mule_url, std::string("10.20.30.40"), cfg.llm.api_key, std::string("@")})
            EXPECT_EQ(out->find(secret), std::string::npos) << "\"" << secret << "\" in " << *out;
    }
    // Serials and versions do appear (4.3).
    EXPECT_NE(details_body.find("23000000001"), std::string::npos);
    EXPECT_NE(frame.find("FE-C3-00000001"), std::string::npos);
    fs::remove_all(dir);
}

TEST(HealthRoute, HealthIsCompactWithTodaysKeysAndTheVersionThePiUpdaterGreps) {
    // The Pi updater's own check, read from the script it runs.
    const std::string script = readFile(fs::path(HMS_CPAP_SOURCE_DIR) / "packaging/pi/apply-update.sh");
    ASSERT_NE(script.find(R"(grep -q "\"version\":\"$VERSION\"")"), std::string::npos)
        << "the updater greps for the compact top-level version";
    Clock c;
    health::Health h(c.fn());
    h.start({HMS_CPAP_VERSION, "linux-armhf", "native"});
    h.databaseEngine("sqlite");
    h.databaseAnswered();
    h.uiReady(true);
    c.t += 5613;
    const auto a = health::healthAnswer(h, {true, true, "local", "sqlite"});
    EXPECT_EQ(a.code, 200);
    EXPECT_EQ(a.body.find('\n'), std::string::npos) << "compact";
    EXPECT_EQ(a.body.find(": "), std::string::npos) << "compact";
    EXPECT_NE(a.body.find("\"version\":\"" HMS_CPAP_VERSION "\""), std::string::npos) << a.body;
    const Json::Value v = parse(a.body);
    const std::vector<std::string> keys = {"components", "database", "service",  "setup_complete", "source",
                                           "started_at", "status",   "ui",       "uptime_s",       "version"};
    EXPECT_EQ(v.getMemberNames(), keys) << "today's keys and the three added, sorted";
    EXPECT_EQ(a.body.rfind("{\"components\":", 0), 0u) << "sorted, as jsoncpp writes them";
    EXPECT_EQ(keysNamed(v, "version"), 1) << "no other key named version, at any depth";
    EXPECT_EQ(v["uptime_s"].asInt64(), 5613);
    EXPECT_EQ(v["service"].asString(), "hms-cpap");
    EXPECT_TRUE(v["ui"].asBool());
    EXPECT_EQ(v["components"].size(), 7u);
    for (const auto& p : kPartNames) EXPECT_TRUE(v["components"][p].isString()) << p;
    // Neither of the other outputs has a key named version: the updaters'
    // grep cannot match inside them either (`release`, `firmware`).
    h.deviceHeard("mule", "FE-C3-00000001", "6.4.0");
    EXPECT_EQ(keysNamed(parse(health::detailsAnswer(h).body), "version"), 0);
    EXPECT_EQ(keysNamed(health::cloudJson(h.snapshot()), "version"), 0);
}

TEST(HealthRoute, HealthIs200AndDetails503WithTheDatabaseDown) {
    Clock c;
    health::Health h(c.fn());
    h.start({"7.4.0", "linux-x64", "docker"});
    h.databaseEngine("postgresql");
    h.databaseAnswered();
    auto d = health::detailsAnswer(h);
    EXPECT_EQ(d.code, 200) << d.body;
    h.databaseFailed();
    const auto a = health::healthAnswer(h, {true, true, "ezshare", "postgresql"});
    EXPECT_EQ(a.code, 200) << "whenever it answers";
    EXPECT_EQ(parse(a.body)["status"].asString(), "fail");
    d = health::detailsAnswer(h);
    EXPECT_EQ(d.code, 503);
    const Json::Value v = parse(d.body);
    EXPECT_EQ(v["components"]["database"]["status"].asString(), "fail");
    EXPECT_EQ(v["components"]["database"]["reason"].asString(), "not_answering");
    // Degraded is 503 too (D4).
    h.databaseAnswered();
    h.mqttUse(true);
    h.mqttConnected(false);
    EXPECT_EQ(health::detailsAnswer(h).code, 503);
    EXPECT_EQ(health::healthAnswer(h, {}).code, 200);
}

// ── the engines tell it ──────────────────────────────────────────────────────

TEST(HealthEngines, SqliteFailureBranchesAndTheNextSuccess) {
    auto& m = freshModel();
    const fs::path dir = scratch("sqlite_branches");
    SQLiteDatabase db((dir / "cpap.db").string());
    ASSERT_TRUE(db.connect());
    EXPECT_EQ(m.snapshot().database.status, Status::Ok) << "a connect";
    db.disconnect();
    db.executeQuery("SELECT 1");
    EXPECT_EQ(m.snapshot().database.status, Status::Fail) << "no database";
    EXPECT_EQ(m.snapshot().database.reason, "not_answering");
    EXPECT_EQ(health::healthAnswer(m, {}).code, 200) << "the database down";
    EXPECT_EQ(health::detailsAnswer(m).code, 503);
    ASSERT_TRUE(db.connect());
    EXPECT_EQ(m.snapshot().database.status, Status::Ok) << "the next success";
    EXPECT_FALSE(db.executeQueryChecked("SELECT * FROM no_such_table", {}).ok);
    EXPECT_EQ(m.snapshot().database.status, Status::Ok) << "a statement refused is the engine answering";
    db.disconnect();   // Windows cannot remove a folder whose database file is open
    fs::remove_all(dir);
}

#ifdef WITH_MYSQL
TEST(HealthEngines, MysqlThatIsNotThereFailsTheDatabase) {
    auto& m = freshModel();
    MySQLDatabase db("127.0.0.1", 1, "nobody", "nothing", "nowhere");   // a port that refuses
    EXPECT_FALSE(db.connect());
    EXPECT_EQ(m.snapshot().database.status, Status::Fail);
    EXPECT_EQ(health::healthAnswer(m, {}).code, 200);
    EXPECT_EQ(health::detailsAnswer(m).code, 503);
    db.executeQuery("SELECT 1");
    EXPECT_EQ(m.snapshot().database.status, Status::Fail) << "still nothing to ask";
}
#endif

#ifdef WITH_POSTGRESQL
TEST(HealthEngines, PostgresThatIsNotThereFailsTheDatabase) {
    auto& m = freshModel();
    DatabaseService db("host=127.0.0.1 port=1 dbname=nowhere user=nobody connect_timeout=2");
    EXPECT_FALSE(db.connect());
    EXPECT_EQ(m.snapshot().database.status, Status::Fail);
    EXPECT_EQ(health::healthAnswer(m, {}).code, 200);
    EXPECT_EQ(health::detailsAnswer(m).code, 503);
    db.executeQuery("SELECT 1");
    EXPECT_EQ(m.snapshot().database.status, Status::Fail);
}
#endif

// Both routes, while a test holds the engine's own mutex (the one isConnected()
// takes and a running query holds) for 10 s: each answers within 50 ms, from
// the model alone.
namespace {

enum class Engine { SQLite, MySQL, Postgres };

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

std::atomic<bool> g_sqlite_held{false};

void holdMs(sqlite3_context* ctx, int, sqlite3_value** argv) {
    g_sqlite_held = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(sqlite3_value_int(argv[0])));
    sqlite3_result_int(ctx, 1);
}

// Each route, many times, while the hold lasts: none over 50 ms.
void expectRoutesAnswerFast(health::Health& m) {
    const health::Liveness l{true, true, "ezshare", "sqlite"};
    long long worst_ms = 0;
    for (int i = 0; i < 25; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto a = health::healthAnswer(m, l);
        const auto t1 = std::chrono::steady_clock::now();
        const auto d = health::detailsAnswer(m);
        const auto t2 = std::chrono::steady_clock::now();
        EXPECT_EQ(a.code, 200);
        EXPECT_FALSE(d.body.empty());
        worst_ms = std::max<long long>(
            worst_ms, std::max(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count(),
                               std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count()));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    EXPECT_LT(worst_ms, 50) << "the slowest answer, in ms";
}

}  // namespace

class HealthUnderAHeldEngine : public ::testing::TestWithParam<Engine> {};

TEST_P(HealthUnderAHeldEngine, BothRoutesAnswerWithin50ms) {
    auto& m = freshModel();
    const fs::path dir = scratch("held");
    m.setReaders(health::feed::readersFor(dir.string()));   // details reads the memory
    m.start({"7.4.0", SetupService::capabilities().platform, "native"});
    std::vector<std::thread> holders;
    std::function<bool()> is_connected;
    std::shared_ptr<void> keep;
    switch (GetParam()) {
        case Engine::SQLite: {
            auto db = std::make_shared<SQLiteDatabase>((dir / "cpap.db").string());
            ASSERT_TRUE(db->connect());
            auto* raw = static_cast<sqlite3*>(db->rawConnection());
            ASSERT_EQ(sqlite3_create_function(raw, "hold_ms", 1, SQLITE_UTF8, nullptr, &holdMs, nullptr, nullptr),
                      SQLITE_OK);
            g_sqlite_held = false;
            holders.emplace_back([db] { db->executeQuery("SELECT hold_ms(10000)"); });
            const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!g_sqlite_held && std::chrono::steady_clock::now() < by)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            ASSERT_TRUE(g_sqlite_held.load());
            is_connected = [db] { return db->isConnected(); };
            keep = db;
            break;
        }
        case Engine::MySQL: {
#ifndef WITH_MYSQL
            GTEST_SKIP() << "built without MySQL (-DBUILD_WITH_MYSQL=OFF)";
#else
            const std::string host = envOr("MYSQL_TEST_HOST", "");
            if (host.empty()) GTEST_SKIP() << "MYSQL_TEST_HOST unset, skipping MySQL.";
            auto db = std::make_shared<MySQLDatabase>(host, std::stoi(envOr("MYSQL_TEST_PORT", "3306")),
                                                      envOr("MYSQL_TEST_USER", ""), envOr("MYSQL_TEST_PASSWORD", ""),
                                                      envOr("MYSQL_TEST_DB", "hms_cpap_test"));
            if (!db->connect()) GTEST_SKIP() << "No usable MySQL at " << host;
            holders.emplace_back([db] { db->executeQuery("SELECT SLEEP(10)"); });
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            is_connected = [db] { return db->isConnected(); };
            keep = db;
#endif
            break;
        }
        case Engine::Postgres: {
#ifndef WITH_POSTGRESQL
            GTEST_SKIP() << "built without PostgreSQL";
#else
            const std::string host = envOr("PGHOST", "");
            if (host.empty()) GTEST_SKIP() << "PGHOST unset, skipping PostgreSQL.";
            const std::string conn = "host=" + host + " port=" + envOr("PGPORT", "5432") +
                                     " user=" + envOr("PGUSER", "maestro") + " password=" + envOr("PGPASSWORD", "") +
                                     " dbname=" + envOr("PGDATABASE", "cpap_monitoring") + " connect_timeout=3";
            auto db = std::make_shared<DatabaseService>(conn);
            if (!db->connect()) GTEST_SKIP() << "No usable PostgreSQL at " << host;
            // Both of its locks: the connection's (what isConnected() and the
            // writes take) and the web reads' own.
            holders.emplace_back([db] { db->executeRaw("SELECT pg_sleep(10)"); });
            holders.emplace_back([db] { db->executeQuery("SELECT pg_sleep(10)"); });
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            is_connected = [db] { return db->isConnected(); };
            keep = db;
#endif
            break;
        }
    }
    // The hold is real: the engine's own isConnected() waits behind it.
    auto probe = std::async(std::launch::async, is_connected);
    EXPECT_EQ(probe.wait_for(std::chrono::milliseconds(300)), std::future_status::timeout)
        << "the engine's mutex is held";
    expectRoutesAnswerFast(m);
    for (auto& t : holders) t.join();
    EXPECT_TRUE(probe.get());
    // Every copy of the engine let go first: Windows cannot remove a folder
    // whose database file is still open.
    probe = {};
    holders.clear();
    is_connected = nullptr;
    keep.reset();
    m.reset();
    fs::remove_all(dir);
}

INSTANTIATE_TEST_SUITE_P(Engines, HealthUnderAHeldEngine,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres),
                         [](const ::testing::TestParamInfo<Engine>& i) {
                             return i.param == Engine::SQLite ? std::string("SQLite")
                                    : i.param == Engine::MySQL ? std::string("MySQL")
                                                               : std::string("Postgres");
                         });

// ── the services tell it ─────────────────────────────────────────────────────

TEST(HealthServices, ASleepBridgesHelloAndCloseAreItsPresence) {
    auto& m = freshModel();
    sbtest::TempDir t;
    sleepbridge::SleepBridgeService svc{{t.path.string(), sleepbridge::kDefaultPort, 0.01},
                                        sbtest::fakeFactory(std::make_shared<sbtest::FakeLog>())};
    const std::string sender = "TAP-S3-00000123";
    auto quiet = [](const std::string&) { return true; };
    auto probe = svc.open({"TAP-S3-00000099", "", ""}, quiet);
    svc.apply("TAP-S3-00000099", probe->onText(R"({"t":"hello","state":{"probe":true}})"));
    EXPECT_FALSE(deviceOf(m.snapshot(), "sleepbridge")) << "a test hello is no session";
    svc.closed(*probe);
    auto c = svc.open({sender, "airsense-bench", "A1B2C3D4E5F6"}, quiet);
    svc.apply(sender, c->onText(R"({"t":"hello","state":{"fw_version":"1.0.4-idf6.dev"}})"));
    auto d = deviceOf(m.snapshot(), "sleepbridge");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->id, sender);
    EXPECT_EQ(d->present, "yes");
    EXPECT_EQ(d->firmware, "1.0.4-idf6.dev");
    svc.closed(*c);
    d = deviceOf(m.snapshot(), "sleepbridge");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->present, "no");
    EXPECT_EQ(d->reason(), "away");
    EXPECT_GT(d->last_heard, 0);
    EXPECT_EQ(svc.forget(sender).status, 200);
    EXPECT_FALSE(deviceOf(m.snapshot(), "sleepbridge")) << "forgotten";
}

TEST(HealthServices, AMuleAndMinersHelloAndCloseAreItsPresence) {
    auto& m = freshModel();
    const fs::path dir = scratch("mule");
    mule::MuleService svc({(dir / "mule").string(), dir.string(), 8894},
                          std::make_shared<As11NightWriter>(dir.string(), hostLocalClock()));
    const uint64_t conn = svc.open("FE-C3-00000001", [](const std::string&) { return true; });
    svc.onText(conn, R"({"t":"hello","test":true})");
    EXPECT_FALSE(deviceOf(m.snapshot(), "mule")) << "a test of the address is no session";
    svc.onText(conn, R"({"t":"hello","fw":"6.4.0","miner_fw":"6.4.0","mode":"as11_ble","state":{}})");
    auto d = deviceOf(m.snapshot(), "mule");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->present, "yes");
    EXPECT_EQ(d->firmware, "6.4.0");
    svc.closed(conn);
    d = deviceOf(m.snapshot(), "mule");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->present, "no");
    EXPECT_EQ(d->status(), Status::Degraded);
    fs::remove_all(dir);
}

TEST(HealthServices, ACardFileWrittenReadsTheSpaceAndTheMemoryThen) {
    auto& m = freshModel();
    int space_reads = 0;
    health::Readers r;
    r.space = [&]() -> std::optional<health::Readers::Space> {
        ++space_reads;
        return health::Readers::Space{150 * kMiB, 100 * kGiB};
    };
    r.memory = []() -> std::optional<health::Readers::Memory> { return health::Readers::Memory{90 * kMiB, 100 * kMiB}; };
    m.setReaders(r);
    (void)health::healthAnswer(m, {});
    (void)m.snapshot();
    EXPECT_EQ(space_reads, 0) << "never on a probe, never on a read";
    card_feed::fileWritten("/made/up/root", "DATALOG/20261116/20261116_220000_BRP.edf", "", card_feed::kSourceCard);
    EXPECT_EQ(space_reads, 1);
    EXPECT_EQ(m.snapshot().storage.reason, "no_space");
    EXPECT_EQ(m.snapshot().memory.reason, "near_limit");
    m.reset();
}

TEST(HealthServices, AFailedWriteInTheDataFolderIsNotWritableUntilOneSucceeds) {
    auto& m = freshModel();
    const fs::path dir = scratch("writes");
    m.storageSpace(50 * kGiB, 100 * kGiB);
    { std::ofstream(dir / "a-file") << "x"; }
    std::string err;
    EXPECT_FALSE(sleepbridge::durableWrite((dir / "a-file" / "below.bin").string(), "x", 1, &err));
    EXPECT_EQ(m.snapshot().storage.status, Status::Fail);
    EXPECT_EQ(m.snapshot().storage.reason, "not_writable");
    EXPECT_TRUE(sleepbridge::durableWrite((dir / "fine.bin").string(), "x", 1, &err)) << err;
    EXPECT_EQ(m.snapshot().storage.status, Status::Ok);
    fs::remove_all(dir);
}

// ── the feed ─────────────────────────────────────────────────────────────────

TEST(HealthFeed, TheMqttClientsCallbackLinesAreItsEvents) {
    EXPECT_EQ(health::feed::mqttLine("MQTT: connected (initial)"), std::optional<bool>(true));
    EXPECT_EQ(health::feed::mqttLine("MQTT: connected (automatic reconnect)"), std::optional<bool>(true));
    EXPECT_EQ(health::feed::mqttLine("MQTT: connected to test-broker:18830"), std::optional<bool>(true));
    EXPECT_EQ(health::feed::mqttLine("MQTT: connection lost: timeout (auto-reconnect enabled)"),
              std::optional<bool>(false));
    EXPECT_EQ(health::feed::mqttLine("MQTT: connection failed: refused (will auto-reconnect)"),
              std::optional<bool>(false));
    EXPECT_EQ(health::feed::mqttLine("MQTT: connection pending (will auto-reconnect in background)"),
              std::optional<bool>(false));
    EXPECT_EQ(health::feed::mqttLine("MQTT: connecting to test-broker:18830..."), std::nullopt);
    EXPECT_EQ(health::feed::mqttLine("MQTT: subscribed to cpap/x"), std::nullopt);
}

TEST(HealthFeed, TheRealClientsCallbacksReachTheModel) {
    // hms-shared's client keeps its callbacks private and says each in its
    // log: pinned here against the client this build links.
    auto& m = freshModel();
    health::feed::watchMqtt();
    m.mqttUse(true);
    hms::MqttClient client(testMqttConfig("hms_cpap_test_health"));
    const bool live = client.connect();
    if (!live) {
        EXPECT_EQ(m.snapshot().mqtt.status, Status::Degraded) << "connection failed";
        EXPECT_EQ(m.snapshot().mqtt.reason, "not_connected");
    } else {
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (m.snapshot().mqtt.status != Status::Ok && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        EXPECT_EQ(m.snapshot().mqtt.status, Status::Ok) << "connected";
    }
    client.disconnect();
    m.reset();
}

TEST(HealthFeed, ACgroupLimitIsBytesOrNone) {
    EXPECT_EQ(health::feed::parseCgroupLimit("max\n"), -1);
    EXPECT_EQ(health::feed::parseCgroupLimit("536870912\n"), 536870912);
    EXPECT_EQ(health::feed::parseCgroupLimit("9223372036854771712\n"), -1) << "v1's no limit";
    EXPECT_EQ(health::feed::parseCgroupLimit(""), -1);
    EXPECT_EQ(health::feed::parseCgroupLimit("nonsense"), -1);
    EXPECT_GT(health::feed::residentBytes(), 0) << "this test process is resident";
}

TEST(HealthFeed, TheNightIsTheNightListsNewestRow) {
    Json::Value row;
    row["sleep_day"] = "2026-11-28";
    row["night_state"] = "live";
    auto n = health::feed::nightOfSessionsRow(row);
    ASSERT_TRUE(n);
    EXPECT_EQ(n->day, "2026-11-28");
    EXPECT_EQ(n->state, "live");
    row["night_state"] = "partial";
    EXPECT_EQ(health::feed::nightOfSessionsRow(row)->state, "partial");
    row.removeMember("night_state");
    EXPECT_EQ(health::feed::nightOfSessionsRow(row)->state, "complete");
    row["sleep_day"] = "20261128";
    EXPECT_FALSE(health::feed::nightOfSessionsRow(row));
}

TEST(HealthFeed, WhereItRunsIsOneOf13point1sWords) {
    EXPECT_EQ(health::feed::installKind(true, true, false), "ha_addon");
    EXPECT_EQ(health::feed::installKind(false, true, true), "docker");
    EXPECT_EQ(health::feed::installKind(false, false, true), "desktop");
    EXPECT_EQ(health::feed::installKind(false, false, false), "native");
    const std::set<std::string> platforms = {"linux-x64",  "linux-arm64", "linux-armhf", "darwin-arm64",
                                             "darwin-x64", "windows-x64", "windows-arm64"};
    EXPECT_TRUE(platforms.count(SetupService::capabilities().platform)) << SetupService::capabilities().platform;
}

TEST(HealthFeed, TheSourceAndItsDevicesComeFromTheSettings) {
    const fs::path dir = scratch("source");
    fs::create_directories(dir / "sleepbridge" / "TAP-S3-00000123" / "DATALOG");
    AppConfig cfg;
    cfg.transport = "local";
    cfg.format = "resmed";
    cfg.local_dir = (dir / "sleepbridge" / "TAP-S3-00000123").string();
    cfg.sleep_bridge.enabled = true;
    auto f = health::feed::sourceFacts(cfg, dir.string(), true);
    EXPECT_EQ(f.kind, "bridge");
    EXPECT_EQ(f.transport, "local");
    ASSERT_TRUE(f.via);
    EXPECT_EQ(f.via->kind, "sleepbridge");
    EXPECT_EQ(f.via->id, "TAP-S3-00000123");
    EXPECT_TRUE(health::feed::configuredDevices(cfg, true).empty()) << "a bridge is a unit, not a setting";

    cfg.transport = "ezshare";
    cfg.local_dir.clear();
    cfg.sleep_bridge.enabled = false;
    cfg.airsense11_ble.enabled = true;
    cfg.airsense11_ble.paired_serial = "23000000001";
    cfg.o2ring.enabled = true;
    cfg.o2ring.mode = "ble";
    f = health::feed::sourceFacts(cfg, dir.string(), false);
    EXPECT_EQ(f.kind, "ble");
    ASSERT_TRUE(f.via);
    EXPECT_EQ(f.via->kind, "as11_ble");
    EXPECT_EQ(f.via->id, "23000000001");
    EXPECT_FALSE(f.bluetooth_compiled);
    const auto specs = health::feed::configuredDevices(cfg, false);
    ASSERT_EQ(specs.size(), 3u);
    EXPECT_EQ(specs[0].kind, "ezshare");
    EXPECT_EQ(specs[0].id, "card");
    EXPECT_EQ(specs[1].kind, "o2ring");
    EXPECT_TRUE(specs[1].not_compiled);
    EXPECT_EQ(specs[2].kind, "as11_ble");
    EXPECT_EQ(specs[2].id, "23000000001");
    fs::remove_all(dir);
}
