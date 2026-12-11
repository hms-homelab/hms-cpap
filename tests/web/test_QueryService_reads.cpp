/**
 * QueryService read paths.
 *
 * QueryService joined the test target with the oximetry fix, and only the
 * oximetry query came with cover, so ~500 lines of hand-built SQL entered the
 * coverage denominator untested and the ratchet went red. Raising the threshold
 * would have hidden that; this covers the code instead.
 *
 * These matter beyond the number. QueryService writes SQL for THREE dialects by
 * hand, and every method here is what the dashboard actually calls. The
 * oximetry bug it was written for (an unnarrowed OR serving one recording on two
 * nights) is exactly the failure that survives a compiler and a type checker and
 * only a query test catches.
 *
 * Every method is also exercised against an EMPTY database. A read path that
 * throws or returns malformed JSON on a fresh install breaks the dashboard for
 * every new user, which is the single worst first impression the product can
 * make, and it is invisible to any test that seeds data first.
 */

#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "web/QueryService.h"
#include "utils/As11OpenNights.h"

#include <algorithm>

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
using namespace std::chrono;
namespace fs = std::filesystem;

namespace {

constexpr const char* kDevice = "cpap-test";

class QueryServiceReadTest : public ::testing::Test {
protected:
    void SetUp() override {
        static int counter = 0;
        db_path_ = (fs::temp_directory_path() /
                    ("hms_cpap_qs_read_" + std::to_string(::getpid()) +
                     "_" + std::to_string(counter++) + ".db")).string();
        cleanup();

        db_ = std::make_shared<SQLiteDatabase>(db_path_);
        ASSERT_TRUE(db_->connect());
        qs_ = std::make_unique<QueryService>(db_, kDevice);
    }

    void TearDown() override {
        qs_.reset();
        db_.reset();
        cleanup();
    }

    void cleanup() {
        for (const auto* suffix : {"", "-wal", "-shm"}) {
            std::error_code ec;
            fs::remove(db_path_ + suffix, ec);
        }
    }

    static system_clock::time_point tp(long secs) {
        return system_clock::time_point{} + seconds(secs);
    }

    /// Noon, `days_ago` days back from today.
    ///
    /// RELATIVE, not a fixed calendar date. The dashboard trends look back a
    /// fixed window from now, so hard-coded dates pass when written and quietly
    /// fall out of range weeks later, which is a test that rots into a
    /// false negative.
    static long noonDaysAgo(int days_ago) {
        const auto now = system_clock::now();
        const long secs = duration_cast<seconds>(now.time_since_epoch()).count();
        const long midnight = (secs / 86400) * 86400;
        return midnight - static_cast<long>(days_ago) * 86400 + 12 * 3600;
    }

    /// One finished night. Deliberately built through saveSession rather than
    /// raw SQL, so the tests exercise the same shape the collector writes.
    void addSession(long start_epoch, int duration_seconds) {
        CPAPSession s;
        s.device_id = kDevice;
        s.device_name = "Test Machine";
        s.session_start = tp(start_epoch);
        s.session_end = tp(start_epoch + duration_seconds);
        s.duration_seconds = duration_seconds;
        ASSERT_TRUE(db_->saveSession(s));
    }

    /// A day in cpap_daily_summary, which is what the dashboard, trends and
    /// statistics actually read. Sessions alone leave all of those empty, so
    /// without this the row-mapping loops, where most of the code lives, never
    /// execute.
    void addDailySummary(long noon_epoch, double ahi, double duration_minutes) {
        STRDailyRecord r;
        r.device_id = kDevice;
        r.record_date = tp(noon_epoch);
        r.ahi = ahi;
        r.duration_minutes = duration_minutes;
        ASSERT_TRUE(db_->saveSTRDailyRecords({r}));
    }

