//
// test_NightQuiet.cpp: SDD-046, a night is over after an hour with no growth.
//
// The helpers against a real SQLite database, and the collector's
// announcement over the same database. SQLite always runs; the SQL is the
// same helper for MySQL and PostgreSQL, one branch for the upsert syntax.
//
#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "services/BurstCollectorService.h"
#include "services/DataPublisherService.h"
#include "services/NightLanded.h"
#include "services/SyncFolderState.h"
#include "utils/AppConfig.h"
#include "utils/MachineZone.h"
#include "utils/NightQuiet.h"
#include "../NightAggregationSpy.h"
#include "StrTestUtil.h"
#include "../services/FakeGarminServer.h"
#include "mqtt_client.h"

#include <chrono>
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
using namespace std::chrono;
namespace fs = std::filesystem;

namespace {

// setenv/unsetenv are POSIX; MSVC has _putenv_s, where "" removes the variable.
void setEnv(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

class NightQuietTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = (fs::temp_directory_path() /
                 ("hms_quiet_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name() + ".db"))
                    .string();
        fs::remove(path_);
        db_ = std::make_shared<test::NightAggregationSpy>(path_);
        ASSERT_TRUE(db_->connect());
        now_ = time_point_cast<seconds>(system_clock::now());
    }
    void TearDown() override {
        db_.reset();
        fs::remove(path_);
    }
    void save(const std::string& dev, system_clock::time_point start) {
        CPAPSession s;
        s.device_id = dev;
        s.device_name = "AirSense 11";
        s.session_start = start;
        s.duration_seconds = 7 * 3600;
        ASSERT_TRUE(db_->saveSession(s));
    }

    /// How the daily summary and the STR were written (NightAggregationSpy.h).
    test::NightAggregationSpy& spy() { return static_cast<test::NightAggregationSpy&>(*db_); }

    std::string path_;
    std::shared_ptr<SQLiteDatabase> db_;
    system_clock::time_point now_;
};

}  // namespace

TEST_F(NightQuietTest, TheHourRunsFromTheLastGrowth) {
    const auto start = now_ - hours(8);
    ASSERT_TRUE(noteNightGrowth(*db_, "q1", "20260923", start, now_ - minutes(59)));
    EXPECT_TRUE(quietUnannouncedNights(*db_, "q1", now_).empty()) << "59 minutes is not an hour";

    ASSERT_TRUE(noteNightGrowth(*db_, "q1", "20260923", start, now_ - minutes(60)));
    const auto quiet = quietUnannouncedNights(*db_, "q1", now_);
    ASSERT_EQ(quiet.size(), 1u);
    EXPECT_EQ(quiet[0].date_folder, "20260923");
    EXPECT_EQ(quiet[0].newest_start, night_quiet::epochOf(start));

    EXPECT_TRUE(quietUnannouncedNights(*db_, "other", now_).empty()) << "per device";
}

TEST_F(NightQuietTest, GrowthKeepsTheNewestSessionAndReopensAnAnnouncedNight) {
    const auto first = now_ - hours(8);
    const auto second = now_ - hours(2);
    ASSERT_TRUE(noteNightGrowth(*db_, "q2", "20260923", second, now_ - hours(2)));
    ASSERT_TRUE(noteNightGrowth(*db_, "q2", "20260923", first, now_ - hours(2)));
    auto quiet = quietUnannouncedNights(*db_, "q2", now_);
    ASSERT_EQ(quiet.size(), 1u);
    EXPECT_EQ(quiet[0].newest_start, night_quiet::epochOf(second))
        << "an older session must not replace the newest";

    ASSERT_TRUE(markNightAnnounced(*db_, "q2", "20260923", now_, "sig"));
    EXPECT_TRUE(quietUnannouncedNights(*db_, "q2", now_ + hours(3)).empty());
    EXPECT_TRUE(nightHourPassed(nightHourStates(*db_, "q2"), "20260923"));

    // The mask back on after it was announced: a night nobody has seen yet.
    ASSERT_TRUE(noteNightGrowth(*db_, "q2", "20260923", second, now_));
    EXPECT_FALSE(nightHourPassed(nightHourStates(*db_, "q2"), "20260923"));
    EXPECT_EQ(quietUnannouncedNights(*db_, "q2", now_ + minutes(60)).size(), 1u);
}

TEST_F(NightQuietTest, ANightSeenWithoutGrowthIsWrittenOnceAndAnOldCloseCountsAsAnnounced) {
    ASSERT_TRUE(noteNightSeen(*db_, "q3", "20260922", now_ - hours(30), now_ - hours(2),
                              /*already_closed=*/true));
    EXPECT_TRUE(quietUnannouncedNights(*db_, "q3", now_).empty())
        << "a night closed before the rule existed is not announced again";

    ASSERT_TRUE(noteNightSeen(*db_, "q3", "20260923", now_ - hours(8), now_ - hours(2),
                              /*already_closed=*/false));
    // Seen again later: the row already exists, so its hour is not restarted.
    ASSERT_TRUE(noteNightSeen(*db_, "q3", "20260923", now_ - hours(8), now_, false));
    EXPECT_EQ(quietUnannouncedNights(*db_, "q3", now_).size(), 1u);
}

TEST_F(NightQuietTest, AFolderWithNoRowPredatesTheRuleAndReadsAsPassed) {
    const std::map<std::string, bool> none;
    EXPECT_TRUE(nightHourPassed(none, "20200101"));
}

TEST_F(NightQuietTest, TheStrSignatureMovesWithTheNightsFigures) {
    STRDailyRecord r;
    r.duration_minutes = 400;
    r.ahi = 1.2;
    const auto a = strSignature(r);
    EXPECT_EQ(a, strSignature(r));
    r.duration_minutes = 431;
    EXPECT_NE(a, strSignature(r)) << "the mask-off rewrite of the day record";
}

// The days written after an STR read: all of them the first time, then only
// the new ones and the ones that differ in ANY field, including the fields
// strSignature leaves out.
TEST_F(NightQuietTest, OnlyTheStrDaysThatDifferAreWrittenAgain) {
    std::vector<STRDailyRecord> days(3);
    for (int i = 0; i < 3; ++i) {
        days[i].device_id = "q_dev";
        days[i].record_date = system_clock::time_point(seconds(1800000000 + 86400LL * i));
        days[i].duration_minutes = 400 + i;
    }
    EXPECT_EQ(strDaysToSave(days, nullptr).size(), 3u) << "nothing written yet: every day";
    EXPECT_TRUE(strDaysToSave(days, &days).empty()) << "the same read again: none";

    auto next = days;
    next[1].spo2_95 = 97;                      // not in strSignature
    auto changed = strDaysToSave(next, &days);
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed[0].record_date, days[1].record_date);

