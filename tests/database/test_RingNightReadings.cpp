//
// test_RingNightReadings.cpp: the O2 ring's recording of a night, read back from
// the database for an AirSense 11's SA2 (SDD-107 D5).
//
// Three things are pinned here, on SQLite:
//   1. ringReadingsOfNight gives the ring's own recording of the sleep day, on
//      the label clock, and leaves out the live stand-in and a watch's readings.
//   2. A night's SA2 takes the recording after a restart: a writer that has
//      nothing in memory reads it back from the database and writes it.
//   3. The recording is in the SA2 after the file is stored, whichever writer
//      does the rewrite, and the stream's values stay where nothing covers them.
//
#include <gtest/gtest.h>

#include "clients/As11Stream.h"
#include "database/SQLiteDatabase.h"
#include "services/As11NightWriter.h"
#include "services/OximetryRingNight.h"
#include "utils/MachineZone.h"
#include "utils/OximetryDevice.h"

#include <cpapdash/parser/EDFFile.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace hms_cpap;
using namespace hms_cpap::as11;
using cpapdash::parser::OximetrySample;
using cpapdash::parser::OximetrySession;
namespace fs = std::filesystem;

namespace {

constexpr const char* kSerial = "23000000001";
// 2026-10-17 03:00:00 UTC, which is 22:00 on the 16th at UTC-5: the night of the
// 16th. On the machine's label clock that night starts at this label second.
constexpr int64_t kT0 = 1792206000000LL;
constexpr long long kLabelStart = 1792188000LL;   // 2026-10-16 22:00:00, as UTC
constexpr const char* kNight = "20261016";

// One second of stream: 25 fast samples, and the slow channels given.
StreamBlock second(int64_t start, std::map<uint8_t, int16_t> slow = {}) {
    StreamBlock b;
    b.start_ms = start;
    b.serial = kSerial;
    b.channels.push_back({kFlow, 0, std::vector<int16_t>(25, 300)});
    b.channels.push_back({kMaskPressure, 0, std::vector<int16_t>(25, 900)});
    for (const auto& [id, v] : slow) b.channels.push_back({id, 1, {v}});
    return b;
}

// A ring file's valid samples from label second [first, first + n), one a second.
OximetrySession ringFile(const std::string& filename, long long first, int n, int spo2, int hr) {
    OximetrySession s;
    s.filename = filename;
    s.start_time = wall::point(first);
    s.sample_interval = 1.0;
    for (int i = 0; i < n; ++i) {
        OximetrySample smp{};
        smp.timestamp    = wall::point(first + i);
        smp.spo2         = static_cast<uint8_t>(spo2);
        smp.heart_rate   = static_cast<uint8_t>(hr);
        smp.invalid_flag = 0;
        s.samples.push_back(smp);
    }
    s.end_time = s.samples.back().timestamp;
    s.duration_seconds = n - 1;
    s.metrics.avg_spo2 = spo2;
    s.metrics.min_spo2 = spo2;
    s.metrics.valid_samples = n;
    s.metrics.total_samples = n;
    return s;
}

std::vector<double> sa2Spo2(const fs::path& sa2) {
    cpapdash::parser::EDFFile edf;
    EXPECT_TRUE(edf.open(sa2.string()));
    std::vector<double> spo2;
    edf.readSignal(edf.findSignal("SpO2.1s"), spo2);
    return spo2;
}

class RingNightReadingsTest : public ::testing::Test {
protected:
    fs::path dir_;
    std::string db_path_;
    std::shared_ptr<SQLiteDatabase> db_;

