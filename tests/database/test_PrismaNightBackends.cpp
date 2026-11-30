//
// test_PrismaNightBackends.cpp: SDD-085 D4 and section 8, a prisma night read
// over Bluetooth in the night list, on every engine. One cpap_daily_summary
// row under source 'prisma_ble', its AHI and every event index NULL (never 0),
// shown by the sessions list and the night's detail as summary-only, never
// over the card's row, and gone to the card once its sessions arrive.
//
// SQLite always runs (temp file), including a database from before the
// index columns existed (the migration path). MySQL runs when
// MYSQL_TEST_HOST is set, PostgreSQL when PGHOST answers; each skips
// cleanly otherwise.
//
// SAFETY: never DROPs or TRUNCATEs a shared database. Rows are under a
// per-process device id and removed in TearDown.
//
#include <gtest/gtest.h>

#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#include "services/As11NightImport.h"
#include "services/NightFacts.h"
#include "services/PrismaNightImport.h"
#include "services/PrismaStore.h"
#include "web/QueryService.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/DatabaseService.h"
#include <pqxx/pqxx>
#endif

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
namespace fs = std::filesystem;
using prisma_import::Outcome;

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

enum class Engine { SQLite, MySQL, Postgres };
const char* engineName(Engine e) {
    return e == Engine::SQLite ? "SQLite" : e == Engine::MySQL ? "MySQL" : "Postgres";
}

/// 23:00 local on a made-up day: its sleep day is that day.
long long localEpoch(int y, int mo, int d, int h) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_isdst = -1;
    return static_cast<long long>(std::mktime(&tm));
}

Json::Value night(const std::string& day, long long start, long long seconds) {
    Json::Value n(Json::objectValue);
    n["sleep_day"] = day;
    n["summary_only"] = true;
    n["source"] = "ble-prisma";
    n["usage_seconds"] = static_cast<Json::Int64>(seconds);
    n["usage_hours"] = static_cast<double>(seconds) / 3600.0;
    Json::Value run(Json::objectValue);
    run["start"] = static_cast<Json::Int64>(start);
    run["end"] = static_cast<Json::Int64>(start + seconds);
    n["runs"].append(run);
    n["pressure_hpa"]["median"] = 6.0;
    n["pressure_hpa"]["p95"] = 6.1;
    n["pressure_hpa"]["max"] = 12.1;
    n["leak"]["median"] = 8.0;
    n["leak"]["p95"] = 24.0;
    n["leak"]["max"] = 41.0;
    n["breath_rate"]["median"] = 14.0;
    n["breath_rate"]["p95"] = 18.0;
    n["breath_rate"]["max"] = 24.0;
    return n;
}

bool isNull(const Json::Value& row, const char* key) { return !row.isMember(key) || row[key].isNull(); }

double num(const Json::Value& row, const char* key) {
    const auto& v = row[key];
    return v.isString() ? std::stod(v.asString()) : v.asDouble();
}

class PrismaNightBackend : public ::testing::TestWithParam<Engine> {
protected:
    std::shared_ptr<IDatabase> db_;
    fs::path dir_;
    std::string device_;
    std::vector<std::chrono::system_clock::time_point> saved_;
    const long long t23_ = localEpoch(2030, 1, 2, 23);
    const std::string day_ = PrismaStore::sleepDay(localEpoch(2030, 1, 2, 23));

    void SetUp() override {
        device_ = "test-prisma-dev-" + std::to_string(::getpid());
        dir_ = fs::temp_directory_path() / ("prisma_backends_" + std::to_string(::getpid()) + "_" +
                                            engineName(GetParam()));
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        switch (GetParam()) {
            case Engine::SQLite: {
                auto lite = std::make_shared<SQLiteDatabase>((dir_ / "t.db").string());
                ASSERT_TRUE(lite->connect());
                db_ = lite;
                break;
            }
            case Engine::MySQL: {
#ifndef WITH_MYSQL
                GTEST_SKIP() << "built without MySQL";
#else
                const std::string host = envOr("MYSQL_TEST_HOST", "");
                if (host.empty()) GTEST_SKIP() << "MYSQL_TEST_HOST unset";
                auto my = std::make_shared<MySQLDatabase>(host, std::stoi(envOr("MYSQL_TEST_PORT", "3306")),
                                                          envOr("MYSQL_TEST_USER", ""),
                                                          envOr("MYSQL_TEST_PASSWORD", ""),
                                                          envOr("MYSQL_TEST_DB", "hms_cpap_test"));
                if (!my->connect()) GTEST_SKIP() << "No usable MySQL at " << host;
                db_ = my;
#endif
                break;
            }
            case Engine::Postgres: {
#ifndef WITH_POSTGRESQL
                GTEST_SKIP() << "built without PostgreSQL";
#else
                const std::string ci = "host=" + envOr("PGHOST", "localhost") + " port=" + envOr("PGPORT", "5432") +
                                       " user=" + envOr("PGUSER", "maestro") + " password=" +
                                       envOr("PGPASSWORD", "") + " dbname=" + envOr("PGDATABASE", "cpap_monitoring") +
                                       " connect_timeout=3";
                try {
                    pqxx::connection probe(ci);
                    if (!probe.is_open()) throw std::runtime_error("not open");
                } catch (const std::exception& e) {
                    GTEST_SKIP() << "No usable PostgreSQL (" << e.what() << ")";
                }
                auto svc = std::make_shared<DatabaseService>(ci);
                if (!svc->connect()) GTEST_SKIP() << "DatabaseService connect failed";
                db_ = svc;
#endif
                break;
            }
        }
    }

