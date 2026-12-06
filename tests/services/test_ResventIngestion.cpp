// SDD-095: a Resvent iBreeze card in a folder, built here in code.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include "../PosixCompat.h"
#include "../ResventCardFixture.h"

#include "database/SQLiteDatabase.h"
#include "services/BurstCollectorService.h"
#include "services/CardUpload.h"
#include "services/DataPublisherService.h"
#include "services/ResventIngestion.h"
#include "sleepbridge/BridgeSource.h"
#include "utils/AppConfig.h"
#include "utils/MachineIdentity.h"

using namespace hms_cpap;
namespace fs = std::filesystem;
namespace rf = resvent_fixture;

namespace {

class ResventIngestionTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() /
                ("resvent_ingest_" + std::to_string(::getpid()) + "_" +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(root_);
        // Two nights: one session, then two sessions an hour apart.
        rf::addConfig(root_);
        rf::addSession(root_, 1, {2031, 1, 15, 22, 0, 0}, 6, 2);
        rf::addSession(root_, 1, {2031, 1, 16, 22, 30, 0}, 5);
        rf::addSession(root_, 2, {2031, 1, 16, 23, 30, 0}, 4, 1);
    }
    void TearDown() override { fs::remove_all(root_); }

    // A rewrite a second later, so its time moves whatever the filesystem's grain.
    static void touchLater(const fs::path& p) {
        std::error_code ec;
        fs::last_write_time(p, fs::last_write_time(p, ec) + std::chrono::seconds(2), ec);
    }

    fs::path root_;
};

}  // namespace

TEST_F(ResventIngestionTest, TheCardIsFoundAtTheRootOrBelowIt) {
    EXPECT_EQ(ResventIngestion::findCardDir(root_.string()), root_.string());
    // A card kept one folder down, as an upload or a Sleep Bridge folder is.
    const fs::path outer = root_.parent_path() / (root_.filename().string() + "_outer");
    fs::remove_all(outer);
    fs::create_directories(outer / "card");
    rf::addSession(outer / "card", 1, {2031, 1, 15, 22, 0, 0}, 4);
    EXPECT_EQ(ResventIngestion::findCardDir(outer.string()), (outer / "card").string());
    EXPECT_FALSE(ResventIngestion::findCardDir(outer.string(), 0));
    fs::remove_all(outer);

    EXPECT_FALSE(ResventIngestion::findCardDir((root_ / "THERAPY" / "CONFIG").string()));
    EXPECT_FALSE(ResventIngestion::findCardDir(""));
    EXPECT_FALSE(ResventIngestion::findCardDir((root_ / "nowhere").string()));
}

TEST_F(ResventIngestionTest, EverySessionOfTheCardIsReadOldestFirst) {
    ResventIngestion card(root_.string());
    const auto read = card.readSessions("dev", "My iBreeze");
    ASSERT_TRUE(read.ok) << read.error;
    EXPECT_EQ(read.card_dir, root_.string());
    EXPECT_EQ(read.days_on_card, 2);
    EXPECT_EQ(read.days_read, 2);
    EXPECT_TRUE(read.problems.empty());
    ASSERT_EQ(read.sessions.size(), 3u);
    for (size_t i = 1; i < read.sessions.size(); ++i)
        EXPECT_LT(*read.sessions[i - 1]->session_start, *read.sessions[i]->session_start);

    const CPAPSession& first = *read.sessions[0];
    EXPECT_EQ(first.manufacturer, DeviceManufacturer::RESVENT);
    EXPECT_EQ(first.device_id, "dev");
    EXPECT_EQ(first.device_name, "My iBreeze");
    EXPECT_EQ(first.product_name, "iBreeze 20A");
    EXPECT_EQ(first.serial_number, "ZZ-00000000");
    EXPECT_EQ(first.duration_seconds, 360);
    EXPECT_EQ(first.events.size(), 2u);
    EXPECT_EQ(first.status, CPAPSession::Status::COMPLETED);
    ASSERT_TRUE(first.settings);
    EXPECT_EQ(first.settings->therapy_mode, 1);   // APAP
    // The two sessions of the second night, an hour apart.
    EXPECT_EQ(*read.sessions[2]->session_start - *read.sessions[1]->session_start,
              std::chrono::hours(1));
    EXPECT_EQ(read.sessions[2]->events.size(), 1u);
}

