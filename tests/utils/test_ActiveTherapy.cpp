#include <gtest/gtest.h>

#include "parsers/CpapdashBridge.h"
#include "services/As11StrWriter.h"
#include "services/As11NightWriter.h"
#include "utils/ActiveTherapy.h"
#include "utils/MachineIdentity.h"

#include <cpapdash/parser/EDFWriter.h>
#include <cpapdash/parser/WallClock.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace hms_cpap;
namespace fs = std::filesystem;

// SDD-086 P3, P4 (D7): a day's bi-level and ASV pressures are its active
// therapy's, set on the parsed record as CpapDash's ingest sets them. An
// AirSense / AirCurve STR lists every profile's labels, so the parser alone,
// which reads the family from the labels, leaves every profile's pressures on
// a day. Every value here is made up; no real machine, no real night.

namespace {

using Bytes = std::vector<uint8_t>;
constexpr const char* kSerial = "23000000001";
constexpr int64_t kMarch1 = 20513;   // days since 1970-01-01
constexpr uint64_t kDay = 86'400'000ULL;
// 2026-03-01 at the machine's noon, UTC-5.
constexpr uint64_t kNoonEst = 1'772'366'400'000ULL + 5 * 3'600'000ULL;

struct Sig { const char* label; int dmin, dmax; double pmin, pmax; int spr; };

Bytes layout(const std::vector<Sig>& sigs) {
    const size_t ns = sigs.size();
    std::string h(256 + 256 * ns, ' ');
    auto put = [&](size_t at, size_t w, const std::string& v) { h.replace(at, std::min(w, v.size()), v.substr(0, w)); };
    put(0, 8, "0");
    put(8, 80, "X X X X");
    put(168, 8, "01.03.26");
    put(176, 8, "12.00.00");
    put(184, 8, std::to_string(h.size()));
    put(236, 8, "0");
    put(244, 8, "86400");
    put(252, 4, std::to_string(ns));
    size_t at = 256;
    auto each = [&](size_t w, auto f) { for (size_t i = 0; i < ns; i++) put(at + i * w, w, f(sigs[i])); at += w * ns; };
    each(16, [](const Sig& s) { return std::string(s.label); });
    each(80, [](const Sig&) { return std::string(); });
    each(8, [](const Sig&) { return std::string(); });
    each(8, [](const Sig& s) { return std::to_string(s.pmin); });
    each(8, [](const Sig& s) { return std::to_string(s.pmax); });
    each(8, [](const Sig& s) { return std::to_string(s.dmin); });
    each(8, [](const Sig& s) { return std::to_string(s.dmax); });
    each(80, [](const Sig&) { return std::string(); });
    each(8, [](const Sig& s) { return std::to_string(s.spr); });
    each(32, [](const Sig&) { return std::string(); });
    return Bytes(h.begin(), h.end());
}

// Every profile's labels, as an AirSense 11 / AirCurve 11 STR lists them.
const std::vector<Sig> kAllProfiles = {
    {"Date", 0, 24836, 0, 24836, 1},       {"MaskOn", 0, 1440, 0, 1440, 10},
    {"MaskOff", 0, 1440, 0, 1440, 10},     {"MaskEvents", 0, 255, 0, 255, 1},
    {"Duration", 0, 1440, 0, 1440, 1},     {"Mode", 0, 15, 0, 15, 1},
    {"S.A.MinPress", 0, 200, 0, 20, 1},    {"S.A.MaxPress", 0, 200, 0, 20, 1},
    {"S.S.IPAP", 0, 200, 0, 20, 1},        {"S.S.EPAP", 0, 200, 0, 20, 1},
    {"S.ST.IPAP", 0, 200, 0, 20, 1},       {"S.ST.EPAP", 0, 200, 0, 20, 1},
    {"S.T.IPAP", 0, 200, 0, 20, 1},        {"S.T.EPAP", 0, 200, 0, 20, 1},
    {"S.VA.MaxIPAP", 0, 200, 0, 20, 1},    {"S.VA.MinEPAP", 0, 200, 0, 20, 1},
    {"S.VA.PS", 0, 200, 0, 20, 1},
    {"S.AV.EPAP", 0, 200, 0, 20, 1},       {"S.AV.MinPS", 0, 200, 0, 20, 1},
    {"S.AV.MaxPS", 0, 200, 0, 20, 1},      {"S.AV.StartPress", 0, 200, 0, 20, 1},
    {"S.AA.MinEPAP", 0, 200, 0, 20, 1},    {"S.AA.MaxEPAP", 0, 200, 0, 20, 1},
    {"S.AA.MinPS", 0, 200, 0, 20, 1},      {"S.AA.MaxPS", 0, 200, 0, 20, 1},
    {"S.AA.StartPress", 0, 200, 0, 20, 1},
    {"AHI", 0, 32767, 0, 32.767, 1},       {"Crc16", -32768, 32767, -32768, 32767, 1},
};

// Each profile's pressures, distinct, so a day shows whose it kept.
const std::vector<std::pair<std::string, double>> kPressures = {
    {"S.A.MinPress", 6.0},  {"S.A.MaxPress", 15.0},
    {"S.S.IPAP", 10.0},     {"S.S.EPAP", 5.0},
    {"S.ST.IPAP", 12.0},    {"S.ST.EPAP", 6.0},
    {"S.T.IPAP", 14.0},     {"S.T.EPAP", 7.0},
    {"S.VA.MaxIPAP", 18.0}, {"S.VA.MinEPAP", 4.0}, {"S.VA.PS", 3.0},
    {"S.AV.EPAP", 8.0},     {"S.AV.MinPS", 2.0},   {"S.AV.MaxPS", 9.0},   {"S.AV.StartPress", 4.5},
    {"S.AA.MinEPAP", 5.5},  {"S.AA.MaxEPAP", 11.0}, {"S.AA.MinPS", 3.5},  {"S.AA.MaxPS", 12.0},
    {"S.AA.StartPress", 4.0},
};

void writeAll(const fs::path& p, const Bytes& b) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(b.data()), b.size());
}
void writeText(const fs::path& p, const std::string& s) { writeAll(p, Bytes(s.begin(), s.end())); }