    std::string db_path_;
    std::shared_ptr<SQLiteDatabase> db_;
    std::unique_ptr<QueryService> qs_;
};

// ─────────────────────────────────────────────────────────────────────────────
// The empty database. Every one of these is a fresh install.
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(QueryServiceReadTest, DashboardOnAFreshInstallIsWellFormed) {
    const auto j = qs_->getDashboard();
    // Not merely "did not throw": the frontend indexes into this, so an object
    // is the contract even when there is nothing to report.
    EXPECT_TRUE(j.isObject()) << "the dashboard must be an object on day one";
}

// SDD-026: the latest night carries the machine's own figures beside ours and
// says which writer filled the row, so the page can show the official number
// without it ever being the headline.
TEST_F(QueryServiceReadTest, TheLatestNightCarriesTheStrCopyAndItsSource) {
    STRDailyRecord r;
    r.device_id = kDevice;
    r.record_date = system_clock::time_point{} + seconds(1756000000);
    r.duration_minutes = 184.0;
    r.ahi = 4.2;
    ASSERT_TRUE(db_->saveSTRDailyRecords({r}));

    const auto j = qs_->getDashboard();
    ASSERT_TRUE(j.isMember("latest_night"));
    const auto& ln = j["latest_night"];
    ASSERT_TRUE(ln.isMember("ahi_str"));
    ASSERT_TRUE(ln.isMember("duration_minutes_str"));
    ASSERT_TRUE(ln.isMember("index_source"));
    EXPECT_NEAR(std::stod(ln["ahi_str"].asString()), 4.2, 0.01);
    EXPECT_NEAR(std::stod(ln["duration_minutes_str"].asString()), 184.0, 0.1);
    EXPECT_EQ(ln["index_source"].asString(), "str") << "no sessions, so the STR filled the row";
}

TEST_F(QueryServiceReadTest, EveryReadPathSurvivesAnEmptyDatabase) {
    // A read that throws on a fresh install breaks the dashboard for every new
    // user, and seeding data first would hide it completely.
    EXPECT_NO_THROW({
        (void)qs_->getSessions(10, 0);
        (void)qs_->getSessionDetail("20260505");
        (void)qs_->getDailySummary("2026-05-01", "2026-05-31");
        (void)qs_->getTrend("ahi", 30);
        (void)qs_->getStatistics("2026-05-01", "2026-05-31");
        (void)qs_->getSummaries("weekly", 5);
        (void)qs_->getInsights(30);
        (void)qs_->getSessionSignals("20260505");
        (void)qs_->getSessionVitals("20260505", 60);
        (void)qs_->getSessionEvents("20260505");
        (void)qs_->getSessionBreaths("20260505");
        (void)qs_->getSessionOximetry("20260505", 1);
    });
}

TEST_F(QueryServiceReadTest, ListsAreEmptyArraysNotNull) {
    // null and [] are different to the frontend: one iterates, the other throws.
    const auto sessions = qs_->getSessions(10, 0);
    EXPECT_TRUE(sessions.isArray()) << "getSessions must return an array";
    EXPECT_EQ(sessions.size(), 0u);
}

// ─────────────────────────────────────────────────────────────────────────────
// With data
// ─────────────────────────────────────────────────────────────────────────────

// Issues #212, #214: an AirSense 11 Bluetooth night the machine's Summary has
// not ended is partial in the list, and says it can be recovered; once ended,
// it is complete like any night.
TEST_F(QueryServiceReadTest, AnOpenBluetoothNightIsPartialAndRecoverable) {
    addSession(1778020200, 8 * 3600);       // 2026-05-05 22:30 UTC
    // Closed with its data end, as the Bluetooth import closes every session.
    ASSERT_TRUE(db_->markSessionCompletedAt(kDevice, tp(1778020200), tp(1778020200 + 8 * 3600)));
    auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);
    std::string day = sessions[0]["sleep_day"].asString();
    day.erase(std::remove(day.begin(), day.end(), '-'), day.end());
    day.resize(8);
    EXPECT_EQ(sessions[0]["night_state"].asString(), "complete");
    EXPECT_FALSE(sessions[0].isMember("as11_recover"));

    ASSERT_TRUE(noteAs11NightOpen(*db_, kDevice, day, tp(1778020200), tp(1778020200 + 8 * 3600)));
    sessions = qs_->getSessions(10, 0);
    EXPECT_EQ(sessions[0]["night_state"].asString(), "partial");
    EXPECT_TRUE(sessions[0]["partial"].asBool());
    EXPECT_TRUE(sessions[0]["as11_recover"].asBool());

    ASSERT_TRUE(closeAs11Night(*db_, kDevice, day));
    sessions = qs_->getSessions(10, 0);
    EXPECT_EQ(sessions[0]["night_state"].asString(), "complete");
    EXPECT_FALSE(sessions[0].isMember("as11_recover"));
}

TEST_F(QueryServiceReadTest, ASavedSessionAppearsInTheList) {
    addSession(1778020200, 8 * 3600);       // 2026-05-05 22:30 UTC
    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_TRUE(sessions.isArray());
    ASSERT_GE(sessions.size(), 1u) << "a saved session never came back";
    EXPECT_TRUE(sessions[0].isMember("sleep_day"));
}

