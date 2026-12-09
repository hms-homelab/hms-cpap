// SDD-033: a night is its minutes, not its sessions.
//
// A night of two sessions of unequal length used to average the sessions'
// averages, so a three-minute mask-fit weighed as much as a five-hour night
// (an AirCurve 11 card, hms-cpap #33: published IPAP 9.395 where the card's
// minutes give 9.313). Its events were the MAX of each type across sessions,
// which counted only the busiest one. And a percentile does not combine at
// all, so on a night of more than one session the STR's own day wins (D1).
//
// Every case runs on each engine the service supports. MySQL and PostgreSQL
// skip unless their env is set; SQLite always runs.
#include <gtest/gtest.h>

#include "database/IDatabase.h"
#include "utils/TimeCompat.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/PostgresDatabase.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif
#include <vector>

using namespace hms_cpap;
using std::chrono::minutes;
using std::chrono::seconds;
using std::chrono::system_clock;
namespace fs = std::filesystem;

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

enum class Engine { SQLite, MySQL, Postgres };

const char* engineName(Engine e) {
    switch (e) {
        case Engine::SQLite:   return "SQLite";
        case Engine::MySQL:    return "MySQL";
        case Engine::Postgres: return "Postgres";
    }
    return "?";
}

class NightAggregationBackendTest : public ::testing::TestWithParam<Engine> {
protected:
    void SetUp() override {
        device_ = "night_agg_" + std::to_string(::getpid());
        switch (GetParam()) {
            case Engine::SQLite: {
                path_ = (fs::temp_directory_path() /
                         ("hms_cpap_night_agg_" + std::to_string(::getpid()) + ".db")).string();
                fs::remove(path_);
                auto lite = std::make_shared<SQLiteDatabase>(path_);
                ASSERT_TRUE(lite->connect());
                db_ = std::move(lite);
                return;
            }
            case Engine::MySQL: {
#ifndef WITH_MYSQL
                GTEST_SKIP() << "built without MySQL (-DBUILD_WITH_MYSQL=OFF)";
#else
                const std::string host = envOr("MYSQL_TEST_HOST", "");
                if (host.empty()) GTEST_SKIP() << "MYSQL_TEST_HOST unset, skipping MySQL.";
                auto my = std::make_shared<MySQLDatabase>(
                    host, std::stoi(envOr("MYSQL_TEST_PORT", "3306")),
                    envOr("MYSQL_TEST_USER", ""), envOr("MYSQL_TEST_PASSWORD", ""),
                    envOr("MYSQL_TEST_DB", "hms_cpap_test"));
                if (!my->connect()) GTEST_SKIP() << "No usable MySQL at " << host;
                db_ = std::move(my);
                return;
#endif
            }
            case Engine::Postgres: {
#ifndef WITH_POSTGRESQL
                GTEST_SKIP() << "built without PostgreSQL";
#else
                const std::string host = envOr("PGHOST", "");
                if (host.empty()) GTEST_SKIP() << "PGHOST unset, skipping PostgreSQL.";
                const std::string conn =
                    "host=" + host + " port=" + envOr("PGPORT", "5432") +
                    " user=" + envOr("PGUSER", "maestro") +
                    " password=" + envOr("PGPASSWORD", "") +
                    " dbname=" + envOr("PGDATABASE", "cpap_monitoring") +
                    " connect_timeout=3";
                auto pg = std::make_shared<PostgresDatabase>(conn);
                if (!pg->connect()) GTEST_SKIP() << "No usable PostgreSQL at " << host;
                db_ = std::move(pg);
                return;
#endif
            }
        }
    }

    void TearDown() override {
        if (db_) {
            for (const char* table : {"cpap_sessions", "cpap_daily_summary"}) {
                db_->executeQuery(std::string("DELETE FROM ") + table + " WHERE device_id = " +
                                      sql::param(1, db_->dbType()),
                                  {device_});
            }
        }
        db_.reset();
        if (!path_.empty()) {
            for (const auto* suffix : {"", "-wal", "-shm"}) {
                std::error_code ec;
                fs::remove(path_ + suffix, ec);
            }
        }
    }

    // 23:00 on the local clock, like test_BilevelPressureBackends: both
    // sessions of the night and the STR's record_date then sit on the same
    // sleep day (start - 12 h) whatever the runner's timezone. A mid-morning
    // anchor would put the second session on the next night.
    static system_clock::time_point nightStart() {
        std::tm tm{};
        tm.tm_year = 2099 - 1900;
        tm.tm_mon = 6;
        tm.tm_mday = 1;
        tm.tm_hour = 23;
        return system_clock::from_time_t(timegm_utc(&tm));   // a label (SDD-074 D4)
    }
    static system_clock::time_point strRecordDate() {
        return nightStart() - std::chrono::hours(12);
    }

