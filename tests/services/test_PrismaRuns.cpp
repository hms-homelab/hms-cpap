/**
 * SDD-086 P8 to P13, P15: a Löwenstein prisma read the way CpapDash's ingest
 * reads it (ingest SDD-064).
 *
 *   - recognition (P12): a bridge folder holding a prisma card is
 *     "lowenstein", never the ResMed default;
 *   - the serial (P11): a SMART max's 10-digit folder, leading zeros kept;
 *     device.xml, when there, wins;
 *   - the growing run (P8, D3, D4): read from its cursors, parsed again at its
 *     first sight, a restart, a complete minute and a named event, on every
 *     engine; an event file before its signal waits;
 *   - the close (P9): no completion before statistic.psstat, one at it,
 *     growth re-opens, the next stop closes and announces again;
 *   - removing a night drops its cursors (D4);
 *   - the live view (P10, P13): mask on at the first signal growth, events in
 *     order with their times, the meaning-open ids never said, mask off at the
 *     stop write;
 *   - --reparse (P15, D6): a dry run lists, --apply backs up first.
 *
 * Every file is SYNTHETIC, built here: no card, no serial, no person's data.
 * Rows are namespaced to a per-process device id, dated 2030, and deleted in
 * TearDown. No clock moves anything: file times are set by the test.
 */
#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "../NightAggregationSpy.h"
#include "database/SqlDialect.h"
#include "services/PrismaIngestion.h"
#include "services/PrismaReparse.h"
#include "services/PrismaRuns.h"
#include "services/RemovedNights.h"
#include "sleepbridge/BridgeSource.h"
#include "utils/MachineZone.h"
#include "sleepbridge/LiveNight.h"
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#ifdef WITH_POSTGRESQL
#include "database/PostgresDatabase.h"
#endif

#include <cpapdash/parser/WallClock.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

// ── a synthetic SMART max run ──

struct Chan {
    std::string label;
    int samples_per_record;
    int bytes;   // 1 => "#1" (8-bit), 2 => 16-bit
};

void pad(std::string& out, const std::string& v, size_t width) {
    std::string s = v.substr(0, width);
    s.resize(width, ' ');
    out += s;
}

std::vector<Chan> smartLayout() {
    return {
        {"RespFlow", 5, 2}, {"LeakFlowBreath", 1, 1}, {"ObstructLevel", 1, 1},
        {"Pressure", 2, 1}, {"CPAPPressure", 1, 1}, {"PressureMeasured", 2, 1},
        {"FlowFull", 5, 2}, {"rRMV", 1, 1}, {"SPRStatus", 1, 1},
        {"IPAP", 1, 1}, {"EPAP", 1, 1}, {"rMVFluctuation", 1, 1},
    };
}

// A WMEDF of `records` one-second records starting 01.01.2030 22:00:00.
std::string makeWmedf(int records) {
    const auto chans = smartLayout();
    const int ns = static_cast<int>(chans.size());
    const int header_bytes = 256 + ns * 256;
    std::string h;
    pad(h, "0", 8);
    pad(h, "Patient Name", 80);
    pad(h, "Recording start at 01.01.2030 22:00:00", 80);
    pad(h, "01.01.30", 8);
    pad(h, "22.00.00", 8);
    pad(h, std::to_string(header_bytes), 8);
    pad(h, "", 44);
    pad(h, std::to_string(records), 8);
    pad(h, "1", 8);
    pad(h, std::to_string(ns), 4);
    for (const auto& c : chans) pad(h, c.label, 16);
    for (int i = 0; i < ns; ++i) pad(h, "transducer", 80);
    for (int i = 0; i < ns; ++i) pad(h, "hPa", 8);
    for (const auto& c : chans) pad(h, c.bytes == 2 ? "-32768" : "0", 8);
    for (const auto& c : chans) pad(h, c.bytes == 2 ? "32767" : "255", 8);
    for (const auto& c : chans) pad(h, c.bytes == 2 ? "-32768" : "0", 8);
    for (const auto& c : chans) pad(h, c.bytes == 2 ? "32767" : "255", 8);
    for (int i = 0; i < ns; ++i) pad(h, "", 80);
    for (const auto& c : chans) pad(h, std::to_string(c.samples_per_record), 8);
    for (const auto& c : chans) pad(h, c.bytes == 2 ? "#2" : "#1", 32);
    std::string out = h;
    for (int r = 0; r < records; ++r)
        for (std::size_t ci = 0; ci < chans.size(); ++ci)
            for (int s = 0; s < chans[ci].samples_per_record; ++s) {
                const int v = 1 + (r * 7 + static_cast<int>(ci) * 3 + s) % 40;
                out.push_back(static_cast<char>(v & 0xff));
                if (chans[ci].bytes == 2) out.push_back(static_cast<char>((v >> 8) & 0xff));
            }
    return out;
}