// SDD-026 as amended 2026-09-13: the sessions list, the session card and the
// dashboard read the same number for the same night, and it is OURS. A night
// of 13 events over a 193-minute recording that the machine counts as 184
// minutes reads 3.22 h and 4.04 everywhere, with the STR's 184 and 4.2 kept
// beside it on the dashboard. The STR's hours lag a live night by everything
// since its last mask-off, so they no longer set any of these.
TEST_F(QueryServiceReadTest, TheListTheCardAndTheDashboardReadOurHours) {
    // Both writers key the night by a LOCAL date: the STR row by its
    // record_date, the session by date(start - 12h). Deriving the STR's date
    // from the session's own start minus twelve hours keeps them on one row
    // in every timezone; an independent "noon" split them on a UTC+12 clock.
    const long start_epoch = noonDaysAgo(1) + 10 * 3600;
    addDailySummary(start_epoch - 12 * 3600, 4.2, 184); // the STR's view of the night

    CPAPSession s;                                       // ours: 13 events over 193 min
    s.device_id = kDevice;
    s.device_name = "Test Machine";
    const auto start = tp(start_epoch);
    s.session_start = start;
    s.session_end = start + seconds(193 * 60);
    s.duration_seconds = 193 * 60;
    SessionMetrics m;
    m.ahi = 13.0 / (193.0 / 60.0);
    m.obstructive_apneas = 10;
    m.central_apneas = 1;
    m.hypopneas = 2;
    m.total_events = 13;
    s.metrics = m;
    ASSERT_TRUE(db_->saveSession(s));
    // What the collector runs after every session save.
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(kDevice));

    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);
    EXPECT_NEAR(std::stod(sessions[0]["duration_hours"].asString()), 193.0 / 60.0, 0.01)
        << "the list shows the STR's hours instead of our recording span";
    EXPECT_NEAR(std::stod(sessions[0]["ahi"].asString()), 4.04, 0.01)
        << "the list's index is not our events over our hours";

    // The session card on the detail page, the same night: its own span and
    // its own index.
    const auto detail = qs_->getSessionDetail(sessions[0]["sleep_day"].asString());
    ASSERT_EQ(detail.size(), 1u) << "one session was saved for the night";
    EXPECT_NEAR(std::stod(detail[0]["duration_hours"].asString()), 193.0 / 60.0, 0.01)
        << "the session card shows a share of the STR's hours";
    EXPECT_NEAR(std::stod(detail[0]["ahi"].asString()), 4.04, 0.01)
        << "the session card's index is not its events over its own span";
    EXPECT_NEAR(std::stod(detail[0]["duration_seconds"].asString()), 193.0 * 60.0, 1.0);

    // And the dashboard's latest night reads the same, with the machine's own
    // figures beside it.
    const auto ln = qs_->getDashboard()["latest_night"];
    EXPECT_NEAR(std::stod(ln["usage_hours"].asString()), 193.0 / 60.0, 0.01)
        << "the dashboard shows the STR's hours";
    EXPECT_NEAR(std::stod(ln["ahi"].asString()), 4.04, 0.01)
        << "the dashboard's index is not our events over our hours";
    EXPECT_NEAR(std::stod(ln["ahi_str"].asString()), 4.2, 0.01);
    EXPECT_NEAR(std::stod(ln["duration_minutes_str"].asString()), 184.0, 0.1);
    EXPECT_EQ(ln["index_source"].asString(), "computed");
}

// Two sessions in one night: each card shows its own span and index, and the
// cards add up to the night on the list. The STR's 300 minutes do not enter.
TEST_F(QueryServiceReadTest, SeveralSessionsShowTheirOwnSpansAndAddUpToTheNight) {
    // The STR's date derives from the first session's start, as above, and the
    // second session starts half an hour later so it cannot cross a local
    // midnight that the first did not.
    const long first_start = noonDaysAgo(1) + 10 * 3600;
    addDailySummary(first_start - 12 * 3600, 4.2, 300); // the machine counted 300 min

    auto session = [&](int start_offset_min, int minutes, double events) {
        CPAPSession s;
        s.device_id = kDevice;
        s.device_name = "Test Machine";
        const auto start = tp(first_start) + std::chrono::minutes(start_offset_min);
        s.session_start = start;
        s.session_end = start + seconds(minutes * 60);
        s.duration_seconds = minutes * 60;
        SessionMetrics m;
        m.ahi = events / (minutes / 60.0);
        m.total_events = static_cast<int>(events);
        m.hypopneas = static_cast<int>(events);   // the night's index counts typed events
        s.metrics = m;
        ASSERT_TRUE(db_->saveSession(s));
    };
    session(0, 240, 8.0);                                // 240 min recorded, 8 events
    session(30, 80, 4.0);                                // 80 min recorded, 4 events

    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);
    const auto detail = qs_->getSessionDetail(sessions[0]["sleep_day"].asString());
    ASSERT_EQ(detail.size(), 2u);
    // Each card is what it recorded: 240 and 80 minutes, 8 and 4 events.
    EXPECT_NEAR(std::stod(detail[0]["duration_hours"].asString()), 240.0 / 60.0, 0.01);
    EXPECT_NEAR(std::stod(detail[1]["duration_hours"].asString()), 80.0 / 60.0, 0.01);
    EXPECT_NEAR(std::stod(detail[0]["ahi"].asString()), 8.0 / (240.0 / 60.0), 0.01);
    EXPECT_NEAR(std::stod(detail[1]["ahi"].asString()), 4.0 / (80.0 / 60.0), 0.01);
    // And the night reads 12 events over the 320 minutes we recorded.
    EXPECT_NEAR(std::stod(sessions[0]["ahi"].asString()), 12.0 / (320.0 / 60.0), 0.01);
    EXPECT_NEAR(std::stod(sessions[0]["duration_hours"].asString()), 320.0 / 60.0, 0.01);
}