std::string identification(const char* product_name, const char* product_code = "39420") {
    return std::string(R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":")") + kSerial +
           R"(","ProductCode":")" + product_code + R"(","ProductName":")" + product_name +
           R"("},"Software":{"PlatformIdentifier":"36","VariantIdentifier":"1"}}}})";
}

// A card STR of one machine: one day per Mode in [modes], from 1 March, each
// with every profile's pressures, as the machine writes them.
Bytes cardStr(const std::vector<int>& modes) {
    Bytes h = layout(kAllProfiles);
    auto put = [&](size_t at, size_t w, const std::string& v) {
        for (size_t i = 0; i < w; i++) h[at + i] = i < v.size() ? static_cast<uint8_t>(v[i]) : ' ';
    };
    put(88, 80, cpapdash::parser::resmedRecordingField({2026, 3, 1, 12, 0, 0}, kSerial, 36, 1));
    put(236, 8, std::to_string(modes.size()));
    Bytes out = h;
    for (size_t i = 0; i < modes.size(); i++) {
        cpapdash::parser::STRDayValues v;
        v.values = {{"Mode", static_cast<double>(modes[i])}, {"AHI", 1.0}, {"Duration", 420}};
        for (const auto& kv : kPressures) v.values.push_back(kv);
        v.sessions = {{600, 1020}};
        const auto rec = cpapdash::parser::writeResMedSTRRecord(h.data(), h.size(), {}, kMarch1 + static_cast<int64_t>(i), v);
        out.insert(out.end(), rec.begin(), rec.end());
    }
    return out;
}

std::vector<STRDailyRecord> parse(const fs::path& str) {
    cpapdash::parser::WallClockLabels labels;   // SDD-074 D4, as every caller reads it
    return EDFParser::parseSTRFile(str.string(), "cpap_test");
}