std::string respEvent(int id, int end_tenths, int dur_tenths) {
    return "<RespEvent RespEventID=\"" + std::to_string(id) + "\" EndTime=\"" + std::to_string(end_tenths) +
           "\" Duration=\"" + std::to_string(dur_tenths) + "\"/>\n";
}

constexpr const char* kSerial = "0000000123";   // made up; the leading zeros are the point
constexpr const char* kNight = "20300101";

// A card root with one SMART max, its file times set by the test.
class Card {
public:
    explicit Card(fs::path root) : root_(std::move(root)) {
        fs::create_directories(runDir("0001"));
        base_ = fs::file_time_type::clock::now() - std::chrono::hours(24);
    }
    const fs::path& root() const { return root_; }
    fs::path runDir(const std::string& run) const { return root_ / kSerial / kNight / run; }

    void signal(int records, const std::string& run = "0001", const std::string& n = "001") {
        put(runDir(run) / ("signal_" + n + ".wmedf"), makeWmedf(records));
    }
    // The event file as the machine holds it so far (no closing tag yet).
    void events(const std::string& body, const std::string& run = "0001", const std::string& n = "001") {
        put(runDir(run) / ("event_" + n + ".xml"), "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<desc>\n" + body);
    }
    void stopWrite() { put(root_ / "statistic.psstat", "stop " + std::to_string(tick_)); }

private:
    void put(const fs::path& p, const std::string& bytes) {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary | std::ios::trunc) << bytes;
        // Each write a second after the one before, whatever the real clock.
        fs::last_write_time(p, base_ + std::chrono::seconds(++tick_));
    }
    fs::path root_;
    fs::file_time_type base_;
    int tick_{0};
};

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

class PrismaRunsTest : public ::testing::TestWithParam<Engine> {
protected:
    void SetUp() override {
        device_ = "prisma_runs_" + std::to_string(::getpid());
        dir_ = fs::temp_directory_path() / ("prisma_runs_" + std::to_string(::getpid()) + "_" +
                                            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
        switch (GetParam()) {
            case Engine::SQLite: {
                auto lite = std::make_shared<SQLiteDatabase>((dir_ / "t.db").string());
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
                    host, std::stoi(envOr("MYSQL_TEST_PORT", "3306")), envOr("MYSQL_TEST_USER", ""),
                    envOr("MYSQL_TEST_PASSWORD", ""), envOr("MYSQL_TEST_DB", "hms_cpap_test"));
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
                const std::string conn = "host=" + host + " port=" + envOr("PGPORT", "5432") +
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
            const auto p = sql::param(1, db_->dbType());
            for (const char* t : {"cpap_sessions", "cpap_daily_summary", "cpap_removed_nights",
                                  "cpap_prisma_cursors"})
                db_->executeQuery(std::string("DELETE FROM ") + t + " WHERE device_id = " + p, {device_});
        }
        db_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::remove_all(fs::temp_directory_path() / "prisma_staged", ec);
    }

    prisma_runs::Look look(const fs::path& root) {
        cpapdash::parser::WallClockLabels labels;   // as the burst reads (SDD-074 D4)
        PrismaIngestion ing(root.string());
        return prisma_runs::look(*db_, ing, device_, "Prisma", removedNightSet(*db_, device_));
    }

    std::chrono::system_clock::time_point start() const {
        std::tm tm{};
        tm.tm_year = 130;
        tm.tm_mon = 0;
        tm.tm_mday = 1;
        tm.tm_hour = 22;
        return wall::point(wall::labelOf(tm));
    }

    bool open() { return db_->getSessionStartForSleepDay(device_, "2030-01-01", true).has_value(); }

    std::shared_ptr<IDatabase> db_;
    std::string device_;
    fs::path dir_;
};

}  // namespace

