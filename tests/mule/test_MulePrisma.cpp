// SDD-085 through a Mule & Miner: a Löwenstein prisma read by the miner, its
// frames handed over the local socket byte for byte (binary kind 10 live,
// kind 9 for the after-night .prsr) and recorded as the direct read records
// them. A fake unit sends synthetic frames built here: no machine wrote any
// of these bytes, every value is made up.

#include "../clients/PrismaTestMachine.h"
#include "mule/MulePrisma.h"
#include "mule/MuleService.h"
#include "services/As11NightWriter.h"
#include "services/PrismaStore.h"

#include <gtest/gtest.h>
#include <json/json.h>

#include <chrono>
#include <filesystem>
#include <sstream>

using namespace hms_cpap;
using namespace hms_cpap::mule;
namespace fs = std::filesystem;
using prismatest::machineFrame;
using prismatest::machineMultipart;
using prismatest::str;
using Bytes = prisma::Bytes;

namespace {

constexpr const char* kUnit   = "FE-C3-00000011";
constexpr const char* kSerial = "00000011";   // made up

Json::Value parse(const std::string& text) {
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::istringstream ss(text);
    Json::parseFromStream(rb, ss, &v, nullptr);
    return v;
}

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

std::string asString(const Bytes& b) { return std::string(b.begin(), b.end()); }

/// A .prsr, written the way the miner's prisma_ble.c writes it.
class PrsrWriter {
public:
    PrsrWriter() { out_ = {'P', 'R', 'S', 'R', 0x01}; }
    PrsrWriter& asked(uint32_t mid, const std::string& name) {
        Bytes p = {static_cast<uint8_t>(mid), static_cast<uint8_t>(mid >> 8), static_cast<uint8_t>(mid >> 16),
                   static_cast<uint8_t>(mid >> 24)};
        p.insert(p.end(), name.begin(), name.end());
        return item(0x01, p);
    }
    PrsrWriter& frame(const Bytes& f) { return item(0x02, f); }
    PrsrWriter& end(uint8_t result, uint8_t answered, uint8_t asked) { return item(0x03, {result, answered, asked}); }
    std::string bytes() const { return asString(out_); }

private:
    PrsrWriter& item(uint8_t kind, const Bytes& p) {
        const uint32_t n = static_cast<uint32_t>(p.size());
        out_.insert(out_.end(), {kind, static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8),
                                 static_cast<uint8_t>(n >> 16), static_cast<uint8_t>(n >> 24)});
        out_.insert(out_.end(), p.begin(), p.end());
        return *this;
    }
    Bytes out_;
};

std::string escaped(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o.push_back('\\');
        o.push_back(c);
    }
    return o;
}

/// A whole after-night read: the six answers the miner asks for, the bundle
/// in three parts carrying one synthetic day of statistics.
std::string fullRead(long long day_wall) {
    const std::string stats = R"({"version":"0.0.0","use":{"1":20,"4":22},"days":[{"day":{"5":)" +
                              std::to_string(day_wall) + R"(,"6":20,"47":20,"50":22,"17":1,"18":0,"10":[1200]}}]})";
    std::string bundle = R"({"configuration":"{}","statistics":")" + escaped(stats) + R"(","signature":"c2ln"})";
    bundle.append(400, ' ');
    PrsrWriter w;
    w.asked(2, "sd2cloud_get");
    for (const auto& part : machineMultipart(2, "sd2cloud_set", str(bundle), 200)) w.frame(part);
    w.frame(machineFrame(2, "ack", {}));
    w.asked(4, "statistic_durations_get").frame(machineFrame(4, "statistic_durations_set", str("89,95")));
    w.asked(6, "device_ident_get")
        .frame(machineFrame(6, "device_ident_set", str(std::string("DT,146;EDT,3;DSN,") + kSerial)));
    w.asked(8, "configuration_get").frame(machineFrame(8, "configuration_set", str(R"({"dev":{"fwversion":"0.0.1"}})")));
    w.asked(10, "device_log_info_get").frame(machineFrame(10, "device_log_info_set", str("1,2")));
    w.asked(12, "base_datetime_get").frame(machineFrame(12, "base_datetime_set", str("2030-01-02T07:00:00")));
    w.end(0, 6, 6);
    return w.bytes();
}

// The unit's end of one connection, in prisma mode.
class FakeUnit {
public:
    explicit FakeUnit(MuleService& svc) : svc_(svc) {
        conn_ = svc_.open(kUnit, [this](const std::string& t) {
            down.push_back(parse(t));
            return true;
        });
    }
    ~FakeUnit() {
        if (conn_) svc_.closed(conn_);
    }
    void text(const Json::Value& v) { svc_.onText(conn_, compact(v)); }

