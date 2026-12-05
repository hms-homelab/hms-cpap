// SDD-092: the web UI hears changes on /api/live.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "../PosixCompat.h"

#include "database/SQLiteDatabase.h"
#include "services/LiveHub.h"

using namespace hms_cpap;

namespace {

// One fake open tab: every text the hub writes, and whether it was closed.
struct Tab {
    std::vector<std::string> got;
    bool closed = false;
    bool alive = true;
    uint64_t id = 0;

    void open() {
        id = LiveHub::instance().subscribe(
            [this](const std::string& t) {
                if (!alive) return false;
                got.push_back(t);
                return true;
            },
            [this] { closed = true; });
    }
    int frames() const {
        int n = 0;
        for (const auto& t : got)
            if (t.rfind("event: changed\n", 0) == 0) ++n;
        return n;
    }
};

class LiveHubTest : public ::testing::Test {
protected:
    void SetUp() override { LiveHub::instance().resetForTest(); }
    void TearDown() override { LiveHub::instance().resetForTest(); }
};

}  // namespace

TEST_F(LiveHubTest, AFrameIsOneSseEventNamingTheKindAndItsIds) {
    EXPECT_EQ(LiveHub::frame("night", {{"device_id", "23243570851"}, {"date", "20261204"}}),
              "event: changed\ndata: {\"date\":\"20261204\",\"device_id\":\"23243570851\",\"kind\":\"night\"}\n\n");
    // Empty ids are left out, and an id cannot overwrite the kind.
    EXPECT_EQ(LiveHub::frame("device", {{"device_id", ""}, {"kind", "x"}}),
              "event: changed\ndata: {\"kind\":\"device\"}\n\n");
}

TEST_F(LiveHubTest, EveryOpenTabGetsEachFrame) {
    Tab a, b;
    a.open();
    b.open();
    liveChanged("report", {{"report_id", "7"}});
    ASSERT_EQ(a.got.size(), 1u);
    ASSERT_EQ(b.got.size(), 1u);
    EXPECT_NE(a.got[0].find("\"kind\":\"report\""), std::string::npos);
    EXPECT_NE(a.got[0].find("\"report_id\":\"7\""), std::string::npos);
}

TEST_F(LiveHubTest, NoTabNoWorkAndNothingKept) {
    liveChanged("night");   // nobody listening: nothing to keep, nothing replayed
    Tab a;
    a.open();
    EXPECT_TRUE(a.got.empty());
}

TEST_F(LiveHubTest, TheKeepAliveIsACommentAndCarriesNoNews) {
    Tab a;
    a.open();
    LiveHub::instance().keepAlive();
    ASSERT_EQ(a.got.size(), 1u);
    EXPECT_EQ(a.got[0], ": keep-alive\n\n");
    EXPECT_EQ(a.frames(), 0);
}

TEST_F(LiveHubTest, ANinthTabClosesTheOldest) {
    std::vector<Tab> tabs(LiveHub::kMaxStreams + 1);
    for (size_t i = 0; i < LiveHub::kMaxStreams; ++i) tabs[i].open();
    EXPECT_EQ(LiveHub::instance().size(), LiveHub::kMaxStreams);
    tabs.back().open();
    EXPECT_EQ(LiveHub::instance().size(), LiveHub::kMaxStreams);
    EXPECT_TRUE(tabs[0].closed);
    EXPECT_FALSE(tabs[1].closed);
    liveChanged("night");
    EXPECT_EQ(tabs[0].frames(), 0);
    EXPECT_EQ(tabs.back().frames(), 1);
}

TEST_F(LiveHubTest, ATabWhoseWriteFailsIsClosedAndDropped) {
    Tab a, b;
    a.open();
    b.open();
    a.alive = false;   // the browser went away
    liveChanged("night");
    EXPECT_TRUE(a.closed);
    EXPECT_EQ(LiveHub::instance().size(), 1u);
    EXPECT_EQ(b.frames(), 1);
}

TEST_F(LiveHubTest, AClosedTabHearsNothingMore) {
    Tab a;
    a.open();
    LiveHub::instance().unsubscribe(a.id);
    liveChanged("night");
    EXPECT_TRUE(a.got.empty());
}

// ── The engines tell the hub (SQLite here; MySQL and Postgres share the shape)

class LiveHubSqliteTest : public LiveHubTest {
protected:
    void SetUp() override {
        LiveHubTest::SetUp();
        path_ = (std::filesystem::temp_directory_path() /
                 ("live_hub_" + std::to_string(::getpid()) + ".db")).string();
        std::filesystem::remove(path_);
        db_ = std::make_unique<SQLiteDatabase>(path_);
        ASSERT_TRUE(db_->connect());
    }
    void TearDown() override {
        db_.reset();
        std::filesystem::remove(path_);
        LiveHubTest::TearDown();
    }
    std::string path_;
    std::unique_ptr<SQLiteDatabase> db_;
};

TEST_F(LiveHubSqliteTest, StoredStrDaysSendOneNightFrame) {
    Tab a;
    a.open();
    STRDailyRecord r;
    r.device_id = "23243570851";
    r.record_date = std::chrono::system_clock::now();
    ASSERT_TRUE(db_->saveSTRDailyRecords({r}));
    ASSERT_EQ(a.frames(), 1);
    EXPECT_NE(a.got[0].find("\"kind\":\"night\""), std::string::npos);
    EXPECT_NE(a.got[0].find("\"device_id\":\"23243570851\""), std::string::npos);
}

TEST_F(LiveHubSqliteTest, AReplacedNightSendsOneFrameAfterItsCommit) {
    Tab a;
    a.open();
    const auto r = db_->replaceNight("23243570851", "20261204", {});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(a.frames(), 1);
    EXPECT_NE(a.got[0].find("\"date\":\"20261204\""), std::string::npos);
}

TEST_F(LiveHubSqliteTest, NothingStoredNothingSent) {
    Tab a;
    a.open();
    ASSERT_TRUE(db_->saveSTRDailyRecords({}));   // nothing to store
    EXPECT_EQ(a.frames(), 0);
}