// ── P8: the growing run, on the cloud's rule ──

TEST_P(PrismaRunsTest, AGrowingRunIsParsedAtEachCompleteMinuteAndNamedEvent) {
    Card card(dir_ / "card");
    card.stopWrite();      // the machine's write before the run
    card.signal(30);

    auto l = look(card.root());
    EXPECT_EQ(l.runs, 1);
    EXPECT_EQ(l.parsed, 1);   // first sight
    EXPECT_EQ(l.closed, 0);
    EXPECT_TRUE(l.any_open);
    EXPECT_TRUE(db_->sessionExists(device_, start()));
    EXPECT_TRUE(open());

    card.signal(50);   // no minute completes
    l = look(card.root());
    EXPECT_EQ(l.read, 1);
    EXPECT_EQ(l.parsed, 0);
    EXPECT_EQ(l.waiting, 1);

    card.signal(65);   // the first minute's 60th record
    l = look(card.root());
    EXPECT_EQ(l.parsed, 1);

    card.events(respEvent(330, 50, 10));   // the event file's first sight
    l = look(card.root());
    EXPECT_EQ(l.parsed, 1);

    card.events(respEvent(330, 50, 10) + respEvent(101, 400, 150));   // a named event
    l = look(card.root());
    EXPECT_EQ(l.parsed, 1);

    card.events(respEvent(330, 50, 10) + respEvent(101, 400, 150) + respEvent(1230, 600, 0));
    l = look(card.root());   // a meaning-open id alone: no parse
    EXPECT_EQ(l.parsed, 0);
    EXPECT_EQ(l.waiting, 1);

    l = look(card.root());   // nothing moved
    EXPECT_EQ(l.read, 0);
    EXPECT_EQ(l.parsed, 0);

    // The cursors as the cloud keeps them.
    std::map<std::string, IDatabase::PrismaCursor> c;
    for (const auto& r : db_->prismaCursors(device_)) c[r.file] = r;
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c["signal"].position, 65);
    EXPECT_EQ(c["signal"].done, 1);
    EXPECT_EQ(c["signal"].night, kNight);
    EXPECT_EQ(c["event"].done, 3);
    EXPECT_FALSE(c["signal"].closed);

    // The stop: the last parse equals one read of the whole files.
    card.stopWrite();
    l = look(card.root());
    EXPECT_EQ(l.closed, 1);
    ASSERT_EQ(l.saved.size(), 1u);
    PrismaIngestion ing(card.root().string());
    ASSERT_TRUE(ing.initialize());
    const auto runs = ing.discoverSessions(std::nullopt);
    ASSERT_EQ(runs.size(), 1u);
    std::unique_ptr<CPAPSession> whole;
    {
        cpapdash::parser::WallClockLabels labels;
        const std::string staged = ing.stageSession(runs[0]);
        whole = createParser(DeviceManufacturer::LOWENSTEIN)->parseSession(staged, device_, "Prisma");
    }
    ASSERT_TRUE(whole && whole->metrics);
    const auto stored = db_->getSessionMetrics(device_, start());
    ASSERT_TRUE(stored.has_value()) << engineName(GetParam());
    EXPECT_EQ(stored->total_events, whole->metrics->total_events);
    EXPECT_NEAR(stored->ahi, whole->metrics->ahi, 0.01);
    EXPECT_EQ(l.saved[0].events.size(), whole->events.size());
}

TEST_P(PrismaRunsTest, AShorterSignalRestartsTheRead) {
    Card card(dir_ / "card");
    card.stopWrite();
    card.signal(70);
    look(card.root());
    card.signal(20);   // a new file under the same name
    const auto l = look(card.root());
    EXPECT_EQ(l.parsed, 1);
    for (const auto& r : db_->prismaCursors(device_))
        if (r.file == "signal") EXPECT_EQ(r.position, 20);
}

