// SDD-098 section 8: the watch's readings and stages filed on the three
// engines, repeats and late data, and the night's recording with no
// desaturation figures, shown only when the night has no other oximetry.
//
// SQLite always runs. MySQL and PostgreSQL run when their usual variables are
// set (MYSQL_TEST_HOST..., PGHOST...). Every row is this process's own (its
// source carries the pid, its nights are in 2099) and is deleted afterwards;
// nothing is dropped or truncated.
#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/PostgresDatabase.h"
#endif
#include "services/WatchStore.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"
#include "web/QueryService.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
using apple_health::Reading;
using apple_health::StageSegment;
namespace fs = std::filesystem;

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

long long utc(int y, int mo, int d, int h, int mi) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon  = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min  = mi;
    return static_cast<long long>(timegm_utc(&tm));
}

// The machine's clock in these tests: UTC-5.
const watch_night::WallOffset kEastern = [](long long) { return -5 * 3600LL; };

// 10 PM on 2099-03-10 at UTC-5.
const long long kBed = utc(2099, 3, 11, 3, 0);
constexpr long long kHour = 3600;
const char* kDay = "2099-03-10";

enum class Engine { SQLite, MySQL, Postgres };

const char* engineName(Engine e) {
    switch (e) {
        case Engine::SQLite:   return "SQLite";
        case Engine::MySQL:    return "MySQL";
        case Engine::Postgres: return "Postgres";
    }
    return "?";
}

class WatchStoreBackendTest : public ::testing::TestWithParam<Engine> {
protected:
    std::shared_ptr<IDatabase> open() {
        switch (GetParam()) {
            case Engine::SQLite: {
                auto lite = std::make_shared<SQLiteDatabase>(path_);
                return lite->connect() ? lite : nullptr;
            }
            case Engine::MySQL: {
#ifdef WITH_MYSQL
                auto my = std::make_shared<MySQLDatabase>(
                    envOr("MYSQL_TEST_HOST", ""), std::stoi(envOr("MYSQL_TEST_PORT", "3306")),
                    envOr("MYSQL_TEST_USER", ""), envOr("MYSQL_TEST_PASSWORD", ""),
                    envOr("MYSQL_TEST_DB", "hms_cpap_test"));
                return my->connect() ? my : nullptr;
#else
                return nullptr;
#endif
            }
            case Engine::Postgres: {
#ifdef WITH_POSTGRESQL
                auto pg = std::make_shared<PostgresDatabase>(
                    "host=" + envOr("PGHOST", "") + " port=" + envOr("PGPORT", "5432") +
                    " user=" + envOr("PGUSER", "maestro") + " password=" + envOr("PGPASSWORD", "") +
                    " dbname=" + envOr("PGDATABASE", "cpap_monitoring") + " connect_timeout=3");
                return pg->connect() ? pg : nullptr;
#else
                return nullptr;
#endif
            }
        }
        return nullptr;
    }

    void SetUp() override {
        watch_ = "sdd098-Watch-" + std::to_string(::getpid());
        path_ = (fs::temp_directory_path() / ("hms_watch_store_" + std::to_string(::getpid()) + ".db")).string();
        if (GetParam() == Engine::SQLite) fs::remove(path_);
        if (GetParam() == Engine::MySQL && envOr("MYSQL_TEST_HOST", "").empty())
            GTEST_SKIP() << "MYSQL_TEST_HOST unset, skipping MySQL.";
        if (GetParam() == Engine::Postgres && envOr("PGHOST", "").empty())
            GTEST_SKIP() << "PGHOST unset, skipping PostgreSQL.";
        db_ = open();
        if (!db_) GTEST_SKIP() << "no usable " << engineName(GetParam());
        watch_store::ensureTables(*db_);
        cleanup();
    }

    void TearDown() override {
        if (db_) cleanup();
        db_.reset();
        if (GetParam() == Engine::SQLite)
            for (const auto* s : {"", "-wal", "-shm"}) {
                std::error_code ec;
                fs::remove(path_ + s, ec);
            }
    }

    /// Only this process's rows: its sources, its recordings, its ring file.
    void cleanup() {
        const DbType dt = db_->dbType();
        const std::string like = "sdd098-%-" + std::to_string(::getpid());
        for (const char* table : {"watch_readings", "watch_sleep_stages"})
            db_->executeQuery(std::string("DELETE FROM ") + table + " WHERE source LIKE " +
                              sql::param(1, dt), {like});
        const std::string mine =
            "(device_name LIKE " + sql::param(1, dt) + " OR filename = " + sql::param(2, dt) + ")";
        db_->executeQuery("DELETE FROM oximetry_samples WHERE oximetry_session_id IN"
                          " (SELECT id FROM oximetry_sessions WHERE " + mine + ")",
                          {like, ringFile()});
        db_->executeQuery("DELETE FROM oximetry_sessions WHERE " + mine, {like, ringFile()});
    }

