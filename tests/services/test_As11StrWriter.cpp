#include <gtest/gtest.h>

#include "parsers/CpapdashBridge.h"
#include "services/AirSense11Pull.h"
#include "services/As11NightWriter.h"
#include "services/As11StrWriter.h"
#include "services/StrLayouts.h"
#include "utils/MachineZone.h"

#include <cpapdash/parser/AirSense11Summary.h>
#include <cpapdash/parser/EDFWriter.h>
#include <cpapdash/parser/WallClock.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace hms_cpap;
namespace fs = std::filesystem;

// SDD-057, the STR decision of 2026-10-31: an STR.edf already in the folder
// (a card copy, or earlier nights) is appended to, never rewritten. Every value
// here is made up; no real night, no real machine.

namespace {

using Bytes = std::vector<uint8_t>;
constexpr const char* kSerial = "23000000001";
constexpr uint64_t kDay = 86'400'000ULL;
// 2026-03-01 at the machine's noon, UTC-5.
constexpr uint64_t kNoonEst = 1'772'366'400'000ULL + 5 * 3'600'000ULL;
constexpr int64_t kMarch1 = 20513;   // days since 1970-01-01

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

// One Summary day: usage minutes and an AHI in hundredths.
Bytes summaryDay(int day_index, int usage, int ahi_x100 = 150) {
    const uint64_t start_ms = kNoonEst + static_cast<uint64_t>(day_index) * kDay;
    Bytes rec;
    append(rec, fieldVarint(2, start_ms));
    append(rec, fieldVarint(3, start_ms + kDay));
    append(rec, fieldVarint(5, static_cast<uint64_t>(usage)));
    Bytes sess;
    if (usage) {
        Bytes s;
        append(s, fieldVarint(1, start_ms + 36'000'000));
        append(s, fieldVarint(2, static_cast<uint64_t>(usage)));
        append(sess, fieldBytes(1, s));
    }
    append(rec, fieldBytes(6, sess));
    append(rec, fieldVarint(7, static_cast<uint64_t>(ahi_x100)));
    append(rec, fieldVarint(39, usage ? 1 : 0));
    return fieldBytes(2, rec);
}

struct Sig { const char* label; int dmin, dmax; double pmin, pmax; int spr; };

// A small STR layout: an EDF header with no records, as a layout file is.
Bytes layout(const std::vector<Sig>& sigs) {
    const size_t ns = sigs.size();
    std::string h(256 + 256 * ns, ' ');
    auto put = [&](size_t at, size_t w, const std::string& v) { h.replace(at, std::min(w, v.size()), v.substr(0, w)); };
    put(0, 8, "0");
    put(8, 80, "X X X X");
    put(168, 8, "01.01.00");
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

const std::vector<Sig> kSigs = {
    {"Date", 0, 24836, 0, 24836, 1},       {"MaskOn", 0, 1440, 0, 1440, 10},
    {"MaskOff", 0, 1440, 0, 1440, 10},     {"MaskEvents", 0, 255, 0, 255, 1},
    {"Duration", 0, 1440, 0, 1440, 1},     {"Mode", 0, 15, 0, 15, 1},
    {"S.A.MinPress", 0, 200, 0, 20, 1},    {"AHI", 0, 32767, 0, 32.767, 1},
    {"Crc16", -32768, 32767, -32768, 32767, 1},
};
constexpr size_t kRecBytes = 2 * (1 + 10 + 10 + 1 + 1 + 1 + 1 + 1 + 1);

Bytes readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
void writeAll(const fs::path& p, const Bytes& b) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(b.data()), b.size());
}
std::string field(const Bytes& b, size_t at, size_t w) { return std::string(b.begin() + at, b.begin() + at + w); }
Bytes record(const Bytes& file, size_t header, size_t i) {
    return Bytes(file.begin() + header + i * kRecBytes, file.begin() + header + (i + 1) * kRecBytes);
}
int16_t sample(const Bytes& rec, size_t at) { return static_cast<int16_t>(rec[at] | (rec[at + 1] << 8)); }

// A card's STR of this machine: `n` days from 1 March, each the machine's own
// record with a Mode, a minimum pressure and a distinct AHI, as a card
// carries what the Summary never does.
Bytes cardStr(int n) {
    Bytes h = layout(kSigs);
    auto put = [&](size_t at, size_t w, const std::string& v) {
        for (size_t i = 0; i < w; i++) h[at + i] = i < v.size() ? static_cast<uint8_t>(v[i]) : ' ';
    };
    put(88, 80, cpapdash::parser::resmedRecordingField({2026, 3, 1, 12, 0, 0}, kSerial, 36, 1));
    put(168, 8, "01.03.26");
    put(236, 8, std::to_string(n));
    Bytes out = h;
    for (int i = 0; i < n; i++) {
        cpapdash::parser::STRDayValues v;
        v.values = {{"Mode", 1}, {"S.A.MinPress", 7.4}, {"AHI", 1.0 + i * 0.1}, {"Duration", 400 + i}};
        v.sessions = {{600, 1000 + i}};
        const auto rec = cpapdash::parser::writeResMedSTRRecord(h.data(), h.size(), {}, kMarch1 + i, v);
        out.insert(out.end(), rec.begin(), rec.end());
    }
    return out;
}