    next = days;
    next[0].settings["S.RampTime"] = 20;       // a setting the machine wrote
    next[2].mask_pairs.push_back({days[2].record_date, days[2].record_date + minutes(5)});
    EXPECT_EQ(strDaysToSave(next, &days).size(), 2u);

    next = days;
    STRDailyRecord fresh = days[2];
    fresh.record_date += hours(24);
    next.push_back(fresh);
    changed = strDaysToSave(next, &days);
    ASSERT_EQ(changed.size(), 1u) << "a new day";
    EXPECT_EQ(changed[0].record_date, fresh.record_date);

    // SDD-029: a removed night is left out of what is written, so once it is
    // restored it is not among the days last written and goes again.
    const std::vector<STRDailyRecord> without = {days[0], days[2]};
    changed = strDaysToSave(days, &without);
    ASSERT_EQ(changed.size(), 1u);
    EXPECT_EQ(changed[0].record_date, days[1].record_date);
}

// ── the collector ───────────────────────────────────────────────────────────

// "Saved 174 STR daily records" on every cycle: the whole STR history was
// written again each time it was read. It is written once after a start, then
// only the days that changed; a write that failed is not remembered, so its
// days go again; and no STR read re-derives every night of the history.
TEST_F(NightQuietTest, TheCollectorWritesTheWholeStrOnceThenOnlyWhatChanged) {
    const fs::path card = fs::temp_directory_path() / ("hms_quiet_str_" + std::to_string(::getpid()));
    fs::remove_all(card);
    fs::create_directories(card / "DATALOG");
    const auto writeStr = [&](int last_off) {
        strtest::write(card / "STR.edf",
                       strtest::str("01.11.26", {{{{660, 1000}}, 340}, {{{660, 1010}}, 350}, {{{660, last_off}}, last_off - 660}}));
    };
    writeStr(900);

    setEnv("CPAP_DEVICE_ID", "q_str");
    BurstCollectorService svc(300);
    setEnv("CPAP_DEVICE_ID", nullptr);
    svc.injectDependenciesForTest(db_, nullptr, nullptr);
    svc.setSourceForTest("local");
    svc.setLocalDirForTest(card.string());

    // The first write fails: nothing is remembered, the same days go again.
    spy().fail_str_save = true;
    svc.processSessionSummaryForTest();
    ASSERT_EQ(spy().str_saves, (std::vector<std::size_t>{3}));
    spy().fail_str_save = false;
    svc.processSessionSummaryForTest();
    ASSERT_EQ(spy().str_saves, (std::vector<std::size_t>{3, 3})) << "the first write since the start: every day";

    svc.processSessionSummaryForTest();
    svc.processSessionSummaryForTest();
    EXPECT_EQ(spy().str_saves.size(), 2u) << "an unchanged STR was written again";

    writeStr(960);   // the machine rewrote the newest day at a mask-off
    svc.processSessionSummaryForTest();
    ASSERT_EQ(spy().str_saves.size(), 3u);
    EXPECT_EQ(spy().str_saves.back(), 1u) << "only the day that changed";
    const auto rows = db_->executeQuery(
        "SELECT duration_minutes_str FROM cpap_daily_summary WHERE device_id = ? ORDER BY record_date", {"q_str"});
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_NEAR(std::stod(rows[2]["duration_minutes_str"].asString()), 300.0, 1e-6);

    EXPECT_EQ(spy().whole, 0) << "an STR read re-derived every night of the history";
    std::error_code ec;
    fs::remove_all(card, ec);
}

