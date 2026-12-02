// Parser SDD-015 (W10 amends SDD-085 D4): a prisma night read only over
// Bluetooth is written as the card files a prisma SMART max writes, for OSCAR
// and SleepHQ. Every value here is made up (serial 00000001, a night in 2030).

#include "services/PrismaCardTree.h"
#include "services/PrismaStore.h"
#include "services/SleepHqExportService.h"
#include "PosixCompat.h"   // setenv / unsetenv on MSVC

#include <cpapdash/parser/EDFFile.h>
#include <cpapdash/parser/PrismaParser.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

constexpr long long kRun = 1894581000;   // 2030-01-14, mid-evening in any zone that matters

std::string escaped(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o.push_back('\\');
        o.push_back(c);
    }
    return o;
}

// The machine's wall epoch at 02:00 on the morning after `sleep_day` (YYYY-MM-DD).
long long wallAfter(const std::string& sleep_day) {
    std::tm tm{};
    tm.tm_year = std::stoi(sleep_day.substr(0, 4)) - 1900;
    tm.tm_mon = std::stoi(sleep_day.substr(5, 2)) - 1;
    tm.tm_mday = std::stoi(sleep_day.substr(8, 2));
#ifdef _WIN32
    const long long midnight = _mkgmtime(&tm);
#else
    const long long midnight = timegm(&tm);
#endif
    return midnight + 26 * 3600;
}

const std::string kConfiguration =
    R"({"version":"1.10.7","acfl":0,"devid":"0x92","cfg": {"1":146,"6":2,"9":400,"10":2000,"38":1300},"crc": "0x00000000"})";

std::string statisticsFor(const std::string& sleep_day) {
    return R"({"version":"1.2.4","date":"0","use":{"1":5,"4":6},"days":[{"day":{"5":)" +
           std::to_string(wallAfter(sleep_day)) + R"(,"6":5,"17":0,"18":0,"50":6}}],"crc":"0x00000000"})";
}

std::string bundleFor(const std::string& sleep_day) {
    return R"({"configuration":")" + escaped(kConfiguration) + R"(","statistics":")" +
           escaped(statisticsFor(sleep_day)) + R"(","signature":"AAAA","certificate":"none"})";
}

prisma::Bytes bytes(const std::string& s) { return prisma::Bytes(s.begin(), s.end()); }

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

class PrismaCardTreeTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() / ("hms_prisma_tree_" + std::to_string(::time(nullptr)) + "_" +
                                            std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(dir_);
        store_ = std::make_unique<PrismaStore>((dir_ / "data").string());
        day_ = PrismaStore::sleepDay(kRun);
        compact_ = day_.substr(0, 4) + day_.substr(5, 2) + day_.substr(8, 2);
        root_ = (dir_ / "archive" / "prisma").string();
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // One therapy run of `n` seconds, 1 Hz, and the after-night read.
    void night(int n, bool with_bundle = true) {
        ASSERT_TRUE(store_->runStarted(kSerial, kRun));
        for (int i = 0; i < n; ++i) {
            PrismaStore::Sample s;
            s.t = kRun + i;
            s.v.pressure_hpa = 4.0 + 0.1 * (i % 3);
            s.v.breath_rate = 12 + i % 4;
            s.v.leak = i % 5;
            s.v.mask_level = 1;
            s.v.soft_start_running = false;
            s.v.soft_start_remaining = 0;
            s.v.breath_phase = 1;
            ASSERT_TRUE(store_->runSample(kSerial, kRun, s));
        }
        ASSERT_TRUE(store_->runEnded(kSerial, kRun, kRun + n, "therapy_off"));
        const long long at = kRun + n + 60;
        if (with_bundle) {
            std::string padded = bundleFor(day_);
            padded.append(16, '\0');
            ASSERT_FALSE(store_->writeRaw(kSerial, "sd2cloud_set", bytes(padded), at).empty());
        }
        ASSERT_FALSE(store_->writeRaw(kSerial, "configuration_set", bytes(kConfiguration), at).empty());
        // The machine's UTC 30 s ahead of the reader's, its zone +1 h.
        const std::time_t m = static_cast<std::time_t>(at + 30);
        std::tm g{};
#ifdef _WIN32
        gmtime_s(&g, &m);
#else
        gmtime_r(&m, &g);
#endif
        char b[32];
        std::strftime(b, sizeof b, "%Y%m%d%H%M%S", &g);
        ASSERT_FALSE(store_->writeRaw(kSerial, "base_datetime_set", bytes(std::string(b) + ",3600"), at).empty());
    }

    std::string nightDir() const { return root_ + "/0000000001/" + compact_; }

    const std::string kSerial = "00000001";
    fs::path dir_;
    std::unique_ptr<PrismaStore> store_;
    std::string day_, compact_, root_;
};

}  // namespace