TEST_F(ResventIngestionTest, AnUnchangedDayIsNotParsedAgain) {
    ResventIngestion card(root_.string());
    EXPECT_EQ(card.readSessions("d", "n").sessions.size(), 3u);

    const auto again = card.readSessions("d", "n");
    ASSERT_TRUE(again.ok);
    EXPECT_EQ(again.days_on_card, 2);
    EXPECT_EQ(again.days_read, 0);
    EXPECT_TRUE(again.sessions.empty());

    // An import reads everything, whatever was read before.
    EXPECT_EQ(card.readAll("d", "n").sessions.size(), 3u);
    EXPECT_EQ(card.readSessions("d", "n").days_read, 0);   // and does not disturb it
}

TEST_F(ResventIngestionTest, ANewSessionMakesItsDayReadAgain) {
    ResventIngestion card(root_.string());
    card.readSessions("d", "n");

    // The machine writes a third session into the second night.
    rf::addSession(root_, 3, {2031, 1, 17, 1, 0, 0}, 4);
    const auto read = card.readSessions("d", "n");
    EXPECT_EQ(read.days_read, 1);
    ASSERT_EQ(read.sessions.size(), 3u);   // the whole day, the new one last
    EXPECT_EQ(read.sessions.back()->duration_seconds, 240);
    EXPECT_EQ(card.readSessions("d", "n").days_read, 0);
}

TEST_F(ResventIngestionTest, AFileRewrittenAtTheSameSizeIsSeenByItsTime) {
    ResventIngestion card(root_.string());
    card.readSessions("d", "n");
    touchLater(rf::dayFolder(root_, {2031, 1, 15, 22, 0, 0}) / "STAT01");
    const auto read = card.readSessions("d", "n");
    EXPECT_EQ(read.days_read, 1);
    EXPECT_EQ(read.sessions.size(), 1u);
}

TEST_F(ResventIngestionTest, AFileThatFailsItsCheckIsNamedAndTheRestIsRead) {
    // The first night's events lose a byte; its waveform is fine.
    const fs::path ev = rf::dayFolder(root_, {2031, 1, 15, 22, 0, 0}) / "EV01";
    std::string bytes = rf::sealed("ID=17,DT=1,DR=20,GD=0,\n");
    bytes[6] ^= 1;
    rf::write(ev, bytes);
    // The second night's first waveform is cut short: that session is gone.
    rf::write(rf::dayFolder(root_, {2031, 1, 16, 22, 30, 0}) / "W01_01", "short");

    ResventIngestion card(root_.string());
    const auto read = card.readSessions("d", "n");
    ASSERT_TRUE(read.ok);
    ASSERT_EQ(read.sessions.size(), 2u);
    EXPECT_TRUE(read.sessions[0]->events.empty());
    ASSERT_EQ(read.problems.size(), 2u);
    EXPECT_EQ(read.problems[0], "203101/15/EV01: check failed");
    EXPECT_EQ(read.problems[1], "203101/16/W01_01: check failed");
}

TEST_F(ResventIngestionTest, AFolderWithNoCardSaysSo) {
    ResventIngestion card((root_ / "THERAPY" / "CONFIG").string());
    const auto read = card.readSessions("d", "n");
    EXPECT_FALSE(read.ok);
    EXPECT_NE(read.error.find("no Resvent card"), std::string::npos);
    EXPECT_TRUE(read.sessions.empty());
}

// ── The burst ───────────────────────────────────────────────────────────────