TEST_F(QueryServiceReadTest, SessionsCarryTheSDD008NightState) {
    // The enrichment added with partial-night reporting. It is attached in C++
    // rather than SQL because the join key needs a string transform across three
    // dialects, and until now nothing tested it at all.
    addSession(1778020200, 8 * 3600);
    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);

    ASSERT_TRUE(sessions[0].isMember("night_state"))
        << "night_state is missing; the frontend would fall back to re-deriving it";
    ASSERT_TRUE(sessions[0].isMember("partial"));

    const auto state = sessions[0]["night_state"].asString();
    EXPECT_TRUE(state == "live" || state == "partial" || state == "complete")
        << "unexpected night_state: " << state;
}

TEST_F(QueryServiceReadTest, WithNoLedgerRowANightIsNotReportedPartial) {
    // No sync-folder ledger exists for a session saved directly, which is the
    // case for every local-directory and Prisma user. Reporting those partial
    // would badge nights that were never transferred at all.
    addSession(1778020200, 8 * 3600);
    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);
    EXPECT_FALSE(sessions[0]["partial"].asBool())
        << "a night with no transfer ledger was reported as partial";
}

TEST_F(QueryServiceReadTest, PagingActuallyPages) {
    // Three separate nights, 24h apart, so each is its own sleep_day.
    addSession(1778020200, 3600);
    addSession(1778020200 + 86400, 3600);
    addSession(1778020200 + 2 * 86400, 3600);

    const auto first = qs_->getSessions(2, 0);
    const auto second = qs_->getSessions(2, 2);
    ASSERT_TRUE(first.isArray());
    ASSERT_TRUE(second.isArray());
    EXPECT_LE(first.size(), 2u) << "limit was not applied";

    if (first.size() > 0 && second.size() > 0) {
        EXPECT_NE(first[0]["sleep_day"].asString(), second[0]["sleep_day"].asString())
            << "offset returned the same page";
    }
}

TEST_F(QueryServiceReadTest, ADayWithNoSessionHasNoDetail) {
    addSession(1778020200, 3600);
    // Returns an ARRAY of that night's sessions, not an object. Asserted as
    // discovered rather than as assumed: an empty array and an object with
    // zeroed metrics look identical to a careless reader and completely
    // different to the frontend.
    const auto detail = qs_->getSessionDetail("19990101");
    ASSERT_TRUE(detail.isArray()) << "getSessionDetail changed shape";
    EXPECT_EQ(detail.size(), 0u) << "a night that does not exist returned rows";
}

TEST_F(QueryServiceReadTest, ADayWithASessionHasDetail) {
    // The other half, so the empty case above cannot pass simply because the
    // query is broken for every date.
    addSession(1778020200, 3600);
    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);

    const auto detail = qs_->getSessionDetail(sessions[0]["sleep_day"].asString());
    ASSERT_TRUE(detail.isArray());
    EXPECT_GE(detail.size(), 1u) << "a night that exists returned no detail";
}

// SDD-077 D1: a session says where its files came from.
TEST_F(QueryServiceReadTest, ASessionSaysWhereItsFilesCameFrom) {
    addSession(1778020200, 3600);
    addSession(1778020200 + 7200, 3600);
    ASSERT_TRUE(db_->replaceSessionFiles(kDevice, tp(1778020200),
                                         {{"brp", "DATALOG/20260505/20260505_223000_BRP.edf"}}));
    ASSERT_TRUE(db_->replaceSessionFiles(
        kDevice, tp(1778020200 + 7200),
        {{"brp", "as11/23000000001/DATALOG/20260505/20260506_003000_BRP.edf", kSourceBleAs11}}));
    const auto sessions = qs_->getSessions(10, 0);
    ASSERT_GE(sessions.size(), 1u);

    const auto detail = qs_->getSessionDetail(sessions[0]["sleep_day"].asString());
    ASSERT_EQ(detail.size(), 2u);
    EXPECT_EQ(detail[0]["source"].asString(), kSourceCard);
    EXPECT_EQ(detail[1]["source"].asString(), kSourceBleAs11);
}

