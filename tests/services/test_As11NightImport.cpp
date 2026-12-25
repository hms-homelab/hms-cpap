#include <gtest/gtest.h>

#include "services/As11NightImport.h"
#include "services/As11NightWriter.h"
#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#include "utils/MachineClocks.h"
#include "utils/MachineZone.h"
#include "utils/SessionEnd.h"
#include "../NightAggregationSpy.h"

#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/PostgresDatabase.h"
#include <pqxx/pqxx>
#endif

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif
#include <vector>

using namespace hms_cpap;
using namespace hms_cpap::as11;
namespace fs = std::filesystem;
using std::chrono::seconds;
using std::chrono::system_clock;

// SDD-057 D9: a night hms-cpap wrote from the machine's Bluetooth stream is a
// session like a night read from files, and D5: the card wins a stretch it
// carries. Every value is made up; no real night.

namespace {

constexpr const char* kSerial = "23000000001";
constexpr const char* kDevice = "bt_import_dev";
// 2026-10-17 03:00:00 UTC: 22:00 on the 16th at UTC-5, the night of the 16th.
constexpr int64_t kT0 = 1792206000000LL;

StreamBlock second(int64_t start) {
    StreamBlock b;
    b.start_ms = start;
    b.serial = kSerial;
    b.channels.push_back({kFlow, 0, std::vector<int16_t>(25, 300)});
    b.channels.push_back({kMaskPressure, 0, std::vector<int16_t>(25, 900)});
    return b;
}

class ImportTest : public ::testing::Test {
protected:
    fs::path dir_;
    std::shared_ptr<SQLiteDatabase> db_;

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("as11_import_" + std::to_string(::getpid()) + "_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
        db_ = std::make_shared<test::NightAggregationSpy>((dir_ / "test.db").string());
        ASSERT_TRUE(db_->connect());
    }
    /// How the daily summary was asked for (NightAggregationSpy.h).
    test::NightAggregationSpy& spy() { return static_cast<test::NightAggregationSpy&>(*db_); }
    void TearDown() override {
        db_->disconnect();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    /// One night of [secs] seconds streamed and completed, as the writer
    /// lays it out under <data dir>/as11/<serial>/DATALOG/20261016/.
    void streamNight(int secs = 60) {
        As11NightWriter w(dir_.string(), fixedOffsetClock(-300));
        for (int i = 0; i < secs; i++) w.onBlock(second(kT0 + i * 1000LL));
        w.onStreamEnd(kSerial);
    }

    As11NightImport importer() { return As11NightImport(dir_.string(), db_, kDevice, "AirSense 11"); }

    /// A card session's row, as the card path stores one.
    void saveCardSession(system_clock::time_point start, int secs) {
        CPAPSession s;
        s.device_id = kDevice;
        s.device_name = "AirSense 11";
        s.session_start = start;
        s.duration_seconds = secs;
        s.brp_file_path = "DATALOG/20261016/20261016_220010_BRP.edf";
        ASSERT_TRUE(db_->saveSession(s));
    }
};

system_clock::time_point at(long long s) { return system_clock::time_point(seconds(s)); }

}  // namespace

// ── the decisions ────────────────────────────────────────────────────────

TEST(As11NightImportDecision, OverlapIsInclusiveOnBothEnds) {
    EXPECT_TRUE(As11NightImport::overlaps(at(100), at(200), at(150), at(300)));
    EXPECT_TRUE(As11NightImport::overlaps(at(100), at(200), at(200), at(300))) << "touching counts";
    EXPECT_TRUE(As11NightImport::overlaps(at(100), at(200), at(50), at(100)));
    EXPECT_TRUE(As11NightImport::overlaps(at(100), at(200), at(120), at(130))) << "contained";
    EXPECT_FALSE(As11NightImport::overlaps(at(100), at(200), at(201), at(300)));
    EXPECT_FALSE(As11NightImport::overlaps(at(100), at(200), at(10), at(99)));
}

// The bench shape: the stream held one stretch (11:58:48 to 12:10:25), the
// machine cut its card files at noon (11:58:58 to 12:00:00, 12:00:05 to
// 12:10:00). Both card files overlap the one Bluetooth stretch.
TEST(As11NightImportDecision, TheCardHoldsAStretchItOverlapsAndOnlyACardCounts) {
    using S = As11NightImport::StoredSpan;
    const auto bt_start = at(43128), bt_end = at(43825);
    std::vector<S> stored = {
        {at(43138), at(43200), false},   // the card's first file
        {at(43205), at(43800), false},   // the card's second file
    };
    EXPECT_TRUE(As11NightImport::cardHolds(bt_start, bt_end, stored));

    std::vector<S> only_bluetooth = {{bt_start, bt_end, true}};
    EXPECT_FALSE(As11NightImport::cardHolds(bt_start, bt_end, only_bluetooth))
        << "a stored Bluetooth row is not the card";

    std::vector<S> another_night = {{at(50000), at(60000), false}};
    EXPECT_FALSE(As11NightImport::cardHolds(bt_start, bt_end, another_night));
    EXPECT_FALSE(As11NightImport::cardHolds(bt_start, bt_end, {}));
}

TEST(As11NightImportDecision, ACardSessionReplacesTheBluetoothRowsItOverlaps) {
    using S = As11NightImport::StoredSpan;
    std::vector<S> stored = {
        {at(43128), at(43825), true},    // the Bluetooth stretch
        {at(43138), at(43200), false},   // the card's own row, already stored
        {at(10000), at(20000), true},    // an earlier Bluetooth night
    };
    const auto replaced = As11NightImport::constructedRowsReplacedBy(at(43138), at(43200), stored);
    ASSERT_EQ(replaced.size(), 1u);
    EXPECT_EQ(replaced[0], at(43128));
    EXPECT_TRUE(As11NightImport::constructedRowsReplacedBy(at(30000), at(40000), stored).empty());
}

// Issue #188: a block the machine opened and closed at once, or a file with
// only its header yet, carries no stretch.
TEST(As11NightImportDecision, ACardSessionWithNoLengthReplacesAndHoldsNothing) {
    using S = As11NightImport::StoredSpan;
    const auto bt_start = at(43128), bt_end = at(43825);
    std::vector<S> stored = {{bt_start, bt_end, true}};
    EXPECT_TRUE(As11NightImport::constructedRowsReplacedBy(at(43500), at(43500), stored).empty())
        << "inside the Bluetooth stretch, with no length";
    EXPECT_TRUE(As11NightImport::constructedRowsReplacedBy(at(43500), at(43400), stored).empty())
        << "an end before the start is no length either";
    EXPECT_EQ(As11NightImport::constructedRowsReplacedBy(at(43500), at(43501), stored).size(), 1u)
        << "one second is a stretch: a night still growing wins";

    std::vector<S> empty_card_row = {{at(43500), at(43500), false}};
    EXPECT_FALSE(As11NightImport::cardHolds(bt_start, bt_end, empty_card_row));
    std::vector<S> short_card_row = {{at(43500), at(43501), false}};
    EXPECT_TRUE(As11NightImport::cardHolds(bt_start, bt_end, short_card_row));
}

// ── the import ───────────────────────────────────────────────────────────

TEST_F(ImportTest, ANightOnDiskBecomesASessionWithItsFilesAndMetrics) {
    streamNight();
    auto imp = importer();
    const auto r = imp.run({});
    EXPECT_EQ(r.imported, 1);
    EXPECT_EQ(r.failed, 0);
    ASSERT_EQ(r.saved.size(), 1u);
    // Issue #214: each saved session's night, which the quiet hour is kept by.
    ASSERT_EQ(r.saved_nights.size(), 1u);
    EXPECT_EQ(r.saved_nights[0], "20261016");
    const auto& s = r.saved[0];
    ASSERT_TRUE(s.session_start.has_value());
    ASSERT_TRUE(s.brp_file_path.has_value());
    EXPECT_EQ(s.brp_file_path->rfind("as11/23000000001/DATALOG/20261016/", 0), 0u) << *s.brp_file_path;
    EXPECT_GE(s.duration_seconds.value_or(0), 59);

    EXPECT_TRUE(db_->sessionExists(kDevice, *s.session_start));
    EXPECT_TRUE(db_->getNightlyMetrics(kDevice, *s.session_start).has_value());
    const auto files = db_->getSessionFilesForDateFolder(kDevice, "20261016");
    ASSERT_FALSE(files.empty());
    for (const auto& f : files) {
        EXPECT_EQ(f.rel_path.rfind("as11/", 0), 0u) << f.rel_path;
        EXPECT_EQ(f.source, kSourceBleAs11) << f.rel_path;   // SDD-077 D1
    }
    // Closed on its own data (SDD-037), not left open.
    EXPECT_TRUE(openSessionsStartedBefore(*db_, kDevice, *s.session_start + seconds(1)).empty());

    // Unchanged on disk: not read again.
    const auto again = imp.run({});
    EXPECT_EQ(again.imported, 0);
    EXPECT_EQ(again.grown, 0);
    EXPECT_TRUE(again.saved.empty());
}

TEST_F(ImportTest, ANewProcessReadsTheNewestStoredNightOnceAndAGrownOneAgain) {
    streamNight(30);
    EXPECT_EQ(importer().run({}).imported, 1);

    // A new importer (a restart) reads the newest stored night once, since it
    // may have grown while the process was down.
    auto imp = importer();
    const auto r = imp.run({});
    EXPECT_EQ(r.imported, 0);
    EXPECT_EQ(r.grown, 1);

    // It grew: read again.
    streamNight(60);
    EXPECT_EQ(imp.run({}).grown, 1);
    EXPECT_EQ(imp.run({}).grown, 0);
}

// An import re-derives the daily row of the night it stored and of no other:
// a night stored long before, with no daily row, still has none afterwards.
// Every night used to be re-derived after each session the import saved.
TEST_F(ImportTest, AnImportReDerivesOnlyTheNightItStored) {
    ASSERT_TRUE(test::seedUntouchedNight(*db_, kDevice, at(kT0 / 1000 - 30 * 86400)));
    streamNight();
    auto imp = importer();
    const auto r = imp.run({});
    ASSERT_EQ(r.imported, 1);
    ASSERT_EQ(r.saved.size(), 1u);

    EXPECT_EQ(spy().whole, 0) << "an import asked for every night of the history";
    ASSERT_EQ(spy().nights.size(), 1u);
    EXPECT_EQ(spy().nights[0], *r.saved[0].session_start);
    EXPECT_EQ(test::dailyRowNights(*db_, kDevice).size(), 1u) << "the stored night's row, and only it";
}

TEST_F(ImportTest, TheCardsCopyReplacesTheBluetoothRowItOverlaps) {
    streamNight();
    const auto r = importer().run({});
    ASSERT_EQ(r.saved.size(), 1u);
    const auto bt_start = *r.saved[0].session_start;

    // The card's file starts ten seconds later and overlaps the stretch.
    const auto card_start = bt_start + seconds(10);
    saveCardSession(card_start, 50);
    const auto end = card_start + seconds(50);
    spy().nights.clear();
    EXPECT_EQ(As11NightImport::replaceConstructedFiles(*db_, kDevice, card_start, end), 1);
    // The night that lost the row is re-derived there, and only that night.
    EXPECT_EQ(spy().whole, 0);
    ASSERT_EQ(spy().nights.size(), 1u);
    EXPECT_EQ(spy().nights[0], bt_start);
    EXPECT_FALSE(db_->sessionExists(kDevice, bt_start)) << "the Bluetooth row is gone";
    EXPECT_TRUE(db_->sessionExists(kDevice, card_start)) << "the card's row stays";
    EXPECT_EQ(As11NightImport::replaceConstructedFiles(*db_, kDevice, card_start, end), 0);

    // The next import leaves the stretch to the card.
    auto imp = importer();
    const auto after = imp.run({});
    EXPECT_EQ(after.imported, 0);
    EXPECT_EQ(after.card_wins, 1);
    EXPECT_FALSE(db_->sessionExists(kDevice, bt_start));
}

// Issue #188: a card session with no length deletes nothing, on the card's
// path and on the importer's next pass.
TEST_F(ImportTest, ACardSessionWithNoLengthLeavesTheBluetoothNight) {
    streamNight();
    const auto r = importer().run({});
    ASSERT_EQ(r.saved.size(), 1u);
    const auto bt_start = *r.saved[0].session_start;

    const auto card_start = bt_start + seconds(10);
    saveCardSession(card_start, 0);
    EXPECT_EQ(As11NightImport::replaceConstructedFiles(*db_, kDevice, card_start, card_start), 0);
    EXPECT_TRUE(db_->sessionExists(kDevice, bt_start)) << "the Bluetooth night stays";

    // A new process reads the newest night again; the empty card row is not
    // the card holding it.
    auto imp = importer();
    const auto after = imp.run({});
    EXPECT_EQ(after.card_wins, 0);
    EXPECT_TRUE(db_->sessionExists(kDevice, bt_start));
}

TEST_F(ImportTest, AStretchTheCardAlreadyHoldsIsNotImported) {
    streamNight();
    // The card's two files around the stream's one stretch, stored first.
    const auto probe = importer().run({});   // only to learn the stretch's start
    ASSERT_EQ(probe.saved.size(), 1u);
    const auto bt_start = *probe.saved[0].session_start;
    ASSERT_TRUE(As11NightImport::deleteSessionAt(*db_, kDevice, bt_start));
    saveCardSession(bt_start + seconds(10), 20);

    auto imp = importer();
    const auto r = imp.run({});
    EXPECT_EQ(r.imported, 0);
    EXPECT_EQ(r.card_wins, 1);
    EXPECT_FALSE(db_->sessionExists(kDevice, bt_start));
    EXPECT_TRUE(db_->sessionExists(kDevice, bt_start + seconds(10)));
}

TEST_F(ImportTest, ARemovedNightIsNotPutBack) {
    streamNight();
    const auto r = importer().run({"20261016"});
    EXPECT_EQ(r.imported, 0);
    EXPECT_TRUE(r.saved.empty());
}

TEST_F(ImportTest, NoFolderNoWork) {
    const auto r = importer().run({});
    EXPECT_EQ(r.imported, 0);
    EXPECT_EQ(r.failed, 0);
}

// ── the trigger ──────────────────────────────────────────────────────────

TEST_F(ImportTest, TheWriterSaysWhenANightIsComplete) {
    As11NightWriter w(dir_.string(), fixedOffsetClock(-300));
    std::vector<std::string> ended;
    w.setNightEndedHook([&](const std::string& serial) { ended.push_back(serial); });
    for (int i = 0; i < 5; i++) w.onBlock(second(kT0 + i * 1000LL));
    EXPECT_TRUE(ended.empty()) << "a block is not the end";
    w.onStreamEnd(kSerial);
    ASSERT_EQ(ended.size(), 1u);
    EXPECT_EQ(ended[0], kSerial);
}

// ── #255: a Bluetooth night named on the host's old zone ─────────────────
//
// A stretch named on an old server zone reads an hour or so off the machine's
// own clock, so the card's copy never overlapped it. shiftedWindow puts it
// back on the machine's clock. The host's zone is injected: the tests never
// depend on the zone of the machine they run on.

namespace {

/// A machine label (its wall clock, as the stored text reads) as a time point.
system_clock::time_point labelAt(int y, int mo, int d, int h, int mi = 0) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    return wall::point(wall::labelOf(tm));
}

/// The device clocks a test sets are forgotten however it ends.
struct ClockReset {
    ~ClockReset() { machine_clocks::clear(); }
};

}  // namespace