    /// One session of the night: [mins] minutes, each minute carrying [leak]
    /// and [ipap], plus its own event counts and leak percentile.
    void saveSession(system_clock::time_point start, int mins, double leak, double ipap,
                     int obstructive, int hypopneas, double leak_p95, double spo2 = 0) {
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "AirCurve 11 VAuto";
        s.serial_number = "SDD033";
        s.session_start = start;
        s.duration_seconds = mins * 60;
        s.data_records = mins;
        for (int i = 0; i < mins; ++i) {
            BreathingSummary b;
            b.timestamp = start + minutes(i);
            b.leak_rate = leak;
            b.therapy_pressure = ipap;
            b.respiratory_rate = 14.0;
            s.breathing_summary.push_back(b);
        }
        SessionMetrics m;
        m.obstructive_apneas = obstructive;
        m.hypopneas = hypopneas;
        m.total_events = obstructive + hypopneas;
        m.ahi = (obstructive + hypopneas) * 3600.0 / (mins * 60.0);
        m.leak_p95 = leak_p95;
        if (spo2 > 0) m.avg_spo2 = spo2;
        s.metrics = m;
        ASSERT_TRUE(db_->saveSession(s)) << engineName(GetParam());
        // saveSession always writes session_end NULL; the collector closes a
        // session with markSessionCompleted, and the range query reads only
        // closed ones.
        db_->markSessionCompleted(device_, start);
    }

    /// The machine's own day, including the percentiles it computed over every
    /// sample of the night.
    void saveStrDay(double leak_95, double leak_50 = 0, double spo2_50 = 0) {
        STRDailyRecord r;
        r.device_id = device_;
        r.record_date = strRecordDate();
        r.duration_minutes = 264;
        r.ahi = 1.3;
        r.leak_95 = leak_95;
        r.leak_50 = leak_50;
        r.spo2_50 = spo2_50;
        ASSERT_TRUE(db_->saveSTRDailyRecords({r})) << engineName(GetParam());
    }

    /// Issue #38: a session whose minutes carry respiratory rate, tidal volume
    /// (mL), minute ventilation and mask pressure, one entry per minute, and
    /// every minute the leak [leak] (none when unset). Empty vectors save
    /// minutes with a leak and nothing else. [leak_pct] is the session's own
    /// leak median and 95th percentile, as the parser computes them.
    void saveRespiratorySession(system_clock::time_point start, int mins,
                                const std::vector<double>& rr,
                                const std::vector<double>& tv_ml,
                                const std::vector<double>& mv,
                                const std::vector<double>& mask = {},
                                std::optional<double> leak = 5.0,
                                std::optional<double> leak_pct = std::nullopt) {
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "AirSense 11";
        s.serial_number = "ISSUE38";
        s.session_start = start;
        s.duration_seconds = mins * 60;
        s.data_records = mins;
        for (int i = 0; i < mins; ++i) {
            BreathingSummary b;
            b.timestamp = start + minutes(i);
            b.leak_rate = leak;
            if (i < static_cast<int>(rr.size())) b.respiratory_rate = rr[i];
            if (i < static_cast<int>(tv_ml.size())) b.tidal_volume = tv_ml[i];
            if (i < static_cast<int>(mv.size())) b.minute_ventilation = mv[i];
            if (i < static_cast<int>(mask.size())) b.mask_pressure = mask[i];
            s.breathing_summary.push_back(b);
        }
        SessionMetrics m;
        m.leak_p50 = leak_pct;
        m.leak_p95 = leak_pct;
        s.metrics = m;
        ASSERT_TRUE(db_->saveSession(s)) << engineName(GetParam());
        db_->markSessionCompleted(device_, start);
    }

    /// The machine's own respiratory figures for the night. Tidal volume in
    /// litres, as the STR records it.
    void saveStrRespiratory(double rr, double tv_l, double mv) {
        STRDailyRecord r;
        r.device_id = device_;
        r.record_date = strRecordDate();
        r.duration_minutes = 264;
        r.resp_rate_50 = rr;
        r.tid_vol_50 = tv_l;
        r.min_vent_50 = mv;
        ASSERT_TRUE(db_->saveSTRDailyRecords({r})) << engineName(GetParam());
    }

    /// The machine's own mask pressure for the night.
    void saveStrPressure(double p95, double max) {
        STRDailyRecord r;
        r.device_id = device_;
        r.record_date = strRecordDate();
        r.duration_minutes = 264;
        r.mask_press_95 = p95;
        r.mask_press_max = max;
        ASSERT_TRUE(db_->saveSTRDailyRecords({r})) << engineName(GetParam());
    }

    /// Issue #56: a session whose minutes carry the delivered therapy pressure
    /// (PLD Press) and the measured mask pressure (MaskPress), one entry each
    /// per minute. An empty [therapy] is a machine or night without Press.
    void saveEprSession(system_clock::time_point start,
                        const std::vector<double>& therapy,
                        const std::vector<double>& mask) {
        const int mins = static_cast<int>(std::max(therapy.size(), mask.size()));
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "AirSense 11 AutoSet";
        s.serial_number = "ISSUE56";
        s.session_start = start;
        s.duration_seconds = mins * 60;
        s.data_records = mins;
        for (int i = 0; i < mins; ++i) {
            BreathingSummary b;
            b.timestamp = start + minutes(i);
            b.leak_rate = 4.0;
            if (i < static_cast<int>(therapy.size())) b.therapy_pressure = therapy[i];
            if (i < static_cast<int>(mask.size())) b.mask_pressure = mask[i];
            s.breathing_summary.push_back(b);
        }
        SessionMetrics m;
        if (!mask.empty()) {
            double sum = 0;
            for (double p : mask) sum += p;
            m.avg_mask_pressure = sum / mask.size();   // as the parser fills it
        }
        s.metrics = m;
        ASSERT_TRUE(db_->saveSession(s)) << engineName(GetParam());
        db_->markSessionCompleted(device_, start);
    }