TEST_P(PrismaRunsTest, AnEventFileBeforeItsSignalWaits) {
    Card card(dir_ / "card");
    card.stopWrite();
    card.signal(30);
    card.events(respEvent(101, 100, 100), "0002", "002");   // run 0002: no signal yet
    const auto l = look(card.root());
    EXPECT_EQ(l.runs, 1);
    for (const auto& r : db_->prismaCursors(device_)) EXPECT_EQ(r.run.find("/0002/"), std::string::npos);
}

// ── P9: the night closes on the machine's stop write, never a timer ──

TEST_P(PrismaRunsTest, TheStopWriteClosesGrowthReopensTheNextStopClosesAgain) {
    Card card(dir_ / "card");
    card.stopWrite();      // before the run
    card.signal(70);
    auto l = look(card.root());
    EXPECT_EQ(l.closed, 0);
    EXPECT_TRUE(l.landed.empty());
    EXPECT_TRUE(open());

    l = look(card.root());   // looked at again, nothing written: still open
    EXPECT_EQ(l.closed, 0);
    EXPECT_TRUE(open());

    card.stopWrite();      // the machine's stop
    l = look(card.root());
    EXPECT_EQ(l.closed, 1);
    ASSERT_EQ(l.landed.size(), 1u);
    EXPECT_EQ(l.landed[0], start());
    EXPECT_FALSE(open());
    EXPECT_FALSE(l.any_open);

    l = look(card.root());   // closed and unchanged: nothing
    EXPECT_EQ(l.closed, 0);
    EXPECT_TRUE(l.landed.empty());

    card.signal(90);       // a later run of the same night under the same name grows
    l = look(card.root());
    EXPECT_EQ(l.reopened, 1);
    EXPECT_TRUE(open());
    EXPECT_TRUE(l.landed.empty());

    card.stopWrite();      // stopped again
    l = look(card.root());
    EXPECT_EQ(l.closed, 1);
    EXPECT_EQ(l.landed.size(), 1u);
    EXPECT_FALSE(open());
}

// A card that writes no statistic.psstat keeps the rule it had: a run is
// complete as it is parsed.
TEST_P(PrismaRunsTest, ACardWithNoStopWriteCompletesEachParse) {
    Card card(dir_ / "card");
    card.signal(70);
    const auto l = look(card.root());
    EXPECT_EQ(l.closed, 1);
    EXPECT_FALSE(open());
}

// An upgrade: a run stored by 7.5.2 in an older night folder is given its
// cursors, never parsed again; the newest night's run is read.
TEST_P(PrismaRunsTest, AStoredRunOfAnOlderNightIsAdoptedNotReparsed) {
    Card card(dir_ / "card");
    card.stopWrite();
    card.signal(70);
    {
        cpapdash::parser::WallClockLabels labels;
        PrismaIngestion ing(card.root().string());
        ASSERT_TRUE(ing.initialize());
        const auto runs = ing.discoverSessions(std::nullopt);
        ASSERT_EQ(runs.size(), 1u);
        auto s = createParser(DeviceManufacturer::LOWENSTEIN)->parseSession(ing.stageSession(runs[0]), device_, "Prisma");
        ASSERT_TRUE(s);
        ASSERT_TRUE(db_->saveSession(*s));
    }
    // A newer night folder with its own run.
    fs::create_directories(card.root() / kSerial / "20300102" / "0001");
    fs::copy_file(card.runDir("0001") / "signal_001.wmedf",
                  card.root() / kSerial / "20300102" / "0001" / "signal_002.wmedf");
    const auto l = look(card.root());
    EXPECT_EQ(l.adopted, 1);
}

// ── D4: removing a night takes its cursors ──