// Every session lands closed, with its minutes and events; a burst that finds
// nothing new stores nothing; a session the machine writes later lands alone.
TEST_F(ResventIngestionTest, TheBurstStoresEverySessionClosedAndOnlyWhatIsNew) {
    auto db = std::make_shared<SQLiteDatabase>((root_ / "cpap.db").string());
    ASSERT_TRUE(db->connect());
    BurstCollectorService svc(60);
    svc.injectDependenciesForTest(
        db, nullptr,
        std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db));
    svc.useResventCardForTest(root_.string());

    const auto value = [&](const std::string& sql) {
        const Json::Value rows = db->executeQuery(sql, {svc.deviceIdForTest()});
        if (!rows.isArray() || rows.empty() || rows[0]["v"].isNull()) return -1.0;
        const Json::Value& v = rows[0]["v"];
        return v.isString() ? std::stod(v.asString()) : v.asDouble();
    };
    const std::string mine = "(SELECT id FROM cpap_sessions WHERE device_id = ?)";
    const auto sessions = [&] { return value("SELECT COUNT(*) AS v FROM cpap_sessions WHERE device_id = ?"); };
    const auto open = [&] {
        return value("SELECT COUNT(*) AS v FROM cpap_sessions WHERE device_id = ? AND session_end IS NULL");
    };
    const auto minutes = [&] {
        return value("SELECT COUNT(*) AS v FROM cpap_breathing_summary WHERE session_id IN " + mine);
    };
    const auto events = [&] {
        return value("SELECT COUNT(*) AS v FROM cpap_events WHERE session_id IN " + mine);
    };
    const auto days = [&] {
        return value("SELECT COUNT(*) AS v FROM cpap_daily_summary WHERE device_id = ?");
    };

    ASSERT_TRUE(svc.runBurstCycleForTest());
    EXPECT_EQ(sessions(), 3);
    EXPECT_EQ(open(), 0) << "the machine writes a session only when it has ended";
    EXPECT_EQ(minutes(), 6 + 5 + 4);
    EXPECT_EQ(events(), 3);
    EXPECT_EQ(days(), 2) << "no STR: the daily summary comes from the sessions";

    ASSERT_TRUE(svc.runBurstCycleForTest());   // nothing changed on the card
    EXPECT_EQ(sessions(), 3);
    EXPECT_EQ(minutes(), 15);

    rf::addSession(root_, 3, {2031, 1, 17, 1, 0, 0}, 4, 1);   // one more, into the second night
    ASSERT_TRUE(svc.runBurstCycleForTest());
    EXPECT_EQ(sessions(), 4);
    EXPECT_EQ(open(), 0);
    EXPECT_EQ(minutes(), 19);
    EXPECT_EQ(events(), 4);
    EXPECT_EQ(days(), 2) << "after midnight it is still the night it began in";
}

TEST_F(ResventIngestionTest, ABurstOnAFolderWithNoCardFailsWithoutStoringAnything) {
    auto db = std::make_shared<SQLiteDatabase>((root_ / "cpap.db").string());
    ASSERT_TRUE(db->connect());
    BurstCollectorService svc(60);
    svc.injectDependenciesForTest(
        db, nullptr,
        std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db));
    svc.useResventCardForTest((root_ / "THERAPY" / "CONFIG").string());
    EXPECT_FALSE(svc.runBurstCycleForTest());
    EXPECT_FALSE(svc.runBurstCycleForTest());   // said once, still failing
}

// ── An uploaded card ────────────────────────────────────────────────────────

TEST_F(ResventIngestionTest, AnUploadedCardIsRecognisedAndItsNightsListed) {
    EXPECT_EQ(classifyUploadedCard(root_.string()), UploadedCard::Resvent);
    EXPECT_STREQ(uploadedCardName(UploadedCard::Resvent), "resvent");
    // A THERAPY/RECORD with no day in it is not a card anybody can read.
    const fs::path empty = root_.parent_path() / (root_.filename().string() + "_empty");
    fs::remove_all(empty);
    fs::create_directories(empty / "THERAPY" / "RECORD");
    EXPECT_EQ(classifyUploadedCard(empty.string()), UploadedCard::Unknown);
    fs::remove_all(empty);

    const auto nights = cardNights(UploadedCard::Resvent, root_.string());
    EXPECT_EQ(nights, (std::set<std::string>{"2031-01-15", "2031-01-16"}));
}

