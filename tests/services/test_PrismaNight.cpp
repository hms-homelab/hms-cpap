// SDD-085: what a prisma read leaves on disk (prisma.json, the raw answers,
// the runs) and the summary-only night a night's runs become (D4).

#include "services/PrismaLiveStats.h"
#include "services/PrismaNight.h"
#include "services/PrismaStore.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

constexpr long long kT0 = 1893492000;   // made up

class PrismaStoreTest : public ::testing::Test {
protected:
    fs::path dir_;
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("prisma_store_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
};

PrismaStore::Sample sample(long long t, double p, double leak, double bf) {
    PrismaStore::Sample s;
    s.t = t;
    s.v.pressure_hpa = p;
    s.v.leak = leak;
    s.v.breath_rate = bf;
    s.v.mask_level = 1;
    return s;
}

}  // namespace

TEST_F(PrismaStoreTest, ThePairingAndTheKeyArePrivate) {
    PrismaStore st(dir_.string());
    PrismaStore::State s;
    PrismaStore::Paired p;
    p.address = "aa:bb";
    p.name = "prismaSMART *000001";
    p.serial = "00000001";
    p.key_pem = "-----BEGIN PRIVATE KEY-----\nmade up\n-----END PRIVATE KEY-----\n";
    p.paired_at = kT0;
    s.paired = p;
    ASSERT_TRUE(st.save(s));
    EXPECT_EQ(st.jsonPath(), (dir_ / "prisma" / "prisma.json").string());
#ifndef _WIN32
    const auto perms = fs::status(st.jsonPath()).permissions();
    EXPECT_EQ(perms & (fs::perms::group_all | fs::perms::others_all), fs::perms::none);
#endif
    const auto back = st.load();
    ASSERT_TRUE(back.paired.has_value());
    EXPECT_EQ(back.paired->key_pem, p.key_pem);
    EXPECT_EQ(back.paired->serial, "00000001");
    EXPECT_EQ(back.paired->paired_at, kT0);
}

TEST_F(PrismaStoreTest, AFirmwareChangeKeepsTheOneBefore) {
    PrismaStore st(dir_.string());
    ASSERT_TRUE(st.noteFirmware("00000001", "1.00.0001", kT0));
    ASSERT_TRUE(st.noteFirmware("00000001", "1.00.0001", kT0 + 10));
    auto m = st.load().machines.at("00000001");
    EXPECT_EQ(m.firmware, "1.00.0001");
    EXPECT_TRUE(m.firmware_before.empty());
    ASSERT_TRUE(st.noteFirmware("00000001", "1.00.0002", kT0 + 20));
    m = st.load().machines.at("00000001");
    EXPECT_EQ(m.firmware, "1.00.0002");
    EXPECT_EQ(m.firmware_before, "1.00.0001");
    EXPECT_EQ(m.firmware_changed_at, kT0 + 20);
}