TEST_P(PrismaRunsTest, RemovingANightDropsItsCursors) {
    Card card(dir_ / "card");
    card.stopWrite();
    card.signal(30);
    card.events(respEvent(101, 100, 100));
    look(card.root());
    ASSERT_EQ(db_->prismaCursors(device_).size(), 2u);
    const auto r = db_->removeNight(device_, kNight);
    ASSERT_TRUE(r.ok) << engineName(GetParam());
    EXPECT_EQ(r.prisma_cursors, 2);
    EXPECT_TRUE(db_->prismaCursors(device_).empty());
    // A removed night is not read again.
    const auto l = look(card.root());
    EXPECT_EQ(l.runs, 0);
    EXPECT_TRUE(db_->prismaCursors(device_).empty());
}

TEST_P(PrismaRunsTest, ACursorRowRoundTrips) {
    IDatabase::PrismaCursor c;
    c.run = "20300101/0001/1";
    c.file = "signal";
    c.night = kNight;
    c.session_start = "2030-01-01 22:00:00";
    c.position = 1234567890123LL;
    c.done = 7;
    c.file_size = 9876543210LL;
    c.file_mtime_ns = 1893535200123456789LL;
    c.closed = true;
    ASSERT_TRUE(db_->upsertPrismaCursor(device_, c)) << engineName(GetParam());
    c.done = 8;
    ASSERT_TRUE(db_->upsertPrismaCursor(device_, c));
    const auto rows = db_->prismaCursors(device_);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].run, c.run);
    EXPECT_EQ(rows[0].session_start, c.session_start);
    EXPECT_EQ(rows[0].position, c.position);
    EXPECT_EQ(rows[0].done, 8);
    EXPECT_EQ(rows[0].file_size, c.file_size);
    EXPECT_EQ(rows[0].file_mtime_ns, c.file_mtime_ns);
    EXPECT_TRUE(rows[0].closed);
    EXPECT_EQ(db_->deletePrismaCursors(device_, kNight), 1);
    EXPECT_TRUE(db_->prismaCursors(device_).empty());
}

// ── P15: --reparse on a prisma card ──

TEST_P(PrismaRunsTest, AReparseIsADryRunUntilAppliedAndBacksUpFirst) {
    Card card(dir_ / "card");
    card.stopWrite();
    card.signal(70);
    card.events(respEvent(101, 400, 150));
    card.stopWrite();
    ASSERT_EQ(look(card.root()).closed, 1);
    ASSERT_TRUE(test::seedUntouchedNight(*db_, device_, start() - std::chrono::hours(24 * 30)));

    cpapdash::parser::WallClockLabels labels;
    PrismaIngestion ing(card.root().string());
    const auto plan = prisma_reparse::plan(*db_, ing, device_, "Prisma", kNight, kNight);
    ASSERT_EQ(plan.runs.size(), 1u);
    EXPECT_TRUE(plan.runs[0].stored);
    EXPECT_EQ(plan.runs[0].events, 1);
    ASSERT_EQ(plan.nights.size(), 1u);
    EXPECT_FALSE(db_->prismaCursors(device_).empty());   // the dry run changed nothing

    const auto applied =
        prisma_reparse::apply(*db_, ing, device_, "Prisma", kNight, kNight, (dir_ / "backups").string());
    ASSERT_TRUE(applied.ok) << applied.why;
    EXPECT_EQ(applied.nights, 1);
    EXPECT_EQ(applied.saved, 1);
    ASSERT_TRUE(fs::exists(applied.backup));
    std::ifstream f(applied.backup);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    EXPECT_NE(text.find("\"sessions\""), std::string::npos);
    EXPECT_NE(text.find("cpap_session_metrics"), std::string::npos);
    EXPECT_TRUE(db_->prismaCursors(device_).empty());   // the next burst adopts the run again
    EXPECT_TRUE(db_->sessionExists(device_, start()));
    // The night stored again has its daily row; a night the reparse did not
    // touch was not re-derived with it.
    const auto rows = test::dailyRowNights(*db_, device_);
    ASSERT_EQ(rows.size(), 1u) << engineName(GetParam());
    EXPECT_EQ(rows[0], "2030-01-01") << engineName(GetParam());
}

INSTANTIATE_TEST_SUITE_P(Engines, PrismaRunsTest,
                         ::testing::Values(Engine::SQLite, Engine::MySQL, Engine::Postgres),
                         [](const ::testing::TestParamInfo<Engine>& info) {
                             return std::string(engineName(info.param));
                         });