    std::string ringFile() const { return "sdd098_ring_" + std::to_string(::getpid()) + ".vld"; }

    std::vector<StageSegment> stages() const {
        return {
            {kBed, kBed + 8 * kHour, apple_health::kStageInBed, watch_},
            {kBed + 600, kBed + 3 * kHour, apple_health::kStageCore, watch_},
            {kBed + 3 * kHour, kBed + 7 * kHour, apple_health::kStageRem, watch_},
        };
    }

    Reading spo2(long long at, double v) const { return {apple_health::kKindSpo2, at, v, watch_}; }
    Reading hr(long long at, double v) const { return {apple_health::kKindHeartRate, at, v, watch_}; }

    Json::Value nightRow() {
        const auto rows = db_->executeQuery(
            "SELECT * FROM oximetry_sessions WHERE filename = " + sql::param(1, db_->dbType()),
            {watch_night::watchNightFilename(kDay, watch_)});
        return rows.empty() ? Json::Value(Json::nullValue) : rows[0];
    }

    int sampleCount() {
        const auto rows = db_->executeQuery(
            "SELECT COUNT(*) AS n FROM oximetry_samples WHERE oximetry_session_id IN"
            " (SELECT id FROM oximetry_sessions WHERE filename = " + sql::param(1, db_->dbType()) + ")",
            {watch_night::watchNightFilename(kDay, watch_)});
        const Json::Value& n = rows[0]["n"];
        return n.isString() ? std::atoi(n.asCString()) : n.asInt();
    }

    std::shared_ptr<IDatabase> db_;
    std::string path_;
    std::string watch_;
};

}  // namespace

TEST_P(WatchStoreBackendTest, TheSameBatchTwiceIsHeldOnce) {
    const std::vector<Reading> readings = {spo2(kBed + kHour, 96), spo2(kBed + 2 * kHour, 94),
                                           hr(kBed + kHour, 55)};
    auto first = watch_store::fileReadings(*db_, readings);
    EXPECT_TRUE(first.ok);
    EXPECT_EQ(first.added, 3);
    EXPECT_EQ(first.held, 0);
    auto again = watch_store::fileReadings(*db_, readings);
    EXPECT_TRUE(again.ok);
    EXPECT_EQ(again.added, 0);
    EXPECT_EQ(again.held, 3);

    auto s1 = watch_store::fileStages(*db_, stages(), kEastern);
    EXPECT_EQ(s1.added, 3);
    auto s2 = watch_store::fileStages(*db_, stages(), kEastern);
    EXPECT_EQ(s2.added, 0);
    EXPECT_EQ(s2.held, 3);
}

TEST_P(WatchStoreBackendTest, TheSameReadingFromAnotherSourceIsHeldOnce) {
    // Health Auto Export names the watch; a Shortcut cannot. The same night
    // sent both ways is one night (Albin, 2026-12-10: "treat identical
    // reading as one").
    const std::string other = "sdd098-Other-" + std::to_string(::getpid());
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 96), hr(kBed + kHour, 58)});
    const auto again = watch_store::fileReadings(*db_, {
        {apple_health::kKindSpo2, kBed + kHour, 96.000000001, other},   // the same, as a fraction made a percent
        {apple_health::kKindHeartRate, kBed + kHour, 58, other},
        {apple_health::kKindHeartRate, kBed + kHour, 61, other},        // another value at that instant: kept
        {apple_health::kKindSpo2, kBed + 2 * kHour, 95, other},         // new
        {apple_health::kKindSpo2, kBed + 2 * kHour, 95, watch_},        // its twin in the same batch
    });
    EXPECT_TRUE(again.ok);
    EXPECT_EQ(again.added, 2);
    EXPECT_EQ(again.held, 3);

    watch_store::fileStages(*db_, stages(), kEastern);
    auto twins = stages();
    for (auto& s : twins) s.source = other;
    const auto st = watch_store::fileStages(*db_, twins, kEastern);
    EXPECT_EQ(st.added, 0);
    EXPECT_EQ(st.held, 3);
}

