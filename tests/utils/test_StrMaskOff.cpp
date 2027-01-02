// SDD-093: a ResMed's mask-off read from its STR. The pure rule, the STR read,
// and the Sleep Bridge's live night: one off at the machine's MaskOff, none at
// the 10-minute checkpoints, the 100 s fallback for an off in a checkpoint's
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

TEST(StrMaskOff, TheStrSaysOffOnlyOnceTheBrpHasStoppedGrowing) {
    const long long end = kStart + 23 * 60;
    const str_mask::Pair p{kOnMin, kOnMin + 23 * 60};
    EXPECT_EQ(str_mask::strSaysOff(p, kStart, end, 0), std::nullopt) << "it has just grown";
    EXPECT_EQ(str_mask::strSaysOff(p, kStart, end, 99), std::nullopt) << "its next record may still come";
    EXPECT_EQ(str_mask::strSaysOff(p, kStart, end, 100), kOnMin + 23 * 60) << "at the machine's MaskOff";
    const str_mask::Pair earlier{kOnMin, kOnMin + 20 * 60};
    EXPECT_EQ(str_mask::strSaysOff(earlier, kStart, end, 600), std::nullopt) << "not this BRP's end";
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
    ASSERT_TRUE(r.last);
    EXPECT_EQ(r.last->on_s, kOnMin);
    EXPECT_EQ(r.last->off_s, kOnMin + 23 * 60);
}

TEST(StrMaskOff, AnAirSense11sStrIsReadTheSameWay) {
    TempDir t;
    const auto path = t.p / "STR.edf";
    strtest::write(path, strtest::str("04.11.26", {{{{kOn, kOn + 23}}, 23}}, /*slots=*/20));
    const auto r = str_mask::readStrLastPair(path.string());
    ASSERT_TRUE(r.last);
    EXPECT_EQ(r.last->off_s, kOnMin + 23 * 60);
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
    EXPECT_TRUE(live.maskOn()) << "a checkpoint";

    brpAt(t.p, 23);
    live.onWritten({kBrp}, t0 + 180s);
    strAt(t.p, 23);
    live.onWritten({"STR.edf"}, t0 + 200s);
    EXPECT_TRUE(live.maskOn()) << "an STR by itself ends nothing";
    live.tick(t0 + 279s);
    EXPECT_TRUE(live.maskOn()) << "the next BRP write may still come";
    live.tick(t0 + 280s);
    EXPECT_FALSE(live.maskOn()) << "no BRP write for 100 s";

    ASSERT_EQ(c.all.size(), 2u);
    EXPECT_TRUE(c.all[0].on);
    EXPECT_FALSE(c.all[1].on);
    EXPECT_EQ(c.all[1].session, "20261104_230030");
    // D4: the machine's MaskOff (23:23:00), not the BRP's end (23:23:30).
    EXPECT_EQ(c.all[1].at - c.all[0].at, std::chrono::seconds(23 * 60 - 30));
}

TEST(StrMaskOffLive, AnOffInACheckpointsMinuteIsTheSame) {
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
    EXPECT_TRUE(live.maskOn()) << "the BRP may still be growing";

    live.tick(t0 + 660s);
    EXPECT_TRUE(live.maskOn()) << "60 s without a BRP write";
    live.tick(t0 + 701s);
    EXPECT_FALSE(live.maskOn()) << "100 s without a BRP write, an STR after it";
    ASSERT_EQ(c.all.size(), 2u);
    EXPECT_EQ(c.all[1].at - c.all[0].at, std::chrono::seconds(30 * 60 - 30)) << "at its MaskOff";
}