    static Json::Value prismaState(bool enabled, bool paired, bool linked, const std::string& therapy = "idle",
                                   const std::string& held = "") {
        Json::Value s(Json::objectValue);
        Json::Value& p   = s["prisma"];
        p["enabled"]     = enabled;
        p["read"]        = true;
        p["paired"]      = paired;
        p["peer"]        = paired ? "AA:BB:CC:00:00:11" : "";
        p["machine"]     = paired ? kSerial : "";
        p["linked"]      = linked;
        p["therapy"]     = linked ? therapy : "unknown";
        p["busy"]        = false;
        p["last_error"]  = "";
        p["last_answered"] = 0;
        p["last_asked"]  = 0;
        p["live_dropped"] = 0;
        if (!held.empty()) p["held"] = held;
        return s;
    }
    void hello(const Json::Value& state) {
        Json::Value h(Json::objectValue);
        h["t"]        = "hello";
        h["fw"]       = "9.9.9";
        h["miner_fw"] = "9.9.9";
        h["mode"]     = "prisma_ble";
        h["state"]    = state;
        text(h);
    }
    void state(const Json::Value& s) {
        Json::Value f(Json::objectValue);
        f["t"]     = "state";
        f["state"] = s;
        text(f);
    }
    /// One live frame from the machine, as kind 10.
    void live(const Bytes& frame) {
        std::string f = encodeHeader({0, seq_++, 0, kKindPrismaLive});
        f += asString(frame);
        svc_.onBinary(conn_, f);
    }
    Json::Value last(const std::string& cmd) const {
        for (auto it = down.rbegin(); it != down.rend(); ++it)
            if ((*it)["t"].asString() == "cmd" && (*it)["cmd"].asString() == cmd) return *it;
        return Json::Value(Json::nullValue);
    }
    size_t count(const std::string& cmd) const {
        size_t n = 0;
        for (const auto& f : down)
            if (f["t"].asString() == "cmd" && f["cmd"].asString() == cmd) ++n;
        return n;
    }
    /// A prisma_read's answer: the file as kind 9 frames, the empty last
    /// frame, then the result.
    void answerRead(uint64_t req_id, const std::string& bytes, bool with_end_frame = true, size_t chunk = 300) {
        const auto rid = static_cast<uint32_t>(req_id);
        uint32_t seq   = 0;
        for (size_t at = 0; at < bytes.size(); at += chunk) {
            std::string f = encodeHeader({rid, seq++, 0, kKindPrisma});
            f += bytes.substr(at, chunk);
            svc_.onBinary(conn_, f);
        }
        if (with_end_frame) svc_.onBinary(conn_, encodeHeader({rid, seq, 1, kKindPrisma}));
        Json::Value r(Json::objectValue);
        r["t"]      = "result";
        r["req_id"] = static_cast<Json::UInt64>(req_id);
        r["ok"]     = true;
        r["result"]["prisma_read"]["ok"] = true;
        r["result"]["prisma_read"]["answered"] = 6;
        r["result"]["prisma_read"]["asked"] = 6;
        text(r);
    }
    void answerFailed(uint64_t req_id, const std::string& token) {
        Json::Value r(Json::objectValue);
        r["t"]                              = "result";
        r["req_id"]                         = static_cast<Json::UInt64>(req_id);
        r["ok"]                             = false;
        r["error"]                          = token;
        r["result"]["prisma_read"]["ok"]    = false;
        r["result"]["prisma_read"]["error"] = token;
        text(r);
    }

    std::vector<Json::Value> down;

private:
    MuleService& svc_;
    uint64_t     conn_{0};
    uint32_t     seq_{0};
};