TEST(As11NightImportShift, TheWindowIsTheHostLabelOnTheMachinesClock) {
    ClockReset reset;
    machine_clocks::set(kDevice, MachineZone::fixed(10 * 3600));
    const auto start = labelAt(2026, 10, 16, 23), end = labelAt(2026, 10, 16, 23, 30);
    // Named on UTC+11: 23:00 there is 12:00 UTC, which is 22:00 on a UTC+10 machine.
    const auto w = As11NightImport::shiftedWindow(kDevice, start, end, MachineZone::fixed(11 * 3600));
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w->first, labelAt(2026, 10, 16, 22));
    EXPECT_EQ(w->second, labelAt(2026, 10, 16, 22, 30));
}

TEST(As11NightImportShift, AMachineOnTheHostsZoneHasNoWindow) {
    ClockReset reset;
    const auto start = labelAt(2026, 10, 16, 23), end = labelAt(2026, 10, 16, 23, 30);
    // No setting: the machine reads on this computer's zone, so there is nothing to move.
    EXPECT_FALSE(As11NightImport::shiftedWindow(kDevice, start, end, MachineZone::fixed(11 * 3600)).has_value());
    machine_clocks::set(kDevice, MachineZone::host());
    EXPECT_FALSE(As11NightImport::shiftedWindow(kDevice, start, end, MachineZone::fixed(11 * 3600)).has_value());
}

