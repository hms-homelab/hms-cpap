//
// test_OximetryFilesBackends.cpp: "Write past recordings" (SDD-103 D5) on every
// engine.
//
// The write-past read is a join with a correlated subquery (sql::oxiNotSuperseded)
// and then one samples query per recording, with a text cast of the timestamp on
// PostgreSQL. Each of those is a statement that can parse on one engine and not
// another, so the read is run on every engine that answers: SQLite always, MySQL
// and PostgreSQL when their servers are reachable (the same environment variables
// as test_ReportBackends.cpp). A skipped arm is not a passing one.
//
// Only this suite's own rows are written and removed. The recording is filed on
// a 2099 night under a per-process name, so a populated database cannot clash
// with it, and TearDown deletes exactly those rows.
//
#include "services/OximetryFiles.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"

#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/DatabaseService.h"
#include "database/PostgresDatabase.h"
#include <pqxx/pqxx>
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
namespace fs = std::filesystem;
namespace of = hms_cpap::oximetry_files;

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

#ifdef WITH_POSTGRESQL
std::string pgConnInfo() {
    return "host=" + envOr("PGHOST", "localhost") +
           " port=" + envOr("PGPORT", "5432") +
           " user=" + envOr("PGUSER", "maestro") +
           " password=" + envOr("PGPASSWORD", "") +
           " dbname=" + envOr("PGDATABASE", "cpap_monitoring") +
           " connect_timeout=3";
}
#endif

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

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

class OximetryFilesBackend : public ::testing::TestWithParam<Engine> {
protected:
    std::unique_ptr<IDatabase> db_;
    std::string sqlite_path_;
    std::string filename_;
    fs::path dir_;

    void SetUp() override {
        const std::string tag = std::to_string(::getpid());
        filename_ = "bk-oxi-files-" + tag + ".vld";
        dir_ = fs::temp_directory_path() / ("hms_oxi_files_bk_" + tag);
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_);

        switch (GetParam()) {
            case Engine::SQLite: {
                sqlite_path_ = (fs::temp_directory_path() / ("hms_oxi_files_bk_" + tag + ".db")).string();
                fs::remove(sqlite_path_, ec);
                auto lite = std::make_unique<SQLiteDatabase>(sqlite_path_);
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
        of::setRoot((dir_ / "oximetry").string());
        of::setEnabled(true);
    }

    void TearDown() override {
        of::setEnabled(false);
        of::setRoot("");
        if (db_) {
            // The samples first, then the recording: no engine relies on a cascade.
            const DbType dt = db_->dbType();
            try {
                db_->executeQuery(
                    "DELETE FROM oximetry_samples WHERE oximetry_session_id IN ("
                    "SELECT id FROM oximetry_sessions WHERE device_id = " + sql::param(1, dt) +
                    " AND filename = " + sql::param(2, dt) + ")",
                    {kOximetryDeviceId, filename_});
                db_->executeQuery("DELETE FROM oximetry_sessions WHERE device_id = " + sql::param(1, dt) +
                                      " AND filename = " + sql::param(2, dt),
                                  {kOximetryDeviceId, filename_});
            } catch (const std::exception&) {
            }
        }
        db_.reset();
        std::error_code ec;
        if (!sqlite_path_.empty()) fs::remove(sqlite_path_, ec);
        fs::remove_all(dir_, ec);
    }
};

}  // namespace

TEST_P(OximetryFilesBackend, WritePastWritesTheRecordingOnceAndAgainTheSameBytes) {
    // A 2099 night of three samples, four seconds apart, from an upload.
    cpapdash::parser::OximetrySession s;
    s.filename = filename_;
    {
        std::tm tm{};
        tm.tm_year = 2099 - 1900;
        tm.tm_mon = 5;     // June
        tm.tm_mday = 15;
        tm.tm_hour = 22;
        s.start_time = std::chrono::system_clock::from_time_t(timegm_utc(&tm));
    }
    for (int i = 0; i < 3; ++i) {
        cpapdash::parser::OximetrySample smp{};
        smp.timestamp = s.start_time + std::chrono::seconds(4 * i);
        smp.spo2 = static_cast<uint8_t>(96 - i);
        smp.heart_rate = 62;
        smp.motion = 0;
        smp.invalid_flag = 0;
        s.samples.push_back(smp);
    }
    s.end_time = s.samples.back().timestamp;
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, s,
                                             IDatabase::OximetryOrigin{kOximetrySourceUpload, "bk"}))
        << engineName(GetParam());

    const std::string csv_name = "O2Ring_20990615220000.csv";
    const std::string archive = (dir_ / "archive").string();
    const int first = of::writePast(*db_, archive);
    ASSERT_GE(first, 1) << engineName(GetParam()) << ": the recording was not read back";
    const fs::path csv = dir_ / "oximetry" / csv_name;
    ASSERT_TRUE(fs::exists(csv)) << engineName(GetParam()) << ": " << csv.string();
    const std::string once = readFile(csv);
    // The header and the three samples, one line each.
    EXPECT_EQ(std::count(once.begin(), once.end(), '\n'), 4) << engineName(GetParam());

    // A second press writes the same bytes: once per recording, not twice.
    EXPECT_GE(of::writePast(*db_, archive), 1);
    EXPECT_EQ(readFile(csv), once) << engineName(GetParam()) << ": idempotent";
}

INSTANTIATE_TEST_SUITE_P(Engines, OximetryFilesBackend,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres,
                                           Engine::PostgresService),
                         [](const ::testing::TestParamInfo<Engine>& info) {
                             return std::string(engineName(info.param));
                         });