TEST_F(PrismaStoreTest, RawAnswersAreKeptAsTheyCame) {
    PrismaStore st(dir_.string());
    prisma::Bytes payload = {'{', '}', 0, 0};
    const std::string rel = st.writeRaw("00000001", "sd2cloud_set", payload, kT0);
    ASSERT_FALSE(rel.empty());
    EXPECT_EQ(rel.rfind("prisma/00000001/raw/", 0), 0u);
    EXPECT_NE(rel.find("-sd2cloud_set.txt"), std::string::npos);
    std::ifstream in(dir_ / rel, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(s.size(), 4u);   // padding and all
}

TEST_F(PrismaStoreTest, ARunRoundTripsThroughItsFile) {
    PrismaStore st(dir_.string());
    ASSERT_TRUE(st.runStarted("00000001", kT0));
    ASSERT_TRUE(st.runSample("00000001", kT0, sample(kT0 + 1, 6.0, 12, 14)));
    PrismaStore::Sample partial;
    partial.t = kT0 + 2;
    partial.v.pressure_hpa = 6.11;
    ASSERT_TRUE(st.runSample("00000001", kT0, partial));
    ASSERT_TRUE(st.runEnded("00000001", kT0, kT0 + 3, "therapy_off"));
    const auto runs = st.runs("00000001", PrismaStore::sleepDay(kT0));
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_EQ(runs[0].start, kT0);
    EXPECT_EQ(runs[0].end, kT0 + 3);
    EXPECT_EQ(runs[0].ended_by, "therapy_off");
    ASSERT_EQ(runs[0].samples.size(), 2u);
    EXPECT_DOUBLE_EQ(*runs[0].samples[0].v.leak, 12.0);
    EXPECT_DOUBLE_EQ(*runs[0].samples[1].v.pressure_hpa, 6.11);
    EXPECT_FALSE(runs[0].samples[1].v.leak.has_value());
    // Another sleep day has none.
    EXPECT_TRUE(st.runs("00000001", PrismaStore::sleepDay(kT0 + 3 * 86400)).empty());
}

TEST(PrismaNight, ARunsUsageAndFiguresAreTheNight) {
    PrismaStore::Run a;
    a.start = kT0;
    a.end = kT0 + 3600;
    a.ended_by = "therapy_off";
    for (int i = 0; i < 10; ++i) a.samples.push_back(sample(kT0 + i * 60, 6.0 + i * 0.1, i, 12 + i));
    PrismaStore::Run b;   // the link dropped: the last value heard ends it
    b.start = kT0 + 7200;
    b.samples.push_back(sample(kT0 + 7260, 7.0, 50, 15));
    b.samples.push_back(sample(kT0 + 7500, 7.5, 60, 16));
    const auto n = prisma_night::summarize("00000001", "2030-01-01", {a, b}, kT0 + 86400);
    ASSERT_TRUE(n.isObject());
    EXPECT_TRUE(n["summary_only"].asBool());
    EXPECT_FALSE(n["oscar_export"].asBool());
    EXPECT_EQ(n["source"].asString(), "ble-prisma");
    EXPECT_EQ(n["usage_seconds"].asInt64(), 3600 + 300);
    ASSERT_EQ(n["runs"].size(), 2u);
    EXPECT_EQ(n["runs"][1]["ended_by"].asString(), "link_lost");
    EXPECT_DOUBLE_EQ(n["pressure_hpa"]["max"].asDouble(), 7.5);
    EXPECT_DOUBLE_EQ(n["leak"]["max"].asDouble(), 60.0);
    EXPECT_EQ(n["leak"]["unit"].asString(), "unconfirmed");
    EXPECT_EQ(n["samples"].asUInt64(), 12u);
    // Never an index it does not have.
    EXPECT_FALSE(n.isMember("ahi"));
    EXPECT_FALSE(n.isMember("events"));
}

TEST(PrismaNight, NoTherapyIsNoNight) {
    EXPECT_TRUE(prisma_night::summarize("x", "2030-01-01", {}, kT0).isNull());
    PrismaStore::Run empty;
    empty.start = kT0;
    empty.end = kT0;
    EXPECT_TRUE(prisma_night::summarize("x", "2030-01-01", {empty}, kT0).isNull());
}

TEST(PrismaNight, PercentilesAreNearestRank) {
    EXPECT_FALSE(prisma_night::percentile({}, 50).has_value());
    EXPECT_DOUBLE_EQ(*prisma_night::percentile({3, 1, 2}, 50), 2.0);
    EXPECT_DOUBLE_EQ(*prisma_night::percentile({1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, 95), 10.0);
    EXPECT_DOUBLE_EQ(*prisma_night::percentile({5}, 0), 5.0);
}

TEST_F(PrismaStoreTest, NightsAreListedNewestFirst) {
    PrismaStore st(dir_.string());
    for (const char* day : {"2030-01-01", "2030-01-03", "2030-01-02"}) {
        Json::Value n(Json::objectValue);
        n["sleep_day"] = day;
        n["summary_only"] = true;
        ASSERT_TRUE(st.writeNight("00000001", n));
    }
    const auto nights = st.nights(2);
    ASSERT_EQ(nights.size(), 2u);
    EXPECT_EQ(nights[0]["sleep_day"].asString(), "2030-01-03");
    EXPECT_EQ(nights[1]["sleep_day"].asString(), "2030-01-02");
}

TEST(PrismaLive, ShowsTheLineWhileTherapyRunsAndForgetsItAfter) {
    long long now = kT0;
    PrismaLiveStats live([&] { return now; });
    EXPECT_FALSE(live.toJson(true)["streaming"].asBool());
    live.connected(true);
    live.therapy(prisma::Therapy::On);
    prisma::OnlineValues v;
    v.mask_level = 2;
    v.leak = 18;
    v.pressure_hpa = 6.0;
    v.breath_rate = 13;
    live.values(v);
    now += 3;
    auto j = live.toJson(true);
    EXPECT_TRUE(j["streaming"].asBool());
    EXPECT_EQ(j["age_s"].asInt64(), 3);
    EXPECT_EQ(j["mask_level"].asInt(), 2);
    EXPECT_DOUBLE_EQ(j["pressure_hpa"].asDouble(), 6.0);
    EXPECT_FALSE(live.toJson(false)["streaming"].asBool());   // switched off in Settings
    live.therapy(prisma::Therapy::Idle);
    j = live.toJson(true);
    EXPECT_FALSE(j["streaming"].asBool());
    EXPECT_FALSE(j.isMember("pressure_hpa"));
    live.connected(false);
    EXPECT_FALSE(live.toJson(true)["connected"].asBool());
}
