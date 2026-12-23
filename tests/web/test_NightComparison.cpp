// #176: QueryService::getNightComparison, today's noon-to-noon nights beside
// nights derived from the sessions' own timestamps, over a stored SQLite
// database. Read-only: the comparison must not change what the daily summary
// says. Made-up dates and figures, on a 12-hour rotating roster.

#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "services/DerivedNights.h"
#include "web/QueryService.h"

#include <chrono>
#include <filesystem>
#include <stdexcept>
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

class NightComparisonTest : public ::testing::Test {
protected:
    void SetUp() override {
        static int counter = 0;
        db_path_ = (fs::temp_directory_path() /
                    ("hms_cpap_night_cmp_" + std::to_string(::getpid()) + "_" +
                     std::to_string(counter++) + ".db")).string();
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

    // A session on the machine's wall clock, [start, end], with [oa] obstructive
    // apneas and [h] hypopneas, saved the way the collector saves one.
    void add(const std::string& start, const std::string& end, int oa, int h) {
        const auto a = *derived_nights::wallSeconds(start), b = *derived_nights::wallSeconds(end);
        CPAPSession s;
        s.device_id = kDevice;
        s.device_name = "Test Machine";
        s.session_start = system_clock::time_point{} + seconds(a);
        s.session_end = system_clock::time_point{} + seconds(b);
        s.duration_seconds = static_cast<int>(b - a);
        SessionMetrics m;
        m.obstructive_apneas = oa;
        m.hypopneas = h;
        m.total_events = oa + h;
        m.ahi = (oa + h) * 3600.0 / (b - a);
        s.metrics = m;
        ASSERT_TRUE(db_->saveSession(s));
    }

    static const Json::Value* night(const Json::Value& list, const std::string& label, size_t nth = 0) {
        size_t seen = 0;
        for (const auto& n : list)
            if (n["label"].asString() == label && seen++ == nth) return &n;
        return nullptr;
    }

    std::string db_path_;
    std::shared_ptr<SQLiteDatabase> db_;
    std::unique_ptr<QueryService> qs_;
};

}  // namespace

TEST_F(NightComparisonTest, AnEmptyRangeIsWellFormed) {
    const auto j = qs_->getNightComparison("2031-03-01", "2031-03-31");
    ASSERT_TRUE(j.isObject());
    EXPECT_TRUE(j["noon"].isArray());
    EXPECT_TRUE(j["derived"].isArray());
    EXPECT_EQ(j["noon"].size(), 0u);
    EXPECT_EQ(j["summary"]["regrouped"].asInt(), 0);
    EXPECT_DOUBLE_EQ(j["gap_hours"].asDouble(), 4.0);
}

TEST_F(NightComparisonTest, BadArgumentsAreRefused) {
    EXPECT_THROW(qs_->getNightComparison("March", "2031-03-31"), std::invalid_argument);
    EXPECT_THROW(qs_->getNightComparison("2031-03-01", "2031-03-31", 0.0), std::invalid_argument);
    EXPECT_THROW(qs_->getNightComparison("2031-03-01", "2031-03-31", 48.0), std::invalid_argument);
}