    void TearDown() override {
        if (db_) {
            for (const auto& s : saved_) As11NightImport::deleteSessionAt(*db_, device_, s);
            db_->executeQuery("DELETE FROM cpap_daily_summary WHERE device_id=" + sql::param(1, db_->dbType()),
                              {device_});
            db_->executeQuery("DELETE FROM oximetry_sessions WHERE filename=" + sql::param(1, db_->dbType()),
                              {ringFile()});
        }
        db_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    Json::Value row() {
        const auto t = db_->dbType();
        const auto rows = db_->executeQuery(
            "SELECT index_source, index_kind, ahi, hi, ai, oai, cai, uai, rin, duration_minutes,"
            " mask_press_50, mask_press_max, leak_50, leak_95, leak_max, leak_raw_50, leak_raw_95,"
            " leak_raw_max, resp_rate_50, mask_events, mask_pairs"
            " FROM cpap_daily_summary WHERE device_id = " + sql::param(1, t) +
                " AND record_date = " + sql::castDate(2, t),
            {device_, day_});
        return rows.empty() ? Json::Value(Json::nullValue) : rows[0];
    }

    int rows() {
        const auto t = db_->dbType();
        return static_cast<int>(db_->executeQuery("SELECT record_date FROM cpap_daily_summary WHERE device_id = " +
                                                      sql::param(1, t),
                                                  {device_})
                                    .size());
    }

    std::string ringFile() const { return device_ + "-ring.vld"; }

    /// The ring's recording of the same night (made-up figures).
    void saveRingNight() {
        const auto t = db_->dbType();
        ASSERT_TRUE(db_->executeQueryChecked(
                           "INSERT INTO oximetry_sessions (device_id, filename, start_time, end_time,"
                           " duration_seconds, avg_spo2, avg_hr) VALUES (" + sql::param(1, t) + ", " +
                               sql::param(2, t) + ", '" + day_ + " 23:30:00', '" + day_ +
                               " 23:59:00', 1740, 94.5, 58)",
                           {"o2ring", ringFile()})
                        .ok);
    }

    void saveSession(long long start, long long seconds) {
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "test";
        s.session_start = std::chrono::system_clock::from_time_t(static_cast<std::time_t>(start));
        s.session_end = *s.session_start + std::chrono::seconds(seconds);
        s.duration_seconds = static_cast<int>(seconds);
        s.metrics = SessionMetrics{};   // the card's night has its metrics
        ASSERT_TRUE(db_->saveSession(s));
        saved_.push_back(*s.session_start);
    }
};

}  // namespace

TEST_P(PrismaNightBackend, ASummaryOnlyNightIsOneRowWithNoIndex) {
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 7 * 3600)), Outcome::Imported);
    const auto r = row();
    ASSERT_TRUE(r.isObject());
    EXPECT_EQ(r["index_source"].asString(), "prisma_ble");   // not 'str', not 'computed': not card data
    EXPECT_EQ(r["index_kind"].asString(), "ungraded");
    for (const char* ix : {"ahi", "hi", "ai", "oai", "cai", "uai", "rin"}) EXPECT_TRUE(isNull(r, ix)) << ix;
    EXPECT_NEAR(num(r, "duration_minutes"), 420.0, 0.01);
    EXPECT_NEAR(num(r, "mask_press_50"), 6.0 * prisma_import::kHpaToCmH2O, 0.01);
    EXPECT_NEAR(num(r, "mask_press_max"), 12.1 * prisma_import::kHpaToCmH2O, 0.01);
    // The leak has no confirmed unit: its own columns, the L/min ones empty.
    EXPECT_NEAR(num(r, "leak_raw_50"), 8.0, 0.01);
    EXPECT_NEAR(num(r, "leak_raw_95"), 24.0, 0.01);
    EXPECT_NEAR(num(r, "leak_raw_max"), 41.0, 0.01);
    for (const char* lpm : {"leak_50", "leak_95", "leak_max"}) EXPECT_TRUE(isNull(r, lpm)) << lpm;
    EXPECT_NEAR(num(r, "resp_rate_50"), 14.0, 0.01);
    EXPECT_EQ(static_cast<int>(num(r, "mask_events")), 2);
    EXPECT_NE(r["mask_pairs"].asString().find("\"on\""), std::string::npos);
}