TEST_F(QueryServiceReadTest, TrendAndStatisticsAcceptOrdinaryArguments) {
    addSession(1778020200, 8 * 3600);
    // Both return arrays of rows. Written after checking, not before: guessing
    // the shape is how a test ends up asserting the wrong thing confidently.
    EXPECT_TRUE(qs_->getTrend("ahi", 30).isArray());
    EXPECT_TRUE(qs_->getStatistics("2026-05-01", "2026-05-31").isArray());
}

TEST_F(QueryServiceReadTest, AnUnknownTrendMetricDoesNotBecomeSql) {
    // The metric name reaches a hand-built query. Whatever it does with an
    // unknown one, it must not throw and must not be interpolated blindly.
    EXPECT_NO_THROW({
        (void)qs_->getTrend("definitely_not_a_column", 30);
        (void)qs_->getTrend("ahi'; DROP TABLE cpap_sessions;--", 30);
    });
    // The table must still be there afterwards.
    EXPECT_NO_THROW({ (void)qs_->getSessions(1, 0); });
}

TEST_F(QueryServiceReadTest, SummariesAcceptEachPeriod) {
    for (const char* period : {"weekly", "monthly", "nightly"}) {
        EXPECT_NO_THROW({ (void)qs_->getSummaries(period, 5); }) << period;
    }
}

TEST_F(QueryServiceReadTest, SignalReadsForAnAbsentNightAreEmptyNotBroken) {
    addSession(1778020200, 3600);
    EXPECT_NO_THROW({
        (void)qs_->getSessionSignals("19990101");
        (void)qs_->getSessionVitals("19990101", 60);
        (void)qs_->getSessionEvents("19990101");
        (void)qs_->getSessionBreaths("19990101");
    });
}


// ─────────────────────────────────────────────────────────────────────────────
// With daily summaries, which is what the dashboard actually reads
//
// Sessions alone leave the dashboard, trends and statistics empty, so these
// exercise the row-mapping loops rather than the early returns above.
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(QueryServiceReadTest, TheDashboardReportsTheLatestNight) {
    addDailySummary(noonDaysAgo(2), 4.2, 430);
    addDailySummary(noonDaysAgo(1), 2.1, 465);   // the newer night

    const auto j = qs_->getDashboard();
    ASSERT_TRUE(j.isObject());
    ASSERT_TRUE(j.isMember("latest_night")) << "the dashboard lost its latest night";
    // Newest wins: showing the night before last is the kind of wrong that
    // looks right.
    // executeQuery hands every column back as a STRING, so this goes through
    // stod rather than asDouble, which throws.
    EXPECT_NEAR(std::stod(j["latest_night"]["ahi"].asString()), 2.1, 0.01);
}

TEST_F(QueryServiceReadTest, TheDashboardCarriesItsTrends) {
    for (int i = 0; i < 5; ++i)
        addDailySummary(noonDaysAgo(5 - i), 3.0 + i, 400 + i);

    const auto j = qs_->getDashboard();
    ASSERT_TRUE(j.isObject());
    for (const char* key : {"ahi_trend", "usage_trend"}) {
        if (j.isMember(key)) {
            EXPECT_TRUE(j[key].isArray()) << key << " must be an array";
            EXPECT_GE(j[key].size(), 1u) << key << " was empty with five nights stored";
        }
    }
}

TEST_F(QueryServiceReadTest, TrendReturnsOneRowPerNight) {
    for (int i = 0; i < 4; ++i)
        addDailySummary(noonDaysAgo(4 - i), 3.0 + i, 400);

    const auto t = qs_->getTrend("ahi", 3650);   // wide window, all four nights
    ASSERT_TRUE(t.isArray());
    EXPECT_GE(t.size(), 4u) << "the trend dropped nights";
}

TEST_F(QueryServiceReadTest, StatisticsAggregateTheStoredNights) {
    addDailySummary(noonDaysAgo(2), 2.0, 400);
    addDailySummary(noonDaysAgo(1), 6.0, 500);

    const auto st = qs_->getStatistics("2000-01-01", "2099-12-31");
    ASSERT_TRUE(st.isArray());
    ASSERT_GE(st.size(), 1u) << "statistics returned nothing for two stored nights";
    // Averaged, not summed or last-wins.
    if (st[0].isMember("avg_ahi") && !st[0]["avg_ahi"].isNull()) {
        EXPECT_NEAR(std::stod(st[0]["avg_ahi"].asString()), 4.0, 0.2);
    }
}