class StrAppend : public ::testing::Test {
protected:
    fs::path dir_, root_, layouts_, str_;
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("as11_str_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        root_ = dir_ / "as11" / kSerial;
        layouts_ = dir_ / "layouts";
        str_ = root_ / "STR.edf";
        fs::create_directories(root_);
        fs::create_directories(layouts_);
        writeAll(layouts_ / "39420.edfh", layout(kSigs));
        ASSERT_TRUE(writeIdentification(root_.string(),
            R"({"IdentificationProfiles":{"Product":{"SerialNumber":"23000000001","ProductCode":"39420"},"Software":{"PlatformIdentifier":"36","VariantIdentifier":"1"}}})"));
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    StrResult run() { return writeStrFromSummaries(root_.string(), layouts_.string()); }
    void summary(const std::string& from, const std::vector<Bytes>& days) {
        Bytes spool;
        for (const auto& d : days) append(spool, d);
        ASSERT_TRUE(keepSummary(root_.string(), from, spool));
    }
};

} // namespace

TEST_F(StrAppend, ANewNightIsAppendedAndEveryOldRecordStaysByteForByte) {
    const Bytes before = cardStr(15);
    writeAll(str_, before);
    const size_t header = before.size() - 15 * kRecBytes;

    // The sixteenth day, 16 March, from the Summary.
    summary("2026-03-14", {summaryDay(15, 420, 230)});
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    EXPECT_FALSE(r.created);
    EXPECT_EQ(r.appended, 1);
    EXPECT_EQ(r.replaced, 0);
    EXPECT_EQ(r.total, 16);

    const Bytes after = readAll(str_);
    ASSERT_EQ(after.size(), header + 16 * kRecBytes);
    EXPECT_EQ(std::atol(field(after, 236, 8).c_str()), 16);
    // The header is the card's but for the count.
    for (size_t i = 0; i < header; i++)
        if (i < 236 || i >= 244) ASSERT_EQ(after[i], before[i]) << "header byte " << i;
    // The fifteen records the card wrote are untouched.
    EXPECT_TRUE(std::equal(before.begin() + header, before.end(), after.begin() + header));
    // The new record is the Summary's day: its Date, usage and AHI; the
    // settings the Summary never carries stay -1.
    const Bytes rec = record(after, header, 15);
    EXPECT_EQ(sample(rec, 0), kMarch1 + 15);
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1)), 420);                 // Duration
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1 + 1)), -1);              // Mode
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1 + 1 + 1)), -1);          // S.A.MinPress
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1 + 1 + 1 + 1)), 2300);    // AHI 2.30
}

TEST_F(StrAppend, TheLastDayIsRewrittenInPlaceOnTheCardsOwnRecord) {
    const Bytes before = cardStr(15);
    writeAll(str_, before);
    const size_t header = before.size() - 15 * kRecBytes;

    // The Summary revises the card's last day, 15 March: more usage, another AHI.
    summary("2026-03-13", {summaryDay(14, 455, 310)});
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    EXPECT_EQ(r.replaced, 1);
    EXPECT_EQ(r.appended, 0);
    EXPECT_EQ(r.total, 15);

    const Bytes after = readAll(str_);
    ASSERT_EQ(after.size(), before.size());
    EXPECT_EQ(std::atol(field(after, 236, 8).c_str()), 15);
    EXPECT_TRUE(std::equal(before.begin(), before.begin() + header + 14 * kRecBytes, after.begin()));
    const Bytes rec = record(after, header, 14);
    EXPECT_EQ(sample(rec, 0), kMarch1 + 14);
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1)), 455);                 // Duration, revised
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1 + 1)), 1);               // Mode, the card's, kept
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1 + 1 + 1)), 74);          // S.A.MinPress 7.4, kept
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1 + 1 + 1 + 1)), 3100);    // AHI 3.10, revised

    // Run again with the same Summary: nothing to do, nothing changes.
    const auto again = run();
    EXPECT_FALSE(again.written);
    EXPECT_EQ(readAll(str_), after);
}

