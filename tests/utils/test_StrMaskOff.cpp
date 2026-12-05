// SDD-093: a ResMed's mask-off read from its STR. The pure rule, the STR read,
// and the Sleep Bridge's live night: one off at the machine's MaskOff, none at
// the 10-minute checkpoints, the 90 s fallback for an off in a checkpoint's
// minute, and an AirSense 11's STR on the rule before it (D5).

#include "StrTestUtil.h"

#include "sleepbridge/LiveNight.h"
#include "utils/MachineZone.h"
#include "utils/StrMaskOff.h"

#include <gtest/gtest.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace hms_cpap;
using namespace std::chrono_literals;
using sleepbridge::LiveNight;
using sleepbridge::LiveSink;

namespace {

long long label(int y, int mo, int d, int h, int mi, int s) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon  = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min  = mi;
    tm.tm_sec  = s;
    return wall::labelOf(tm);
}

// The session: 2026-11-04 23:00:30 on the machine's clock, MaskOn minute 660
// from that day's noon.
const long long kStart = label(2026, 11, 4, 23, 0, 30);
const long long kOnMin = label(2026, 11, 4, 23, 0, 0);
constexpr int   kOn    = 660;

struct TempDir {
    fs::path p;
    TempDir() {
        p = fs::temp_directory_path() /
            ("strmask_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(p);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

}  // namespace

// ── the pure rule ────────────────────────────────────────────────────────────

TEST(StrMaskOff, TheOffIsTheBrpsEndWithinAMinute) {
    const long long end = kStart + 23 * 60;   // 23 records
    const str_mask::Pair p{kOnMin, kOnMin + 23 * 60};   // 30 s before the end
    EXPECT_TRUE(str_mask::matchesBrpEnd(p, kStart, end));
    EXPECT_FALSE(str_mask::matchesBrpEnd({kOnMin, kOnMin + 21 * 60}, kStart, end)) << "two minutes short";
    EXPECT_FALSE(str_mask::matchesBrpEnd({kOnMin - 3600, kOnMin - 600}, kStart, end))
        << "an earlier session's pair";
}

TEST(StrMaskOff, TheGridIsEveryTenMinutesGiveOrTakeOne) {
    EXPECT_TRUE(str_mask::onGrid(kOnMin + 600, kOnMin));
    EXPECT_TRUE(str_mask::onGrid(kOnMin + 1860, kOnMin)) << "31: the grid drifts a minute";
    EXPECT_TRUE(str_mask::onGrid(kOnMin + 1140, kOnMin)) << "19";
    EXPECT_FALSE(str_mask::onGrid(kOnMin + 1380, kOnMin)) << "23";
    EXPECT_FALSE(str_mask::onGrid(kOnMin + 180, kOnMin)) << "3";
}

TEST(StrMaskOff, OffNeedsTheStrAfterTheBrpAndOffTheGrid) {
    const long long end = kStart + 23 * 60;
    const str_mask::Pair p{kOnMin, kOnMin + 23 * 60};
    EXPECT_EQ(str_mask::strSaysOff(p, kStart, end, true, kOnMin + 1200), kOnMin + 23 * 60);
    EXPECT_EQ(str_mask::strSaysOff(p, kStart, end, false, kOnMin + 1200), std::nullopt)
        << "written before the last BRP write";
    const str_mask::Pair at_checkpoint{kOnMin, kOnMin + 1800};
    EXPECT_EQ(str_mask::strSaysOff(at_checkpoint, kStart, kStart + 1800, true, kOnMin + 1200), std::nullopt)
        << "on the grid: a checkpoint, or an off the fallback must tell";
    EXPECT_EQ(str_mask::strSaysOff(at_checkpoint, kStart, kStart + 1800, true, std::nullopt), kOnMin + 1800)
        << "no grid (ez Share: the BRP was already seen unchanged)";
}

// ── the STR read ─────────────────────────────────────────────────────────────

TEST(StrMaskOff, TheNewestPairIsReadAndTheMaskOnRewriteIsNone) {
    TempDir t;
    const auto path = t.p / "STR.edf";
    // Day 1 (Nov 3): one session. Day 2 (Nov 4): an evening nap, the night's
    // session, and a mask just put on (MaskOff == MaskOn).
    strtest::write(path, strtest::str("03.11.26", {{{{600, 900}}, 300},
                                                    {{{300, 320}, {kOn, kOn + 23}, {kOn + 40, kOn + 40}}, 43}}));
    const auto r = str_mask::readStrLastPair(path.string());
    EXPECT_EQ(r.slots, 10);
    EXPECT_TRUE(str_mask::ruleApplies(r));
    ASSERT_TRUE(r.last);
    EXPECT_EQ(r.last->on_s, kOnMin);
    EXPECT_EQ(r.last->off_s, kOnMin + 23 * 60);
}

TEST(StrMaskOff, AnAirSense11sStrKeepsTodaysRules) {
    TempDir t;
    const auto path = t.p / "STR.edf";
    strtest::write(path, strtest::str("04.11.26", {{{{kOn, kOn + 23}}, 23}}, /*slots=*/20));
    const auto r = str_mask::readStrLastPair(path.string());
    EXPECT_EQ(r.slots, 20);
    EXPECT_FALSE(str_mask::ruleApplies(r)) << "D5: not until its bench check";
}

// ── the Sleep Bridge's live night ────────────────────────────────────────────

namespace {

const std::string kBrp = "DATALOG/20261104/20261104_230030_BRP.edf";
const auto t0 = std::chrono::system_clock::from_time_t(1793900000);

struct Changes {
    struct C {
        bool on;
        std::string session;
        std::chrono::system_clock::time_point at;
    };
    std::vector<C> all;
    LiveSink sink() {
        LiveSink s;
        s.mask_change = [this](bool on, const std::string& session, std::chrono::system_clock::time_point at) {
            all.push_back({on, session, at});
        };
        return s;
    }
};

void brpAt(const fs::path& root, int records) {
    strtest::write(root / kBrp, strtest::brp("04.11.26", "23.00.30", records));
}

void strAt(const fs::path& root, int off_min_after_on, int slots = 10) {
    strtest::write(root / "STR.edf",
                   strtest::str("04.11.26", {{{{kOn, kOn + off_min_after_on}}, off_min_after_on}}, slots));
}

}  // namespace

TEST(StrMaskOffLive, ACheckpointInItsOwnBatchIsNotAnOffAndTheRealOffIsAtTheMachinesMaskOff) {
    TempDir t;
    Changes c;
    LiveNight live(t.p.string(), c.sink());

    brpAt(t.p, 20);
    live.onWritten({kBrp}, t0);
    ASSERT_TRUE(live.maskOn());

    // The 20-minute checkpoint, delivered in a batch of its own (before this
    // SDD, an STR with no therapy write in its batch was the off).
    strAt(t.p, 20);
    live.onWritten({"STR.edf"}, t0 + 1s);
    EXPECT_TRUE(live.maskOn()) << "a checkpoint, on the grid";

    brpAt(t.p, 23);
    live.onWritten({kBrp}, t0 + 180s);
    strAt(t.p, 23);
    live.onWritten({"STR.edf"}, t0 + 200s);
    EXPECT_FALSE(live.maskOn()) << "the BRP's end, after its last write, 3 minutes past the grid";

    ASSERT_EQ(c.all.size(), 2u);
    EXPECT_TRUE(c.all[0].on);
    EXPECT_FALSE(c.all[1].on);
    EXPECT_EQ(c.all[1].session, "20261104_230030");
    // D4: the machine's MaskOff (23:23:00), not the BRP's end (23:23:30).
    EXPECT_EQ(c.all[1].at - c.all[0].at, std::chrono::seconds(23 * 60 - 30));
}

TEST(StrMaskOffLive, AnOffInACheckpointsMinuteIsCalledByTheFallback) {
    TempDir t;
    Changes c;
    LiveNight live(t.p.string(), c.sink());

    brpAt(t.p, 20);
    live.onWritten({kBrp}, t0);
    strAt(t.p, 20);
    live.onWritten({"STR.edf"}, t0 + 1s);

    brpAt(t.p, 30);
    live.onWritten({kBrp}, t0 + 600s);
    strAt(t.p, 30);   // the mask came off on the 30-minute checkpoint
    live.onWritten({"STR.edf"}, t0 + 610s);
    EXPECT_TRUE(live.maskOn()) << "on the grid: the rule cannot tell";

    live.tick(t0 + 660s);
    EXPECT_TRUE(live.maskOn()) << "60 s without a BRP write";
    live.tick(t0 + 691s);
    EXPECT_FALSE(live.maskOn()) << "90 s without a BRP write, an STR after it";
    ASSERT_EQ(c.all.size(), 2u);
    EXPECT_EQ(c.all[1].at - c.all[0].at, std::chrono::seconds(30 * 60 - 30)) << "at its MaskOff";
}

TEST(StrMaskOffLive, TheFallbackNeedsAnStrAfterTheLastBrpWrite) {
    TempDir t;
    Changes c;
    LiveNight live(t.p.string(), c.sink());
    brpAt(t.p, 20);
    live.onWritten({kBrp}, t0);
    strAt(t.p, 20);
    live.onWritten({"STR.edf"}, t0 + 1s);
    brpAt(t.p, 21);
    live.onWritten({kBrp}, t0 + 60s);
    live.tick(t0 + 200s);
    EXPECT_TRUE(live.maskOn()) << "no STR since the last BRP write: the 5-minute rule decides";
}

TEST(StrMaskOffLive, AnAirSense11KeepsTheRuleBeforeIt) {
    TempDir t;
    Changes c;
    LiveNight live(t.p.string(), c.sink());
    brpAt(t.p, 20);
    live.onWritten({kBrp}, t0);
    strAt(t.p, 20, /*slots=*/20);
    live.onWritten({"STR.edf"}, t0 + 1s);
    EXPECT_FALSE(live.maskOn()) << "an STR with no therapy write in its batch, as before (D5)";
}