TEST_F(QueryServiceReadTest, DailySummaryReturnsTheRangeAsked) {
    for (int i = 0; i < 3; ++i)
        addDailySummary(noonDaysAgo(3 - i), 3.0, 400);

    const auto all = qs_->getDailySummary("2000-01-01", "2099-12-31");
    ASSERT_TRUE(all.isArray());
    EXPECT_GE(all.size(), 3u);

    // A range with nothing in it must come back empty rather than unfiltered.
    const auto none = qs_->getDailySummary("1990-01-01", "1990-12-31");
    ASSERT_TRUE(none.isArray());
    EXPECT_EQ(none.size(), 0u) << "the date range was not applied";
}

TEST_F(QueryServiceReadTest, ASavedSummaryComesBack) {
    ASSERT_TRUE(db_->saveSummary(kDevice, "weekly", "2026-05-01", "2026-05-07",
                                 7, 3.5, 7.2, 85.0, "A steady week."));
    const auto s = qs_->getSummaries("weekly", 5);
    ASSERT_TRUE(s.isArray());
    ASSERT_GE(s.size(), 1u) << "a saved summary never came back";
    // SDD-013: and it says what wrote it.
    EXPECT_EQ(s[0]["source"].asString(), "llm");

    // And the period filter is real, not decorative.
    const auto monthly = qs_->getSummaries("monthly", 5);
    ASSERT_TRUE(monthly.isArray());
    EXPECT_EQ(monthly.size(), 0u) << "the period filter was ignored";
}

TEST_F(QueryServiceReadTest, InsightsRunOverStoredNights) {
    for (int i = 0; i < 10; ++i)
        addDailySummary(noonDaysAgo(10 - i), 2.0 + (i % 3), 400 + i * 5);
    EXPECT_NO_THROW({ (void)qs_->getInsights(3650); });
}

// ─────────────────────────────────────────────────────────────────────────────
// Issue #56: the dashboard's "Therapy Pressure" read the mask pressure. On a
// minimum of 7 with EPR 3 the mask sits about 2 lower, so the panel showed ~5.
// ─────────────────────────────────────────────────────────────────────────────

namespace {
double numAt(const Json::Value& row, const char* key) {
    const auto& v = row[key];
    if (v.isNull()) return -1.0;
    return v.isString() ? std::stod(v.asString()) : v.asDouble();
}
}  // namespace

TEST_F(QueryServiceReadTest, ThePressureReadsCarryTheTherapyPressureBesideTheMask) {
    // One night two days back: 30 minutes at a delivered 7.0 to 8.0, each with
    // a mask pressure 2 lower, as EPR 3 gives.
    CPAPSession s;
    s.device_id = kDevice;
    s.device_name = "AirSense 11 AutoSet";
    const auto start = tp(noonDaysAgo(2) - 2 * 3600);   // 10:00
    s.session_start = start;
    s.duration_seconds = 30 * 60;
    s.data_records = 30;
    SessionMetrics m;
    double mask_sum = 0;
    for (int i = 0; i < 30; ++i) {
        BreathingSummary b;
        b.timestamp = start + minutes(i);
        b.therapy_pressure = i < 20 ? 7.0 : 8.0;
        b.mask_pressure = *b.therapy_pressure - 2.0;
        mask_sum += *b.mask_pressure;
        s.breathing_summary.push_back(b);
    }
    m.avg_mask_pressure = mask_sum / 30;
    s.metrics = m;
    ASSERT_TRUE(db_->saveSession(s));
    db_->markSessionCompleted(kDevice, start);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(kDevice));

    const auto trend = qs_->getTrend("pressure", 3650);
    ASSERT_TRUE(trend.isArray());
    ASSERT_EQ(trend.size(), 1u);
    EXPECT_NEAR(numAt(trend[0], "therapy_press_50"), 7.0, 1e-6)
        << "the trend must carry the delivered pressure";
    EXPECT_NEAR(numAt(trend[0], "therapy_press_95"), 8.0, 1e-6);
    EXPECT_NEAR(numAt(trend[0], "therapy_press_max"), 8.0, 1e-6);
    EXPECT_NEAR(numAt(trend[0], "mask_press_95"), 6.0, 1e-6)
        << "and the mask's beside it, as its own value";

    const auto daily = qs_->getDailySummary("2000-01-01", "2099-12-31");
    ASSERT_TRUE(daily.isArray());
    ASSERT_EQ(daily.size(), 1u);
    EXPECT_NEAR(numAt(daily[0], "therapy_press_50"), 7.0, 1e-6)
        << "the dashboard's panel reads this row";
    EXPECT_LT(numAt(daily[0], "mask_press_50"), 7.0);

    // The PDF report's "Avg Pressure 95th" is the machine's.
    const auto st = qs_->getStatistics("2000-01-01", "2099-12-31");
    ASSERT_TRUE(st.isArray() && st.size() == 1u);
    EXPECT_NEAR(numAt(st[0], "avg_pressure_95"), 8.0, 1e-6);
}