    Json::Value dailyRow() {
        return db_->executeQuery(
            "SELECT leak_95, leak_50, spo2_50, leak_95_str, spo2_50_str, mask_events,"
            " resp_rate_50, tid_vol_50, min_vent_50, mask_press_95, mask_press_max,"
            " mask_press_50, therapy_press_50, therapy_press_95, therapy_press_max"
            " FROM cpap_daily_summary WHERE device_id = " + sql::param(1, db_->dbType()),
            {device_});
    }
    static double num(const Json::Value& v) {
        return v.isNull() ? -1.0 : (v.isString() ? std::atof(v.asCString()) : v.asDouble());
    }

    std::string path_;
    std::string device_;
    std::shared_ptr<IDatabase> db_;
};

}  // namespace

// The night of 2026-09-12 on the reporter's card, in shape: 161 minutes at one
// pressure and 103 at another. The minutes decide, not the session count.
TEST_P(NightAggregationBackendTest, ANightsAveragesAreOverItsMinutes) {
    saveSession(nightStart(), 161, /*leak=*/10.0, /*ipap=*/9.023, 0, 1, 8.4);
    saveSession(nightStart() + minutes(300), 103, /*leak=*/20.0, /*ipap=*/9.768, 2, 3, 16.8);

    const auto m = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(m.has_value()) << engineName(GetParam());

    const double weighted_ipap = (9.023 * 161 + 9.768 * 103) / 264.0;   // 9.313
    const double weighted_leak = (10.0 * 161 + 20.0 * 103) / 264.0;     // 13.90
    ASSERT_TRUE(m->avg_therapy_pressure.has_value()) << engineName(GetParam());
    EXPECT_NEAR(*m->avg_therapy_pressure, weighted_ipap, 1e-3)
        << engineName(GetParam()) << ": the plain mean of the sessions would be 9.3955";
    ASSERT_TRUE(m->avg_leak_rate.has_value()) << engineName(GetParam());
    EXPECT_NEAR(*m->avg_leak_rate, weighted_leak, 1e-3) << engineName(GetParam());
}

// Each session holds the events that happened in it (SDD-047), so the night's
// events are their sum. MAX gave 5 where the card holds 6, and an AHI of 1.14
// against the daily summary's 1.36.
TEST_P(NightAggregationBackendTest, ANightsEventsAreTheSumOfItsSessions) {
    saveSession(nightStart(), 161, 10.0, 9.0, /*OA=*/0, /*H=*/1, 8.4);
    saveSession(nightStart() + minutes(300), 103, 20.0, 9.7, /*OA=*/2, /*H=*/3, 16.8);

    const auto m = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(m.has_value()) << engineName(GetParam());
    EXPECT_EQ(m->total_events, 6) << engineName(GetParam());
    EXPECT_EQ(m->obstructive_apneas, 2) << engineName(GetParam());
    EXPECT_EQ(m->hypopneas, 4) << engineName(GetParam());
    EXPECT_NEAR(m->ahi, 6 * 3600.0 / (264 * 60.0), 1e-3)
        << engineName(GetParam()) << ": MAX per type would give 5 events";

    // The range query reads the same night the same way.
    const auto range = db_->getMetricsForDateRange(device_, 36500);
    ASSERT_FALSE(range.empty()) << engineName(GetParam());
    EXPECT_EQ(range.back().total_events, 6) << engineName(GetParam());
}

// D1: a percentile does not combine, so a night of more than one session takes
// the STR's; a single-session night keeps the parser's own, from the samples.
TEST_P(NightAggregationBackendTest, AMultiSessionNightTakesTheStrsPercentile) {
    saveSession(nightStart(), 161, 10.0, 9.0, 0, 1, /*leak_p95=*/8.4);
    saveSession(nightStart() + minutes(300), 103, 20.0, 9.7, 2, 3, /*leak_p95=*/16.8);
    saveStrDay(/*leak_95=*/15.6, /*leak_50=*/6.0, /*spo2_50=*/95.0);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    const auto m = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(m.has_value()) << engineName(GetParam());
    ASSERT_TRUE(m->leak_p95.has_value()) << engineName(GetParam());
    EXPECT_NEAR(*m->leak_p95, 15.6, 1e-6)
        << engineName(GetParam()) << ": the MAX of the sessions would be 16.8";

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["leak_95"]), 15.6, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["leak_95_str"]), 15.6, 1e-6)
        << engineName(GetParam()) << ": the STR's copy is kept in its own column";
    EXPECT_NEAR(num(rows[0u]["spo2_50"]), 95.0, 1e-6)
        << engineName(GetParam()) << ": no session measured SpO2, so the STR's stands";
    EXPECT_EQ(static_cast<int>(num(rows[0u]["mask_events"])), 6) << engineName(GetParam());
}