bool noBilevel(const STRDailyRecord& r) {
    return !r.bl_ipap && !r.bl_epap && !r.bl_max_ipap && !r.bl_min_epap && !r.bl_ps && !r.asv_epap &&
           !r.asv_min_ps && !r.asv_max_ps && !r.asv_start_press && !r.asvauto_min_epap && !r.asvauto_max_epap;
}

class ActiveTherapyTest : public ::testing::Test {
protected:
    fs::path dir_, root_;
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("active_therapy_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        root_ = dir_ / "card";
        fs::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
};

}  // namespace

// ── the family, from the machine's model ──

TEST(ActiveTherapyFamily, TheModelNamesTheFamilyAsIngestReadsIt) {
    using F = STRDailyRecord::Family;
    EXPECT_EQ(familyOfModel("AirSense 11 AutoSet"), F::AutoSet);
    EXPECT_EQ(familyOfModel("AirSense 10 Elite"), F::Cpap);
    EXPECT_EQ(familyOfModel("AirCurve 11 VAuto"), F::BiLevel);
    EXPECT_EQ(familyOfModel("AirCurve 10 ASV"), F::Asv);
    EXPECT_EQ(familyOfModel("AirCurve 10 ASVAuto"), F::Asv);
    EXPECT_EQ(familyOfModel("Lumis 150 VPAP ST"), F::BiLevel);
    EXPECT_FALSE(familyOfModel("").has_value());
    EXPECT_FALSE(familyOfModel("Prisma 20A").has_value());
}

// ── a card's STR (P3) ──

// An AirSense 11 AutoSet's STR lists every profile, ASV's too: the parser
// files it as ASV and keeps every profile's pressures. The machine's own
// identity says AutoSet: the day keeps none.
TEST_F(ActiveTherapyTest, AnAutoSetDayKeepsNoBilevelPressure) {
    writeAll(root_ / "STR.edf", cardStr({1, 1}));
    writeText(root_ / "Identification.json", identification("AirSense11AutoSet"));
    auto days = parse(root_ / "STR.edf");
    ASSERT_EQ(days.size(), 2u);
    // What 7.5.2 stored: the labels' family, every profile's pressures.
    EXPECT_EQ(days[0].family, STRDailyRecord::Family::Asv);
    EXPECT_FALSE(noBilevel(days[0]));

    EXPECT_EQ(keepActiveTherapyAt(days, root_.string(), readIdentification(root_.string())), 2);
    for (const auto& d : days) {
        EXPECT_TRUE(noBilevel(d));
        EXPECT_EQ(d.mode, 1);
        EXPECT_DOUBLE_EQ(d.min_pressure, 6.0);   // the AutoSet's own stay
    }
}

TEST_F(ActiveTherapyTest, AnAirCurve11SDayKeepsSAndAVAutoDayVAuto) {
    // Mode 4 is S, 8 VAuto, on an AirCurve 11's card (parser TherapyProfile.h).
    writeAll(root_ / "STR.edf", cardStr({4, 8}));
    writeText(root_ / "Identification.json", identification("AirCurve11VAuto", "39517"));
    auto days = parse(root_ / "STR.edf");
    ASSERT_EQ(days.size(), 2u);
    EXPECT_TRUE(days[0].bl_max_ipap.has_value());   // 7.5.2: VAuto's beside S's

    keepActiveTherapyAt(days, root_.string(), readIdentification(root_.string()));
    const auto& s = days[0];
    EXPECT_DOUBLE_EQ(s.bl_ipap.value_or(-1), 10.0);
    EXPECT_DOUBLE_EQ(s.bl_epap.value_or(-1), 5.0);
    EXPECT_FALSE(s.bl_max_ipap || s.bl_min_epap || s.bl_ps || s.asv_epap || s.asv_min_ps || s.asvauto_min_epap);
    const auto& va = days[1];
    EXPECT_DOUBLE_EQ(va.bl_max_ipap.value_or(-1), 18.0);
    EXPECT_DOUBLE_EQ(va.bl_min_epap.value_or(-1), 4.0);
    EXPECT_DOUBLE_EQ(va.bl_ps.value_or(-1), 3.0);
    EXPECT_FALSE(va.bl_ipap || va.bl_epap || va.asv_epap || va.asv_min_ps || va.asvauto_min_epap);
}