TEST(As11NightImportShift, AZeroShiftHasNoWindow) {
    ClockReset reset;
    machine_clocks::set(kDevice, MachineZone::fixed(11 * 3600));
    const auto start = labelAt(2026, 10, 16, 23), end = labelAt(2026, 10, 16, 23, 30);
    EXPECT_FALSE(As11NightImport::shiftedWindow(kDevice, start, end, MachineZone::fixed(11 * 3600)).has_value());
}

// The offset is the one at each end's own instant. New York is on EDT (UTC-4)
// in July and EST (UTC-5) in January; the machine is fixed at UTC-5.
TEST(As11NightImportShift, EachEndTakesTheHostsOffsetAtItsOwnInstant) {
    ClockReset reset;
    const auto ny = MachineZone::parse("America/New_York");
    if (!ny) GTEST_SKIP() << "America/New_York is not in this build's zone database";
    machine_clocks::set(kDevice, MachineZone::fixed(-5 * 3600));
    const auto summer = labelAt(2026, 7, 15, 12), winter = labelAt(2026, 1, 15, 12);

    const auto july = As11NightImport::shiftedWindow(kDevice, summer, summer + seconds(1800), *ny);
    ASSERT_TRUE(july.has_value());
    EXPECT_EQ(july->first, summer - seconds(3600)) << "EDT: an hour off";
    EXPECT_EQ(july->second, summer + seconds(1800) - seconds(3600));

    EXPECT_FALSE(As11NightImport::shiftedWindow(kDevice, winter, winter + seconds(1800), *ny).has_value())
        << "EST: the same clock, no shift";

    // A window from January into July: its start takes January's offset, its end July's.
    const auto across = As11NightImport::shiftedWindow(kDevice, winter, summer, *ny);
    ASSERT_TRUE(across.has_value());
    EXPECT_EQ(across->first, winter);
    EXPECT_EQ(across->second, summer - seconds(3600));
}