// Issue #218: SQLite had no standard deviation, and the report printed 0.0.
TEST_F(QueryServiceReadTest, StatisticsCarryTheSpreadOfTheNightlyIndex) {
    addDailySummary(noonDaysAgo(3), 1.0, 400);
    addDailySummary(noonDaysAgo(2), 2.0, 400);
    addDailySummary(noonDaysAgo(1), 3.0, 400);
    const auto st = qs_->getStatistics("2000-01-01", "2099-12-31");
    ASSERT_TRUE(st.isArray() && st.size() == 1u);
    EXPECT_NEAR(numAt(st[0], "stddev_ahi"), 1.0, 1e-9);   // the sample's: 1, 2, 3
}

TEST_F(QueryServiceReadTest, OneNightHasNoSpreadAndSaysNull) {
    addDailySummary(noonDaysAgo(1), 2.0, 400);
    const auto st = qs_->getStatistics("2000-01-01", "2099-12-31");
    ASSERT_TRUE(st.isArray() && st.size() == 1u);
    EXPECT_TRUE(st[0]["stddev_ahi"].isNull()) << "no spread to state, never 0";
    const auto none = qs_->getStatistics("1990-01-01", "1990-12-31");
    ASSERT_TRUE(none.isArray() && none.size() == 1u);
    EXPECT_TRUE(none[0]["stddev_ahi"].isNull());
}

TEST(SampleStddev, IsTheSampleOneAndNeedsTwoValues) {
    EXPECT_NEAR(*sampleStddev({1, 2, 3}), 1.0, 1e-12);
    EXPECT_NEAR(*sampleStddev({2, 2, 2}), 0.0, 1e-12);
    EXPECT_NEAR(*sampleStddev({3.5, 3.75, 4.0}), 0.25, 1e-12);   // what get_statistics says
    // The nine nights of the issue.
    EXPECT_NEAR(*sampleStddev({0.63, 2.82, 2.54, 0.86, 1.74, 2.04, 3.86, 1.15, 2.84}), 1.065, 0.001);
    EXPECT_FALSE(sampleStddev({2}));
    EXPECT_FALSE(sampleStddev({}));
}

TEST_F(QueryServiceReadTest, ANightWithoutTherapyPressureFallsBackToTheMask) {
    STRDailyRecord r;
    r.device_id = kDevice;
    r.record_date = tp(noonDaysAgo(1));
    r.duration_minutes = 400;
    r.mask_press_50 = 9.1;
    r.mask_press_95 = 11.2;
    ASSERT_TRUE(db_->saveSTRDailyRecords({r}));

    const auto trend = qs_->getTrend("pressure", 3650);
    ASSERT_TRUE(trend.isArray() && trend.size() == 1u);
    EXPECT_TRUE(trend[0]["therapy_press_50"].isNull())
        << "no PLD minutes, no therapy pressure: NULL, never a 0 reading";

    const auto st = qs_->getStatistics("2000-01-01", "2099-12-31");
    ASSERT_TRUE(st.isArray() && st.size() == 1u);
    EXPECT_NEAR(numAt(st[0], "avg_pressure_95"), 11.2, 1e-6);
}

// ─────────────────────────────────────────────────────────────────────────────
// SDD-001: desaturations at the Settings threshold, breath by breath.
// ─────────────────────────────────────────────────────────────────────────────

namespace {
void setDesatEnv(const char* value) {
#ifdef _WIN32
    _putenv_s("DESAT_DROP_PCT", value ? value : "");
#else
    if (value) setenv("DESAT_DROP_PCT", value, 1);
    else unsetenv("DESAT_DROP_PCT");
#endif
}

/// 23:00 local on 2030-07-01, so the night is 2030-07-01 on any runner's clock.
system_clock::time_point desatNightStart() {
    std::tm tm{};
    tm.tm_year = 2030 - 1900;
    tm.tm_mon = 6;
    tm.tm_mday = 1;
    tm.tm_hour = 23;
    tm.tm_isdst = -1;
    return system_clock::from_time_t(std::mktime(&tm));
}

/// Half an hour of 1 Hz SpO2 at 97 %, dipping 4.5 points at minute 5 and 3.5
/// at minute 15 (20 s each), plus three breaths.
CPAPSession desatNight() {
    CPAPSession s;
    s.device_id = kDevice;
    s.device_name = "AirSense 10";
    const auto start = desatNightStart();
    s.session_start = start;
    s.duration_seconds = 30 * 60;
    for (int i = 0; i < 30 * 60; ++i) {
        CPAPVitals v(start + seconds(i));
        v.spo2 = (i >= 300 && i < 320) ? 92.5 : (i >= 900 && i < 920) ? 93.5 : 97.0;
        v.heart_rate = 60;
        s.vitals.push_back(v);
    }
    for (int i = 0; i < 3; ++i) {
        Breath b;
        b.onset = start + seconds(60 + 4 * i);
        b.tidal_volume = 450 + 10 * i;
        b.inspiratory_time = 1.5;
        b.expiratory_time = 2.5;
        b.flow_limitation = 0.1 * i;
        s.breaths.push_back(b);
    }
    SessionMetrics m;
    m.usage_hours = 0.5;
    m.avg_spo2 = 96.9;
    m.spo2_drops = 2;   // the parser's, at its 3 % default
    m.odi = 4.0;
    s.metrics = m;
    return s;
}

int desatRows(const Json::Value& events) {
    int n = 0;
    for (const auto& e : events)
        if (e["event_type"].asString() == "Desaturation") ++n;
    return n;
}
}  // namespace