// No identity: the parser's own reading stands, nothing is guessed.
TEST_F(ActiveTherapyTest, WithNoIdentityTheParsersReadingStands) {
    writeAll(root_ / "STR.edf", cardStr({1}));
    auto days = parse(root_ / "STR.edf");
    const auto before = days;
    EXPECT_EQ(keepActiveTherapyAt(days, root_.string(), readIdentification(root_.string())), 0);
    EXPECT_EQ(days[0].asv_epap, before[0].asv_epap);
    EXPECT_EQ(days[0].bl_ipap, before[0].bl_ipap);
}

// A bi-level day in a Mode no card has shown keeps what the labels gave (the
// parser's rule): Mode is never guessed.
TEST_F(ActiveTherapyTest, ABilevelDayInAnUnseenModeKeepsItsLabels) {
    writeAll(root_ / "STR.edf", cardStr({5}));
    writeText(root_ / "Identification.json", identification("AirCurve11VAuto", "39517"));
    auto days = parse(root_ / "STR.edf");
    const auto before = days;
    keepActiveTherapyAt(days, root_.string(), readIdentification(root_.string()));
    EXPECT_EQ(days[0].bl_ipap, before[0].bl_ipap);
    EXPECT_EQ(days[0].asv_epap, before[0].asv_epap);
}

// ── an STR built from Bluetooth through a mule (P4) ──

namespace {

Bytes varint(uint64_t n) {
    Bytes out;
    do { uint8_t b = n & 0x7F; n >>= 7; out.push_back(n ? (b | 0x80) : b); } while (n);
    return out;
}
void append(Bytes& to, const Bytes& b) { to.insert(to.end(), b.begin(), b.end()); }
Bytes fieldVarint(uint32_t num, uint64_t v) { Bytes o = varint(uint64_t(num) << 3); append(o, varint(v)); return o; }
Bytes fieldBytes(uint32_t num, const Bytes& v) {
    Bytes o = varint((uint64_t(num) << 3) | 2); append(o, varint(v.size())); append(o, v); return o;
}

// One Summary day with usage.
Bytes summaryDay(int day_index) {
    const uint64_t start_ms = kNoonEst + static_cast<uint64_t>(day_index) * kDay;
    Bytes rec;
    append(rec, fieldVarint(2, start_ms));
    append(rec, fieldVarint(3, start_ms + kDay));
    append(rec, fieldVarint(5, 420));
    Bytes s;
    append(s, fieldVarint(1, start_ms + 36'000'000));
    append(s, fieldVarint(2, 420));
    Bytes sess;
    append(sess, fieldBytes(1, s));
    append(rec, fieldBytes(6, sess));
    append(rec, fieldVarint(7, 150));
    append(rec, fieldVarint(39, 1));
    return fieldBytes(2, rec);
}

// A profile message: its mode code (field 1) then its fields, in hundredths.
Bytes profile(int mode, const std::vector<std::pair<uint32_t, uint64_t>>& fields) {
    Bytes p = fieldVarint(1, static_cast<uint64_t>(mode));
    for (const auto& [n, v] : fields) append(p, fieldVarint(n, v));
    return p;
}

// One settings history record applied at `applied_ms`, the active profile in
// slot `active_slot`. Every therapy's profile is there, as a machine sends
// them; the slots for S/T, Timed, ASV and ASVAuto are not 1, 4 or 8, whose
// numbers are also STR Mode codes.
Bytes settingsRecord(uint64_t applied_ms, int active_slot) {
    Bytes attrs = fieldVarint(1, applied_ms);
    Bytes act = fieldVarint(1, static_cast<uint64_t>(active_slot));
    Bytes profiles;
    append(profiles, fieldBytes(1, profile(2, {{3, 600}, {4, 1500}})));                  // AutoSet
    append(profiles, fieldBytes(4, profile(4, {{3, 1000}, {4, 500}})));                   // S
    append(profiles, fieldBytes(2, profile(5, {{3, 1200}, {4, 600}})));                   // S/T
    append(profiles, fieldBytes(3, profile(6, {{3, 1400}, {4, 700}})));                   // Timed
    append(profiles, fieldBytes(9, profile(7, {{3, 1800}, {4, 400}, {5, 300}})));         // VAuto
    append(profiles, fieldBytes(5, profile(8, {{2, 450}, {3, 800}, {4, 900}, {5, 200}}))); // ASV
    append(profiles, fieldBytes(6, profile(9, {{2, 400}, {3, 1100}, {4, 550}, {5, 1200}, {6, 350}})));   // ASVAuto
    Bytes rec = fieldBytes(1, attrs);
    append(rec, fieldBytes(2, act));
    append(rec, fieldBytes(3, profiles));
    return fieldBytes(3, rec);
}

}  // namespace

