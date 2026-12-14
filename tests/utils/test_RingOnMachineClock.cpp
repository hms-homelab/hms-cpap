// SDD-074 decision 8 (amended 2026-12-14): the O2 ring's recording is put on
// the Machine clock. With no Ring clock the ring IS on the Machine clock and
// nothing moves; an explicit Ring clock still wins. Pure: the stored settings
// are held in memory (machine_clocks), no database.
#include <gtest/gtest.h>

#include "utils/MachineClocks.h"
#include "utils/MachineZone.h"
#include "utils/OximetryDevice.h"
#include "utils/SessionLabels.h"

#include <ctime>
#include <string>

using namespace hms_cpap;

namespace {

constexpr const char* kCpap = "23243570851";

long long L(int y, int mo, int d, int h, int mi = 0, int s = 0) {
    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = s;
    return wall::labelOf(t);
}

MachineZone zone(const std::string& s) {
    std::string why;
    auto z = MachineZone::parse(s, &why);
    EXPECT_TRUE(z.has_value()) << s << ": " << why;
    return z.value_or(MachineZone::host());
}

/// A two-sample recording whose file prints `start` (a label) on the ring.
OximetrySession recording(long long start) {
    OximetrySession s{};
    s.start_time = wall::point(start);
    s.end_time = wall::point(start + 1);
    OximetrySample a{}, b{};
    a.timestamp = wall::point(start);
    b.timestamp = wall::point(start + 1);
    s.samples = {a, b};
    return s;
}

class RingOnMachineClock : public ::testing::Test {
protected:
    void SetUp() override {
        machine_clocks::clear();
        machine_clocks::setPrimaryDevice(kCpap);
    }
    void TearDown() override {
        machine_clocks::clear();
        machine_clocks::setPrimaryDevice("");
    }
    static long long startOf(const OximetrySession& s) { return wall::seconds(s.start_time); }
};

}  // namespace

// Ticket 210: a Docker install (this computer on UTC), the Machine clock on
// Los Angeles, no Ring clock. The CSV printed 23:20:42 and was stored 15:20.
TEST_F(RingOnMachineClock, NoRingClockLeavesTheRingOnTheMachineClock) {
    machine_clocks::set(kCpap, zone("America/Los_Angeles"));
    auto s = recording(L(2026, 12, 12, 23, 20, 42));
    putRingOnMachineClock(s);
    EXPECT_EQ(startOf(s), L(2026, 12, 12, 23, 20, 42));
    EXPECT_EQ(wall::seconds(s.samples[1].timestamp), L(2026, 12, 12, 23, 20, 43));
    EXPECT_EQ(wall::seconds(s.end_time), L(2026, 12, 12, 23, 20, 43));
}

TEST_F(RingOnMachineClock, AnExplicitRingClockStillWins) {
    machine_clocks::set(kCpap, zone("America/Los_Angeles"));
    machine_clocks::set(kOximetryDeviceId, zone("UTC"));
    auto s = recording(L(2026, 12, 12, 23, 20, 42));
    putRingOnMachineClock(s);
    EXPECT_EQ(startOf(s), L(2026, 12, 12, 15, 20, 42)) << "23:20 UTC is 15:20 in Los Angeles";
}

TEST_F(RingOnMachineClock, TheSameClockOnBothMovesNothing) {
    machine_clocks::set(kCpap, zone("+10:00"));
    machine_clocks::set(kOximetryDeviceId, zone("+10:00"));
    auto s = recording(L(2026, 1, 10, 22));
    putRingOnMachineClock(s);
    EXPECT_EQ(startOf(s), L(2026, 1, 10, 22));
}

TEST_F(RingOnMachineClock, NeitherClockSetMovesNothing) {
    auto s = recording(L(2026, 3, 8, 2, 30));   // inside a US spring-forward hour, too
    putRingOnMachineClock(s);
    EXPECT_EQ(startOf(s), L(2026, 3, 8, 2, 30));
}

// Issue #79's shape, accepted by the amendment (A2): an AirCurve on a fixed
// UTC+10 and a ring on Sydney time. Its owner sets the Ring clock to the zone,
// and a January (daylight saving) night moves back the hour.
TEST_F(RingOnMachineClock, ARingOnSydneyTimeBesideAFixedOffsetMachineMovesTheDstHour) {
    machine_clocks::set(kCpap, zone("+10:00"));
    machine_clocks::set(kOximetryDeviceId, zone("Australia/Sydney"));
    auto s = recording(L(2026, 1, 10, 23));
    putRingOnMachineClock(s);
    EXPECT_EQ(startOf(s), L(2026, 1, 10, 22)) << "Sydney is UTC+11 in January";
}