TEST_P(NightAggregationBackendTest, ASingleSessionNightKeepsItsOwnPercentile) {
    saveSession(nightStart(), 264, 12.0, 9.3, 2, 4, /*leak_p95=*/8.4);
    saveStrDay(/*leak_95=*/15.6);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    const auto m = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(m.has_value()) << engineName(GetParam());
    ASSERT_TRUE(m->leak_p95.has_value()) << engineName(GetParam());
    EXPECT_NEAR(*m->leak_p95, 8.4, 1e-6)
        << engineName(GetParam()) << ": one session's percentile IS the night's";

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["leak_95"]), 8.4, 1e-6) << engineName(GetParam());
}

// A card with no STR day (Löwenstein, Sefam, or a night the STR has not
// reached): the night keeps our estimate rather than losing the figure.
TEST_P(NightAggregationBackendTest, WithNoStrDayTheNightKeepsOurs) {
    saveSession(nightStart(), 161, 10.0, 9.0, 0, 1, /*leak_p95=*/8.4);
    saveSession(nightStart() + minutes(300), 103, 20.0, 9.7, 2, 3, /*leak_p95=*/16.8);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    const auto m = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(m.has_value()) << engineName(GetParam());
    ASSERT_TRUE(m->leak_p95.has_value()) << engineName(GetParam());
    EXPECT_NEAR(*m->leak_p95, 16.8, 1e-6) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["leak_95_str"].isNull()) << engineName(GetParam());
}

// The STR's sentinels are not values: no oximeter reads SpO2 0, and a day
// still recording reads negative. Neither may beat a session's own number.
TEST_P(NightAggregationBackendTest, TheStrsSentinelsAreNotCopied) {
    saveSession(nightStart(), 161, 10.0, 9.0, 0, 1, 8.4, /*spo2=*/94.0);
    saveSession(nightStart() + minutes(300), 103, 20.0, 9.7, 2, 3, 16.8, /*spo2=*/96.0);
    saveStrDay(/*leak_95=*/-0.02, /*leak_50=*/-0.02, /*spo2_50=*/0.0);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["leak_95_str"].isNull()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["spo2_50_str"].isNull()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["leak_95"]), 12.6, 1e-6)
        << engineName(GetParam()) << ": ours, since the STR day holds no reading";
    // Two sessions' SpO2, weighted by their minutes.
    EXPECT_NEAR(num(rows[0u]["spo2_50"]), (94.0 * 161 + 96.0 * 103) / 264.0, 0.05)
        << engineName(GetParam());
}

// Issue #38: an AirSense 11 night the STR had not reached charted respiratory
// rate, tidal volume and minute ventilation as zero, because only the STR ever
// wrote them. They are the median of the night's minutes, across sessions: the
// four minutes below give 15 / 475 mL / 7.5, where a mean would be pulled to
// 20.5 / 837.5 mL / 12.75 by the one leaky minute.
TEST_P(NightAggregationBackendTest, ANightWithNoStrGetsItsRespiratoryMediansFromItsMinutes) {
    saveRespiratorySession(nightStart(), 3, {12.0, 40.0, 14.0}, {400.0, 2000.0, 450.0},
                           {6.0, 30.0, 7.0});
    saveRespiratorySession(nightStart() + minutes(300), 1, {16.0}, {500.0}, {8.0});
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["resp_rate_50"]), 15.0, 1e-6)
        << engineName(GetParam()) << ": -1 is NULL, which the dashboard drew as 0";
    EXPECT_NEAR(num(rows[0u]["tid_vol_50"]), 0.475, 1e-6)
        << engineName(GetParam()) << ": litres, like the STR's";
    EXPECT_NEAR(num(rows[0u]["min_vent_50"]), 7.5, 1e-6) << engineName(GetParam());
}

// Calculated metrics supersede the STR: an STR read after our aggregate (the
// next burst) does not put the machine's figures over ours, and a re-aggregate
// after it keeps ours too.
TEST_P(NightAggregationBackendTest, OurRespiratoryMediansWinOverTheStrs) {
    saveRespiratorySession(nightStart(), 3, {12.0, 40.0, 14.0}, {400.0, 2000.0, 450.0},
                           {6.0, 30.0, 7.0});
    saveRespiratorySession(nightStart() + minutes(300), 1, {16.0}, {500.0}, {8.0});
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());
    saveStrRespiratory(/*rr=*/13.0, /*tv_l=*/0.41, /*mv=*/5.9);

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["resp_rate_50"]), 15.0, 1e-6)
        << engineName(GetParam()) << ": the STR read must not overwrite ours";
    EXPECT_NEAR(num(rows[0u]["tid_vol_50"]), 0.475, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["min_vent_50"]), 7.5, 1e-6) << engineName(GetParam());

    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());
    rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["resp_rate_50"]), 15.0, 1e-6) << engineName(GetParam());
}

// A night whose minutes carry no respiratory figure (a Löwenstein, or a
// session with no BRP yet) keeps the STR's, the fallback.
TEST_P(NightAggregationBackendTest, TheStrFillsRespiratoryFiguresWeDidNotCompute) {
    saveRespiratorySession(nightStart(), 4, {}, {}, {});
    saveStrRespiratory(/*rr=*/13.0, /*tv_l=*/0.41, /*mv=*/5.9);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["resp_rate_50"]), 13.0, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["tid_vol_50"]), 0.41, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["min_vent_50"]), 5.9, 1e-6) << engineName(GetParam());
}