TEST_P(WatchStoreBackendTest, OverlappingBatchesStoreTheirUnion) {
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 96), spo2(kBed + 2 * kHour, 94)});
    const auto second =
        watch_store::fileReadings(*db_, {spo2(kBed + 2 * kHour, 94), spo2(kBed + 3 * kHour, 95)});
    EXPECT_EQ(second.added, 1);
    EXPECT_EQ(second.held, 1);
    int mine = 0;
    for (const auto& r : watch_store::readingsBetween(*db_, kBed, kBed + 8 * kHour))
        if (r.source == watch_) ++mine;
    EXPECT_EQ(mine, 3);
}

TEST_P(WatchStoreBackendTest, ASegmentIsFiledUnderItsSleepDayOnTheMachinesClock) {
    watch_store::fileStages(*db_, stages(), kEastern);
    int mine = 0;
    for (const auto& s : watch_store::stagesOfDay(*db_, kDay))
        if (s.source == watch_) ++mine;
    EXPECT_EQ(mine, 3);   // 10 PM, 10:10 PM and 1 AM all belong to 03-10
    for (const auto& s : watch_store::stagesOfDay(*db_, "2099-03-11")) EXPECT_NE(s.source, watch_);
}

TEST_P(WatchStoreBackendTest, ReadingsWaitUntilTheSleepRecordArrives) {
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 96), hr(kBed + kHour + 30, 55)});
    EXPECT_TRUE(watch_store::rebuild(*db_, {kDay}, kEastern).empty());
    EXPECT_TRUE(nightRow().isNull());

    watch_store::fileStages(*db_, stages(), kEastern);
    const auto stored = watch_store::rebuild(*db_, {kDay}, kEastern);
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored[0], watch_night::watchNightFilename(kDay, watch_));
    EXPECT_FALSE(nightRow().isNull());
    EXPECT_EQ(sampleCount(), 1);
}

TEST_P(WatchStoreBackendTest, TheNightHasNoDesaturationFiguresAndIsOnTheMachinesClock) {
    watch_store::fileStages(*db_, stages(), kEastern);
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 96), spo2(kBed + 5 * kHour, 92),
                                     hr(kBed + kHour + 30, 55), hr(kBed + 4 * kHour, 61)});
    ASSERT_EQ(watch_store::rebuild(*db_, {kDay}, kEastern).size(), 1u);
    const Json::Value row = nightRow();
    ASSERT_FALSE(row.isNull());
    EXPECT_EQ(row["source"].asString(), kOximetrySourceAppleWatch);
    EXPECT_EQ(row["device_name"].asString(), watch_);
    EXPECT_EQ(row["device_id"].asString(), kOximetryDeviceId);
    for (const char* col : {"odi_3pct", "desat_count", "time_below_90", "time_below_88", "spo2_baseline"})
        EXPECT_TRUE(row[col].isNull()) << col;
    EXPECT_NEAR(std::atof(row["avg_spo2"].asString().c_str()), 94.0, 1e-6);
    EXPECT_NEAR(std::atof(row["min_spo2"].asString().c_str()), 92.0, 1e-6);
    EXPECT_NEAR(std::atof(row["avg_hr"].asString().c_str()), 58.0, 1e-6);
    // 11 PM on the machine's clock, stored as every oximetry row is.
    EXPECT_NE(row["start_time"].asString().find("2099-03-10"), std::string::npos)
        << row["start_time"].asString();
    EXPECT_NE(row["start_time"].asString().find("23:00"), std::string::npos)
        << row["start_time"].asString();
}

TEST_P(WatchStoreBackendTest, ALaterBatchReplacesTheNightsSamplesInOneRow) {
    watch_store::fileStages(*db_, stages(), kEastern);
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 96)});
    watch_store::rebuild(*db_, {kDay}, kEastern);
    EXPECT_EQ(sampleCount(), 1);

    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 96), spo2(kBed + 2 * kHour, 95),
                                     spo2(kBed + 3 * kHour, 93)});
    watch_store::rebuild(*db_, {kDay}, kEastern);
    EXPECT_EQ(sampleCount(), 3);
    const auto rows = db_->executeQuery(
        "SELECT COUNT(*) AS n FROM oximetry_sessions WHERE device_name = " +
            sql::param(1, db_->dbType()), {watch_});
    EXPECT_EQ(std::atoi(rows[0]["n"].asString().c_str()), 1);
}