TEST_F(PrismaCardTreeTest, TheBluetoothNightIsWrittenAndReadsBack) {
    night(150);
    const auto r = prisma_tree::writeNight(*store_, kSerial, day_, root_, false, false, 0);
    ASSERT_EQ(r.outcome, prisma_tree::Outcome::Written) << r.error;

    // The machine's own strings, byte for byte; no .pscloud until W5's check.
    EXPECT_EQ(slurp(fs::path(root_) / "config.pscfg"), kConfiguration);
    EXPECT_EQ(slurp(fs::path(root_) / "statistic.psstat"), statisticsFor(day_));
    EXPECT_FALSE(fs::exists(fs::path(root_) / "Upload_1.pscloud"));

    const fs::path run = fs::path(nightDir()) / "9000";
    const std::string sig = slurp(run / "signal_900.wmedf");
    const std::string ev = slurp(run / "event_900.xml");
    ASSERT_FALSE(sig.empty());
    EXPECT_NE(ev.find("written from Bluetooth"), std::string::npos);

    // W6: the header carries the machine's wall clock (reader + 1 h + 30 s).
    const std::time_t w = static_cast<std::time_t>(kRun + 3600 + 30);
    std::tm g{};
#ifdef _WIN32
    gmtime_s(&g, &w);
#else
    gmtime_r(&w, &g);
#endif
    char hhmmss[16];
    std::strftime(hhmmss, sizeof hhmmss, "%H.%M.%S", &g);
    EXPECT_EQ(sig.substr(176, 8), hhmmss);

    // The parser reads it back: 150 s, pressure about 4.1 hPa, no events but
    // the run's two markers.
    std::map<std::string, std::pair<const uint8_t*, size_t>> bufs = {
        {"signal_900.wmedf", {reinterpret_cast<const uint8_t*>(sig.data()), sig.size()}},
        {"event_900.xml", {reinterpret_cast<const uint8_t*>(ev.data()), ev.size()}},
    };
    cpapdash::parser::PrismaParser p;
    auto s = p.parseSessionFromBuffers(bufs, "dev", "prisma");
    ASSERT_TRUE(s);
    EXPECT_EQ(s->duration_seconds.value_or(0), 150);
    ASSERT_FALSE(s->breathing_summary.empty());
    EXPECT_NEAR(s->breathing_summary[0].avg_pressure, 4.1 * 1.0197, 0.01);
    // Parser SDD-015 §11: pressure only in the file; leak and breath rate stay
    // in hms-cpap's own night.
    EXPECT_FALSE(s->breathing_summary[0].leak_rate.has_value());
    EXPECT_FALSE(s->breathing_summary[0].respiratory_rate.has_value());
    EXPECT_EQ(s->events.size(), 2u);
    for (const auto& e : s->events) EXPECT_EQ(e.event_type, cpapdash::parser::EventType::OTHER);
}

TEST_F(PrismaCardTreeTest, NothingIsWrittenWhileTherapyRuns) {
    night(60);
    const auto r = prisma_tree::writeNight(*store_, kSerial, day_, root_, true, false, 0);
    EXPECT_EQ(r.outcome, prisma_tree::Outcome::TherapyOn);
    EXPECT_FALSE(fs::exists(root_));
}

TEST_F(PrismaCardTreeTest, TheCardWins) {
    night(60);
    // A card night of the same machine and day in the archive folder.
    const fs::path card = fs::path(dir_) / "card" / "0000000001" / compact_ / "0002";
    fs::create_directories(card);
    std::ofstream(card / "signal_008.wmedf") << "card";
    EXPECT_TRUE(prisma_tree::cardNightExists({(dir_ / "card").string()}, kSerial, day_));
    EXPECT_FALSE(prisma_tree::cardNightExists({(dir_ / "card").string()}, kSerial, "2030-02-01"));
    // The writer's own 9000 folder is never taken for a card.
    const fs::path own = fs::path(dir_) / "own" / "0000000001" / compact_ / "9000";
    fs::create_directories(own);
    std::ofstream(own / "signal_900.wmedf") << "ours";
    EXPECT_FALSE(prisma_tree::cardNightExists({(dir_ / "own").string()}, kSerial, day_));

    const auto r = prisma_tree::writeNight(*store_, kSerial, day_, root_, false, true, 0);
    EXPECT_EQ(r.outcome, prisma_tree::Outcome::CardWins);
    EXPECT_FALSE(fs::exists(root_));
}