TEST_F(StrAppend, ADayTheMachineDidNotReportIsADayOffRecordSoTheIndexStaysTheDate) {
    writeAll(str_, cardStr(15));
    // 18 March, with 16 and 17 unreported.
    summary("2026-03-16", {summaryDay(17, 300)});
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    EXPECT_EQ(r.appended, 3);
    EXPECT_EQ(r.total, 18);
    const Bytes after = readAll(str_);
    const size_t header = after.size() - 18 * kRecBytes;
    for (int i = 15; i < 18; i++) EXPECT_EQ(sample(record(after, header, i), 0), kMarch1 + i) << i;
    EXPECT_EQ(sample(record(after, header, 15), 2 * (1 + 10 + 10 + 1)), -1);    // day off
    EXPECT_EQ(sample(record(after, header, 17), 2 * (1 + 10 + 10 + 1)), 300);
}

TEST_F(StrAppend, SeveralNightsInARowAppendInOrderAndSurviveAReread) {
    writeAll(str_, cardStr(15));
    for (int i = 15; i < 20; i++) {
        summary("2026-03-" + std::to_string(i - 1), {summaryDay(i - 1, 400 + i), summaryDay(i, 400 + i)});
        const auto r = run();
        ASSERT_TRUE(r.written) << i << ": " << r.why;
        EXPECT_EQ(r.appended, 1) << i;
        EXPECT_EQ(r.total, i + 1) << i;
    }
    const Bytes after = readAll(str_);
    const auto h = readStrHeader(after);
    ASSERT_TRUE(h.ok);
    EXPECT_EQ(h.records, 20);
    EXPECT_EQ(h.first_day, kMarch1);
    EXPECT_EQ(after.size(), h.header_bytes + 20 * kRecBytes);
}

TEST_F(StrAppend, ADayOlderThanTheFileIsLeftAloneAndCounted) {
    const Bytes before = cardStr(15);
    writeAll(str_, before);
    summary("2026-03-01", {summaryDay(2, 999), summaryDay(5, 999)});
    const auto r = run();
    EXPECT_FALSE(r.written);
    EXPECT_EQ(r.skipped, 2);
    EXPECT_EQ(readAll(str_), before);
}

TEST_F(StrAppend, AnotherMachinesStrIsNeverAppendedTo) {
    Bytes other = cardStr(3);
    const std::string rec = cpapdash::parser::resmedRecordingField({2026, 3, 1, 12, 0, 0}, "23000000999", 36, 1);
    for (size_t i = 0; i < 80; i++) other[88 + i] = i < rec.size() ? static_cast<uint8_t>(rec[i]) : ' ';
    writeAll(str_, other);
    summary("2026-03-03", {summaryDay(5, 300)});
    const auto r = run();
    EXPECT_FALSE(r.written);
    EXPECT_NE(r.why.find("another machine"), std::string::npos) << r.why;
    EXPECT_EQ(readAll(str_), other);
}

TEST_F(StrAppend, AFileWhoseSignalsDifferFromTheLayoutIsReportedNotRewritten) {
    const Bytes before = cardStr(15);
    writeAll(str_, before);
    // The layout for this product code names other signals.
    std::vector<Sig> other = kSigs;
    other.push_back({"S.RampTime", 0, 45, 0, 45, 1});
    writeAll(layouts_ / "39420.edfh", layout(other));
    summary("2026-03-14", {summaryDay(15, 420)});
    const auto r = run();
    EXPECT_FALSE(r.written);
    EXPECT_NE(r.why.find("differ"), std::string::npos) << r.why;
    EXPECT_EQ(readAll(str_), before);
}

TEST_F(StrAppend, WithNoStrOneIsCreatedFromTheLayoutAndThenAppendedTo) {
    summary("2026-03-01", {summaryDay(0, 420), summaryDay(2, 380)});
    const auto made = run();
    ASSERT_TRUE(made.written) << made.why;
    EXPECT_TRUE(made.created);
    EXPECT_EQ(made.total, 3);
    const Bytes first = readAll(str_);
    EXPECT_EQ(field(first, 168, 8), "01.03.26");
    EXPECT_NE(field(first, 88, 80).find("SRN=23000000001"), std::string::npos);

    summary("2026-03-02", {summaryDay(2, 385), summaryDay(3, 410)});
    const auto more = run();
    ASSERT_TRUE(more.written) << more.why;
    EXPECT_FALSE(more.created);
    EXPECT_EQ(more.replaced, 1);
    EXPECT_EQ(more.appended, 1);
    EXPECT_EQ(more.total, 4);
    const Bytes second = readAll(str_);
    EXPECT_EQ(second.size(), first.size() + kRecBytes);
    EXPECT_EQ(std::atol(field(second, 236, 8).c_str()), 4);
}