TEST_P(WatchStoreBackendTest, ANightWithARingRecordingShowsTheRing) {
    watch_store::fileStages(*db_, stages(), kEastern);
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 91), spo2(kBed + 2 * kHour, 92)});
    watch_store::rebuild(*db_, {kDay}, kEastern);

    const DbType dt = db_->dbType();
    const std::string shown =
        "SELECT os.filename FROM oximetry_sessions os WHERE " + sql::sleepDay("os.start_time", dt) +
        " = " + sql::castDate(1, dt) + " AND " + sql::oxiNotSuperseded("os", dt);
    const auto has = [&](const std::string& filename) {
        for (const auto& r : db_->executeQuery(shown, {kDay}))
            if (r["filename"].asString() == filename) return true;
        return false;
    };
    const std::string watch_file = watch_night::watchNightFilename(kDay, watch_);
    EXPECT_TRUE(has(watch_file));   // alone on its night, the watch is what is shown

    // A ring's own file for the same night, on the machine's wall clock.
    cpapdash::parser::OximetrySession ring;
    ring.filename = ringFile();
    const auto start = std::chrono::system_clock::from_time_t(
        static_cast<std::time_t>(kBed - 5 * kHour + 600));
    for (int i = 0; i < 5; ++i) {
        cpapdash::parser::OximetrySample s{};
        s.timestamp = start + std::chrono::seconds(i * 4);
        s.spo2 = 97;
        s.heart_rate = 60;
        ring.samples.push_back(s);
    }
    ring.start_time = start;
    ring.end_time = ring.samples.back().timestamp;
    ring.duration_seconds = 16;
    ring.sample_interval = 4;
    ring.metrics.avg_spo2 = 97;
    IDatabase::OximetryOrigin origin;
    origin.source = kOximetrySourceRing;
    origin.device_name = watch_;   // so cleanup finds it
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, ring, origin));

    EXPECT_TRUE(has(ringFile()));
    EXPECT_FALSE(has(watch_file));          // the ring wins
    EXPECT_FALSE(nightRow().isNull());      // and the watch's row is still stored
}

TEST_P(WatchStoreBackendTest, AWatchNightIsInNeitherTheReportsChartNorItsRangeSummary) {
    watch_store::fileStages(*db_, stages(), kEastern);
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 91), spo2(kBed + 5 * kHour, 93)});
    ASSERT_EQ(watch_store::rebuild(*db_, {kDay}, kEastern).size(), 1u);
    // The report's per-night SpO2 and its range figures are of oximeter
    // recordings. (A populated database may hold other rows in 2099; none of
    // this night's can be the watch's.)
    for (const auto& p : db_->getOximetryNightlySpo2(kOximetryDeviceId, "20990310", "20990311"))
        EXPECT_FALSE(p.date == "20990310" && std::abs(p.avg_spo2 - 92.0) < 1e-6 &&
                     std::abs(p.min_spo2 - 91.0) < 1e-6)
            << "the watch's night is in the report's chart";
    if (GetParam() == Engine::SQLite) {   // its own scratch file: nothing else is there
        EXPECT_TRUE(db_->getOximetryNightlySpo2(kOximetryDeviceId, "20990310", "20990311").empty());
        EXPECT_FALSE(db_->getOximetryRangeSummary(kOximetryDeviceId, "20990310", "20990311").found);
    }
}

TEST_P(WatchStoreBackendTest, TheNightsSummarySaysSpotReadingsAndPrefersARecording) {
    watch_store::fileStages(*db_, stages(), kEastern);
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 91), spo2(kBed + 5 * kHour, 93),
                                     hr(kBed + kHour, 57)});
    watch_store::rebuild(*db_, {kDay}, kEastern);

    // Filed under the date its first sample has on the machine's clock.
    auto s = db_->getOximetrySummary(kOximetryDeviceId, "20990310", "20990311");
    ASSERT_TRUE(s.found);
    EXPECT_TRUE(s.spot_readings);
    EXPECT_NEAR(s.avg_spo2, 92.0, 1e-6);
    EXPECT_NEAR(s.min_spo2, 91.0, 1e-6);
    EXPECT_DOUBLE_EQ(s.odi_3pct, 0);          // NULL in the row, never a figure
    EXPECT_EQ(s.desat_count, 0);

    // A short ring recording on the same night is what the summary reads,
    // though the watch's row spans more hours.
    cpapdash::parser::OximetrySession ring;
    ring.filename = ringFile();
    const auto start = std::chrono::system_clock::from_time_t(
        static_cast<std::time_t>(kBed - 5 * kHour + 600));
    for (int i = 0; i < 40; ++i) {
        cpapdash::parser::OximetrySample smp{};
        smp.timestamp = start + std::chrono::seconds(i * 4);
        smp.spo2 = 97;
        smp.heart_rate = 60;
        ring.samples.push_back(smp);
    }
    ring.start_time = start;
    ring.end_time = ring.samples.back().timestamp;
    ring.duration_seconds = 156;
    ring.sample_interval = 4;
    ring.metrics.avg_spo2 = 97;
    ring.metrics.odi_3pct = 2.5;
    IDatabase::OximetryOrigin origin;
    origin.source = kOximetrySourceRing;
    origin.device_name = watch_;   // so cleanup finds it
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, ring, origin));

    s = db_->getOximetrySummary(kOximetryDeviceId, "20990310", "20990311");
    ASSERT_TRUE(s.found);
    EXPECT_FALSE(s.spot_readings);
    EXPECT_NEAR(s.avg_spo2, 97.0, 1e-6);
    EXPECT_NEAR(s.odi_3pct, 2.5, 1e-6);
}