// Issue #38: the pressure trend's P95 came only from the STR too. It is the
// 95th percentile of the night's minutes, interpolated the way Postgres's
// percentile_cont does: minutes 1..20 put it at 19 + 0.05 * (20 - 19). The
// maximum is the highest minute. An STR read after it does not replace ours.
TEST_P(NightAggregationBackendTest, ANightsPressureP95AndMaxComeFromItsMinutes) {
    std::vector<double> mask;
    for (int i = 20; i >= 1; --i) mask.push_back(static_cast<double>(i));
    saveRespiratorySession(nightStart(), 20, {}, {}, {}, mask);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());
    saveStrPressure(/*p95=*/12.0, /*max=*/13.0);

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["mask_press_95"]), 19.05, 1e-6)
        << engineName(GetParam()) << ": -1 is NULL, which the dashboard drew as 0";
    EXPECT_NEAR(num(rows[0u]["mask_press_max"]), 20.0, 1e-6) << engineName(GetParam());
}

TEST_P(NightAggregationBackendTest, TheStrFillsPressureP95WeDidNotCompute) {
    saveRespiratorySession(nightStart(), 4, {}, {}, {});
    saveStrPressure(/*p95=*/12.0, /*max=*/13.0);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["mask_press_95"]), 12.0, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["mask_press_max"]), 13.0, 1e-6) << engineName(GetParam());
}

// Issue #56: an AirSense 11 on AutoSet, minimum 7, EPR 3. The machine never
// delivers less than 7, and lifts to 9 for a while; the mask pressure, measured
// on every breath out as well as in, sits about 2 below it, so its median is
// near 5. The night's therapy pressure is the machine's, across both sessions:
// a median, 95th percentile and maximum of its minutes, all at or above 7.
TEST_P(NightAggregationBackendTest, ANightWithEprReportsTheTherapyPressureNotTheMask) {
    // 20 minutes: 14 at 7.0, then 7.5, 8.0, 8.5, 9.0, 9.0, 9.0.
    std::vector<double> therapy(14, 7.0);
    for (double p : {7.5, 8.0, 8.5, 9.0, 9.0, 9.0}) therapy.push_back(p);
    std::vector<double> mask;
    for (double p : therapy) mask.push_back(p - 2.0);   // EPR 3 averaged over a breath
    // Split across two sessions, the way a mask-off splits a night.
    saveEprSession(nightStart(),
                   {therapy.begin(), therapy.begin() + 12}, {mask.begin(), mask.begin() + 12});
    saveEprSession(nightStart() + minutes(300),
                   {therapy.begin() + 12, therapy.end()}, {mask.begin() + 12, mask.end()});
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    const auto& r = rows[0u];
    // Sorted minutes: position 0.5 * 19 = 9.5, between two 7.0s.
    EXPECT_NEAR(num(r["therapy_press_50"]), 7.0, 1e-6)
        << engineName(GetParam()) << ": -1 is NULL, the column the dashboard reads";
    // Position 0.95 * 19 = 18.05, between 9.0 and 9.0.
    EXPECT_NEAR(num(r["therapy_press_95"]), 9.0, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(r["therapy_press_max"]), 9.0, 1e-6) << engineName(GetParam());

    // The issue: the mask's figures sit under the prescribed minimum.
    EXPECT_GE(num(r["therapy_press_50"]), 7.0) << engineName(GetParam());
    // mask_press_50 is the minute-weighted mean of the sessions' mask means:
    // (5.0 * 12 + 6.125 * 8) / 20 = 5.45, stored to one decimal. Still stored,
    // as its own value, and below the minimum the user set.
    EXPECT_NEAR(num(r["mask_press_50"]), 5.45, 0.051) << engineName(GetParam());
    EXPECT_LT(num(r["mask_press_50"]), 7.0) << engineName(GetParam());
    EXPECT_NEAR(num(r["mask_press_95"]), 7.0, 1e-6) << engineName(GetParam());

    // A re-derive is idempotent, and an STR read after it (which has only
    // mask pressure) leaves the therapy pressure alone.
    saveStrPressure(/*p95=*/6.8, /*max=*/7.2);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());
    rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["therapy_press_50"]), 7.0, 1e-6) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["therapy_press_95"]), 9.0, 1e-6) << engineName(GetParam());
}

// Issue #56: a night with no therapy-pressure minutes (no PLD Press: an older
// parse, or a machine without the channel) has no therapy pressure. NULL, not
// zero, so the readers fall back to the mask's.
TEST_P(NightAggregationBackendTest, ANightWithoutPressHasNoTherapyPressure) {
    saveEprSession(nightStart(), {}, {5.0, 5.5, 6.0, 6.5});
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["therapy_press_50"].isNull()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["therapy_press_95"].isNull()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["therapy_press_max"].isNull()) << engineName(GetParam());
    EXPECT_GT(num(rows[0u]["mask_press_95"]), 0.0) << engineName(GetParam());
}

// Issue #38: an AirSense 11 reads a leak of 0 most of the night, so the
// session's median and 95th percentile are 0. That is a reading, and the
// night keeps it; it used to be thrown away as "no data".
TEST_P(NightAggregationBackendTest, ALeakOfZeroIsAReading) {
    saveRespiratorySession(nightStart(), 4, {}, {}, {}, {}, /*leak=*/0.0, /*leak_pct=*/0.0);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["leak_50"]), 0.0, 1e-6)
        << engineName(GetParam()) << ": -1 is NULL, which the dashboard drew as 0";
    EXPECT_NEAR(num(rows[0u]["leak_95"]), 0.0, 1e-6) << engineName(GetParam());
}

