// SDD-085 amendment A: the per-day statistics inside a prisma's sd2cloud
// bundle, decoded with the provisional names, and a night that carries them
// without ever computing an index. Every value is made up.

#include "services/PrismaNight.h"
#include "services/PrismaStatistics.h"

#include <gtest/gtest.h>

using namespace hms_cpap;

namespace {

constexpr long long kWall = 1893549600;   // 2030-01-02 02:00 machine wall time, made up

std::string escaped(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o.push_back('\\');
        o.push_back(c);
    }
    return o;
}

std::string statistics() {
    std::string bins10 = "[600";
    for (int i = 1; i < 20; ++i) bins10 += ",0";
    bins10 += "]";
    std::string bins21 = "[9,2,3";
    for (int i = 3; i < 33; ++i) bins21 += ",0";
    bins21 += "]";
    return R"({"version":"0.0.0","date":"1893499200","use":{"1":25,"2":0,"3":25,"4":30,"31":1893551100},)"
           R"("days":[{"day":{"cfg":"{\"cfg\":{\"1\":1}}","5":)" + std::to_string(kWall) +
           R"(,"6":25,"7":0,"10":)" + bins10 + R"(,"16":0,"17":2,"18":1,"19":0,"20":3,"21":)" + bins21 +
           R"(,"47":25,"50":30}}],"crc":"0x00000000"})";
}

std::string bundle() {
    return R"({"configuration":"{}","statistics":")" + escaped(statistics()) +
           R"(","signature":"AAAA","certificate":"none"})";
}

}  // namespace

TEST(PrismaStatistics, TheSleepDayIsTheWallTimeTwelveHoursEarlier) {
    EXPECT_EQ(prisma_stats::sleepDayOfWall(kWall), "2030-01-01");
    EXPECT_EQ(prisma_stats::sleepDayOfWall(1893456000 + 13 * 3600), "2030-01-01");   // 13:00
    EXPECT_EQ(prisma_stats::sleepDayOfWall(1893456000 + 11 * 3600), "2029-12-31");   // 11:00
}

TEST(PrismaStatistics, TheBundleDecodesWithItsPaddingAndProvisionalNames) {
    std::string padded = bundle();
    padded.append(40, '\0');
    const auto b = prisma_stats::decode(padded);
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(b->version, "0.0.0");
    EXPECT_EQ(b->use_therapy_minutes, 25);
    EXPECT_EQ(b->use_powered_minutes, 30);
    ASSERT_EQ(b->days.size(), 1u);
    const auto& d = b->days[0];
    EXPECT_EQ(d.start_wall, kWall);
    EXPECT_EQ(d.sleep_day, "2030-01-01");
    EXPECT_EQ(d.therapy_minutes, 25);
    EXPECT_EQ(d.powered_minutes, 30);
    EXPECT_EQ(d.f17, 2);
    EXPECT_EQ(d.f18, 1);
    EXPECT_EQ(d.f20, 3);
    EXPECT_EQ(d.histogram_10.size(), 20u);
    EXPECT_EQ(d.histogram_10[0], 600);
    EXPECT_EQ(d.histogram_21.size(), 33u);
    EXPECT_FALSE(d.raw.isMember("cfg"));   // the config snapshot stays in the raw bundle

    const auto j = prisma_stats::toJson(d);
    EXPECT_TRUE(j["provisional"].asBool());
    EXPECT_EQ(j["therapy_minutes"].asInt(), 25);
    EXPECT_EQ(j["event_counts"]["f18_rera"].asInt(), 1);
    EXPECT_EQ(j["event_counts"]["f17_unresolved"].asInt(), 2);
    EXPECT_EQ(j["event_counts"]["f20_unresolved"].asInt(), 3);
    EXPECT_EQ(j["event_counts"]["f16_id1008_candidate"].asInt(), 0);
    EXPECT_EQ(j["raw"]["50"].asInt(), 30);
    EXPECT_FALSE(j.isMember("ahi"));
}

TEST(PrismaStatistics, ThirtySevenStandsInForSixWhenSixIsMissing) {
    const auto b = prisma_stats::decode(
        R"({"statistics":{"days":[{"day":{"5":)" + std::to_string(kWall) + R"(,"47":12}}]}})");
    ASSERT_TRUE(b.has_value());
    ASSERT_EQ(b->days.size(), 1u);
    EXPECT_EQ(b->days[0].therapy_minutes, 12);
    EXPECT_FALSE(b->days[0].powered_minutes.has_value());
}

TEST(PrismaStatistics, NotABundleIsNothing) {
    EXPECT_FALSE(prisma_stats::decode("").has_value());
    EXPECT_FALSE(prisma_stats::decode("DT,146").has_value());
    EXPECT_FALSE(prisma_stats::decode(R"({"configuration":"{}"})").has_value());
}

TEST(PrismaStatistics, ANightCarriesThemAndNeverAnIndex) {
    const auto b = prisma_stats::decode(bundle());
    ASSERT_TRUE(b.has_value());
    const auto stats = prisma_stats::toJson(b->days[0]);
    // A run heard live: usage from it, the machine's day beside it.
    PrismaStore::Run r;
    r.start = 1000;
    r.end = 1000 + 1500;
    r.ended_by = "therapy_off";
    const auto n = prisma_night::summarize("00000001", "2030-01-01", {r}, 5000, stats);
    ASSERT_TRUE(n.isObject());
    EXPECT_EQ(n["usage_from"].asString(), "live_runs");
    EXPECT_EQ(n["usage_seconds"].asInt64(), 1500);
    EXPECT_TRUE(n["machine_statistics"]["provisional"].asBool());
    EXPECT_FALSE(n.isMember("ahi"));
    // No run heard (the link was not up during therapy): the machine's minutes.
    const auto only = prisma_night::summarize("00000001", "2030-01-01", {}, 5000, stats);
    ASSERT_TRUE(only.isObject());
    EXPECT_EQ(only["usage_from"].asString(), "machine_statistics");
    EXPECT_EQ(only["usage_seconds"].asInt64(), 25 * 60);
    EXPECT_TRUE(only["summary_only"].asBool());
    EXPECT_FALSE(only.isMember("ahi"));
    // Neither: no night.
    EXPECT_TRUE(prisma_night::summarize("00000001", "2030-01-01", {}, 5000).isNull());
}
