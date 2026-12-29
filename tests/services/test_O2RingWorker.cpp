// The O2 ring's own thread: what one poll does, how soon the next one is, and
// that it runs whatever else hms-cpap is busy with.
#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "services/O2RingWorker.h"
#include "utils/OximetryDevice.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace hms_cpap;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

// A VLD night of [n] samples, 4 s apart.
std::vector<uint8_t> vldNight(int n = 30) {
    std::vector<uint8_t> d(40 + n * 5, 0);
    const uint32_t size = static_cast<uint32_t>(d.size());
    const uint16_t secs = static_cast<uint16_t>(n * 4);
    d[0] = 3;
    d[2] = 0xEA; d[3] = 0x07;   // 2026
    d[4] = 5; d[5] = 13; d[6] = 23; d[7] = 0; d[8] = 0;
    for (int i = 0; i < 4; ++i) d[9 + i] = static_cast<uint8_t>(size >> (8 * i));
    d[13] = static_cast<uint8_t>(secs); d[14] = static_cast<uint8_t>(secs >> 8);
    for (int i = 0; i < n; ++i) { d[40 + i * 5] = 96; d[41 + i * 5] = 60; }
    return d;
}

class Ring : public IO2RingClient {
public:
    std::atomic<int> state{0};   // 0 away, 1 on the finger, 2 off it
    std::atomic<int> polls{0}, lists{0};
    std::vector<std::string> files;
    bool isConnected() override { return state != 0; }
    std::vector<std::string> listFiles() override { ++lists; return files; }
    std::vector<uint8_t> downloadFile(const std::string&) override { return vldNight(); }
    LiveReading getLive() override {
        ++polls;
        LiveReading r;
        if (state == 1) { r.spo2 = 95; r.hr = 60; r.run = 2; r.active = r.valid = true; }
        if (state == 2) { r.spo2 = 255; r.hr = 65535; r.run = 3; }
        return r;
    }
    int getBattery() const override { return 80; }
};

class O2RingWorkerTest : public ::testing::Test {
protected:
    fs::path dir;
    std::shared_ptr<SQLiteDatabase> db;
    std::shared_ptr<Ring> ring = std::make_shared<Ring>();
    O2RingWorker::Source src;
    std::atomic<int> live{0}, saved{0}, ended{0};
    std::vector<std::string> nights;
    std::chrono::seconds cycle{65};

    void SetUp() override {
        dir = fs::temp_directory_path() /
              ("o2worker_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir);
        db = std::make_shared<SQLiteDatabase>((dir / "hms.db").string());
        ASSERT_TRUE(db->connect());
        src.service = std::make_shared<OximetryService>(ring, db);
        src.direct = true;
    }
    void TearDown() override {
        src.service.reset();
        db.reset();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    O2RingWorker::Hooks hooks() {
        O2RingWorker::Hooks h;
        h.source = [this] { auto s = src; src.night_landed = false; return s; };
        h.live = [this](const IO2RingClient::LiveReading&) { ++live; };
        h.night_stored = [this](const std::string& n) { nights.push_back(n); };
        h.saved = [this] { ++saved; };
        h.night_ended = [this] { ++ended; };
        h.cycle = [this] { return cycle; };
        return h;
    }
    template <typename F> static bool within(std::chrono::milliseconds limit, F f) {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < end) {
            if (f()) return true;
            std::this_thread::sleep_for(5ms);
        }
        return f();
    }
};

}  // namespace

TEST(O2RingWorkerInterval, AConnectedRingIsAskedTwiceInTheMinuteItStaysAwake) {
    EXPECT_EQ(O2RingWorker::interval(true, true, 65s), 30s);
    EXPECT_EQ(O2RingWorker::interval(true, true, 300s), 30s);
    EXPECT_EQ(O2RingWorker::interval(true, true, 10s), 10s) << "a shorter cycle is kept";
    EXPECT_EQ(O2RingWorker::interval(true, false, 65s), 65s) << "a ring not found costs a scan";
    EXPECT_EQ(O2RingWorker::interval(false, true, 65s), 65s) << "a mule's radio is shared";
    EXPECT_EQ(O2RingWorker::interval(true, true, 0s), 1s) << "never a busy loop";
}

