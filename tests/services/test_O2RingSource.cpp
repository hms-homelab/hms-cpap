#include <gtest/gtest.h>

#include "services/O2RingSource.h"

using namespace hms_cpap;

// SDD-107: where this host reads the O2 ring from. Every value is made up.

namespace {

MuleUnitFacts mule(const std::string& serial, const std::string& ip, bool connected, bool ring_on) {
    MuleUnitFacts m;
    m.serial    = serial;
    m.machine   = "23000000001";
    m.ip        = ip;
    m.connected = connected;
    m.ring_on   = ring_on;
    return m;
}

}  // namespace

// D1: a source set in Settings wins, and a Mule & Miner never replaces it.
TEST(O2RingSourceResolve, BluetoothSetInSettingsWinsOverAConnectedMuleRing) {
    const auto src = resolveO2RingSource(true, true, "", {mule("FE-C3-1", "192.168.2.30", true, true)});
    EXPECT_EQ(src.source, "ble");
    EXPECT_TRUE(src.url.empty());
    EXPECT_TRUE(src.serial.empty());
}

TEST(O2RingSourceResolve, AnAddressSetInSettingsWinsOverAConnectedMuleRing) {
    const auto src = resolveO2RingSource(false, true, "http://192.168.2.40", {mule("FE-C3-1", "192.168.2.30", true, true)});
    EXPECT_EQ(src.source, "url");
    EXPECT_EQ(src.url, "http://192.168.2.40");
    EXPECT_TRUE(src.serial.empty());
}

TEST(O2RingSourceResolve, BluetoothSetButNotCompiledFallsBackToAnAddressOnly) {
    EXPECT_EQ(resolveO2RingSource(true, false, "http://192.168.2.40", {}).source, "url");
    // Set but unusable, with no address: nothing reads it, and a Mule & Miner
    // does not take its place.
    const auto none = resolveO2RingSource(true, false, "", {mule("FE-C3-1", "192.168.2.30", true, true)});
    EXPECT_EQ(none.source, "none");
    EXPECT_FALSE(none.reason.empty());
}

// D2: with neither set, the connected Mule & Miner whose ring is on.
TEST(O2RingSourceResolve, NeitherSetAndOneMuleRingOnIsTheDefault) {
    const auto src = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "192.168.2.30", true, true)});
    EXPECT_EQ(src.source, "mule");
    EXPECT_EQ(src.url, "http://192.168.2.30");
    EXPECT_EQ(src.serial, "FE-C3-1");
}

TEST(O2RingSourceResolve, TheDefaultFollowsTheConnectionsAddress) {
    const auto a = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "192.168.2.30", true, true)});
    const auto b = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "192.168.2.31", true, true)});
    EXPECT_EQ(b.url, "http://192.168.2.31");
    EXPECT_NE(a, b);
}

TEST(O2RingSourceResolve, AnIpv4MappedPeerIsTheIpv4Address) {
    const auto src = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "::ffff:192.168.2.30", true, true)});
    EXPECT_EQ(src.url, "http://192.168.2.30");
}

TEST(O2RingSourceResolve, AnIpv6PeerIsBracketed) {
    const auto src = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "fe80::1", true, true)});
    EXPECT_EQ(src.url, "http://[fe80::1]");
}

// D2: two Mule & Miners with rings on: no default, and the reason says so.
TEST(O2RingSourceResolve, TwoMuleRingsOnGivesNoDefault) {
    const auto src = resolveO2RingSource(false, true, "",
                                         {mule("FE-C3-1", "192.168.2.30", true, true),
                                          mule("FE-C3-2", "192.168.2.31", true, true)});
    EXPECT_EQ(src.source, "none");
    EXPECT_TRUE(src.url.empty());
    EXPECT_NE(src.reason.find("two"), std::string::npos);
}

// D2: with two connected, only the one whose ring is on is the default.
TEST(O2RingSourceResolve, OfTwoConnectedTheOneWithItsRingOnIsTheDefault) {
    const auto src = resolveO2RingSource(false, true, "",
                                         {mule("FE-C3-1", "192.168.2.30", true, false),
                                          mule("FE-C3-2", "192.168.2.31", true, true)});
    EXPECT_EQ(src.source, "mule");
    EXPECT_EQ(src.serial, "FE-C3-2");
}

// D2: the Mule ring off, or the Mule not connected, gives no default.
TEST(O2RingSourceResolve, MuleRingOffGivesNoDefault) {
    const auto src = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "192.168.2.30", true, false)});
    EXPECT_EQ(src.source, "none");
    EXPECT_TRUE(src.url.empty());
}

TEST(O2RingSourceResolve, AMuleAwayGivesNoDefault) {
    const auto src = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "192.168.2.30", false, true)});
    EXPECT_EQ(src.source, "none");
}

TEST(O2RingSourceResolve, AConnectedMuleWithNoAddressGivesNoDefault) {
    const auto src = resolveO2RingSource(false, true, "", {mule("FE-C3-1", "", true, true)});
    EXPECT_EQ(src.source, "none");
}

TEST(O2RingSourceResolve, NoMulesAtAllIsNone) {
    const auto src = resolveO2RingSource(false, true, "", {});
    EXPECT_EQ(src.source, "none");
    EXPECT_FALSE(src.reason.empty());
}

// D3: the default's ring is not asked while its night streams; it is asked
// once the night lands, on each poll, until a file is stored or the tries run out.
TEST(MuleNightAskTest, NothingIsOwedUntilANightLands) {
    MuleNightAsk ask;
    EXPECT_FALSE(ask.due(false));
    EXPECT_EQ(ask.tries(), 0);
}

TEST(MuleNightAskTest, NotAskedWhileTheNightStreams) {
    MuleNightAsk ask;
    ask.landed();
    EXPECT_FALSE(ask.due(true));
    EXPECT_EQ(ask.tries(), MuleNightAsk::kTries) << "a poll during the night uses no try";
    EXPECT_TRUE(ask.due(false));
}

TEST(MuleNightAskTest, AskedOnEachPollUntilAFileIsStored) {
    MuleNightAsk ask;
    ask.landed();
    EXPECT_TRUE(ask.due(false));
    ask.asked(false);   // listed nothing new
    EXPECT_TRUE(ask.due(false));
    ask.asked(true);    // the file is stored
    EXPECT_FALSE(ask.due(false));
}

TEST(MuleNightAskTest, GivesUpAfterTheTries) {
    MuleNightAsk ask;
    ask.landed();
    for (int i = 0; i < MuleNightAsk::kTries; i++) {
        ASSERT_TRUE(ask.due(false));
        ask.asked(false);
    }
    EXPECT_FALSE(ask.due(false));
}
