//
// test_As11NightEnd.cpp: issue #214, when an AirSense 11 Bluetooth night is over.
//
// The machine drops the Bluetooth link and takes it back within seconds while
// therapy goes on. Every drop ended the stream, and every stream end published
// the night as finished: partial off, the night's metrics, the AI summary,
// SleepHQ, in the middle of the night. Now a night the stream stored is in
// progress until a Summary pulled after it last grew, with the machine out of
// therapy, carries its day. That is the machine's own word; nothing waits on a
// clock.
//
#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "services/BurstCollectorService.h"
#include "services/DataPublisherService.h"
#include "services/SyncFolderState.h"
#include "utils/As11OpenNights.h"
#include "utils/NightQuiet.h"

#include "PosixCompat.h"   // getpid, setenv/unsetenv on MSVC too

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>

using namespace hms_cpap;
using namespace std::chrono;
namespace fs = std::filesystem;

// ── the rule ────────────────────────────────────────────────────────────────

namespace {

As11OpenNight openNight(long long grew_at) {
    As11OpenNight n;
    n.date_folder  = "20261209";
    n.newest_start = grew_at - 7 * 3600;
    n.grew_at      = grew_at;
    return n;
}

As11SummaryWord word(long long pulled_at, bool in_therapy, std::set<std::string> days) {
    As11SummaryWord w;
    w.pulled_at  = pulled_at;
    w.in_therapy = in_therapy;
    w.days       = std::move(days);
    return w;
}

}  // namespace

TEST(As11NightEndRule, ASummaryOutOfTherapyThatCarriesTheDayEndsTheNight) {
    EXPECT_TRUE(as11NightEnded(openNight(1000), "20261209", word(1005, false, {"20261208", "20261209"})));
}

TEST(As11NightEndRule, ASummaryTakenDuringTherapyEndsNothing) {
    // The link dropped and the machine answered mid-night: it is still in therapy.
    EXPECT_FALSE(as11NightEnded(openNight(1000), "20261209", word(1005, true, {"20261209"})));
}

TEST(As11NightEndRule, ASummaryWithoutTheNightsDayEndsNothing) {
    EXPECT_FALSE(as11NightEnded(openNight(1000), "20261209", word(1005, false, {"20261208"})));
}

TEST(As11NightEndRule, ASummaryFromBeforeTheNightLastGrewEndsNothing) {
    // The night was over, the mask went back on: the Summary that ended it
    // the first time cannot know about the second stretch.
    EXPECT_FALSE(as11NightEnded(openNight(1000), "20261209", word(999, false, {"20261209"})));
}

// ── the collector ───────────────────────────────────────────────────────────

namespace {

class As11NightEndTest : public ::testing::Test {
protected:
    void SetUp() override {
        device_ = "i214_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        path_ = (fs::temp_directory_path() / (device_ + ".db")).string();
        fs::remove(path_);
        db_ = std::make_shared<SQLiteDatabase>(path_);
        ASSERT_TRUE(db_->connect());
        now_   = time_point_cast<seconds>(system_clock::now());
        start_ = now_ - hours(7);
        night_ = strDayForSessionStart(start_);

        CPAPSession s;
        s.device_id        = device_;
        s.device_name      = "AirSense 11";
        s.session_start    = start_;
        s.duration_seconds = 7 * 3600;
        ASSERT_TRUE(db_->saveSession(s));

        setenv("CPAP_DEVICE_ID", device_.c_str(), 1);
        svc_ = std::make_unique<BurstCollectorService>(60);
        auto pub = std::make_unique<DataPublisherService>(nullptr, db_);
        unsetenv("CPAP_DEVICE_ID");
        svc_->injectDependenciesForTest(db_, nullptr, std::move(pub));
        svc_->setSourceForTest("local");
    }
    void TearDown() override {
        svc_.reset();
        db_.reset();
        fs::remove(path_);
    }

    /// A pull that came, the machine in therapy or not, carrying [days].
    static AirSense11Pull::Result pull(bool in_therapy, std::vector<std::string> days) {
        AirSense11Pull::Result r;
        r.asked      = true;
        r.in_therapy = in_therapy;
        r.used_days  = std::move(days);
        r.written    = static_cast<int>(r.used_days.size());
        return r;
    }