TEST_F(QueryServiceReadTest, DesaturationsAreStoredAtTheSettingsThreshold) {
    setDesatEnv("4.000000");
    ASSERT_TRUE(db_->saveSession(desatNight()));
    setDesatEnv(nullptr);

    const auto events = qs_->getSessionEvents("2030-07-01");
    ASSERT_TRUE(events.isArray());
    ASSERT_EQ(desatRows(events), 1) << "at 4 % only the deeper dip counts";
    for (const auto& e : events) {
        if (e["event_type"].asString() != "Desaturation") continue;
        EXPECT_NEAR(numAt(e, "duration_seconds"), 20.0, 1e-6);
        EXPECT_NE(e["details"].asString().find("\"nadir\":92.5"), std::string::npos)
            << "the span's nadir and depth ride in details: " << e["details"].asString();
    }

    const auto detail = qs_->getSessionDetail("2030-07-01");
    ASSERT_TRUE(detail.isArray() && detail.size() >= 1u);
    EXPECT_NEAR(numAt(detail[0], "spo2_drops"), 1.0, 1e-6);
    EXPECT_NEAR(numAt(detail[0], "odi"), 2.0, 1e-6) << "one in half an hour";
}

TEST_F(QueryServiceReadTest, SavingANightAgainReplacesItsDesaturations) {
    // At the default both dips count; after the owner moves to 4 % and the
    // night is saved again, the shallower one is gone rather than left beside it.
    ASSERT_TRUE(db_->saveSession(desatNight()));
    EXPECT_EQ(desatRows(qs_->getSessionEvents("2030-07-01")), 2);

    setDesatEnv("4.000000");
    ASSERT_TRUE(db_->saveSession(desatNight()));
    setDesatEnv(nullptr);
    EXPECT_EQ(desatRows(qs_->getSessionEvents("2030-07-01")), 1);

    ASSERT_TRUE(db_->saveSession(desatNight()));
    EXPECT_EQ(desatRows(qs_->getSessionEvents("2030-07-01")), 2) << "and back, idempotent";
}

TEST_F(QueryServiceReadTest, TheNightsMetricsCarryItsOdi) {
    ASSERT_TRUE(db_->saveSession(desatNight()));
    const auto m = db_->getNightlyMetrics(kDevice, desatNightStart());
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->spo2_drops, 2);
    ASSERT_TRUE(m->odi.has_value());
    EXPECT_NEAR(*m->odi, 4.0, 1e-6);
}

TEST_F(QueryServiceReadTest, BreathsComeBackColumnOriented) {
    ASSERT_TRUE(db_->saveSession(desatNight()));
    const auto b = qs_->getSessionBreaths("2030-07-01");
    ASSERT_TRUE(b.isObject());
    for (const char* col : {"onset", "tidal_volume", "inspiratory_time",
                            "expiratory_time", "flow_limitation"}) {
        ASSERT_TRUE(b[col].isArray()) << col;
        EXPECT_EQ(b[col].size(), 3u) << col;
    }
    const auto tv = b["tidal_volume"][1];
    EXPECT_NEAR(tv.isString() ? std::stod(tv.asString()) : tv.asDouble(), 460.0, 1e-6);
    EXPECT_LT(b["onset"][0].asString(), b["onset"][2].asString()) << "in onset order";

    const auto empty = qs_->getSessionBreaths("1999-01-01");
    ASSERT_TRUE(empty.isObject());
    EXPECT_TRUE(empty["onset"].isArray());
    EXPECT_EQ(empty["onset"].size(), 0u) << "an empty night is empty arrays, not null";
}

}  // namespace