// Two Summary files with the very same write time: the later-dated name wins
// a day both carry, whatever order the directory lists them in.
TEST_F(StrAppend, SummariesWithOneWriteTimeAreOrderedByName) {
    summary("2026-03-01", {summaryDay(0, 420), summaryDay(2, 380)});
    ASSERT_TRUE(run().written);
    summary("2026-03-02", {summaryDay(2, 385), summaryDay(3, 410)});
    const auto stamp = fs::last_write_time(root_ / "AS11" / "summary-2026-03-01.as11");
    fs::last_write_time(root_ / "AS11" / "summary-2026-03-02.as11", stamp);
    const auto more = run();
    ASSERT_TRUE(more.written) << more.why;
    EXPECT_EQ(more.replaced, 1);   // 3 March took the later file's 385, not the earlier 380
    EXPECT_EQ(more.appended, 1);
}

TEST_F(StrAppend, ATornTailPastTheCountIsOverwrittenByTheNextAppend) {
    Bytes torn = cardStr(15);
    torn.insert(torn.end(), kRecBytes / 2, 0x7F);   // a write that died before its count
    writeAll(str_, torn);
    summary("2026-03-14", {summaryDay(15, 420)});
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    const Bytes after = readAll(str_);
    const auto h = readStrHeader(after);
    EXPECT_EQ(h.records, 16);
    EXPECT_EQ(after.size(), h.header_bytes + 16 * kRecBytes);
}

// ── the built-in layouts ──

TEST(StrLayouts, EveryBuiltInLayoutIsAWholeAnonymousStrHeader) {
    size_t n = 0;
    const auto* all = builtinStrLayouts(&n);
    ASSERT_GE(n, 8u);
    std::vector<int> codes;
    for (size_t i = 0; i < n; i++) {
        const Bytes b(all[i].bytes, all[i].bytes + all[i].size);
        const auto h = readStrHeader(b);
        ASSERT_TRUE(h.ok) << all[i].product_code;
        EXPECT_EQ(h.header_bytes, b.size()) << all[i].product_code;
        EXPECT_EQ(h.records, 0) << all[i].product_code;
        EXPECT_TRUE(h.recording.empty()) << all[i].product_code << ": " << h.recording;
        EXPECT_EQ(field(b, 8, 7), "X X X X") << all[i].product_code;
        EXPECT_NE(std::find(h.labels.begin(), h.labels.end(), "Date"), h.labels.end());
        EXPECT_NE(std::find(h.labels.begin(), h.labels.end(), "MaskOn"), h.labels.end());
        EXPECT_NE(std::find(h.labels.begin(), h.labels.end(), "AHI"), h.labels.end());
        EXPECT_NE(std::find(h.labels.begin(), h.labels.end(), "Crc16"), h.labels.end());
        codes.push_back(all[i].product_code);
    }
    // 39478: AirCurve 11 ASV (issue #217).
    for (int code : {39420, 39478, 39485, 39488, 39494, 39517, 39520, 39523, 39532})
        EXPECT_NE(std::find(codes.begin(), codes.end(), code), codes.end()) << code;
    // An owner's own file wins over the built-in one; a code nobody has is empty.
    EXPECT_EQ(strLayoutFor(39420, "/nonexistent/dir").size(), all[0].size);
    EXPECT_TRUE(strLayoutFor(1, "/nonexistent/dir").empty());
}

