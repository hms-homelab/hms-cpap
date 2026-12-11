//
// test_As11OpenNightsBackends.cpp: issue #214's table of AirSense 11 Bluetooth
// nights in progress (utils/As11OpenNights.h), on every engine.
//
// SQLite always runs (temp file, no server). MySQL runs when MYSQL_TEST_HOST is
// set, PostgreSQL when a server answers; both skip cleanly otherwise.
//
// SAFETY: never DROPs or TRUNCATEs. Every row is namespaced to a per-process
// device_id and deleted in TearDown.
//
#include <gtest/gtest.h>

#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#include "utils/As11OpenNights.h"

#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/PostgresDatabase.h"
#include <pqxx/pqxx>
#endif

#include "PosixCompat.h"   // getpid on MSVC too

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

using namespace hms_cpap;
using namespace std::chrono;

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

enum class Engine { SQLite, MySQL, Postgres };

class As11OpenNightsBackend : public ::testing::TestWithParam<Engine> {
protected:
    std::unique_ptr<IDatabase> db_;
    std::string path_, device_;

    void SetUp() override {
        device_ = "test-as11-open-" + std::to_string(::getpid());
        switch (GetParam()) {
            case Engine::SQLite: {
                path_ = (std::filesystem::temp_directory_path() /
                         ("hms_as11_open_" + std::to_string(::getpid()) + ".db")).string();
                std::filesystem::remove(path_);
                auto lite = std::make_unique<SQLiteDatabase>(path_);
                ASSERT_TRUE(lite->connect());
                db_ = std::move(lite);
                break;
            }
            case Engine::MySQL: {
#ifndef WITH_MYSQL
                GTEST_SKIP() << "built without MySQL (-DBUILD_WITH_MYSQL=OFF)";
#else
                const std::string host = envOr("MYSQL_TEST_HOST", "");
                if (host.empty()) GTEST_SKIP() << "MYSQL_TEST_HOST unset";
                auto my = std::make_unique<MySQLDatabase>(
                    host, std::stoi(envOr("MYSQL_TEST_PORT", "3306")),
                    envOr("MYSQL_TEST_USER", ""), envOr("MYSQL_TEST_PASSWORD", ""),
                    envOr("MYSQL_TEST_DB", "hms_cpap_test"));
                if (!my->connect()) GTEST_SKIP() << "No usable MySQL at " << host;
                db_ = std::move(my);
#endif
                break;
            }
            case Engine::Postgres: {
#ifndef WITH_POSTGRESQL
                GTEST_SKIP() << "built without PostgreSQL";
#else
                const std::string conn = "host=" + envOr("PGHOST", "localhost") +
                                         " port=" + envOr("PGPORT", "5432") +
                                         " user=" + envOr("PGUSER", "maestro") +
                                         " password=" + envOr("PGPASSWORD", "") +
                                         " dbname=" + envOr("PGDATABASE", "cpap_monitoring") +
                                         " connect_timeout=3";
                try {
                    pqxx::connection probe(conn);
                    if (!probe.is_open()) throw std::runtime_error("not open");
                } catch (const std::exception& e) {
                    GTEST_SKIP() << "No usable PostgreSQL (" << e.what() << ")";
                }
                auto pg = std::make_unique<PostgresDatabase>(conn);
                if (!pg->connect()) GTEST_SKIP() << "PostgresDatabase connect failed";
                db_ = std::move(pg);
#endif
                break;
            }
        }
        clean();
    }
    void TearDown() override {
        if (db_) clean();
        db_.reset();
        if (!path_.empty()) std::filesystem::remove(path_);
    }
    void clean() {
        as11_open::ensureTable(*db_);
        db_->executeQuery("DELETE FROM cpap_as11_open_nights WHERE device_id = " +
                              sql::param(1, db_->dbType()),
                          {device_});
    }
};

system_clock::time_point at(long long s) { return system_clock::time_point{seconds(s)}; }

}  // namespace

TEST_P(As11OpenNightsBackend, ANightIsOpenGrowsAndCloses) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, "20261209", at(1000), at(2000)));
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, "20261208", at(500), at(600)));

    auto open = as11OpenNights(*db_, device_);
    ASSERT_EQ(open.size(), 2u);
    EXPECT_EQ(open[0].date_folder, "20261208") << "oldest first";
    EXPECT_EQ(open[1].date_folder, "20261209");
    EXPECT_EQ(open[1].newest_start, 1000);
    EXPECT_EQ(open[1].grew_at, 2000);

    // Growth again: grew_at moves, the newest start only forward.
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, "20261209", at(900), at(3000)));
    open = as11OpenNights(*db_, device_);
    ASSERT_EQ(open.size(), 2u);
    EXPECT_EQ(open[1].grew_at, 3000);
    EXPECT_EQ(open[1].newest_start, 1000) << "an older start does not move it back";
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, "20261209", at(1500), at(3100)));
    EXPECT_EQ(as11OpenNights(*db_, device_)[1].newest_start, 1500);

    ASSERT_TRUE(closeAs11Night(*db_, device_, "20261209"));
    open = as11OpenNights(*db_, device_);
    ASSERT_EQ(open.size(), 1u);
    EXPECT_EQ(open[0].date_folder, "20261208");
}

INSTANTIATE_TEST_SUITE_P(Engines, As11OpenNightsBackend,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres),
                         [](const ::testing::TestParamInfo<Engine>& i) {
                             switch (i.param) {
                                 case Engine::SQLite: return std::string("SQLite");
                                 case Engine::MySQL:  return std::string("MySQL");
                                 default:             return std::string("Postgres");
                             }
                         });