TEST_P(PrismaNightBackend, TheNightListShowsItAsSummaryOnly) {
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 6 * 3600)), Outcome::Imported);
    QueryService q(db_, device_);
    const auto list = q.getSessions(50, 0);
    int found = 0;
    for (const auto& s : list) {
        if (s["sleep_day"].asString().substr(0, 10) != day_) continue;
        ++found;
        EXPECT_EQ(s["night_source"].asString(), "prisma_ble");
        EXPECT_TRUE(isNull(s, "ahi"));
        EXPECT_TRUE(isNull(s, "total_events"));
        EXPECT_EQ(s["index_kind"].asString(), "ungraded");
        EXPECT_NEAR(num(s, "duration_hours"), 6.0, 0.01);
        EXPECT_EQ(s["night_state"].asString(), "complete");
    }
    EXPECT_EQ(found, 1);
    const auto detail = q.getSessionDetail(day_);
    ASSERT_EQ(detail.size(), 1u);
    EXPECT_TRUE(detail[0]["summary_only"].asBool());
    EXPECT_EQ(detail[0]["night_source"].asString(), "prisma_ble");
    EXPECT_TRUE(isNull(detail[0], "ahi"));
    EXPECT_EQ(detail[0]["events"].size(), 0u);
}

TEST_P(PrismaNightBackend, TheRingsFiguresAreMergedIntoTheNightNotHidden) {
    saveRingNight();
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 6 * 3600)), Outcome::Imported);
    QueryService q(db_, device_);
    int rows_for_day = 0;
    for (const auto& s : q.getSessions(50, 0)) {
        if (s["sleep_day"].asString().substr(0, 10) != day_) continue;
        ++rows_for_day;
        // One row: the summary-only night, carrying the ring's figures.
        EXPECT_EQ(s["night_source"].asString(), "prisma_ble");
        EXPECT_NEAR(num(s, "avg_spo2"), 94.5, 0.05);
        EXPECT_NEAR(num(s, "avg_heart_rate"), 58.0, 0.5);
        EXPECT_FALSE(s["oximetry_only"].asString() == "1");
    }
    EXPECT_EQ(rows_for_day, 1);
}

TEST_P(PrismaNightBackend, NoLMinSurfaceReadsItsLeak) {
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 6 * 3600)), Outcome::Imported);
    QueryService q(db_, device_);
    // The leak trend (charted in L/min) has nothing for this night.
    for (const auto& r : q.getTrend("leak", 100000)) {
        if (r["record_date"].asString().substr(0, 10) != day_) continue;
        EXPECT_TRUE(isNull(r, "leak_50"));
        EXPECT_TRUE(isNull(r, "leak_95"));
        EXPECT_TRUE(isNull(r, "leak_max"));
    }
    // The Dashboard carries the machine's own figure separately.
    const auto d = q.getDashboard();
    ASSERT_TRUE(d["latest_night"].isObject());
    ASSERT_EQ(d["latest_night"]["date"].asString().substr(0, 10), day_);
    EXPECT_EQ(d["latest_night"]["index_source"].asString(), "prisma_ble");
    EXPECT_NEAR(num(d["latest_night"], "leak_raw_95"), 24.0, 0.01);
    // The AI's facts never call it L/min.
    const auto facts = night_facts::loadDailyOnlyNight(*db_, device_, day_);
    ASSERT_TRUE(facts.has_value());
    EXPECT_FALSE(facts->leak_p95.has_value());
    ASSERT_TRUE(facts->leak_raw_p95.has_value());
    EXPECT_NEAR(*facts->leak_raw_p95, 24.0, 0.01);
    const std::string text = night_facts::renderDailyOnly(*facts);
    EXPECT_EQ(text.find("L/min"), std::string::npos);
    EXPECT_NE(text.find("unit not confirmed"), std::string::npos);
    EXPECT_NE(text.find("AHI: not available"), std::string::npos);
}

TEST_P(PrismaNightBackend, ASecondWriteUpdatesItsOwnRow) {
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 3600)), Outcome::Imported);
    auto n = night(day_, t23_, 5 * 3600);
    n["leak"] = Json::Value(Json::nullValue);   // a figure gone is NULL, not a stale value
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, n), Outcome::Updated);
    EXPECT_EQ(rows(), 1);
    const auto r = row();
    EXPECT_NEAR(num(r, "duration_minutes"), 300.0, 0.01);
    EXPECT_TRUE(isNull(r, "leak_raw_50"));
    EXPECT_TRUE(isNull(r, "ahi"));
}