TEST_F(O2RingWorkerTest, ANightIsSavedOnceTheRingIsOffTheFinger) {
    ring->files = {"20260513230000"};
    O2RingWorker w(hooks(), db, "cpap");

    ring->state = 1;
    EXPECT_EQ(w.poll(), 30s);
    EXPECT_EQ(ring->lists, 0) << "no file while it records";
    EXPECT_EQ(saved, 0);

    ring->state = 2;
    EXPECT_EQ(w.poll(), 30s);
    EXPECT_TRUE(db->oximetrySessionExists(kOximetryDeviceId, "20260513230000"));
    EXPECT_EQ(saved, 1);
    EXPECT_EQ(ended, 1);
    EXPECT_EQ(nights, std::vector<std::string>{"20260513"});

    w.poll();
    EXPECT_EQ(ring->lists, 1) << "the file is no longer owed";
    EXPECT_EQ(live, 3) << "every poll is published";
}

TEST_F(O2RingWorkerTest, ALiveReadingIsSavedOnlyFromTheFinger) {
    const auto rows = [&] {
        return db->executeQuery("SELECT COUNT(*) AS n FROM oximetry_samples", {})[0u]["n"].asString();
    };
    O2RingWorker w(hooks(), db, "cpap");
    ring->state = 2;
    w.poll();
    EXPECT_EQ(rows(), "0");
    ring->state = 1;
    w.poll();
    EXPECT_EQ(rows(), "1");
}

TEST_F(O2RingWorkerTest, AFileNotListedYetIsAskedForAgain) {
    O2RingWorker w(hooks(), db, "cpap");
    ring->state = 1; w.poll();
    ring->state = 2; w.poll();
    EXPECT_EQ(saved, 0);
    ring->files = {"20260513230000"};
    w.poll();
    EXPECT_EQ(saved, 1);
    EXPECT_EQ(ended, 1) << "the end is told once";
}

TEST_F(O2RingWorkerTest, AStreamingMuleIsNotAskedForFilesUntilItsNightLands) {
    ring->files = {"20260513230000"};
    src.direct = false;
    src.mule = src.mule_streaming = true;
    O2RingWorker w(hooks(), db, "cpap");
    ring->state = 1; EXPECT_EQ(w.poll(), 65s);
    ring->state = 2; w.poll();
    EXPECT_EQ(ring->lists, 0);
    src.mule_streaming = false;
    src.night_landed = true;
    w.poll();
    EXPECT_EQ(saved, 1);
}

TEST_F(O2RingWorkerTest, NoRingAndAFailureAreBothJustTheNextTurn) {
    O2RingWorker none([&] { auto h = hooks(); h.source = [] { return O2RingWorker::Source{}; }; return h; }(),
                      db, "cpap");
    EXPECT_EQ(none.poll(), 65s);
    EXPECT_EQ(live, 0);
    O2RingWorker bad([&] {
        auto h = hooks();
        h.source = []() -> O2RingWorker::Source { throw std::runtime_error("no"); };
        return h;
    }(), db, "cpap");
    EXPECT_EQ(bad.poll(), 65s);
}

// The morning this was made for: the caller's thread is stuck in a long read.
TEST_F(O2RingWorkerTest, ItPollsWhileTheRestIsBusyAndStopsWhenTold) {
    cycle = 1s;
    ring->state = 1;
    ring->files = {"20260513230000"};
    O2RingWorker w(hooks(), db, "cpap");
    w.start();
    ASSERT_TRUE(within(2s, [&] { return ring->polls >= 1; }));
    ring->state = 2;
    EXPECT_TRUE(within(5s, [&] { return saved == 1; }));
    w.stop();
    const int polls = ring->polls;
    std::this_thread::sleep_for(1200ms);
    EXPECT_EQ(ring->polls, polls);
}

TEST_F(O2RingWorkerTest, AWakeCutsTheWaitShort) {
    ring->state = 2;
    O2RingWorker w(hooks(), db, "cpap");
    w.start();
    ASSERT_TRUE(within(2s, [&] { return live >= 1; }));
    w.wake();
    EXPECT_TRUE(within(2s, [&] { return live >= 2; })) << "not in 30 s";
    const auto t = std::chrono::steady_clock::now();
    w.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - t, 2s) << "nor does a stop wait it out";
}

// Two minutes of asks at 30 s: a ring busy or slow for a minute is not given up on.
TEST_F(O2RingWorkerTest, ItKeepsAskingForTwoMinutes) {
    ring->state = 1;
    O2RingWorker w(hooks(), db, "cpap");
    w.poll();
    ring->state = 2;
    for (int i = 0; i < 4; ++i) w.poll();
    EXPECT_EQ(saved, 0);
    ring->files = {"20260513230000"};
    w.poll();
    EXPECT_EQ(saved, 1);
}