// ...but a session with no leak minutes at all has no leak, even on the
// engine that stores its missing percentile as 0.
TEST_P(NightAggregationBackendTest, ASessionWithNoLeakMinutesHasNoLeak) {
    saveRespiratorySession(nightStart(), 4, {14.0, 14.0, 14.0, 14.0}, {}, {}, {},
                           /*leak=*/std::nullopt);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    auto rows = dailyRow();
    ASSERT_TRUE(rows.isArray() && !rows.empty()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["leak_50"].isNull()) << engineName(GetParam());
    EXPECT_TRUE(rows[0u]["leak_95"].isNull()) << engineName(GetParam());
}

// A burst saves the session after every file, so it re-derives that session's
// night alone: the same row the whole-history pass writes.
TEST_P(NightAggregationBackendTest, OneNightsAggregationEqualsTheWholeHistorys) {
    saveRespiratorySession(nightStart(), 4, {12.0, 14.0, 16.0, 18.0}, {400, 420, 440, 460},
                           {5.0, 6.0, 7.0, 8.0}, {9.0, 9.5, 10.0, 10.5});
    saveRespiratorySession(nightStart() + minutes(300), 2, {20.0, 22.0}, {500, 520}, {9.0, 10.0});
    ASSERT_TRUE(db_->aggregateDailySummaryForNight(device_, nightStart() + minutes(300)))
        << engineName(GetParam());
    const auto one = dailyRow();
    ASSERT_EQ(one.size(), 1u) << engineName(GetParam());
    EXPECT_GT(num(one[0u]["resp_rate_50"]), 0.0) << engineName(GetParam());

    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());
    EXPECT_EQ(one, dailyRow()) << engineName(GetParam());
}

// Every engine narrows it: the other nights are not read and not written.
TEST_P(NightAggregationBackendTest, OneNightsAggregationLeavesTheOtherNights) {
    saveRespiratorySession(nightStart() - std::chrono::hours(24), 1, {12.0}, {400}, {5.0});
    saveRespiratorySession(nightStart(), 1, {14.0}, {420}, {6.0});
    ASSERT_TRUE(db_->aggregateDailySummaryForNight(device_, nightStart())) << engineName(GetParam());

    const auto rows = dailyRow();
    ASSERT_EQ(rows.size(), 1u) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["resp_rate_50"]), 14.0, 1e-6) << engineName(GetParam());
}

// Three nights: one before with a single session, the STR's night with two
// sessions (so the STR's percentiles win, SDD-033 D1) and events, and one
// after with therapy pressure. Each night re-derived alone gives the row the
// whole-history pass gives it, column for column, and touches no other row.
TEST_P(NightAggregationBackendTest, EachNightAloneEqualsItsRowInTheWholeHistory) {
    const auto before = nightStart() - std::chrono::hours(24);
    const auto after = nightStart() + std::chrono::hours(24);
    saveStrDay(/*leak_95=*/21.5, /*leak_50=*/6.5, /*spo2_50=*/94.0);
    saveRespiratorySession(before, 3, {12.0, 13.0, 15.0}, {400, 410, 430}, {5.0, 5.5, 6.0}, {8.0, 8.5, 9.0});
    saveSession(nightStart(), 161, /*leak=*/10.0, /*ipap=*/9.023, 2, 1, 8.4, /*spo2=*/95.0);
    saveSession(nightStart() + minutes(200), 103, /*leak=*/4.0, /*ipap=*/9.766, 1, 3, 30.1);
    saveEprSession(after, {9.0, 9.2, 9.4, 9.6}, {7.0, 7.2, 7.4, 7.6});

    // Every column the re-derive writes, but not updated_at (the clock).
    const auto rowsOf = [&] {
        return db_->executeQuery(
            "SELECT record_date, duration_minutes, patient_hours, ahi, hi, ai, oai, cai, uai, rin,"
            " mask_events, mask_press_50, leak_50, leak_95, spo2_50, epr_level, mode, index_kind,"
            " index_source, resp_rate_50, tid_vol_50, min_vent_50, mask_press_95, mask_press_max,"
            " therapy_press_50, therapy_press_95, therapy_press_max, leak_95_str, spo2_50_str"
            " FROM cpap_daily_summary WHERE device_id = " + sql::param(1, db_->dbType()) +
                " ORDER BY record_date",
            {device_});
    };

    // One at a time, newest first: each adds or changes its own row only.
    ASSERT_TRUE(db_->aggregateDailySummaryForNight(device_, after)) << engineName(GetParam());
    auto rows = rowsOf();
    ASSERT_EQ(rows.size(), 2u) << engineName(GetParam()) << ": the STR's row and the night asked for";
    const auto str_row_untouched = rows[0u];
    EXPECT_EQ(rows[0u]["index_source"].asString(), "str") << engineName(GetParam());

    ASSERT_TRUE(db_->aggregateDailySummaryForNight(device_, before)) << engineName(GetParam());
    rows = rowsOf();
    ASSERT_EQ(rows.size(), 3u) << engineName(GetParam());
    EXPECT_EQ(rows[1u], str_row_untouched) << engineName(GetParam()) << ": another night's pass changed it";

    ASSERT_TRUE(db_->aggregateDailySummaryForNight(device_, nightStart() + minutes(200)))
        << engineName(GetParam());
    const auto one_by_one = rowsOf();
    ASSERT_EQ(one_by_one.size(), 3u) << engineName(GetParam());
    EXPECT_EQ(one_by_one[1u]["index_source"].asString(), "computed") << engineName(GetParam());
    // SDD-033 D1 through the one-night form: two sessions, the STR's percentile.
    EXPECT_NEAR(num(one_by_one[1u]["leak_95"]), 21.5, 0.01) << engineName(GetParam());
    EXPECT_GT(num(one_by_one[2u]["therapy_press_95"]), 0.0) << engineName(GetParam());
    EXPECT_GT(num(one_by_one[0u]["resp_rate_50"]), 0.0) << engineName(GetParam());

    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());
    EXPECT_EQ(one_by_one, rowsOf()) << engineName(GetParam());

    // And the helper the services call: the same rows, each night once.
    ASSERT_TRUE(db_->aggregateDailySummaryForNights(
        device_, {before, nightStart(), nightStart() + minutes(200), after}))
        << engineName(GetParam());
    EXPECT_EQ(one_by_one, rowsOf()) << engineName(GetParam());
}