TEST(As11NightImportDecision, TheCardsOverlapWithTheStretchIsCountedOncePerSecond) {
    using S = As11NightImport::StoredSpan;
    const std::vector<S> stored = {
        {at(100), at(130), false},
        {at(120), at(160), false},      // overlaps the first by ten seconds
        {at(300), at(300), false},      // no length: covers nothing
        {at(140), at(150), true},       // constructed: not the card
    };
    EXPECT_EQ(As11NightImport::cardCoveredSeconds(at(0), at(1000), stored), 60) << "100 to 160, once";
    EXPECT_EQ(As11NightImport::cardCoveredSeconds(at(150), at(1000), stored), 10) << "150 to 160";
    EXPECT_EQ(As11NightImport::cardCoveredSeconds(at(500), at(600), stored), 0);
}

// The run, on every engine. Each test writes its own stretches under a
// temp data dir and namespaces its rows to a per-process device id (SQLite
// always runs; MySQL and PostgreSQL run when their env points at a server and
// skip cleanly otherwise). Nothing is dropped or truncated.

namespace {

enum class ShiftEngine { SQLite, MySQL, Postgres };

const char* shiftEngineName(ShiftEngine e) {
    switch (e) {
        case ShiftEngine::SQLite: return "SQLite";
        case ShiftEngine::MySQL: return "MySQL";
        case ShiftEngine::Postgres: return "Postgres";
    }
    return "";
}

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

constexpr int64_t kDayMs = 24 * 60 * 60 * 1000LL;
// The card's true label for the bench stretch: 22:00 on the 16th at UTC-5.
const auto kTrueLabel = at(1792188000);
// The same stretch named on UTC-4 (the old host zone): an hour late, 23:00.
const auto kNamedLabel = at(1792191600);

}  // namespace