TEST(StrLayouts, ABuiltInLayoutLaysASummaryDayOutAsTheCardWould) {
    const fs::path dir = fs::temp_directory_path() /
        ("as11_builtin_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path root = dir / "as11" / kSerial;
    fs::create_directories(root);
    ASSERT_TRUE(writeIdentification(root.string(),
        R"({"IdentificationProfiles":{"Product":{"SerialNumber":"23000000001","ProductCode":"39420"},"Software":{"PlatformIdentifier":"36","VariantIdentifier":"1"}}})"));
    Bytes spool;
    append(spool, summaryDay(0, 420, 150));
    ASSERT_TRUE(keepSummary(root.string(), "2026-03-01", spool));
    const auto r = writeStrFromSummaries(root.string(), (dir / "no-layouts").string());
    ASSERT_TRUE(r.written) << r.why;
    const Bytes str = readAll(root / "STR.edf");
    const auto h = readStrHeader(str);
    ASSERT_TRUE(h.ok);
    EXPECT_EQ(h.records, 1);
    EXPECT_EQ(h.labels.size(), 78u);
    EXPECT_EQ(h.record_bytes, 232u);
    EXPECT_EQ(str.size(), h.header_bytes + 232);
    EXPECT_NE(h.recording.find("SRN=23000000001"), std::string::npos);
    EXPECT_NE(h.recording.find("MID=36"), std::string::npos);
    fs::remove_all(dir);
}

// ── the settings (Mode and the S.* fields), from SETTINGS/CurrentSettings.json ──

namespace {

// A machine's SettingProfiles as a card's file holds them: made-up pressures,
// applied at 17:00:10 UTC on 3 March, which is noon on the machine's clock at
// UTC-5, so the sleep day of 3 March.
std::string settingsFile(double min_press, const char* mode = "AutoSet",
                         const char* applied = "2026-03-03T17:00:10.000Z") {
    return std::string(R"({"FlowGenerator":{"SettingProfiles":{"Attributes":{"AppliedDateTime":")") + applied +
           R"("},"ActiveProfiles":{"TherapyProfile":"AutoSetProfile"},"TherapyProfiles":{"AutoSetProfile":{"TherapyMode":")" +
           mode + R"(","MaxPressure":15.0,"MinPressure":)" + std::to_string(min_press) +
           R"(,"StartPressure":4.0}},"FeatureProfiles":{"TimeZoneFeature":{"TimeZoneOffset":"-05:00"}}}}})";
}

void putSettings(const fs::path& root, const std::string& text) {
    writeAll(root / "SETTINGS" / "CurrentSettings.json", Bytes(text.begin(), text.end()));
}

constexpr size_t kModeAt = 2 * (1 + 10 + 10 + 1 + 1);        // byte offsets in a record
constexpr size_t kMinPressAt = 2 * (1 + 10 + 10 + 1 + 1 + 1);

}  // namespace

TEST_F(StrAppend, SettingsAreWrittenOnTheDaysFromTheDayTheyWereApplied) {
    putSettings(root_, settingsFile(8.0));
    // 1 to 4 March; the settings were applied on the 3rd.
    summary("2026-03-01", {summaryDay(0, 400), summaryDay(1, 410), summaryDay(2, 420), summaryDay(3, 430)});
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    ASSERT_TRUE(r.created);
    const Bytes after = readAll(str_);
    const size_t header = after.size() - 4 * kRecBytes;
    for (size_t i : {0u, 1u}) {   // before they were applied: not written
        EXPECT_EQ(sample(record(after, header, i), kModeAt), -1) << "day " << i;
        EXPECT_EQ(sample(record(after, header, i), kMinPressAt), -1) << "day " << i;
    }
    for (size_t i : {2u, 3u}) {
        EXPECT_EQ(sample(record(after, header, i), kModeAt), 1) << "day " << i;          // AutoSet
        EXPECT_EQ(sample(record(after, header, i), kMinPressAt), 80) << "day " << i;     // 8.0 cmH2O
    }
}

// The settings reach the database as a card's do: the Summary's days (no
// settings) take them from the STR this writer laid out, read back by the
// card's own STR parser. A day before the settings were applied keeps none.
TEST_F(StrAppend, ABluetoothDayAndACardDayOfTheSameNightReadTheSameSettings) {
    putSettings(root_, settingsFile(8.0));
    const std::vector<Bytes> days = {summaryDay(0, 400), summaryDay(1, 410), summaryDay(2, 420), summaryDay(3, 430)};
    summary("2026-03-01", days);
    ASSERT_TRUE(run().written);

    Bytes spool;
    for (const auto& d : days) append(spool, d);
    using cpapdash::parser::AirSense11SummaryParser;
    auto bluetooth = AirSense11SummaryParser::toStrRecords(AirSense11SummaryParser::parse(spool.data(), spool.size()),
                                                           "cpap_test");
    ASSERT_EQ(bluetooth.size(), 4u);
    // As the pull holds them (SDD-074 D4): the Summary's instants as labels on
    // the machine's clock, and the card's STR read as labels.
    AirSense11Pull::onMachineClock(bluetooth, "cpap_test");
    cpapdash::parser::WallClockLabels labels;
    const auto card = EDFParser::parseSTRFile(str_.string(), "cpap_test");
    ASSERT_EQ(card.size(), 4u);

    EXPECT_EQ(AirSense11Pull::withStrSettings(bluetooth, card), 2);
    for (size_t i : {0u, 1u}) {   // 1 and 2 March: before the settings were applied
        EXPECT_EQ(bluetooth[i].mode, 0) << "day " << i;
        EXPECT_EQ(bluetooth[i].family, STRDailyRecord::Family::Unknown) << "day " << i;
    }
    for (size_t i : {2u, 3u}) {   // 3 and 4 March: as the card parser reads them
        EXPECT_EQ(bluetooth[i].mode, 1) << "day " << i;   // AutoSet
        EXPECT_EQ(bluetooth[i].mode, card[i].mode);
        EXPECT_EQ(bluetooth[i].epr_level, card[i].epr_level);
        EXPECT_EQ(bluetooth[i].pressure_setting, card[i].pressure_setting);
        EXPECT_EQ(bluetooth[i].max_pressure, card[i].max_pressure);
        EXPECT_EQ(bluetooth[i].min_pressure, card[i].min_pressure);
        EXPECT_EQ(bluetooth[i].family, card[i].family);
    }
}

TEST_F(StrAppend, ANewDayIsAppendedWithTheSettings) {
    writeAll(str_, cardStr(15));
    const size_t header = readAll(str_).size() - 15 * kRecBytes;
    putSettings(root_, settingsFile(9.0));
    summary("2026-03-14", {summaryDay(15, 420)});
    ASSERT_TRUE(run().written);
    const Bytes rec = record(readAll(str_), header, 15);
    EXPECT_EQ(sample(rec, kModeAt), 1);
    EXPECT_EQ(sample(rec, kMinPressAt), 90);
}

TEST_F(StrAppend, ACardsOwnRecordOfTheLastDayKeepsItsSettings) {
    // The card wrote 15 March with Mode 1 and a minimum of 7.4; today's file says 8.
    const Bytes before = cardStr(15);
    writeAll(str_, before);
    const size_t header = before.size() - 15 * kRecBytes;
    putSettings(root_, settingsFile(8.0, "AutoSet", "2026-03-01T17:00:10.000Z"));
    summary("2026-03-13", {summaryDay(14, 455, 310)});
    ASSERT_TRUE(run().written);
    const Bytes rec = record(readAll(str_), header, 14);
    EXPECT_EQ(sample(rec, 2 * (1 + 10 + 10 + 1)), 455);   // the Summary's usage went in
    EXPECT_EQ(sample(rec, kMinPressAt), 74);              // the card's 7.4, not today's 8
}

TEST_F(StrAppend, ALastDayWithNoModeGetsTheSettingsOnceTheyAreKnown) {
    // The night is written first with no settings file (as before this
    // existed), then the machine's settings are read and the day is revised.
    summary("2026-03-01", {summaryDay(0, 400), summaryDay(1, 410)});
    ASSERT_TRUE(run().created);
    Bytes file = readAll(str_);
    const size_t header = file.size() - 2 * kRecBytes;
    EXPECT_EQ(sample(record(file, header, 1), kModeAt), -1);

    putSettings(root_, settingsFile(8.0, "AutoSet", "2026-03-01T17:00:10.000Z"));
    summary("2026-03-02", {summaryDay(1, 415)});   // the machine revised its day
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    EXPECT_EQ(r.replaced, 1);
    file = readAll(str_);
    EXPECT_EQ(sample(record(file, header, 1), kModeAt), 1);
    EXPECT_EQ(sample(record(file, header, 1), kMinPressAt), 80);
    EXPECT_EQ(sample(record(file, header, 0), kModeAt), -1);   // an earlier day is left as it was
}

TEST_F(StrAppend, NoSettingsFileLeavesTheSettingsUnsetAndADayOffGetsNone) {
    summary("2026-03-01", {summaryDay(0, 400)});
    ASSERT_TRUE(run().created);
    Bytes file = readAll(str_);
    EXPECT_EQ(sample(record(file, file.size() - kRecBytes, 0), kModeAt), -1);

    // With settings, a day without usage is still the machine's day-off record.
    fs::remove(str_);
    putSettings(root_, settingsFile(8.0, "AutoSet", "2026-03-01T17:00:10.000Z"));
    summary("2026-03-01", {summaryDay(0, 400), summaryDay(1, 0)});
    ASSERT_TRUE(run().created);
    file = readAll(str_);
    const size_t header = file.size() - 2 * kRecBytes;
    EXPECT_EQ(sample(record(file, header, 0), kModeAt), 1);
    EXPECT_EQ(sample(record(file, header, 1), kModeAt), -1);
}

// ── the settings history a mule pulls (AS11/settings-<from>.as11set) ──
//
// A mule pulls the machine's settings history spool, not its SettingProfiles.
// It used to be kept and never read, so an AirCurve read by a mule had Mode -1
// and no bi-level settings. Each day now takes the record in force when it
// ended, as CpapDash reads the same spool.

namespace {

// A layout with an AirCurve's bi-level fields.
const std::vector<Sig> kBiLevelSigs = {
    {"Date", 0, 24836, 0, 24836, 1},       {"MaskOn", 0, 1440, 0, 1440, 10},
    {"MaskOff", 0, 1440, 0, 1440, 10},     {"MaskEvents", 0, 255, 0, 255, 1},
    {"Duration", 0, 1440, 0, 1440, 1},     {"Mode", 0, 15, 0, 15, 1},
    {"S.VA.MinEPAP", 0, 200, 0, 20, 1},    {"S.S.IPAP", 0, 200, 0, 20, 1},
    {"AHI", 0, 32767, 0, 32.767, 1},       {"Crc16", -32768, 32767, -32768, 32767, 1},
};
constexpr size_t kBlRecBytes = 2 * (1 + 10 + 10 + 1 + 1 + 1 + 1 + 1 + 1 + 1);
constexpr size_t kBlModeAt = 2 * (1 + 10 + 10 + 1 + 1);
constexpr size_t kVaMinEpapAt = kBlModeAt + 2;
constexpr size_t kSIpapAt = kBlModeAt + 4;

// One settings record: applied at `applied_ms`, the active profile's STR code
// `active`, a CPAP profile in slot 3, Spont (mode 4) in slot 4 with its IPAP,
// VAuto (mode 7) in slot 9 with its minimum EPAP. Pressures in hundredths.
Bytes settingsRecord(uint64_t applied_ms, int active, int s_ipap_x100, int va_min_epap_x100) {
    Bytes attrs = fieldVarint(1, applied_ms);
    Bytes act = fieldVarint(1, static_cast<uint64_t>(active));
    Bytes cpap = fieldVarint(1, 1);
    append(cpap, fieldVarint(2, 1000));
    Bytes spont = fieldVarint(1, 4);
    append(spont, fieldVarint(3, static_cast<uint64_t>(s_ipap_x100)));
    Bytes vauto = fieldVarint(1, 7);
    append(vauto, fieldVarint(4, static_cast<uint64_t>(va_min_epap_x100)));
    Bytes profiles = fieldBytes(3, cpap);
    append(profiles, fieldBytes(4, spont));
    append(profiles, fieldBytes(9, vauto));
    Bytes rec = fieldBytes(1, attrs);
    append(rec, fieldBytes(2, act));
    append(rec, fieldBytes(3, profiles));
    return fieldBytes(3, rec);
}

}  // namespace

TEST_F(StrAppend, AMulesSettingsHistoryGivesEachDayTheSettingsInForceThatDay) {
    writeAll(layouts_ / "39420.edfh", layout(kBiLevelSigs));
    // VAuto from 1 March (EPAP 5.5), S from noon on 3 March (IPAP 9).
    Bytes spool = settingsRecord(kNoonEst - 3'600'000, 8, 800, 550);
    append(spool, settingsRecord(kNoonEst + 2 * kDay + 10'000, 4, 900, 550));
    writeAll(root_ / "AS11" / "settings-2000-01-01.as11set", spool);
    summary("2026-03-01", {summaryDay(0, 400), summaryDay(1, 410), summaryDay(2, 420)});

    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    const Bytes after = readAll(str_);
    const size_t header = after.size() - 3 * kBlRecBytes;
    auto at = [&](size_t day, size_t off) {
        return static_cast<int16_t>(after[header + day * kBlRecBytes + off] |
                                    (after[header + day * kBlRecBytes + off + 1] << 8));
    };
    for (size_t d : {0u, 1u}) {
        EXPECT_EQ(at(d, kBlModeAt), 8) << "day " << d;         // VAuto
        EXPECT_EQ(at(d, kVaMinEpapAt), 55) << "day " << d;     // 5.5 cmH2O
        EXPECT_EQ(at(d, kSIpapAt), 80) << "day " << d;
    }
    EXPECT_EQ(at(2, kBlModeAt), 4);                            // S from the 3rd
    EXPECT_EQ(at(2, kSIpapAt), 90);
}

// Both sources there: the one the machine applied later wins the day.
TEST_F(StrAppend, BetweenTheHistoryAndTheSettingsFileTheLaterAppliedWins) {
    writeAll(layouts_ / "39420.edfh", layout(kBiLevelSigs));
    writeAll(root_ / "AS11" / "settings-2000-01-01.as11set",
             settingsRecord(kNoonEst - 3'600'000, 8, 800, 550));
    // The SettingProfiles file applied on 2 March: S, IPAP 10.
    const std::string json = std::string(R"({"FlowGenerator":{"SettingProfiles":{"Attributes":{"AppliedDateTime":")") +
                             "2026-03-02T17:00:10.000Z" +
                             R"("},"ActiveProfiles":{"TherapyProfile":"SpontProfile"},"TherapyProfiles":{)"
                             R"("SpontProfile":{"TherapyMode":"Spont","TargetInspiratoryPressure":10.0}},)"
                             R"("FeatureProfiles":{"TimeZoneFeature":{"TimeZoneOffset":"-05:00"}}}}})";
    putSettings(root_, json);
    summary("2026-03-01", {summaryDay(0, 400), summaryDay(1, 410)});

    ASSERT_TRUE(run().written);
    const Bytes after = readAll(str_);
    const size_t header = after.size() - 2 * kBlRecBytes;
    auto at = [&](size_t day, size_t off) {
        return static_cast<int16_t>(after[header + day * kBlRecBytes + off] |
                                    (after[header + day * kBlRecBytes + off + 1] << 8));
    };
    EXPECT_EQ(at(0, kBlModeAt), 8);      // 1 March: only the history
    EXPECT_EQ(at(0, kSIpapAt), 80);
    EXPECT_EQ(at(1, kBlModeAt), 4);      // 2 March: the file, applied later
    EXPECT_EQ(at(1, kSIpapAt), 100);
}

// ── Ti and I:E ratio (SDD-086 P1, parser 12.6.0) ──
//
// Summary fields 26 (Ti, in milliseconds) and 27 (IERatio) are the STR's
// Ti.50/95/Max and IERatio.50/95/Max. Before the parser read them, an STR
// built from Bluetooth left both at -1.

namespace {

const std::vector<Sig> kTiSigs = {
    {"Date", 0, 24836, 0, 24836, 1},       {"MaskOn", 0, 1440, 0, 1440, 10},
    {"MaskOff", 0, 1440, 0, 1440, 10},     {"MaskEvents", 0, 255, 0, 255, 1},
    {"Duration", 0, 1440, 0, 1440, 1},
    {"Ti.50", 0, 1000, 0, 10, 1},          {"Ti.95", 0, 1000, 0, 10, 1},
    {"Ti.Max", 0, 1000, 0, 10, 1},
    {"IERatio.50", 0, 1000, 0, 100, 1},    {"IERatio.95", 0, 1000, 0, 100, 1},
    {"IERatio.Max", 0, 1000, 0, 100, 1},
    {"Crc16", -32768, 32767, -32768, 32767, 1},
};
constexpr size_t kTiRecBytes = 2 * (1 + 10 + 10 + 1 + 1 + 6 + 1);
constexpr size_t kTiAt = 2 * (1 + 10 + 10 + 1 + 1);   // Ti.50, then Ti.95, Ti.Max, IERatio.*

// A percentile message {2: 50th, 3: 95th, 4: max}.
Bytes percentiles(uint64_t p50, uint64_t p95, uint64_t max) {
    Bytes m = fieldVarint(2, p50);
    append(m, fieldVarint(3, p95));
    append(m, fieldVarint(4, max));
    return m;
}

// summaryDay() with fields 26 and 27 inside its day record.
Bytes summaryDayWithTi(int day_index, int usage) {
    const uint64_t start_ms = kNoonEst + static_cast<uint64_t>(day_index) * kDay;
    Bytes rec;
    append(rec, fieldVarint(2, start_ms));
    append(rec, fieldVarint(3, start_ms + kDay));
    append(rec, fieldVarint(5, static_cast<uint64_t>(usage)));
    Bytes s;
    append(s, fieldVarint(1, start_ms + 36'000'000));
    append(s, fieldVarint(2, static_cast<uint64_t>(usage)));
    Bytes sess;
    append(sess, fieldBytes(1, s));
    append(rec, fieldBytes(6, sess));
    append(rec, fieldVarint(7, 150));
    append(rec, fieldBytes(26, percentiles(1100, 1800, 2300)));   // Ti, ms
    append(rec, fieldBytes(27, percentiles(6400, 8200, 9600)));   // IERatio
    append(rec, fieldVarint(39, 1));
    return fieldBytes(2, rec);
}

}  // namespace

TEST_F(StrAppend, ABluetoothDayCarriesItsTiAndIERatio) {
    writeAll(layouts_ / "39420.edfh", layout(kTiSigs));
    summary("2026-03-01", {summaryDayWithTi(0, 420)});
    const auto r = run();
    ASSERT_TRUE(r.written) << r.why;
    const Bytes after = readAll(str_);
    ASSERT_GE(after.size(), kTiRecBytes);
    const Bytes rec(after.end() - static_cast<long>(kTiRecBytes), after.end());
    // Ti in seconds at 0.01 s per unit; IERatio at 0.1 per unit.
    EXPECT_EQ(sample(rec, kTiAt + 0), 110);     // 1.1 s
    EXPECT_EQ(sample(rec, kTiAt + 2), 180);     // 1.8 s
    EXPECT_EQ(sample(rec, kTiAt + 4), 230);     // 2.3 s
    EXPECT_EQ(sample(rec, kTiAt + 6), 640);     // 64.0
    EXPECT_EQ(sample(rec, kTiAt + 8), 820);     // 82.0
    EXPECT_EQ(sample(rec, kTiAt + 10), 960);    // 96.0
}

// A day without the fields (an AutoSet's) writes neither label: -1, as before.
TEST_F(StrAppend, ADayWithoutTiLeavesTiAndIERatioUnset) {
    writeAll(layouts_ / "39420.edfh", layout(kTiSigs));
    summary("2026-03-01", {summaryDay(0, 420)});
    ASSERT_TRUE(run().written);
    const Bytes after = readAll(str_);
    const Bytes rec(after.end() - static_cast<long>(kTiRecBytes), after.end());
    for (size_t i = 0; i < 6; i++) EXPECT_EQ(sample(rec, kTiAt + 2 * i), -1) << "label " << i;
}