// SDD-047 D2: one night, one AHI. A day of three stretches, one of them
// carrying unclassified apneas (ResMed's bare "Apnea"). The daily summary and
// getNightlyMetrics compute the index with the same formula, the day's typed
// events, the unclassified ones included, over the day's summed hours, so they
// agree; the daily summary used to take a duration-weighted mean of each
// session's own index instead, and getNightlyMetrics left the unclassified
// apneas out altogether.
TEST_P(NightAggregationBackendTest, TheDailySummaryAndTheNightlyMetricsGiveOneAhi) {
    struct Stretch { int start_min, mins, obstructive, central, unclassified, hypopneas; };
    const Stretch stretches[] = {
        {0,   23,  0, 0, 0, 0},    // an evening stretch with nothing in it
        {300, 240, 3, 1, 4, 5},    // the night
        {660, 37,  0, 0, 2, 1},    // back on before the alarm
    };
    for (const auto& st : stretches) {
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "AirSense 10";
        s.serial_number = "SDD047";
        s.session_start = nightStart() + minutes(st.start_min);
        s.duration_seconds = st.mins * 60;
        s.data_records = st.mins;
        SessionMetrics m;
        m.obstructive_apneas = st.obstructive;
        m.central_apneas = st.central;
        m.unclassified_apneas = st.unclassified;
        m.hypopneas = st.hypopneas;
        m.total_events = st.obstructive + st.central + st.unclassified + st.hypopneas;
        m.ahi = m.total_events * 3600.0 / (st.mins * 60.0);
        s.metrics = m;
        ASSERT_TRUE(db_->saveSession(s)) << engineName(GetParam());
        db_->markSessionCompleted(device_, *s.session_start);
    }
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(device_)) << engineName(GetParam());

    const double hours = (23 + 240 + 37) / 60.0;
    const double expected_ahi = (3 + 1 + 6 + 6) / hours;   // 16 events over 5 h = 3.2

    const auto m = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(m.has_value()) << engineName(GetParam());
    EXPECT_NEAR(m->ahi, expected_ahi, 1e-3)
        << engineName(GetParam()) << ": the six unclassified apneas were left out";
    EXPECT_EQ(m->unclassified_apneas, 6) << engineName(GetParam());

    const auto rows = db_->executeQuery(
        "SELECT ahi, ai, uai FROM cpap_daily_summary WHERE device_id = " +
            sql::param(1, db_->dbType()),
        {device_});
    ASSERT_TRUE(rows.isArray() && rows.size() == 1u) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["ahi"]), m->ahi, 0.005)
        << engineName(GetParam()) << ": two AHIs for one night";
    EXPECT_NEAR(num(rows[0u]["ai"]), (3 + 1 + 6) / hours, 0.005) << engineName(GetParam());
    EXPECT_NEAR(num(rows[0u]["uai"]), 6 / hours, 0.005) << engineName(GetParam());

    // The range query is the same aggregation again.
    const auto range = db_->getMetricsForDateRange(device_, 36500);
    ASSERT_FALSE(range.empty()) << engineName(GetParam());
    EXPECT_NEAR(range.back().ahi, m->ahi, 1e-3) << engineName(GetParam());
    // Issue #78: and it carries the unclassified apneas, which the weekly and
    // monthly AI summaries list.
    EXPECT_EQ(range.back().unclassified_apneas, 6) << engineName(GetParam());
}