    void SetUp() override {
        const auto tag = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        dir_ = fs::temp_directory_path() / ("ring_night_" + tag);
        fs::create_directories(dir_);
        db_path_ = (dir_ / "hms.db").string();
        db_ = std::make_shared<SQLiteDatabase>(db_path_);
        ASSERT_TRUE(db_->connect()) << "SQLite connect failed";
    }
    void TearDown() override {
        db_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    As11NightWriter writer() { return As11NightWriter(dir_.string(), fixedOffsetClock(-300)); }
    fs::path night() const { return dir_ / "as11" / kSerial / "DATALOG" / kNight; }
    fs::path sa2() const { return night() / "20261016_220000_SA2.edf"; }

    // The reader the burst service gives the writer: the database's recording.
    As11NightWriter::RingNightReader fromDb() {
        auto db = db_;
        return [db](const std::string& n) { return ringReadingsOfNight(*db, n); };
    }
};

// ---------------------------------------------------------------------------
// What is read
// ---------------------------------------------------------------------------

TEST_F(RingNightReadingsTest, TheRingsRecordingOfTheNightIsReadOnTheLabelClock) {
    ASSERT_TRUE(db_->saveOximetrySession(kOximetryDeviceId,
                                         ringFile("20261016_220000.vld", kLabelStart, 10, 88, 70)));
    const auto readings = ringReadingsOfNight(*db_, kNight);
    ASSERT_EQ(readings.size(), 10u);
    EXPECT_EQ(readings.front().label_ms, kLabelStart * 1000);
    EXPECT_EQ(readings.back().label_ms, (kLabelStart + 9) * 1000);
    EXPECT_EQ(readings.front().spo2, 88);
    EXPECT_EQ(readings.front().heart_rate, 70);
    EXPECT_EQ(readings.front().span_ms, 1000);
}

TEST_F(RingNightReadingsTest, ANightWithNoRecordingReadsNothing) {
    ASSERT_TRUE(db_->saveOximetrySession(kOximetryDeviceId,
                                         ringFile("20261016_220000.vld", kLabelStart, 10, 88, 70)));
    EXPECT_TRUE(ringReadingsOfNight(*db_, "20261017").empty());
    EXPECT_TRUE(ringReadingsOfNight(*db_, "not a night").empty());
}

TEST_F(RingNightReadingsTest, TheLiveStandInIsNotARecording) {
    // The ring's live samples for the night, and no file yet: the night chart
    // shows them, but they are not a recording to put in the SA2.
    ASSERT_TRUE(db_->saveLiveOximetrySample(kOximetryDeviceId, wall::point(kLabelStart + 5), 90, 64, 0));
    EXPECT_TRUE(ringReadingsOfNight(*db_, kNight).empty());
}

TEST_F(RingNightReadingsTest, AWatchsReadingsAreNotARecording) {
    OximetrySession watch = ringFile("watch_20261016.vld", kLabelStart, 10, 95, 60);
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, watch,
                                             IDatabase::OximetryOrigin{"apple_watch", "Watch"}));
    EXPECT_TRUE(ringReadingsOfNight(*db_, kNight).empty());
}

// ---------------------------------------------------------------------------
// What the SA2 takes
// ---------------------------------------------------------------------------

// The ring file is stored after the stream, and the writer that streamed the
// night has gone: a restarted writer rewrites the night from the database.
TEST_F(RingNightReadingsTest, ARestartedWriterWritesTheStoredRecordingIntoTheSa2) {
    {
        auto streamed = writer();
        for (int i = 0; i < 10; i++)
            streamed.onBlock(second(kT0 + i * 1000, {{kSpO2, 960}, {kHeartRate, 62}}));
        streamed.onStreamEnd(kSerial);
    }
    // The ring's file lands: covers seconds 5 to 9 of the stream.
    ASSERT_TRUE(db_->saveOximetrySession(kOximetryDeviceId,
                                         ringFile("20261016_220000.vld", kLabelStart + 5, 5, 88, 70)));

    auto restarted = writer();
    restarted.setRingReader(fromDb());
    ASSERT_EQ(restarted.rewriteRingNight(kSerial, kNight), 1);

    const auto spo2 = sa2Spo2(sa2());
    ASSERT_GE(spo2.size(), 10u);
    for (int i = 0; i < 10; i++)
        EXPECT_DOUBLE_EQ(spo2[i], (i >= 5 && i < 10) ? 88.0 : 96.0) << "second " << i;
}

// A second restart, with the same database: the recording is still there.
TEST_F(RingNightReadingsTest, TheRecordingIsStillInTheSa2AfterASecondRestart) {
    {
        auto streamed = writer();
        for (int i = 0; i < 10; i++)
            streamed.onBlock(second(kT0 + i * 1000, {{kSpO2, 960}, {kHeartRate, 62}}));
        streamed.onStreamEnd(kSerial);
    }
    ASSERT_TRUE(db_->saveOximetrySession(kOximetryDeviceId,
                                         ringFile("20261016_220000.vld", kLabelStart + 5, 5, 88, 70)));
    {
        auto first = writer();
        first.setRingReader(fromDb());
        ASSERT_EQ(first.rewriteRingNight(kSerial, kNight), 1);
    }
    auto second_restart = writer();
    second_restart.setRingReader(fromDb());
    ASSERT_EQ(second_restart.rewriteRingNight(kSerial, kNight), 1);

    const auto spo2 = sa2Spo2(sa2());
    ASSERT_GE(spo2.size(), 10u);
    for (int i = 0; i < 10; i++)
        EXPECT_DOUBLE_EQ(spo2[i], (i >= 5 && i < 10) ? 88.0 : 96.0) << "second " << i;
}

} // namespace
