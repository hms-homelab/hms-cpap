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

// Settings' o2ring fields, as a configuration gives them.
O2RingChoice choice(const std::string& policy, bool enabled, const std::string& mode,
                    const std::string& url) {
    return O2RingChoice{policy, enabled, mode, url};
}

const std::vector<MuleUnitFacts> kOneMuleRingOn{mule("FE-C3-1", "192.168.2.30", true, true)};

}  // namespace

// D1: a source named in Settings wins, and a Mule & Miner never replaces it.
TEST(O2RingSourceResolve, BluetoothSetInSettingsWinsOverAConnectedMuleRing) {
    const auto src = resolveO2RingSource(choice("auto", true, "ble", ""), true, kOneMuleRingOn);
    EXPECT_EQ(src.source, "ble");
    EXPECT_TRUE(src.url.empty());
    EXPECT_TRUE(src.serial.empty());
}

TEST(O2RingSourceResolve, AnAddressSetInSettingsWinsOverAConnectedMuleRing) {
    const auto src = resolveO2RingSource(choice("auto", true, "http", "http://192.168.2.40"), true,
                                         kOneMuleRingOn);
    EXPECT_EQ(src.source, "url");
    EXPECT_EQ(src.url, "http://192.168.2.40");
    EXPECT_TRUE(src.serial.empty());
}

TEST(O2RingSourceResolve, BluetoothNotCompiledFallsBackToAnAddressOnly) {
    EXPECT_EQ(resolveO2RingSource(choice("auto", true, "ble", "http://192.168.2.40"), false, {}).source,
              "url");
    // Set but unusable, with no address: nothing reads it, and a Mule & Miner
    // does not take its place.
    const auto none = resolveO2RingSource(choice("auto", true, "ble", ""), false, kOneMuleRingOn);
    EXPECT_EQ(none.source, "none");
    EXPECT_FALSE(none.reason.empty());
}

// SDD-107 D7: the configuration's rules under "auto" are unchanged. These pin
// the results an existing install got before the tri-state existed.
TEST(O2RingSourceCompat, AnAddressAloneIsASourceWithTheCheckboxOff) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", "http://192.168.2.40"), true, {});
    EXPECT_EQ(src.source, "url");
    EXPECT_EQ(src.url, "http://192.168.2.40");
}

TEST(O2RingSourceCompat, BluetoothNeedsTheCheckboxOrAnAddress) {
    // Mode ble with the checkbox off and no address: not a named ring.
    const auto src = resolveO2RingSource(choice("auto", false, "ble", ""), true, {});
    EXPECT_EQ(src.source, "none");
    EXPECT_FALSE(o2RingNamedInSettings(choice("auto", false, "ble", "")));
}

TEST(O2RingSourceCompat, BluetoothWithAnAddressAndNoCheckboxIsBluetooth) {
    const auto src = resolveO2RingSource(choice("auto", false, "ble", "http://192.168.2.40"), true, {});
    EXPECT_EQ(src.source, "ble");
}

TEST(O2RingSourceCompat, CheckboxWithNoAddressIsTheMuleDefaultNotOff) {
    // Before the default existed this was "on, but no address": off, with a log
    // line saying so. Under auto it now reads a connected Mule & Miner's ring.
    const auto src = resolveO2RingSource(choice("auto", true, "http", ""), true, kOneMuleRingOn);
    EXPECT_EQ(src.source, "mule");
}

TEST(O2RingSourceCompat, NamedMeansTheCheckboxOrAnAddressUnderAuto) {
    EXPECT_TRUE(o2RingNamedInSettings(choice("auto", true, "http", "")));
    EXPECT_TRUE(o2RingNamedInSettings(choice("auto", false, "http", "http://192.168.2.40")));
    EXPECT_FALSE(o2RingNamedInSettings(choice("auto", false, "http", "")));
}

// D2: with nothing named, the connected Mule & Miner whose ring is on.
TEST(O2RingSourceResolve, NothingNamedAndOneMuleRingOnIsTheDefault) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true, kOneMuleRingOn);
    EXPECT_EQ(src.source, "mule");
    EXPECT_EQ(src.url, "http://192.168.2.30");
    EXPECT_EQ(src.serial, "FE-C3-1");
}

TEST(O2RingSourceResolve, TheDefaultFollowsTheConnectionsAddress) {
    const auto a = resolveO2RingSource(choice("auto", false, "http", ""), true, kOneMuleRingOn);
    const auto b = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                       {mule("FE-C3-1", "192.168.2.31", true, true)});
    EXPECT_EQ(b.url, "http://192.168.2.31");
    EXPECT_NE(a, b);
}

TEST(O2RingSourceResolve, AnIpv4MappedPeerIsTheIpv4Address) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "::ffff:192.168.2.30", true, true)});
    EXPECT_EQ(src.url, "http://192.168.2.30");
}