// A source with no STR re-derives the nights of the sessions the cycle stored,
// each once, and nothing when it stored none: never every night.
TEST_F(NightQuietTest, WithNoStrOnlyTheStoredNightsAreReDerived) {
    setEnv("CPAP_DEVICE_ID", "q_nostr");
    BurstCollectorService svc(300);
    setEnv("CPAP_DEVICE_ID", nullptr);
    svc.injectDependenciesForTest(db_, nullptr, nullptr);

    const auto evening = system_clock::time_point(seconds(1800000000 / 86400 * 86400 + 22 * 3600));
    ASSERT_TRUE(test::seedUntouchedNight(*db_, "q_nostr", evening - hours(24 * 30)));
    ASSERT_TRUE(test::seedUntouchedNight(*db_, "q_nostr", evening));
    ASSERT_TRUE(test::seedUntouchedNight(*db_, "q_nostr", evening + hours(3)));
    ASSERT_TRUE(test::seedUntouchedNight(*db_, "q_nostr", evening + hours(24)));

    for (const char* source : {"sefam", "lowenstein", "bmc", "philips", "resvent"}) {
        svc.setSourceForTest(source);
        svc.processSessionSummaryForTest();
        EXPECT_TRUE(spy().nights.empty()) << source << ": nothing stored, nothing re-derived";
        svc.processSessionSummaryForTest({evening, evening + hours(3), evening + hours(24)});
        EXPECT_EQ(spy().nights.size(), 2u) << source << ": two nights, each once";
        spy().nights.clear();
    }
    // A ResMed source whose STR cannot be read: the same.
    svc.setSourceForTest("local");
    svc.setLocalDirForTest((fs::temp_directory_path() / "hms_quiet_no_such_card").string());
    svc.processSessionSummaryForTest();
    EXPECT_TRUE(spy().nights.empty());

    EXPECT_EQ(spy().whole, 0) << "a cycle re-derived every night of the history";
    EXPECT_EQ(test::dailyRowNights(*db_, "q_nostr").size(), 2u) << "the night stored long before has no row";
}

TEST_F(NightQuietTest, TheCollectorAnnouncesAQuietNightOnce) {
    setEnv("CPAP_DEVICE_ID", "q_dev");
    BurstCollectorService svc(300);
    setEnv("CPAP_DEVICE_ID", nullptr);
    svc.injectDependenciesForTest(db_, nullptr, nullptr);
    svc.setSourceForTest("local");

    const auto start = now_ - hours(8);
    save("q_dev", start);
    ASSERT_TRUE(noteNightGrowth(*db_, "q_dev", "20260923", start, now_ - minutes(30)));
    EXPECT_EQ(svc.announceQuietNightsForTest(now_), 0) << "inside the hour";

    EXPECT_EQ(svc.announceQuietNightsForTest(now_ + minutes(30)), 1);
    EXPECT_EQ(svc.announceQuietNightsForTest(now_ + minutes(31)), 0) << "once";
    EXPECT_TRUE(nightHourPassed(nightHourStates(*db_, "q_dev"), "20260923"));
}