// ── P12: a prisma bridge is read as a prisma ──

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("prisma_recog_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

}  // namespace

TEST(PrismaRecognition, ACardIsKnownByItsFiles) {
    TempDir t;
    EXPECT_FALSE(sleepbridge::holdsPrismaCard(t.path.string()));
    Card card(t.path / "smart");
    card.signal(5);
    EXPECT_TRUE(sleepbridge::holdsPrismaCard(card.root().string()));

    fs::create_directories(t.path / "cfg");
    std::ofstream(t.path / "cfg" / "config.pscfg") << "x";
    EXPECT_TRUE(sleepbridge::holdsPrismaCard((t.path / "cfg").string()));

    fs::create_directories(t.path / "line");
    std::ofstream(t.path / "line" / "therapy.pdat") << "x";
    EXPECT_TRUE(sleepbridge::holdsPrismaCard((t.path / "line").string()));

    // A Line card whose therapy.pdat has not been written yet: only its
    // config.pcfg.
    fs::create_directories(t.path / "line_cfg");
    std::ofstream(t.path / "line_cfg" / "config.pcfg") << "x";
    EXPECT_TRUE(sleepbridge::holdsPrismaCard((t.path / "line_cfg").string()));

    // A ResMed card is never walked for one.
    fs::create_directories(t.path / "resmed" / "DATALOG");
    std::ofstream(t.path / "resmed" / "config.pscfg") << "x";
    EXPECT_FALSE(sleepbridge::holdsPrismaCard((t.path / "resmed").string()));
}

TEST(PrismaRecognition, UseThisBridgeOnAPrismaFolderIsLowensteinNeverResMed) {
    TempDir t;
    Card card(t.path / "bridge");
    card.signal(5);
    Json::Value status(Json::objectValue);
    Json::Value b(Json::objectValue);
    b["sender"] = "SB-1";
    b["card_root"] = card.root().string();
    b["card_format"] = "";
    status["bridges"].append(b);
    std::string why;
    const auto s = sleepbridge::bridgeSource(status, "SB-1", &why);
    ASSERT_TRUE(s.has_value()) << why;
    EXPECT_EQ(s->format, "lowenstein");
    EXPECT_TRUE(s->format_known);
}

TEST(PrismaRecognition, ALearnedCardsBrandNamesIt) {
    EXPECT_EQ(sleepbridge::formatForBrand("L\xc3\xb6wenstein"), "lowenstein");
    EXPECT_EQ(sleepbridge::formatForBrand("Lowenstein Medical"), "lowenstein");
    EXPECT_EQ(sleepbridge::formatForBrand("prisma SMART max"), "lowenstein");
    EXPECT_EQ(sleepbridge::formatForBrand("ResMed"), "resmed");
}

// ── P11: the machine's serial from its own tree ──

TEST(PrismaSerial, TheTenDigitFolderIsTheSerialWithItsLeadingZeros) {
    TempDir t;
    Card card(t.path / "card");
    card.signal(70);
    std::ofstream(card.root() / "config.pscfg") << "x";
    PrismaIngestion ing(card.root().string());
    ASSERT_TRUE(ing.initialize());
    EXPECT_EQ(ing.treeSerial(), kSerial);
    EXPECT_EQ(fs::path(ing.cardRoot()), card.root());

    const auto runs = ing.discoverSessions(std::nullopt);
    ASSERT_EQ(runs.size(), 1u);
    const std::string staged = ing.stageSession(runs[0]);
    EXPECT_TRUE(fs::exists(fs::path(staged) / "config.pscfg"));
    auto s = createParser(DeviceManufacturer::LOWENSTEIN)->parseSession(staged, "d", "Prisma");
    ASSERT_TRUE(s);
    EXPECT_TRUE(s->serial_number.empty());   // a SMART max writes no device.xml
    ing.nameMachine(*s);
    EXPECT_EQ(s->serial_number, kSerial);
    fs::remove_all(staged);
}