TEST_P(WatchStoreBackendTest, AWatchSaveLeavesTheNightsLiveRingSessionAlone) {
    // A live ring sample for the night, then the watch's night.
    const auto live_at = std::chrono::system_clock::from_time_t(
        static_cast<std::time_t>(kBed - 5 * kHour + 1200));
    if (!db_->saveLiveOximetrySample(kOximetryDeviceId, live_at, 96, 60, 0))
        GTEST_SKIP() << "this engine stores no live samples";
    const std::string live = liveOximetryFilename(live_at);
    watch_store::fileStages(*db_, stages(), kEastern);
    watch_store::fileReadings(*db_, {spo2(kBed + kHour, 91)});
    watch_store::rebuild(*db_, {kDay}, kEastern);

    const DbType dt = db_->dbType();
    const auto rows = db_->executeQuery(
        "SELECT os.filename FROM oximetry_sessions os WHERE " + sql::sleepDay("os.start_time", dt) +
        " = " + sql::castDate(1, dt) + " AND " + sql::oxiNotSuperseded("os", dt), {kDay});
    bool live_shown = false, watch_shown = false;
    for (const auto& r : rows) {
        if (r["filename"].asString() == live) live_shown = true;
        if (r["filename"].asString() == watch_night::watchNightFilename(kDay, watch_)) watch_shown = true;
    }
    EXPECT_TRUE(live_shown);     // the watch's readings are not a ring file
    EXPECT_FALSE(watch_shown);   // and they rank after the ring's live readings

    // This test's live row goes with it.
    db_->executeQuery("DELETE FROM oximetry_samples WHERE oximetry_session_id IN"
                      " (SELECT id FROM oximetry_sessions WHERE filename = " + sql::param(1, dt) + ")",
                      {live});
    db_->executeQuery("DELETE FROM oximetry_sessions WHERE filename = " + sql::param(1, dt), {live});
}

TEST(WatchStoreSqlite, RemoveAllTakesEverythingTheWatchBrought) {
    const std::string path =
        (fs::temp_directory_path() / ("hms_watch_remove_" + std::to_string(::getpid()) + ".db")).string();
    fs::remove(path);
    {
        SQLiteDatabase db(path);
        ASSERT_TRUE(db.connect());
        const std::string w = "Made-up Watch";
        watch_store::fileStages(db, {{kBed, kBed + 8 * kHour, apple_health::kStageInBed, w}}, kEastern);
        watch_store::fileReadings(db, {{apple_health::kKindSpo2, kBed + kHour, 96, w},
                                       {apple_health::kKindRespRate, kBed + kHour, 14, w}});
        ASSERT_EQ(watch_store::rebuild(db, {kDay}, kEastern).size(), 1u);
        auto c = watch_store::counts(db);
        EXPECT_EQ(c.readings, 2);
        EXPECT_EQ(c.stages, 1);
        EXPECT_EQ(c.nights, 1);
        EXPECT_TRUE(watch_store::removeAll(db));
        c = watch_store::counts(db);
        EXPECT_EQ(c.readings, 0);
        EXPECT_EQ(c.stages, 0);
        EXPECT_EQ(c.nights, 0);
    }
    for (const auto* s : {"", "-wal", "-shm"}) {
        std::error_code ec;
        fs::remove(path + s, ec);
    }
}

INSTANTIATE_TEST_SUITE_P(Engines, WatchStoreBackendTest,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres),
                         [](const ::testing::TestParamInfo<Engine>& i) { return engineName(i.param); });