class ShiftedNightImport : public ::testing::TestWithParam<ShiftEngine> {
protected:
    fs::path dir_;
    std::shared_ptr<IDatabase> db_;
    std::string device_;

    void SetUp() override {
        const auto pid = std::to_string(::getpid());
        device_ = "bt_shift_" + pid;
        dir_ = fs::temp_directory_path() /
               ("as11_shift_" + pid + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
        switch (GetParam()) {
            case ShiftEngine::SQLite: {
                auto lite = std::make_shared<SQLiteDatabase>((dir_ / "test.db").string());
                ASSERT_TRUE(lite->connect());
                db_ = lite;
                break;
            }
            case ShiftEngine::MySQL: {
#ifndef WITH_MYSQL
                GTEST_SKIP() << "built without MySQL (-DBUILD_WITH_MYSQL=OFF)";
#else
                const std::string host = envOr("MYSQL_TEST_HOST", "");
                if (host.empty()) GTEST_SKIP() << "MYSQL_TEST_HOST unset";
                auto my = std::make_shared<MySQLDatabase>(
                    host, std::stoi(envOr("MYSQL_TEST_PORT", "3306")), envOr("MYSQL_TEST_USER", ""),
                    envOr("MYSQL_TEST_PASSWORD", ""), envOr("MYSQL_TEST_DB", "hms_cpap_test"));
                if (!my->connect()) GTEST_SKIP() << "No usable MySQL at " << host;
                db_ = my;
#endif
                break;
            }
            case ShiftEngine::Postgres: {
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
                auto pg = std::make_shared<PostgresDatabase>(conn);
                if (!pg->connect()) GTEST_SKIP() << "PostgresDatabase connect failed";
                db_ = pg;
#endif
                break;
            }
        }
        clean();
    }

    void TearDown() override {
        if (db_) clean();
        db_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    /// This process's rows only: the card's, the Bluetooth ones, their files and the daily rows.
    void clean() {
        const auto p = sql::param(1, db_->dbType());
        db_->executeQuery("DELETE FROM cpap_session_files WHERE session_id IN "
                          "(SELECT id FROM cpap_sessions WHERE device_id = " + p + ")", {device_});
        db_->executeQuery("DELETE FROM cpap_sessions WHERE device_id = " + p, {device_});
        db_->executeQuery("DELETE FROM cpap_daily_summary WHERE device_id = " + p, {device_});
    }

    /// One stretch of [secs] seconds streamed from [instant_ms], its labels
    /// written on a machine clock of [clock_min] minutes east of UTC.
    void streamAt(int64_t instant_ms, int secs, int clock_min) {
        As11NightWriter w(dir_.string(), fixedOffsetClock(clock_min));
        for (int i = 0; i < secs; i++) w.onBlock(second(instant_ms + i * 1000LL));
        w.onStreamEnd(kSerial);
    }

    /// The bench stretch, named on UTC-4 (an hour late), and a newer live one after it.
    void streamNamedLate(bool with_live) {
        streamAt(1792206000000LL, 60, -240);   // 2026-10-17 03:00 UTC, labelled UTC-4
        if (with_live) streamAt(1792206000000LL + 2 * kDayMs, 60, -240);
    }

    void saveCard(system_clock::time_point start, int secs) {
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "AirSense 11";
        s.session_start = start;
        s.duration_seconds = secs;
        s.brp_file_path = "DATALOG/20261016/20261016_220010_BRP.edf";
        ASSERT_TRUE(db_->saveSession(s));
    }

    As11NightImport importer() {
        As11NightImport imp(dir_.string(), db_, device_, "AirSense 11");
        imp.setHostZone(MachineZone::fixed(-4 * 3600));   // the old host zone the stretch was named on
        return imp;
    }
};

// Issue #255's case: a stretch named an hour late, the card's copy at the true
// label and shorter than the stretch. Nothing is stored; the live stretch is.
TEST_P(ShiftedNightImport, AStretchNamedAnHourLateIsTheCardsAndNotImportedAgain) {
    ClockReset reset;
    machine_clocks::set(device_, MachineZone::fixed(-5 * 3600));
    streamNamedLate(true);
    saveCard(kTrueLabel, 30);

    auto imp = importer();
    const auto r = imp.run({});
    EXPECT_EQ(r.card_wins, 1);
    EXPECT_EQ(r.imported, 1) << "the live stretch is read as it is";
    EXPECT_FALSE(db_->sessionExists(device_, kNamedLabel)) << "the named-late copy is not stored";
    EXPECT_TRUE(db_->sessionExists(device_, kTrueLabel)) << "the card's row stays";

    // The same process again: the stretch is left alone.
    EXPECT_EQ(imp.run({}).card_wins, 0);
    // A new process: the card still wins it, and nothing is stored.
    const auto again = importer().run({});
    EXPECT_EQ(again.card_wins, 1);
    EXPECT_EQ(again.imported, 0);
    EXPECT_FALSE(db_->sessionExists(device_, kNamedLabel));
}

// No card at the shifted window: the stretch is a night of its own, imported.
TEST_P(ShiftedNightImport, WithNoCardAtTheShiftedWindowTheStretchIsImported) {
    ClockReset reset;
    machine_clocks::set(device_, MachineZone::fixed(-5 * 3600));
    streamNamedLate(true);
    const auto r = importer().run({});
    EXPECT_EQ(r.card_wins, 0);
    EXPECT_EQ(r.imported, 2);
    EXPECT_TRUE(db_->sessionExists(device_, kNamedLabel));
}

// A card session over the stretch as it was named: the card has it the old way (D5 as before).
TEST_P(ShiftedNightImport, ACardOverTheStretchAsNamedIsTheCardsAsBefore) {
    ClockReset reset;
    machine_clocks::set(device_, MachineZone::fixed(-5 * 3600));
    streamNamedLate(true);
    saveCard(kNamedLabel + seconds(10), 20);
    const auto r = importer().run({});
    EXPECT_EQ(r.card_wins, 1);
    EXPECT_EQ(r.imported, 1) << "only the live stretch";
    EXPECT_FALSE(db_->sessionExists(device_, kNamedLabel));
}

// A card that covers less than half of the stretch on the shifted window is
// not the same stretch: imported as before.
TEST_P(ShiftedNightImport, ACardCoveringLessThanHalfIsNotTheSameStretch) {
    ClockReset reset;
    machine_clocks::set(device_, MachineZone::fixed(-5 * 3600));
    streamNamedLate(true);
    saveCard(kTrueLabel, 10);   // 10 of the stretch's 60 seconds
    const auto r = importer().run({});
    EXPECT_EQ(r.card_wins, 0);
    EXPECT_EQ(r.imported, 2);
    EXPECT_TRUE(db_->sessionExists(device_, kNamedLabel));
}

// The newest stretch is the live one: it is read as it is, even when a card
// holds it at the shifted window.
TEST_P(ShiftedNightImport, TheNewestStretchIsExemptFromTheShift) {
    ClockReset reset;
    machine_clocks::set(device_, MachineZone::fixed(-5 * 3600));
    streamNamedLate(false);
    saveCard(kTrueLabel, 30);
    const auto r = importer().run({});
    EXPECT_EQ(r.card_wins, 0);
    EXPECT_EQ(r.imported, 1);
    EXPECT_TRUE(db_->sessionExists(device_, kNamedLabel));
}

INSTANTIATE_TEST_SUITE_P(Engines, ShiftedNightImport,
                         ::testing::Values(ShiftEngine::SQLite, ShiftEngine::MySQL, ShiftEngine::Postgres),
                         [](const ::testing::TestParamInfo<ShiftEngine>& info) {
                             return std::string(shiftEngineName(info.param));
                         });