// A day-shift night, a nap before the first night shift, then the sleep after
// that shift with a mask-off break across noon.
TEST_F(NightComparisonTest, TheRosterRegroupsOnlyWhatTodaysRuleCuts) {
    add("2031-03-04 20:30:00", "2031-03-05 03:30:00", 4, 3);   // day-shift sleep: 7 events, 7 h
    add("2031-03-05 14:00:00", "2031-03-05 16:00:00", 1, 0);   // the nap before the first night shift
    add("2031-03-06 06:00:00", "2031-03-06 11:30:00", 3, 1);   // after the shift...
    add("2031-03-06 12:10:00", "2031-03-06 14:00:00", 2, 0);   // ...back on after noon
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(kDevice));

    const auto j = qs_->getNightComparison("2031-03-04", "2031-03-06");

    // today: 03-04, 03-05 (the nap and the morning sleep summed), 03-06 (the afternoon piece)
    ASSERT_EQ(j["noon"].size(), 3u) << j.toStyledString();
    const auto* n05 = night(j["noon"], "2031-03-05");
    ASSERT_NE(n05, nullptr);
    EXPECT_EQ((*n05)["sessions"].size(), 2u);

    // derived: 03-04 as today; the nap; the whole post-shift sleep, dated 03-05
    ASSERT_EQ(j["derived"].size(), 3u) << j.toStyledString();
    const auto* d04 = night(j["derived"], "2031-03-04");
    ASSERT_NE(d04, nullptr);
    EXPECT_TRUE((*d04)["same_as_noon"].asBool());
    EXPECT_FALSE((*d04)["crosses_noon"].asBool());

    const auto* nap = night(j["derived"], "2031-03-05", 0);
    const auto* sleep = night(j["derived"], "2031-03-05", 1);
    ASSERT_NE(nap, nullptr);
    ASSERT_NE(sleep, nullptr);
    EXPECT_DOUBLE_EQ((*nap)["hours"].asDouble(), 2.0);
    EXPECT_TRUE((*nap)["shared_label"].asBool());
    EXPECT_EQ((*sleep)["sessions"].size(), 2u);
    EXPECT_TRUE((*sleep)["crosses_noon"].asBool());
    EXPECT_EQ((*sleep)["start"].asString(), "2031-03-06 06:00:00");
    EXPECT_EQ((*sleep)["end"].asString(), "2031-03-06 14:00:00");
    EXPECT_EQ((*sleep)["events"].asInt(), 6);
    EXPECT_NEAR((*sleep)["ahi"].asDouble(), 0.82, 1e-9);   // 6 events over 7 h 20 min

    EXPECT_EQ(j["summary"]["regrouped"].asInt(), 2);       // the nap and the post-shift sleep
    EXPECT_EQ(j["summary"]["crosses_noon"].asInt(), 1);
    EXPECT_EQ(j["summary"]["shared_label"].asInt(), 2);
}

// A night both rules agree on carries the daily summary's own figures, and the
// comparison leaves the daily summary as it was.
TEST_F(NightComparisonTest, AnUnchangedNightMatchesTheDailySummary) {
    add("2031-03-10 22:00:00", "2031-03-11 01:30:00", 2, 1);
    add("2031-03-11 02:00:00", "2031-03-11 06:15:00", 3, 2);
    ASSERT_TRUE(db_->aggregateDailySummaryFromSessions(kDevice));
    const auto before = qs_->getDailySummary("2031-03-10", "2031-03-10");
    ASSERT_EQ(before.size(), 1u);

    const auto j = qs_->getNightComparison("2031-03-10", "2031-03-10");
    ASSERT_EQ(j["derived"].size(), 1u);
    const auto& d = j["derived"][0];
    EXPECT_TRUE(d["same_as_noon"].asBool());
    EXPECT_NEAR(d["ahi"].asDouble(), std::stod(before[0]["ahi"].asString()), 0.005);
    EXPECT_NEAR(d["hours"].asDouble() * 60.0, std::stod(before[0]["duration_minutes"].asString()), 0.6);

    const auto after = qs_->getDailySummary("2031-03-10", "2031-03-10");
    EXPECT_EQ(after.toStyledString(), before.toStyledString()) << "the comparison must not write";
}

// A wider gap joins what a narrower one splits.
TEST_F(NightComparisonTest, TheGapIsTheCallersChoice) {
    add("2031-03-12 21:00:00", "2031-03-13 01:00:00", 0, 0);
    add("2031-03-13 03:00:00", "2031-03-13 07:00:00", 0, 0);   // two hours later
    EXPECT_EQ(qs_->getNightComparison("2031-03-12", "2031-03-12", 1.0)["derived"].size(), 2u);
    EXPECT_EQ(qs_->getNightComparison("2031-03-12", "2031-03-12", 4.0)["derived"].size(), 1u);
}