TEST_F(PrismaCardTreeTest, ARewriteReplacesOnlyTheWritersOwnRuns) {
    night(60);
    // A card file that sits in the same night folder stays byte for byte.
    const fs::path card = fs::path(nightDir()) / "0002";
    fs::create_directories(card);
    std::ofstream(card / "signal_008.wmedf", std::ios::binary) << "card bytes";
    fs::create_directories(fs::path(nightDir()) / "9000");
    std::ofstream(fs::path(nightDir()) / "9000" / "signal_905.wmedf") << "stale";
    const auto r = prisma_tree::writeNight(*store_, kSerial, day_, root_, false, false, 0);
    ASSERT_EQ(r.outcome, prisma_tree::Outcome::Written) << r.error;
    EXPECT_EQ(slurp(card / "signal_008.wmedf"), "card bytes");
    EXPECT_FALSE(fs::exists(fs::path(nightDir()) / "9000" / "signal_905.wmedf"));
    EXPECT_TRUE(fs::exists(fs::path(nightDir()) / "9000" / "signal_900.wmedf"));
}

TEST_F(PrismaCardTreeTest, WithoutTheBundleTheRunIsStillWrittenFromTheConfiguration) {
    night(30, /*with_bundle=*/false);
    const auto r = prisma_tree::writeNight(*store_, kSerial, day_, root_, false, false, 0);
    ASSERT_EQ(r.outcome, prisma_tree::Outcome::Written) << r.error;
    EXPECT_EQ(slurp(fs::path(root_) / "config.pscfg"), kConfiguration);
    EXPECT_FALSE(fs::exists(fs::path(root_) / "statistic.psstat"));
}

TEST_F(PrismaCardTreeTest, NoArchiveFolderNoFiles) {
    night(30);
    EXPECT_EQ(prisma_tree::writeNight(*store_, kSerial, day_, "", false, false, 0).outcome,
              prisma_tree::Outcome::NoRoot);
    EXPECT_EQ(prisma_tree::treeRoot(""), "");
}

TEST_F(PrismaCardTreeTest, ABluetoothOnlyNightIsWrittenForOscarAndSkippedBySleepHq) {
    night(30);
    const std::string archive = (dir_ / "archive").string();
    ASSERT_EQ(prisma_tree::writeNight(*store_, kSerial, day_, root_, false, false, 0).outcome,
              prisma_tree::Outcome::Written);
    // The OSCAR tree is there, and no .pscloud (parser SDD-015 §12).
    EXPECT_TRUE(fs::exists(fs::path(nightDir()) / "9000" / "signal_900.wmedf"));
    EXPECT_FALSE(fs::exists(fs::path(root_) / "Upload_1.pscloud"));
    EXPECT_TRUE(prisma_tree::bluetoothOnlyNight(archive, compact_));

    // SleepHQ: skipped with its reason, never sent, not a failure (no retry).
    ::setenv("CPAP_ARCHIVE_DIR", archive.c_str(), 1);
    auto& shq = SleepHqExportService::getInstance();
    shq.resetForTest();
    EXPECT_TRUE(shq.exportDate(compact_));
    const auto o = shq.outcome(compact_);
    ASSERT_TRUE(o);
    EXPECT_EQ(o->status, "skipped");
    EXPECT_EQ(o->reason, "Bluetooth-only night: SleepHQ needs the card");
    ::unsetenv("CPAP_ARCHIVE_DIR");
    shq.resetForTest();
}

TEST_F(PrismaCardTreeTest, ACardNightStillGoesToSleepHq) {
    night(30);
    const std::string archive = (dir_ / "archive").string();
    ASSERT_EQ(prisma_tree::writeNight(*store_, kSerial, day_, root_, false, false, 0).outcome,
              prisma_tree::Outcome::Written);
    // The prisma card's own run beside it: not Bluetooth-only any more.
    const fs::path card = fs::path(nightDir()) / "0002";
    fs::create_directories(card);
    std::ofstream(card / "signal_008.wmedf") << "card";
    EXPECT_FALSE(prisma_tree::bluetoothOnlyNight(archive, compact_));
    fs::remove_all(card);
    // A ResMed card night in DATALOG/ of the same date: also a card night.
    const fs::path datalog = dir_ / "archive" / "DATALOG" / compact_;
    fs::create_directories(datalog);
    std::ofstream(datalog / "20300114_230000_BRP.edf") << "x";
    EXPECT_FALSE(prisma_tree::bluetoothOnlyNight(archive, compact_));
    const auto files =
        SleepHqExportService::collectExportFiles(compact_, datalog.string(), archive);
    ASSERT_FALSE(files.empty());
    EXPECT_EQ(files[0].import_path, "DATALOG/" + compact_);

}

TEST_F(PrismaCardTreeTest, NoWrittenNightIsNotBluetoothOnly) {
    EXPECT_FALSE(prisma_tree::bluetoothOnlyNight((dir_ / "archive").string(), compact_));
    EXPECT_FALSE(prisma_tree::bluetoothOnlyNight("", compact_));
}