class BluetoothActiveTherapyTest : public ActiveTherapyTest {
protected:
    fs::path as11_, layouts_;
    void SetUp() override {
        ActiveTherapyTest::SetUp();
        as11_ = dir_ / "as11" / kSerial;
        layouts_ = dir_ / "layouts";
        writeAll(layouts_ / "39420.edfh", layout(kAllProfiles));
        writeText(as11_ / "Identification.json", identification("AirCurve11VAuto", "39420"));
    }
    // Two days under the therapy in slot [slot], through the writer, read back.
    std::vector<STRDailyRecord> nights(int slot) {
        writeAll(as11_ / "AS11" / "settings-2000-01-01.as11set", settingsRecord(kNoonEst - 3'600'000, slot));
        Bytes spool = summaryDay(0);
        append(spool, summaryDay(1));
        EXPECT_TRUE(keepSummary(as11_.string(), "2026-03-01", spool));
        const auto w = writeStrFromSummaries(as11_.string(), layouts_.string());
        EXPECT_TRUE(w.written) << w.why;
        return parse(as11_ / "STR.edf");
    }
};

TEST_F(BluetoothActiveTherapyTest, TheHistoryNamesEachDaysTherapy) {
    writeAll(as11_ / "AS11" / "settings-2000-01-01.as11set", settingsRecord(kNoonEst - 3'600'000, 5));
    Bytes spool = summaryDay(0);
    ASSERT_TRUE(keepSummary(as11_.string(), "2026-03-01", spool));
    const auto t = bluetoothTherapies(as11_.string());
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t.begin()->first, kMarch1);
    EXPECT_EQ(t.begin()->second, cpapdash::parser::ResMedTherapy::Asv);
}

TEST_F(BluetoothActiveTherapyTest, AnAsvNightKeepsOnlyAsvsPressures) {
    auto days = nights(5);
    ASSERT_EQ(days.size(), 2u);
    EXPECT_EQ(days[0].mode, -1);               // ASV's STR Mode code is unseen: never written
    EXPECT_TRUE(days[0].bl_ipap.has_value());  // 7.5.2: S's beside ASV's
    keepActiveTherapyAt(days, as11_.string(), readIdentification(as11_.string()));
    for (const auto& d : days) {
        EXPECT_DOUBLE_EQ(d.asv_epap.value_or(-1), 8.0);
        EXPECT_DOUBLE_EQ(d.bl_epap.value_or(-1), 8.0);
        EXPECT_DOUBLE_EQ(d.asv_min_ps.value_or(-1), 2.0);
        EXPECT_DOUBLE_EQ(d.asv_max_ps.value_or(-1), 9.0);
        EXPECT_DOUBLE_EQ(d.asv_start_press.value_or(-1), 4.5);
        EXPECT_FALSE(d.bl_ipap || d.bl_max_ipap || d.bl_min_epap || d.bl_ps || d.asvauto_min_epap ||
                     d.asvauto_max_epap);
    }
}