TEST(PrismaSerial, DeviceXmlStillWins) {
    CPAPSession s;
    s.serial_number = "FROMXML";
    TempDir t;
    Card card(t.path / "card");
    card.signal(5);
    PrismaIngestion ing(card.root().string());
    ASSERT_TRUE(ing.initialize());
    ing.nameMachine(s);
    EXPECT_EQ(s.serial_number, "FROMXML");
}

// ── P10, P13: the live view ──

TEST(PrismaLive, MaskOnEventsInOrderUnnamedNeverSaidMaskOffAtTheStop) {
    TempDir t;
    Card card(t.path / "card");
    const std::string sig = std::string(kSerial) + "/" + kNight + "/0001/signal_001.wmedf";
    const std::string evt = std::string(kSerial) + "/" + kNight + "/0001/event_001.xml";

    struct Mask { bool on; std::string session; std::chrono::system_clock::time_point at; };
    std::vector<Mask> masks;
    std::vector<sleepbridge::LiveEvent> events;
    sleepbridge::LiveSink sink;
    sink.event = [&](const sleepbridge::LiveEvent& e) { events.push_back(e); };
    sink.mask_change = [&](bool on, const std::string& s, std::chrono::system_clock::time_point at) {
        masks.push_back({on, s, at});
    };
    sleepbridge::LiveNight live(card.root().string(), sink);

    card.signal(30);
    live.onWritten({sig});
    ASSERT_EQ(masks.size(), 1u);
    EXPECT_TRUE(masks[0].on);
    EXPECT_EQ(masks[0].session, std::string(kNight) + "/0001");
    const auto on_at = masks[0].at;

    card.events(respEvent(101, 400, 150) + respEvent(330, 450, 10) + respEvent(111, 900, 200));
    card.signal(60);
    live.onWritten({sig, evt});
    ASSERT_EQ(events.size(), 2u);   // 330 is never said
    EXPECT_EQ(events[0].type, "OA");
    EXPECT_EQ(events[1].type, "H");
    // EndTime minus Duration, in tenths of a second from the signal's start.
    EXPECT_EQ(events[0].at - on_at, std::chrono::seconds(25));
    EXPECT_EQ(events[1].at - on_at, std::chrono::seconds(70));
    EXPECT_EQ(live.counts().count("OTHER"), 0u);

    // A partial element waits; it is read whole on the next write.
    card.events(respEvent(101, 400, 150) + respEvent(330, 450, 10) + respEvent(111, 900, 200) +
                "<RespEvent RespEventID=\"102\" EndTi");
    live.onWritten({evt});
    EXPECT_EQ(events.size(), 2u);
    card.events(respEvent(101, 400, 150) + respEvent(330, 450, 10) + respEvent(111, 900, 200) +
                respEvent(102, 1000, 100) + respEvent(1240, 1100, 0));
    live.onWritten({evt});
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[2].type, "CA");

    card.stopWrite();
    live.onWritten({"statistic.psstat"});
    ASSERT_EQ(masks.size(), 2u);
    EXPECT_FALSE(masks[1].on);
    EXPECT_EQ(masks[1].at - on_at, std::chrono::seconds(60));   // the end of its last record
}

// The stop write in the same step as the signal's last growth closes it when
// it comes after; the machine's write before a run does not.
TEST(PrismaLive, AStopWriteBeforeTheRunInOneStepIsNotTheStop) {
    TempDir t;
    Card card(t.path / "card");
    const std::string sig = std::string(kSerial) + "/" + kNight + "/0001/signal_001.wmedf";
    std::vector<bool> masks;
    sleepbridge::LiveSink sink;
    sink.mask = [&](bool on) { masks.push_back(on); };
    sleepbridge::LiveNight live(card.root().string(), sink);
    card.stopWrite();
    card.signal(10);
    live.onWritten({"statistic.psstat", sig});
    ASSERT_EQ(masks.size(), 1u);
    EXPECT_TRUE(masks[0]);
    card.signal(20);
    card.stopWrite();
    live.onWritten({sig, "statistic.psstat"});
    ASSERT_EQ(masks.size(), 2u);
    EXPECT_FALSE(masks[1]);
}
