//
// test_KbRepairBackends.cpp: issue #164's repair-pass record, across engines.
//
// cpap_kb_repair is created at runtime and written with an upsert whose
// syntax differs on MySQL, so each engine is exercised: a pass that cannot
// record a folder would probe it again on every burst.
//
// SQLite always runs (temp file). MySQL and PostgreSQL run when their test
// servers are set (MYSQL_TEST_*, PG*) and skip cleanly otherwise.
//
// SAFETY: never DROPs or TRUNCATEs. Rows belong to a per-process device id
// and are removed in TearDown.
//
#include <gtest/gtest.h>

#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#include "utils/KbRepairStore.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/DatabaseService.h"
#include "database/PostgresDatabase.h"
#include <pqxx/pqxx>
#endif

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

enum class Engine { SQLite, MySQL, Postgres, PostgresService };
const char* engineName(Engine e) {
    switch (e) {
        case Engine::SQLite:          return "SQLite";
        case Engine::MySQL:           return "MySQL";
        case Engine::Postgres:        return "Postgres";
        case Engine::PostgresService: return "PostgresService";
    }
    return "?";
}

#ifdef WITH_POSTGRESQL
std::string pgConnInfo() {
    return "host=" + envOr("PGHOST", "localhost") + " port=" + envOr("PGPORT", "5432") +
           " user=" + envOr("PGUSER", "maestro") + " password=" + envOr("PGPASSWORD", "") +
           " dbname=" + envOr("PGDATABASE", "cpap_monitoring") + " connect_timeout=3";
}
#endif

class KbRepairBackend : public ::testing::TestWithParam<Engine> {
protected:
    std::unique_ptr<IDatabase> db_;
    std::string path_;
    std::string device_;

    void SetUp() override {
        device_ = "test-kbrepair-" + std::to_string(::getpid());
        switch (GetParam()) {
            case Engine::SQLite: {
                path_ = (std::filesystem::temp_directory_path() /
                         ("hms_kbrepair_" + std::to_string(::getpid()) + ".db")).string();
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
            case Engine::Postgres:
            case Engine::PostgresService: {
#ifndef WITH_POSTGRESQL
                GTEST_SKIP() << "built without PostgreSQL";
#else
                try {
                    pqxx::connection probe(pgConnInfo());
                    if (!probe.is_open()) throw std::runtime_error("not open");
                } catch (const std::exception& e) {
                    GTEST_SKIP() << "No usable PostgreSQL (" << e.what() << ")";
                }
                if (GetParam() == Engine::Postgres) {
                    auto pg = std::make_unique<PostgresDatabase>(pgConnInfo());
                    if (!pg->connect()) GTEST_SKIP() << "PostgresDatabase connect failed";
                    db_ = std::move(pg);
                } else {
                    auto svc = std::make_unique<DatabaseService>(pgConnInfo());
                    if (!svc->connect()) GTEST_SKIP() << "DatabaseService connect failed";
                    db_ = std::move(svc);
                }
#endif
                break;
            }
        }
    }

    void TearDown() override {
        if (db_ && !device_.empty())
            db_->executeQuery("DELETE FROM cpap_kb_repair WHERE device_id = " +
                                  sql::param(1, db_->dbType()),
                              {device_});
        db_.reset();
        if (!path_.empty()) std::filesystem::remove(path_);
    }
};

}  // namespace

TEST_P(KbRepairBackend, AFolderIsRecordedAndItsStateMoves) {
    IDatabase& db = *db_;
    EXPECT_TRUE(kb_repair::load(db, device_).empty());

    ASSERT_TRUE(kb_repair::save(db, device_, "20261012", kb_repair::kReparse));
    ASSERT_TRUE(kb_repair::save(db, device_, "20261011", kb_repair::kProbed));
    ASSERT_TRUE(kb_repair::save(db, device_, "20261012", kb_repair::kReparsed));   // the upsert

    const auto got = kb_repair::load(db, device_);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got.at("20261012"), kb_repair::kReparsed);
    EXPECT_EQ(got.at("20261011"), kb_repair::kProbed);
    EXPECT_TRUE(kb_repair::load(db, device_ + "-other").empty()) << "per device";
}

TEST(KbRepairStore, AFolderNameBecomesTheDateAReparseTakes) {
    EXPECT_EQ(kb_repair::folderDate("20261012"), "2026-10-12");
    EXPECT_EQ(kb_repair::folderDate("2026101"), "");
    EXPECT_EQ(kb_repair::folderDate("2026101x"), "");
}

INSTANTIATE_TEST_SUITE_P(
    Engines, KbRepairBackend,
    ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres, Engine::PostgresService),
    [](const ::testing::TestParamInfo<Engine>& info) { return std::string(engineName(info.param)); });