class MulePrismaTest : public ::testing::Test {
protected:
    fs::path dir_;
    std::unique_ptr<MuleService> svc_;
    std::unique_ptr<MulePrisma> pr_;
    std::vector<std::pair<std::string, std::string>> nights_;

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("mule_prisma_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
        MuleService::Options o;
        o.data_dir = dir_.string();
        o.root     = (dir_ / "mule").string();
        svc_ = std::make_unique<MuleService>(o, std::make_shared<As11NightWriter>(o.data_dir, hostLocalClock()));
        MulePrisma::Options p;
        p.data_dir   = o.data_dir;
        p.units_root = o.root;
        pr_ = std::make_unique<MulePrisma>(p, *svc_);
        svc_->setAnswerHook([this](const MuleService::Answered& a) { pr_->onAnswer(a); });
        svc_->addStateHook([this](const std::string& s, const Json::Value& st) { pr_->onState(s, st); });
        svc_->setLiveFrameHook([this](const std::string& s, const std::string& f) { pr_->onLiveFrame(s, f); });
        pr_->setNightListener([this](const std::string& s, const std::string& d) { nights_.emplace_back(s, d); });
    }
    void TearDown() override {
        pr_.reset();
        svc_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    PrismaStore store() const { return PrismaStore(dir_.string()); }
    int rawFiles() const {
        int n = 0;
        std::error_code ec;
        const fs::path raw = fs::path(store().machineDir(kSerial)) / "raw";
        if (!fs::exists(raw, ec)) return 0;
        for (const auto& e : fs::directory_iterator(raw, ec)) (void)e, ++n;
        return n;
    }
    bool rawHas(const std::string& name) const {
        std::error_code ec;
        const fs::path raw = fs::path(store().machineDir(kSerial)) / "raw";
        if (!fs::exists(raw, ec)) return false;
        for (const auto& e : fs::directory_iterator(raw, ec))
            if (e.path().filename().string().find(name) != std::string::npos) return true;
        return false;
    }
    Json::Value unitCommand(uint64_t req) const {
        const Json::Value status = svc_->status();
        for (const auto& u : status["units"])
            for (const auto& c : u["commands"])
                if (c["req_id"].asUInt64() == req) return c;
        return Json::Value(Json::nullValue);
    }
};

}  // namespace

TEST_F(MulePrismaTest, TheCommandsAreCheckedBeforeTheyGo) {
    FakeUnit unit(*svc_);
    unit.hello(FakeUnit::prismaState(true, false, false));
    auto q = [&](const Json::Value& r) { return svc_->queueCommand(kUnit, r).status; };
    Json::Value r(Json::objectValue);
    r["cmd"] = "prisma_bond";
    EXPECT_EQ(q(r), 400) << "an action is needed";
    r["action"] = "pair";
    EXPECT_EQ(q(r), 400);
    r["action"] = "code";
    r["code"]   = "12345";
    EXPECT_EQ(q(r), 400) << "four digits";
    r["code"] = "12a4";
    EXPECT_EQ(q(r), 400);
    r["code"] = "1234";
    EXPECT_EQ(q(r), 200);
    EXPECT_EQ(unit.last("prisma_bond")["action"].asString(), "code");
    EXPECT_EQ(unit.last("prisma_bond")["code"].asString(), "1234");

    Json::Value c(Json::objectValue);
    c["cmd"]                   = "config";
    c["config"]["ble_machine"] = "prisma";
    c["confirm"]               = true;
    EXPECT_EQ(q(c), 200) << "prisma is a Bluetooth machine a unit reads";
    c["config"]["ble_machine"] = "lowenstein";
    EXPECT_EQ(q(c), 400);
}

TEST_F(MulePrismaTest, TheLiveFramesMakeTheRunAndItsNight) {
    long long clock = 1893456000;   // 2030-01-01 00:00 UTC, made up
    pr_->setClock([&clock] { return clock; });
    FakeUnit unit(*svc_);
    unit.hello(FakeUnit::prismaState(true, true, true, "idle"));
    EXPECT_EQ(svc_->status()["units"][0]["mode"].asString(), "prisma_ble");
    unit.live(machineFrame(1, "device_ident_set", str(std::string("DT,146;EDT,3;DSN,") + kSerial)));
    unit.live(machineFrame(3, "therapy_set", str("therapy")));
    // An hour of the 1 Hz line, a sample a minute.
    for (int i = 0; i < 60; ++i) {
        clock += 60;
        unit.live(machineFrame(5 + 2 * static_cast<uint32_t>(i), "onlinevalues_set",
                               str("ML,2;SSRT,0;SSR,0;LFM,23;TBF,1;BF,14;P,1212")));
    }
    // A damaged frame is not recorded.
    Bytes bad = machineFrame(199, "onlinevalues_set", str("ML,9;P,9999"));
    bad[12] ^= 1;
    unit.live(bad);
    const Json::Value v = pr_->view(kUnit);
    EXPECT_EQ(v["machine"].asString(), kSerial);
    EXPECT_EQ(v["live"]["mask_level"].asInt(), 2) << "the damaged frame's 9 is not shown";
    clock += 30;
    unit.live(machineFrame(201, "therapy_set", str("idle")));
    ASSERT_EQ(nights_.size(), 1u) << "the stop writes the summary-only night";
    EXPECT_EQ(nights_[0].first, kSerial);
    EXPECT_FALSE(store().nights(10).empty());
    EXPECT_EQ(store().nights(10)[0]["serial"].asString(), kSerial);
}