TEST(O2RingSourceResolve, AnIpv6PeerIsBracketed) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "fe80::1", true, true)});
    EXPECT_EQ(src.url, "http://[fe80::1]");
}

// D2: two Mule & Miners with rings on: no default, and the reason says so.
TEST(O2RingSourceResolve, TwoMuleRingsOnGivesNoDefault) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "192.168.2.30", true, true),
                                          mule("FE-C3-2", "192.168.2.31", true, true)});
    EXPECT_EQ(src.source, "none");
    EXPECT_TRUE(src.url.empty());
    EXPECT_NE(src.reason.find("two"), std::string::npos);
}

// D2: with two connected, only the one whose ring is on is the default.
TEST(O2RingSourceResolve, OfTwoConnectedTheOneWithItsRingOnIsTheDefault) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "192.168.2.30", true, false),
                                          mule("FE-C3-2", "192.168.2.31", true, true)});
    EXPECT_EQ(src.source, "mule");
    EXPECT_EQ(src.serial, "FE-C3-2");
}

// D2: the Mule ring off, or the Mule not connected, gives no default.
TEST(O2RingSourceResolve, MuleRingOffGivesNoDefault) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "192.168.2.30", true, false)});
    EXPECT_EQ(src.source, "none");
    EXPECT_TRUE(src.url.empty());
}

TEST(O2RingSourceResolve, AMuleAwayGivesNoDefault) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "192.168.2.30", false, true)});
    EXPECT_EQ(src.source, "none");
}

TEST(O2RingSourceResolve, AConnectedMuleWithNoAddressGivesNoDefault) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true,
                                         {mule("FE-C3-1", "", true, true)});
    EXPECT_EQ(src.source, "none");
}

TEST(O2RingSourceResolve, NoMulesAtAllIsNone) {
    const auto src = resolveO2RingSource(choice("auto", false, "http", ""), true, {});
    EXPECT_EQ(src.source, "none");
    EXPECT_FALSE(src.reason.empty());
}

// SDD-107 D7: "off" is no ring at all, and no Mule & Miner's ring either.
TEST(O2RingSourceOff, OffGivesNoneEvenWithAMuleRingOn) {
    const auto src = resolveO2RingSource(choice("off", false, "http", ""), true, kOneMuleRingOn);
    EXPECT_EQ(src.source, "none");
    EXPECT_TRUE(src.url.empty());
    EXPECT_TRUE(src.serial.empty());
    EXPECT_NE(src.reason.find("off"), std::string::npos);
}

TEST(O2RingSourceOff, OffGivesNoneEvenWithASourceNamedInSettings) {
    // Off beats the fields behind it: the Bluetooth and the address stay in
    // the configuration, and nothing reads them.
    EXPECT_EQ(resolveO2RingSource(choice("off", true, "ble", ""), true, kOneMuleRingOn).source, "none");
    EXPECT_EQ(resolveO2RingSource(choice("off", true, "http", "http://192.168.2.40"), true, {}).source,
              "none");
}

TEST(O2RingSourceOff, OffIsNotNamed) {
    EXPECT_FALSE(o2RingNamedInSettings(choice("off", true, "ble", "http://192.168.2.40")));
}

// SDD-107 D7: "set" makes the mode and address the choice. No default is
// read under it: an address, or Bluetooth, or nothing.
TEST(O2RingSourceSet, AnAddressIsTheSourceWithNoCheckbox) {
    const auto src = resolveO2RingSource(choice("set", false, "http", "http://192.168.2.40"), true,
                                         kOneMuleRingOn);
    EXPECT_EQ(src.source, "url");
    EXPECT_EQ(src.url, "http://192.168.2.40");
}

TEST(O2RingSourceSet, BluetoothIsTheSourceWithNoCheckbox) {
    EXPECT_EQ(resolveO2RingSource(choice("set", false, "ble", ""), true, kOneMuleRingOn).source, "ble");
}

TEST(O2RingSourceSet, NoAddressIsNoneEvenWithAMuleRingOn) {
    const auto src = resolveO2RingSource(choice("set", false, "http", ""), true, kOneMuleRingOn);
    EXPECT_EQ(src.source, "none");
    EXPECT_FALSE(src.reason.empty());
}

TEST(O2RingSourceSet, BluetoothNotCompiledFallsBackToAnAddress) {
    EXPECT_EQ(resolveO2RingSource(choice("set", false, "ble", "http://192.168.2.40"), false, {}).source,
              "url");
    EXPECT_EQ(resolveO2RingSource(choice("set", false, "ble", ""), false, kOneMuleRingOn).source, "none");
}

TEST(O2RingSourceSet, IsNamed) {
    EXPECT_TRUE(o2RingNamedInSettings(choice("set", false, "http", "")));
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