TEST(StrMaskOffLive, TheOffNeedsAnStrAfterTheLastBrpWrite) {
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

// An AirSense 11 as it ran on 2027-01-02 through a Sleep Bridge: 129
// minutes of therapy from 06:31:16, a BRP write a minute, and every 10 minutes
// an STR.edf on its own, 5 s before the next BRP write, whose MaskOff is the
// next whole minute. Each of those was called a mask-off (12 in the session).
TEST(StrMaskOffLive, AnAirSense11sCheckpointsAreNotMaskOffs) {
    TempDir t;
    Changes c;
    LiveNight live(t.p.string(), c.sink());
    const std::string brp = "DATALOG/20270101/20270102_063116_BRP.edf";
    constexpr int on = 1111;   // 06:31, minutes from noon
    const auto brpAt11 = [&](int records) {
        strtest::write(t.p / brp, strtest::brp("02.01.27", "06.31.16", records));
    };
    const auto strAt11 = [&](int minutes) {
        strtest::write(t.p / "STR.edf",
                       strtest::str("01.01.27", {{{{on, on + minutes}}, minutes}}, /*slots=*/20));
    };

    for (int m = 1; m <= 128; ++m) {
        if (m % 10 == 0) {
            strAt11(m);
            live.onWritten({"STR.edf"}, t0 + std::chrono::seconds(60 * m - 5));
            ASSERT_TRUE(live.maskOn()) << "the " << m << "-minute checkpoint";
        }
        brpAt11(m);
        live.onWritten({brp}, t0 + std::chrono::seconds(60 * m));
        live.tick(t0 + std::chrono::seconds(60 * m + 30));
        ASSERT_TRUE(live.maskOn()) << "minute " << m;
    }
    ASSERT_EQ(c.all.size(), 1u) << "on once, and nothing else in two hours";

    // The real end, 08:40: an STR, and the BRP has stopped growing.
    strAt11(129);
    live.onWritten({"STR.edf"}, t0 + std::chrono::seconds(60 * 128 + 10));
    live.tick(t0 + std::chrono::seconds(60 * 128 + 60));
    ASSERT_TRUE(live.maskOn()) << "the next BRP write may still come";
    live.tick(t0 + std::chrono::seconds(60 * 128 + 101));
    EXPECT_FALSE(live.maskOn());
    ASSERT_EQ(c.all.size(), 2u);
    EXPECT_EQ(c.all[1].session, "20270102_063116");
    EXPECT_EQ(c.all[1].at - c.all[0].at, std::chrono::seconds(129 * 60 - 16)) << "08:40:00, from 06:31:16";
}

// Whatever minute it falls on, whichever ResMed wrote it (10 or 20 mask slots a
// day, or a count never seen), an STR ends nothing while the BRP still grows.
TEST(StrMaskOffLive, NoResMedsStrEndsAnythingWhileTheBrpGrows) {
    for (const int slots : {10, 20, 5}) {
        SCOPED_TRACE(slots);
        TempDir t;
        Changes c;
        LiveNight live(t.p.string(), c.sink());
        brpAt(t.p, 20);
        live.onWritten({kBrp}, t0);
        strAt(t.p, 20, slots);
        live.onWritten({"STR.edf"}, t0 + 1s);
        EXPECT_TRUE(live.maskOn()) << "10 minutes' checkpoint";
        brpAt(t.p, 25);
        live.onWritten({kBrp}, t0 + 300s);
        strAt(t.p, 25, slots);
        live.onWritten({"STR.edf"}, t0 + 310s);
        EXPECT_TRUE(live.maskOn()) << "off any 10-minute mark";
        brpAt(t.p, 26);
        live.onWritten({kBrp}, t0 + 360s);
        live.tick(t0 + 460s);
        EXPECT_TRUE(live.maskOn()) << "it grew after that STR";
        strAt(t.p, 26, slots);
        live.onWritten({"STR.edf"}, t0 + 465s);
        live.tick(t0 + 466s);
        EXPECT_FALSE(live.maskOn()) << "an STR, and no BRP write for 100 s";
        EXPECT_EQ(c.all.size(), 2u);
    }
}

// The last BRP write and the STR can come in one step: the same 100 s, not the
// quiet rule's 5 minutes.
TEST(StrMaskOffLive, TheLastBrpWriteAndTheStrInOneStep) {
    for (const int slots : {10, 20}) {
        SCOPED_TRACE(slots);
        TempDir t;
        Changes c;
        LiveNight live(t.p.string(), c.sink());
        brpAt(t.p, 20);
        strAt(t.p, 20, slots);
        live.onWritten({kBrp, "STR.edf"}, t0);   // a checkpoint
        live.tick(t0 + 30s);
        EXPECT_TRUE(live.maskOn());
        brpAt(t.p, 21);
        live.onWritten({kBrp}, t0 + 60s);
        live.tick(t0 + 161s);
        EXPECT_TRUE(live.maskOn()) << "that STR was not written after this BRP";
        brpAt(t.p, 23);
        strAt(t.p, 23, slots);
        live.onWritten({kBrp, "STR.edf"}, t0 + 180s);
        live.tick(t0 + 279s);
        EXPECT_TRUE(live.maskOn());
        live.tick(t0 + 280s);
        EXPECT_FALSE(live.maskOn());
        ASSERT_EQ(c.all.size(), 2u);
        EXPECT_EQ(c.all[1].at - c.all[0].at, std::chrono::seconds(23 * 60 - 30)) << "at its MaskOff";
    }
}