TEST_F(MulePrismaTest, TheNightHeldSinceTheStopIsAskedForOnItsAppearanceOnce) {
    FakeUnit unit(*svc_);
    unit.hello(FakeUnit::prismaState(true, true, true, "on"));
    EXPECT_EQ(unit.count("prisma_read"), 0u);
    // Held while therapy still runs (a second run): not asked.
    unit.state(FakeUnit::prismaState(true, true, true, "on", "whole"));
    EXPECT_EQ(unit.count("prisma_read"), 0u) << "never during therapy";
    unit.state(FakeUnit::prismaState(true, true, true, "idle"));
    unit.state(FakeUnit::prismaState(true, true, true, "idle", "whole"));
    ASSERT_EQ(unit.count("prisma_read"), 1u) << "the held night is the event";
    // The same hold said again (the unit's minute state) asks nothing more.
    unit.state(FakeUnit::prismaState(true, true, true, "idle", "whole"));
    EXPECT_EQ(unit.count("prisma_read"), 1u);
    EXPECT_TRUE(unitCommand(unit.last("prisma_read")["req_id"].asUInt64())["automatic"].asBool());
}

TEST_F(MulePrismaTest, AReadIsStoredAsTheDirectReadStoresIt) {
    FakeUnit unit(*svc_);
    unit.hello(FakeUnit::prismaState(true, true, true, "idle"));
    ASSERT_EQ(pr_->readNow(kUnit).status, 200);
    const auto req = unit.last("prisma_read")["req_id"].asUInt64();
    const long long wall = 1893477600;   // 2030-01-02 06:00 UTC, made up
    unit.answerRead(req, fullRead(wall));
    EXPECT_EQ(rawFiles(), 5) << "the five answers the direct read keeps raw";
    for (const char* n : {"sd2cloud_set", "statistic_durations_set", "configuration_set", "device_log_info_set",
                          "base_datetime_set"})
        EXPECT_TRUE(rawHas(n)) << n;
    EXPECT_FALSE(nights_.empty()) << "the bundle's day becomes a night";
    const auto st = store().load();
    ASSERT_TRUE(st.machines.count(kSerial));
    EXPECT_EQ(st.machines.at(kSerial).firmware, "0.0.1");
    EXPECT_EQ(st.machines.at(kSerial).last_files, 5);
    EXPECT_TRUE(st.machines.at(kSerial).last_error.empty()) << st.machines.at(kSerial).last_error;
    const Json::Value v = pr_->view(kUnit);
    EXPECT_EQ(v["last_read"]["files"].asInt(), 5);
    EXPECT_EQ(v["last_read"]["answered"].asInt(), 6);
    EXPECT_TRUE(v["last_read"].isMember("at"));
    EXPECT_EQ(v["firmware"].asString(), "0.0.1");
    EXPECT_NE(unitCommand(req)["outcome"].asString().find("5 answer(s) stored"), std::string::npos);
}

TEST_F(MulePrismaTest, ABrokenOrRefusedReadStoresNothing) {
    FakeUnit unit(*svc_);
    unit.hello(FakeUnit::prismaState(true, true, true, "idle"));
    // A file with no END (the link went mid-file): nothing kept.
    ASSERT_EQ(pr_->readNow(kUnit).status, 200);
    auto req = unit.last("prisma_read")["req_id"].asUInt64();
    std::string cut = fullRead(1893477600);
    cut.resize(cut.size() - 8);
    unit.answerRead(req, cut);
    EXPECT_EQ(rawFiles(), 0);
    EXPECT_FALSE(pr_->view(kUnit)["last_read"]["error"].asString().empty());
    // The miner said why it read nothing.
    ASSERT_EQ(pr_->readNow(kUnit).status, 200);
    req = unit.last("prisma_read")["req_id"].asUInt64();
    unit.answerFailed(req, "therapy");
    EXPECT_EQ(pr_->view(kUnit)["last_read"]["error"].asString(), "therapy");
    EXPECT_EQ(rawFiles(), 0);
}

TEST_F(MulePrismaTest, ReadNowSaysWhyNot) {
    EXPECT_EQ(pr_->readNow(kUnit).status, 404);
    FakeUnit unit(*svc_);
    unit.hello(FakeUnit::prismaState(false, false, false));
    EXPECT_EQ(pr_->readNow(kUnit).body["result"].asString(), "mode_off");
    unit.state(FakeUnit::prismaState(true, false, false));
    EXPECT_EQ(pr_->readNow(kUnit).body["result"].asString(), "not_paired");
    unit.state(FakeUnit::prismaState(true, true, true, "on"));
    EXPECT_EQ(pr_->readNow(kUnit).body["result"].asString(), "therapy");
    unit.state(FakeUnit::prismaState(true, true, true, "idle"));
    EXPECT_EQ(pr_->readNow(kUnit).status, 200);
    EXPECT_EQ(pr_->readNow(kUnit).body["result"].asString(), "busy") << "one read at a time";
}