TEST_P(PrismaNightBackend, AnotherSourcesRowIsNeverTouched) {
    const auto t = db_->dbType();
    ASSERT_TRUE(db_->executeQueryChecked(
                       "INSERT INTO cpap_daily_summary (device_id, record_date, duration_minutes, ahi, index_source)"
                       " VALUES (" + sql::param(1, t) + ", " + sql::castDate(2, t) + ", 400, 2.5, 'str')",
                       {device_, day_})
                    .ok);
    EXPECT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 7 * 3600)), Outcome::OtherSource);
    const auto r = row();
    EXPECT_EQ(r["index_source"].asString(), "str");
    EXPECT_NEAR(num(r, "ahi"), 2.5, 0.001);
    EXPECT_NEAR(num(r, "duration_minutes"), 400.0, 0.01);
}

TEST_P(PrismaNightBackend, TheCardsSessionsWinTheNight) {
    // Bluetooth first, the card's sessions after: the row becomes the card's.
    ASSERT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 7 * 3600)), Outcome::Imported);
    saveSession(t23_, 2 * 3600);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_));
    const auto r = row();
    ASSERT_TRUE(r.isObject());
    EXPECT_NE(r["index_source"].asString(), "prisma_ble");
    // The list shows the card's night once, never the summary beside it.
    QueryService q(db_, device_);
    int found = 0;
    for (const auto& s : q.getSessions(50, 0)) {
        if (s["sleep_day"].asString().substr(0, 10) != day_) continue;
        ++found;
        EXPECT_TRUE(isNull(s, "night_source"));
    }
    EXPECT_EQ(found, 1);
    // And a later Bluetooth write leaves it alone.
    EXPECT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 7 * 3600)), Outcome::HasSessions);
}

TEST_P(PrismaNightBackend, ARemovedNightIsNotWritten) {
    const std::string key = day_.substr(0, 4) + day_.substr(5, 2) + day_.substr(8, 2);
    EXPECT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 3600), {key}), Outcome::Removed);
    EXPECT_EQ(rows(), 0);
    EXPECT_EQ(prisma_import::writeNight(*db_, device_, night("not a day", t23_, 3600)), Outcome::Invalid);
    EXPECT_EQ(prisma_import::writeNight(*db_, device_, night(day_, t23_, 0)), Outcome::Invalid);
}

TEST_P(PrismaNightBackend, ImportAllTakesTheStoresNights) {
    PrismaStore store(dir_.string());
    ASSERT_TRUE(store.writeNight("00000001", night(day_, t23_, 3 * 3600)));
    const auto r = prisma_import::importAll(*db_, device_, store, {});
    EXPECT_EQ(r.imported, 1);
    EXPECT_EQ(r.failed, 0);
    const auto again = prisma_import::importAll(*db_, device_, store, {});
    EXPECT_EQ(again.updated, 1);
    EXPECT_EQ(rows(), 1);
}

INSTANTIATE_TEST_SUITE_P(Engines, PrismaNightBackend,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres),
                         [](const ::testing::TestParamInfo<Engine>& i) { return std::string(engineName(i.param)); });

// The migration path: a database from before the index columns. Opening it
// adds them, and the night is written as on a fresh one.
TEST(PrismaNightMigration, AnOldSQLiteDatabaseTakesTheNightAfterItsMigration) {
    const fs::path dir = fs::temp_directory_path() / ("prisma_mig_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string path = (dir / "old.db").string();
    {
        SQLiteDatabase db(path);
        ASSERT_TRUE(db.connect());
        ASSERT_TRUE(db.executeQueryChecked("ALTER TABLE cpap_daily_summary DROP COLUMN index_source", {}).ok);
        ASSERT_TRUE(db.executeQueryChecked("ALTER TABLE cpap_daily_summary DROP COLUMN index_kind", {}).ok);
    }
    {
        SQLiteDatabase db(path);
        ASSERT_TRUE(db.connect());
        const long long t = localEpoch(2030, 1, 2, 23);
        const std::string day = PrismaStore::sleepDay(t);
        EXPECT_EQ(prisma_import::writeNight(db, "old", night(day, t, 3600)), Outcome::Imported);
        const auto r = db.executeQuery("SELECT index_source, index_kind, ahi FROM cpap_daily_summary", {});
        ASSERT_EQ(r.size(), 1u);
        EXPECT_EQ(r[0]["index_source"].asString(), "prisma_ble");
        EXPECT_EQ(r[0]["index_kind"].asString(), "ungraded");
        EXPECT_TRUE(r[0]["ahi"].isNull());
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}