// SDD-078: the close is told to every listener (Garmin), once each, and to
// none after they are cleared. SDD-013 D-701-3: and it is a night landed,
// which is how the local sleep model hears it.
TEST_F(NightQuietTest, EveryNightClosedListenerIsToldOnce) {
    setEnv("CPAP_DEVICE_ID", "q_two");
    BurstCollectorService svc(300);
    setEnv("CPAP_DEVICE_ID", nullptr);
    svc.injectDependenciesForTest(db_, nullptr, nullptr);
    svc.setSourceForTest("local");

    std::vector<std::string> first, second, landed;
    svc.addNightClosedListener([&first](const std::string& f) { first.push_back(f); });
    svc.addNightClosedListener([&second](const std::string& f) { second.push_back(f); });
    night_landed::clear();
    night_landed::listen([&landed](const std::string& f, const std::optional<STRDailyRecord>&) {
        landed.push_back(f);
    });

    const auto start = now_ - hours(8);
    save("q_two", start);
    ASSERT_TRUE(noteNightGrowth(*db_, "q_two", "20260923", start, now_ - minutes(30)));
    EXPECT_EQ(svc.announceQuietNightsForTest(now_ + minutes(30)), 1);
    EXPECT_EQ(first, std::vector<std::string>{"20260923"});
    EXPECT_EQ(second, std::vector<std::string>{"20260923"});
    EXPECT_EQ(landed, std::vector<std::string>{"20260923"});
    night_landed::clear();

    svc.clearNightClosedListeners();
    const auto next = now_ + hours(20);
    save("q_two", next);
    ASSERT_TRUE(noteNightGrowth(*db_, "q_two", "20260924", next, next + minutes(1)));
    EXPECT_EQ(svc.announceQuietNightsForTest(next + minutes(62)), 1);
    EXPECT_EQ(first.size(), 1u) << "a cleared listener is not told";
}

TEST_F(NightQuietTest, ARemovedNightIsMarkedButNotAnnounced) {
    setEnv("CPAP_DEVICE_ID", "q_gone");
    BurstCollectorService svc(300);
    setEnv("CPAP_DEVICE_ID", nullptr);
    svc.injectDependenciesForTest(db_, nullptr, nullptr);
    svc.setSourceForTest("local");

    // Growth recorded, then the night's session removed (SDD-029).
    ASSERT_TRUE(noteNightGrowth(*db_, "q_gone", "20260923", now_ - hours(8), now_ - hours(2)));
    EXPECT_EQ(svc.announceQuietNightsForTest(now_), 0);
    EXPECT_TRUE(quietUnannouncedNights(*db_, "q_gone", now_).empty())
        << "it is not asked about on every burst after";
}

// A night's LLM summary is filed under that night, whenever its hour comes.
// After a card read at 13:00 the hour ends in the afternoon, when "now - 12 h"
// is today: the summary went to the next day's row, and the night kept the
// summary written before the card's copy replaced its data.
TEST_F(NightQuietTest, ANightsSummaryIsFiledUnderItsNightNotTheDayItIsWritten) {
    garminfake::Server llm;
    llm.route = [](const garminfake::Request&) {
        garminfake::Response r;
        r.body = R"({"response":"A quiet night."})";
        return r;
    };
    const fs::path dir = fs::path(path_).replace_extension(".d");
    fs::create_directories(dir / "DATALOG");
    const std::vector<std::pair<const char*, std::string>> env = {
        {"CPAP_DEVICE_ID", "q_sum"}, {"CPAP_SOURCE", "local"}, {"CPAP_LOCAL_DIR", dir.string()},
        {"DB_TYPE", "sqlite"}, {"SQLITE_PATH", (dir / "init.db").string()},
        {"MQTT_ENABLED", "false"}, {"LLM_ENABLED", "true"}, {"LLM_PROVIDER", "ollama"},
        {"LLM_ENDPOINT", llm.base()}};
    for (const auto& [k, v] : env) setEnv(k, v.c_str());
    AppConfig cfg;
    cfg.o2ring.enabled = false;
    BurstCollectorService svc(300);
    svc.initialize(&cfg);   // the only way to an LLM client: initLlm reads the environment
    for (const auto& [k, v] : env) setEnv(k, nullptr);
    svc.injectDependenciesForTest(db_, nullptr,
        std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db_));
    svc.setSourceForTest("local");

    const auto start = wall::point(*wall::parseText("2020-03-13 23:00:00"));
    CPAPSession s;
    s.device_id = "q_sum";
    s.device_name = "AirSense 11";
    s.session_start = start;
    s.duration_seconds = 7 * 3600;
    SessionMetrics m;
    m.hypopneas = 7;
    m.total_events = 7;
    m.ahi = 1.0;
    s.metrics = m;
    ASSERT_TRUE(db_->saveSession(s));
    ASSERT_TRUE(noteNightGrowth(*db_, "q_sum", "20200313", start, now_ - hours(2)));
    EXPECT_EQ(svc.announceQuietNightsForTest(now_), 1);
    svc.injectDependenciesForTest(nullptr, nullptr, nullptr);

    const auto rows = db_->executeQuery(
        "SELECT range_start FROM cpap_summaries WHERE device_id = ? AND period = 'daily' "
        "AND source = 'llm'", {"q_sum"});
    ASSERT_EQ(rows.size(), 1u) << llm.requests().size() << " LLM request(s)";
    EXPECT_EQ(rows[0]["range_start"].asString(), "2020-03-13")
        << "filed under the day it was written, not its night";
    fs::remove_all(dir);
}