TEST_F(BluetoothActiveTherapyTest, AnAsvAutoNightKeepsOnlyAsvAutosPressures) {
    auto days = nights(6);
    keepActiveTherapyAt(days, as11_.string(), readIdentification(as11_.string()));
    for (const auto& d : days) {
        EXPECT_DOUBLE_EQ(d.bl_min_epap.value_or(-1), 5.5);
        EXPECT_DOUBLE_EQ(d.asvauto_min_epap.value_or(-1), 5.5);
        EXPECT_DOUBLE_EQ(d.asvauto_max_epap.value_or(-1), 11.0);
        EXPECT_DOUBLE_EQ(d.asv_min_ps.value_or(-1), 3.5);
        EXPECT_DOUBLE_EQ(d.asv_max_ps.value_or(-1), 12.0);
        EXPECT_DOUBLE_EQ(d.asv_start_press.value_or(-1), 4.0);
        EXPECT_FALSE(d.bl_ipap || d.bl_epap || d.bl_max_ipap || d.bl_ps || d.asv_epap);
    }
}

TEST_F(BluetoothActiveTherapyTest, AnSTNightKeepsOnlySTsPressures) {
    auto days = nights(2);
    keepActiveTherapyAt(days, as11_.string(), readIdentification(as11_.string()));
    for (const auto& d : days) {
        EXPECT_DOUBLE_EQ(d.bl_ipap.value_or(-1), 12.0);
        EXPECT_DOUBLE_EQ(d.bl_epap.value_or(-1), 6.0);
        EXPECT_FALSE(d.bl_max_ipap || d.bl_min_epap || d.bl_ps || d.asv_epap || d.asv_min_ps ||
                     d.asvauto_min_epap);
    }
}

TEST_F(BluetoothActiveTherapyTest, ATimedNightKeepsOnlyTimedsPressures) {
    auto days = nights(3);
    keepActiveTherapyAt(days, as11_.string(), readIdentification(as11_.string()));
    for (const auto& d : days) {
        EXPECT_DOUBLE_EQ(d.bl_ipap.value_or(-1), 14.0);
        EXPECT_DOUBLE_EQ(d.bl_epap.value_or(-1), 7.0);
        EXPECT_FALSE(d.bl_max_ipap || d.bl_min_epap || d.bl_ps || d.asv_epap || d.asv_min_ps ||
                     d.asvauto_min_epap);
    }
}

// S and VAuto were right before (their Mode is written); they stay right.
TEST_F(BluetoothActiveTherapyTest, AnSNightAndAVAutoNightStayTheirOwn) {
    auto s = nights(4);
    keepActiveTherapyAt(s, as11_.string(), readIdentification(as11_.string()));
    EXPECT_DOUBLE_EQ(s[0].bl_ipap.value_or(-1), 10.0);
    EXPECT_FALSE(s[0].asv_epap || s[0].bl_max_ipap);

    fs::remove(as11_ / "STR.edf");
    auto va = nights(9);
    keepActiveTherapyAt(va, as11_.string(), readIdentification(as11_.string()));
    EXPECT_DOUBLE_EQ(va[0].bl_max_ipap.value_or(-1), 18.0);
    EXPECT_FALSE(va[0].bl_ipap || va[0].asv_epap);
}

// The settings file applied after the history wins the day (the writer's
// rule), and names no therapy here: the day is not taken from the history.
TEST_F(BluetoothActiveTherapyTest, ADayTheSettingsFileWonIsNotTakenFromTheHistory) {
    writeAll(as11_ / "AS11" / "settings-2000-01-01.as11set", settingsRecord(kNoonEst - 3'600'000, 5));
    writeText(as11_ / "SETTINGS" / "CurrentSettings.json",
              R"({"FlowGenerator":{"SettingProfiles":{"Attributes":{"AppliedDateTime":"2026-03-01T17:30:00.000Z"},)"
              R"("ActiveProfiles":{"TherapyProfile":"SpontProfile"},"TherapyProfiles":{"SpontProfile":)"
              R"({"TherapyMode":"Spont","TargetInspiratoryPressure":10.0}},)"
              R"("FeatureProfiles":{"TimeZoneFeature":{"TimeZoneOffset":"-05:00"}}}}})");
    ASSERT_TRUE(keepSummary(as11_.string(), "2026-03-01", summaryDay(0)));
    EXPECT_TRUE(bluetoothTherapies(as11_.string()).empty());
}