// A metrics row written before the unclassified count was stored has none, so
// at startup it is counted from the session's own stored events, once.
TEST_P(NightAggregationBackendTest, AnOlderRowCountsItsUnclassifiedApneasFromItsEvents) {
    CPAPSession s;
    s.device_id = device_;
    s.device_name = "AirSense 10";
    s.serial_number = "SDD047";
    s.session_start = nightStart();
    s.duration_seconds = 120 * 60;
    s.data_records = 120;
    for (int i = 0; i < 3; ++i)
        s.events.emplace_back(EventType::APNEA, nightStart() + minutes(10 + i), 12.0);
    s.events.emplace_back(EventType::HYPOPNEA, nightStart() + minutes(40), 15.0);
    SessionMetrics m;
    m.hypopneas = 1;
    m.unclassified_apneas = 3;
    m.total_events = 4;
    s.metrics = m;
    ASSERT_TRUE(db_->saveSession(s)) << engineName(GetParam());

    // As a build before the column left it.
    const auto p = sql::param(1, db_->dbType());
    db_->executeQuery(
        "UPDATE cpap_session_metrics SET unclassified_apneas = NULL WHERE session_id IN"
        " (SELECT id FROM cpap_sessions WHERE device_id = " + p + ")",
        {device_});

    db_->disconnect();
    ASSERT_TRUE(db_->connect()) << engineName(GetParam());

    const auto rows = db_->executeQuery(
        "SELECT m.unclassified_apneas AS n FROM cpap_session_metrics m"
        " JOIN cpap_sessions s ON s.id = m.session_id WHERE s.device_id = " + p,
        {device_});
    ASSERT_TRUE(rows.isArray() && rows.size() == 1u) << engineName(GetParam());
    EXPECT_EQ(static_cast<int>(num(rows[0u]["n"])), 3)
        << engineName(GetParam()) << ": the stored 'Apnea' events were not counted";
}

// SDD-001: the desaturations are stored at the threshold set in Settings, a
// night saved again replaces them, and the night's ODI is over the sessions
// that recorded SpO2.
TEST_P(NightAggregationBackendTest, DesaturationsFollowTheSettingsThresholdAndTheNightCarriesItsOdi) {
    auto setDesat = [](const char* v) {
#ifdef _WIN32
        _putenv_s("DESAT_DROP_PCT", v ? v : "");
#else
        if (v) setenv("DESAT_DROP_PCT", v, 1);
        else unsetenv("DESAT_DROP_PCT");
#endif
    };
    const auto start = nightStart();

    // Half an hour of 1 Hz SpO2 at 97 %, dipping 4.5 points at minute 5 and
    // 3.5 at minute 15, 20 s each: two at 3 %, one at 4 %.
    CPAPSession s;
    s.device_id = device_;
    s.device_name = "AirSense 10";
    s.serial_number = "SDD001";
    s.session_start = start;
    s.duration_seconds = 30 * 60;
    for (int i = 0; i < 30 * 60; ++i) {
        CPAPVitals v(start + seconds(i));
        v.spo2 = (i >= 300 && i < 320) ? 92.5 : (i >= 900 && i < 920) ? 93.5 : 97.0;
        v.heart_rate = 60;
        s.vitals.push_back(v);
    }
    SessionMetrics m;
    m.usage_hours = 0.5;
    m.avg_spo2 = 96.9;
    s.metrics = m;

    const auto p = sql::param(1, db_->dbType());
    auto desatRows = [&] {
        const auto rows = db_->executeQuery(
            "SELECT COUNT(*) AS n FROM cpap_events e JOIN cpap_sessions s ON s.id = e.session_id"
            " WHERE e.event_type = 'Desaturation' AND s.device_id = " + p,
            {device_});
        return rows.isArray() && rows.size() == 1u ? static_cast<int>(num(rows[0u]["n"])) : -1;
    };

    ASSERT_TRUE(db_->saveSession(s)) << engineName(GetParam());
    EXPECT_EQ(desatRows(), 2) << engineName(GetParam()) << ": the parser's default, 3 %";

    setDesat("4.000000");
    const bool saved = db_->saveSession(s);
    setDesat(nullptr);
    ASSERT_TRUE(saved) << engineName(GetParam());
    db_->markSessionCompleted(device_, start);
    EXPECT_EQ(desatRows(), 1) << engineName(GetParam()) << ": saved again at 4 %, replaced";

    // A second session the same night without SpO2: its hours are not the ODI's.
    saveSession(start + std::chrono::hours(1), 30, 10.0, 8.0, 0, 0, 20.0);

    const auto night = db_->getNightlyMetrics(device_, start);
    ASSERT_TRUE(night.has_value()) << engineName(GetParam());
    EXPECT_EQ(night->spo2_drops, 1) << engineName(GetParam());
    ASSERT_TRUE(night->odi.has_value()) << engineName(GetParam());
    EXPECT_NEAR(*night->odi, 2.0, 1e-6) << engineName(GetParam());
}

TEST_P(NightAggregationBackendTest, ANightWithoutSpo2HasNoOdi) {
    saveSession(nightStart(), 30, 10.0, 8.0, 0, 0, 20.0);
    const auto night = db_->getNightlyMetrics(device_, nightStart());
    ASSERT_TRUE(night.has_value()) << engineName(GetParam());
    EXPECT_FALSE(night->odi.has_value()) << engineName(GetParam()) << ": not an ODI of zero";
    EXPECT_FALSE(night->spo2_drops.has_value()) << engineName(GetParam());
}

INSTANTIATE_TEST_SUITE_P(Engines, NightAggregationBackendTest,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres),
                         [](const ::testing::TestParamInfo<Engine>& i) {
                             return engineName(i.param);
                         });