    bool announced() {
        const auto states = nightHourStates(*db_, device_);
        const auto it = states.find(night_);
        return it != states.end() && it->second;
    }

    std::string device_, path_, night_;
    std::shared_ptr<SQLiteDatabase> db_;
    std::unique_ptr<BurstCollectorService> svc_;
    system_clock::time_point now_, start_;
};

}  // namespace

TEST_F(As11NightEndTest, AStreamThatDroppedLeavesTheNightInProgress) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    // The machine answered the Summary pull mid-night, still in therapy.
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(true, {night_}), now_ + seconds(30)), 0);
    EXPECT_EQ(as11OpenNights(*db_, device_).size(), 1u) << "still in progress";
    EXPECT_FALSE(announced()) << "nothing final published mid-night";
}

TEST_F(As11NightEndTest, APullThatFailedEndsNothing) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    auto r = pull(false, {night_});
    r.error = "no summary from the bridge";
    EXPECT_EQ(svc_->endAs11NightsForTest(r, now_ + seconds(30)), 0);
    EXPECT_EQ(as11OpenNights(*db_, device_).size(), 1u);
}

TEST_F(As11NightEndTest, ASummaryWithoutTheDayKeepsItInProgressUntilOneBringsIt) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(false, {}), now_ + seconds(30)), 0);
    EXPECT_EQ(as11OpenNights(*db_, device_).size(), 1u);

    // The next pull brings it: the night is over then, with no hour to wait.
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(false, {night_}), now_ + minutes(2)), 1);
    EXPECT_TRUE(as11OpenNights(*db_, device_).empty());
    EXPECT_TRUE(announced());
}

TEST_F(As11NightEndTest, TheSummaryAtTherapyEndEndsTheNightAtOnce) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(false, {night_}), now_ + seconds(30)), 1);
    EXPECT_TRUE(as11OpenNights(*db_, device_).empty());
    EXPECT_TRUE(announced()) << "announced on the Summary, not an hour later";
    // And the quiet hour does not announce it a second time.
    EXPECT_EQ(svc_->announceQuietNightsForTest(now_ + hours(2)), 0);
}

// Issue #212: a night whose stored pages were not read to the end stays
// partial, even on a Summary that would otherwise end it.
TEST_F(As11NightEndTest, ANightNotRecoveredToTheEndStaysPartial) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    auto r = pull(false, {night_});
    r.not_recovered = {night_};
    EXPECT_EQ(svc_->endAs11NightsForTest(r, now_ + seconds(30)), 0);
    EXPECT_EQ(as11OpenNights(*db_, device_).size(), 1u);
    EXPECT_FALSE(announced());
    // Recovered on a later read: over then.
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(false, {night_}), now_ + minutes(5)), 1);
}

// Issue #212: "Recover from the machine" is a Bluetooth-mode action only.
TEST_F(As11NightEndTest, RecoveryIsRefusedOutsideBluetoothMode) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    EXPECT_EQ(svc_->requestAs11Recover(night_), 409) << "this collector is not in Bluetooth mode";
}

TEST_F(As11NightEndTest, ANightThatGrowsAgainIsInProgressAgainAndEndsAgain) {
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_));
    ASSERT_EQ(svc_->endAs11NightsForTest(pull(false, {night_}), now_ + seconds(30)), 1);

    // The mask back on: the stream stores more of the same night.
    ASSERT_TRUE(noteAs11NightOpen(*db_, device_, night_, start_, now_ + minutes(20)));
    ASSERT_EQ(as11OpenNights(*db_, device_).size(), 1u);
    // A Summary from before that does not end it.
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(false, {night_}), now_ + minutes(10)), 0);
    EXPECT_EQ(as11OpenNights(*db_, device_).size(), 1u);
    // The one after the second stretch does.
    EXPECT_EQ(svc_->endAs11NightsForTest(pull(false, {night_}), now_ + minutes(50)), 1);
    EXPECT_TRUE(as11OpenNights(*db_, device_).empty());
}