TEST_F(ResventIngestionTest, AnImportSavesWhatTheDatabaseLacksAndCountsTheRest) {
    auto db = std::make_shared<SQLiteDatabase>((root_ / "import.db").string());
    ASSERT_TRUE(db->connect());
    int last_done = -1, last_total = -1;
    const auto first = importCardSessions(*db, UploadedCard::Resvent, root_.string(), "dev", "iBreeze",
                                          [&](int done, int total) { last_done = done; last_total = total; });
    EXPECT_EQ(first.found, 3);
    EXPECT_EQ(first.imported, 3);
    EXPECT_EQ(first.refused, 0);
    EXPECT_EQ(first.nights, (std::set<std::string>{"2031-01-15", "2031-01-16"}));
    EXPECT_EQ(last_done, 3);
    EXPECT_EQ(last_total, 3);

    const auto again = importCardSessions(*db, UploadedCard::Resvent, root_.string(), "dev", "iBreeze");
    EXPECT_EQ(again.found, 3);
    EXPECT_EQ(again.already_stored, 3);
    EXPECT_EQ(again.imported, 0);

    // A removed night stays removed.
    auto db2 = std::make_shared<SQLiteDatabase>((root_ / "import2.db").string());
    ASSERT_TRUE(db2->connect());
    ASSERT_TRUE(db2->removeNight("dev", "20310116").ok);
    const auto kept = importCardSessions(*db2, UploadedCard::Resvent, root_.string(), "dev", "iBreeze");
    EXPECT_EQ(kept.imported, 1);
    EXPECT_EQ(kept.removed, 2);
}

// ── A Sleep Bridge's folder, the format, the name ───────────────────────────

TEST_F(ResventIngestionTest, ASleepBridgeFolderIsKnownByItsTree) {
    EXPECT_TRUE(sleepbridge::holdsResventCard(root_.string()));
    EXPECT_FALSE(sleepbridge::holdsResventCard((root_ / "THERAPY").string()));
    EXPECT_FALSE(sleepbridge::holdsResventCard(""));
    EXPECT_EQ(sleepbridge::formatForBrand("Resvent"), "resvent");
    EXPECT_EQ(sleepbridge::formatForBrand("iBreeze 20A"), "resvent");

    // A bridge whose rebuild names no machine: the files say which card it is.
    Json::Value status, bridge;
    bridge["sender"] = "TAP-S3-00000099";
    bridge["card_root"] = root_.string();
    status["bridges"].append(bridge);
    const auto source = sleepbridge::bridgeSource(status, "TAP-S3-00000099", nullptr);
    ASSERT_TRUE(source);
    EXPECT_EQ(source->format, "resvent");
    EXPECT_TRUE(source->format_known);
}

TEST(ResventFormat, IsALocalFolderFormatAndNeverBehindAWifiCard) {
    EXPECT_EQ(AppConfig::transportForSource("resvent"), "local");
    EXPECT_EQ(AppConfig::formatForSource("resvent"), "resvent");
    EXPECT_EQ(AppConfig::collectorSource("local", "resvent"), "resvent");
    // No WiFi SD card has been tried in an iBreeze: not a pair (SDD-095 D2).
    EXPECT_EQ(AppConfig::collectorSource("ezshare", "resvent"), "ezshare");
    EXPECT_EQ(AppConfig::collectorSource("flashair", "resvent"), "flashair");
    AppConfig cfg;
    cfg.source = "resvent";
    cfg.migrateSource();
    EXPECT_EQ(cfg.transport, "local");
    EXPECT_EQ(cfg.format, "resvent");
    EXPECT_EQ(cfg.legacySource(), "resvent");
    EXPECT_FALSE(cfg.needsArchive());
}

TEST_F(ResventIngestionTest, TheMachineIsNamedFromItsCard) {
    const auto read = ResventIngestion(root_.string()).readAll("dev", "name");
    ASSERT_FALSE(read.sessions.empty());
    const auto id = identityFromSession(*read.sessions[0]);
    EXPECT_EQ(id.manufacturer, "Resvent");
    EXPECT_EQ(id.serial, "ZZ-00000000");
    EXPECT_EQ(id.model, "iBreeze 20A");   // as the card writes it, not "20 A"
}
