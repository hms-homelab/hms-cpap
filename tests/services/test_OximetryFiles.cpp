// SDD-103: ring recordings are saved as oximetry files.
//
// What each stored recording writes to <data_dir>/oximetry/: the CSV the ring's
// app exports (the parser's writeO2RingCsv, byte for byte), the ring's own file
// beside it when the recording came off the ring as one, and nothing at all
// with the setting off, for a live session, or for an Apple Watch's readings.
// Also: storing again rewrites the same files, a name never leaves the folder,
// the real upload store sites write, and "Write past recordings" writes every
// stored recording once and again to the same bytes. The store sites are
// checked by source, so a new one fails here until it calls the writer.
//
// Every value is made up; no real night, no real account.

#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "services/OximetryFiles.h"
#include "services/OximetryImport.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"

#include <cpapdash/parser/O2RingSParser.h>
#include <cpapdash/parser/OximetryCsv.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

namespace fs = std::filesystem;
namespace of = hms_cpap::oximetry_files;
using hms_cpap::IDatabase;
using hms_cpap::SQLiteDatabase;
using hms_cpap::kOximetryDeviceId;
using hms_cpap::kOximetrySourceAppleWatch;
using hms_cpap::kOximetrySourceGarmin;
using hms_cpap::kOximetrySourceRing;
using hms_cpap::kOximetrySourceUpload;

namespace {

fs::path sourceDir() { return fs::path(__FILE__).parent_path().parent_path().parent_path(); }

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::chrono::system_clock::time_point utc(int y, int mo, int d, int h, int mi, int s) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    return std::chrono::system_clock::from_time_t(timegm_utc(&tm));
}

/// A recording of [n] samples, one every 4 seconds from [start].
cpapdash::parser::OximetrySession makeSession(const std::string& filename,
                                              std::chrono::system_clock::time_point start, int n) {
    cpapdash::parser::OximetrySession s;
    s.filename = filename;
    s.start_time = start;
    s.sample_interval = 4;
    for (int i = 0; i < n; ++i) {
        cpapdash::parser::OximetrySample smp{};
        smp.timestamp = start + std::chrono::seconds(4 * i);
        smp.spo2 = static_cast<uint8_t>(95 - i % 3);
        smp.heart_rate = static_cast<uint8_t>(60 + i % 5);
        smp.motion = static_cast<uint8_t>(i % 2);
        smp.invalid_flag = 0;
        s.samples.push_back(smp);
    }
    if (n) s.end_time = s.samples.back().timestamp;
    return s;
}

/// A synthetic Wellue .vld (the layout test_OximetryImport.cpp builds), which
/// the shared parser reads: 2026-09-12 at [hour]:30:00, one sample every 4 s.
std::string vld(int records = 5, int hour = 22) {
    std::vector<uint8_t> d(40 + 5 * records, 0);
    auto u32 = [&](size_t off, uint32_t v) {
        for (int i = 0; i < 4; ++i) d[off + i] = static_cast<uint8_t>(v >> (8 * i));
    };
    d[0] = 3;
    d[2] = 0xEA; d[3] = 0x07;
    d[4] = 9; d[5] = 12; d[6] = static_cast<uint8_t>(hour); d[7] = 30; d[8] = 0;
    u32(9, static_cast<uint32_t>(d.size()));
    u32(13, static_cast<uint32_t>(records * 4));
    d[22] = 4;
    for (int i = 0; i < records; ++i) {
        d[40 + 5 * i] = static_cast<uint8_t>(95 - i);
        d[40 + 5 * i + 1] = 70;
    }
    return std::string(d.begin(), d.end());
}

/// A finished O2Ring-S recording (the layout test_OximetryImport.cpp builds).
std::string o2s(int records = 5) {
    std::string d("\x01\x03\x00\x00\x00\x00\x00\x00\x04\x00", 10);
    for (int i = 0; i < records; ++i) {
        d.push_back(static_cast<char>(96 - i));
        d.push_back(static_cast<char>(62));
        d.push_back('\0');
    }
    std::string t(48, '\0');
    t[4] = '\x48'; t[5] = '\x12'; t[6] = '\x5a'; t[7] = '\xda';
    return d + t;
}

class OximetryFilesTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto tag = std::to_string(::getpid()) + "_" +
                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        dir_ = fs::temp_directory_path() / ("hms_oxi_files_" + tag);
        archive_ = dir_ / "archive";
        root_ = of::rootFor(dir_.string());
        fs::create_directories(dir_);
        of::setRoot(root_.string());
        of::setEnabled(true);
    }
    void TearDown() override {
        of::setEnabled(false);
        of::setRoot("");
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    /// The file names in the folder, sorted; empty when there is no folder.
    std::vector<std::string> names() const {
        std::vector<std::string> out;
        std::error_code ec;
        if (!fs::is_directory(root_, ec)) return out;
        for (const auto& e : fs::directory_iterator(root_))
            if (e.is_regular_file()) out.push_back(e.path().filename().string());
        std::sort(out.begin(), out.end());
        return out;
    }

    /// name -> bytes for every file in the folder.
    std::map<std::string, std::string> contents() const {
        std::map<std::string, std::string> out;
        for (const auto& n : names()) out[n] = readFile(root_ / n);
        return out;
    }

    /// The CSV's name without ".csv", the stem the ring's own copy shares.
    static std::string stemOf(const std::string& csv) { return csv.substr(0, csv.size() - 4); }

    fs::path dir_;
    fs::path archive_;
    fs::path root_;
};

const IDatabase::OximetryOrigin kRing{kOximetrySourceRing, "O2Ring"};
const IDatabase::OximetryOrigin kUpload{kOximetrySourceUpload, "Wellue export"};
const IDatabase::OximetryOrigin kGarmin{kOximetrySourceGarmin, "Forerunner"};
const IDatabase::OximetryOrigin kWatch{kOximetrySourceAppleWatch, ""};

}  // namespace

// ── what is written ──────────────────────────────────────────────────────────

TEST_F(OximetryFilesTest, TheCsvIsNamedFromTheStartAndIsTheRingsOwnCsvBytes) {
    const auto row = makeSession("20261218210000.vld", utc(2026, 12, 18, 21, 0, 0), 5);
    EXPECT_EQ(of::csvName(row), "O2Ring_20261218210000.csv");
    const std::string csv = of::stored(row, kUpload, "");
    ASSERT_EQ(csv, "O2Ring_20261218210000.csv");
    EXPECT_EQ(readFile(root_ / csv), cpapdash::parser::writeO2RingCsv(row))
        << "byte-identical to the writer SleepHQ and CpapDash Desktop use";
}

TEST_F(OximetryFilesTest, ARingRecordingWritesItsCsvAndItsOwnFileBesideIt) {
    const auto row = makeSession("20261218210000.vld", utc(2026, 12, 18, 21, 0, 0), 5);
    const std::string raw = vld(5);
    const std::string csv = of::stored(row, kRing, raw);
    ASSERT_FALSE(csv.empty());
    EXPECT_TRUE(std::regex_match(csv, std::regex(R"(O2Ring_\d{14}\.csv)")));
    const std::string own = stemOf(csv) + ".vld";
    EXPECT_EQ(names(), (std::vector<std::string>{csv, own}));   // sorted
    EXPECT_EQ(readFile(root_ / csv), cpapdash::parser::writeO2RingCsv(row));
    EXPECT_EQ(readFile(root_ / own), raw) << "the ring's own file, byte for byte";
}

TEST_F(OximetryFilesTest, AnO2RingSFileIsKeptAsAnO2s) {
    // The O2Ring-S names its recording by its start, with no extension.
    const auto row = makeSession("20261218210000", utc(2026, 12, 18, 21, 0, 0), 5);
    const std::string raw = o2s(5);
    const std::string csv = of::stored(row, kRing, raw);
    ASSERT_FALSE(csv.empty());
    const std::string own = stemOf(csv) + ".o2s";
    EXPECT_EQ(names(), (std::vector<std::string>{csv, own}));   // sorted
    EXPECT_EQ(readFile(root_ / own), raw);
}

TEST_F(OximetryFilesTest, AnUploadedCsvAndAGarminNightAreWrittenAsTheCsvOnly) {
    for (const auto& origin : {kUpload, kGarmin}) {
        fs::remove_all(root_);
        const auto row = makeSession("night", utc(2026, 12, 18, 21, 0, 0), 4);
        const std::string csv = of::stored(row, origin, "");
        ASSERT_EQ(csv, "O2Ring_20261218210000.csv") << origin.source;
        EXPECT_EQ(names(), (std::vector<std::string>{csv})) << origin.source << ": no ring file to copy";
        EXPECT_EQ(readFile(root_ / csv), cpapdash::parser::writeO2RingCsv(row));
    }
}

TEST_F(OximetryFilesTest, AWatchNightAndALiveSessionWriteNothing) {
    EXPECT_EQ(of::stored(makeSession("watch-night", utc(2026, 12, 18, 21, 0, 0), 4), kWatch, ""), "");
    EXPECT_EQ(of::stored(makeSession("live_20261218.vld", utc(2026, 12, 18, 21, 0, 0), 4), kRing, ""), "");
    EXPECT_EQ(of::stored(makeSession("empty", utc(2026, 12, 18, 21, 0, 0), 0), kRing, ""), "");
    EXPECT_FALSE(fs::exists(root_)) << "not even the folder is made for them";
}

// ── the switch and the folder ────────────────────────────────────────────────

TEST_F(OximetryFilesTest, SettingOffWritesNothing) {
    of::setEnabled(false);
    const auto row = makeSession("20261218210000.vld", utc(2026, 12, 18, 21, 0, 0), 5);
    EXPECT_EQ(of::stored(row, kRing, vld(5)), "");
    EXPECT_FALSE(fs::exists(root_));
}

TEST_F(OximetryFilesTest, WithNoFolderNothingIsWritten) {
    of::setRoot("");
    EXPECT_EQ(of::stored(makeSession("x.vld", utc(2026, 12, 18, 21, 0, 0), 3), kRing, vld(3)), "");
}

TEST_F(OximetryFilesTest, TheFolderIsOximetryUnderTheDataDirectory) {
    EXPECT_EQ(of::rootFor("/config"), (fs::path("/config") / "oximetry").string());
}

// ── storing again, and names ─────────────────────────────────────────────────

TEST_F(OximetryFilesTest, StoringAgainRewritesTheSameFilesWhenTheRecordingGrew) {
    const auto start = utc(2026, 12, 18, 21, 0, 0);
    const std::string csv = of::stored(makeSession("20261218210000.vld", start, 3), kRing, vld(3));
    const std::string before = readFile(root_ / csv);
    const auto grown = makeSession("20261218210000.vld", start, 6);
    EXPECT_EQ(of::stored(grown, kRing, vld(6)), csv) << "the same name, so the same files";
    EXPECT_EQ(names().size(), 2u) << "no second copy";
    EXPECT_NE(readFile(root_ / csv), before);
    EXPECT_EQ(readFile(root_ / csv), cpapdash::parser::writeO2RingCsv(grown));
}

TEST_F(OximetryFilesTest, ANameFromTheSenderNeverLeavesTheFolder) {
    // The ring's own copy is named from the start, never from the filename a
    // sender gives, so a hostile name writes nothing outside the folder.
    const auto row = makeSession("../../escape.vld", utc(2026, 12, 18, 21, 0, 0), 4);
    const std::string csv = of::stored(row, kUpload, vld(4));
    ASSERT_FALSE(csv.empty());
    EXPECT_FALSE(fs::exists(dir_ / "escape.vld"));
    EXPECT_FALSE(fs::exists(fs::path(dir_).parent_path() / "escape.vld"));
    for (const auto& n : names()) EXPECT_EQ(n.find('/'), std::string::npos) << n;
    EXPECT_EQ(names().size(), 2u);
}

// ── the real store sites, against a database ─────────────────────────────────

class OximetryFilesDbTest : public OximetryFilesTest {
protected:
    void SetUp() override {
        OximetryFilesTest::SetUp();
        db_path_ = (fs::temp_directory_path() / ("hms_oxi_files_db_" + std::to_string(::getpid()) + "_" +
                                                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                                                 ".db"))
                       .string();
        auto lite = std::make_unique<SQLiteDatabase>(db_path_);
        ASSERT_TRUE(lite->connect());
        db_ = std::move(lite);
    }
    void TearDown() override {
        db_.reset();
        std::error_code ec;
        fs::remove(db_path_, ec);
        OximetryFilesTest::TearDown();
    }
    std::string db_path_;
    std::unique_ptr<IDatabase> db_;
};

TEST_F(OximetryFilesDbTest, AnUploadedRingFileIsWrittenAsItsCsvAndItsOwnFile) {
    const auto r = hms_cpap::importVldFile(*db_, vld(5), "20260912223000.vld");
    ASSERT_TRUE(r.ok) << r.error;
    const auto all = names();
    ASSERT_EQ(all.size(), 2u);
    EXPECT_EQ(all[0], "O2Ring_20260912223000.csv");
    EXPECT_EQ(all[1], "O2Ring_20260912223000.vld") << "the upload's own file, kept under the CSV's stem";
}

TEST_F(OximetryFilesDbTest, AnUploadedCsvIsWrittenAsTheCsvOnly) {
    const std::string csv_text = cpapdash::parser::writeO2RingCsv(
        makeSession("night", utc(2026, 12, 18, 21, 0, 0), 6));
    const auto up = hms_cpap::importOximetryUpload(*db_, csv_text, "night.csv",
                                                    hms_cpap::uploadOrigin("", ""));
    ASSERT_FALSE(up.isMember("error")) << up.toStyledString();
    EXPECT_EQ(names(), (std::vector<std::string>{"O2Ring_20261218210000.csv"}));
}

// ── "Write past recordings" (SDD-103 D5) ─────────────────────────────────────

TEST_F(OximetryFilesDbTest, WritePastWritesEveryStoredRecordingOnceAndAgainTheSameBytes) {
    // A ring recording whose own file is kept in the archive's DATALOG.
    const std::string vld_name = "20260912223000.vld";
    const std::string raw = vld(5, 22);
    auto ring_session = cpapdash::parser::parseOximetryFile(reinterpret_cast<const uint8_t*>(raw.data()),
                                                            raw.size(), vld_name);
    ASSERT_TRUE(ring_session.has_value());
    ring_session->filename = vld_name;
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, *ring_session, kRing));
    fs::create_directories(archive_ / "DATALOG");
    std::ofstream(archive_ / "DATALOG" / vld_name, std::ios::binary) << raw;

    // An upload CSV and a Garmin night, on other nights.
    const auto up = makeSession("up-night", utc(2026, 12, 1, 20, 0, 0), 4);
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, up, kUpload));
    const auto gar = makeSession("garmin-1795006800000", utc(2026, 12, 10, 21, 0, 0), 3);
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, gar, kGarmin));

    // A watch's night, and a live session on a night of its own: neither is a
    // recording, so neither is written.
    const auto watch = makeSession("apple-night", utc(2026, 12, 15, 21, 0, 0), 3);
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, watch, kWatch));
    ASSERT_TRUE(db_->saveLiveOximetrySample(kOximetryDeviceId, utc(2026, 12, 20, 3, 0, 0), 96, 61, 0));

    const std::string archive = archive_.string();
    EXPECT_EQ(of::writePast(*db_, archive), 3);
    const auto first = contents();
    const std::set<std::string> want{"O2Ring_20260912223000.csv", "O2Ring_20260912223000.vld",
                                     of::csvName(up), of::csvName(gar)};
    const auto listed = names();   // one list: begin and end must come from the same vector
    EXPECT_EQ(std::set<std::string>(listed.begin(), listed.end()), want);
    EXPECT_EQ(first.at("O2Ring_20260912223000.vld"), raw) << "the ring's own file, from the archive";

    // Running it again changes nothing: the same files, the same bytes.
    EXPECT_EQ(of::writePast(*db_, archive), 3);
    EXPECT_EQ(contents(), first);
}

TEST_F(OximetryFilesDbTest, WritePastWithTheSettingOffWritesNothing) {
    const auto up = makeSession("up-night", utc(2026, 12, 1, 20, 0, 0), 4);
    ASSERT_TRUE(db_->saveOximetrySessionFrom(kOximetryDeviceId, up, kUpload));
    of::setEnabled(false);
    EXPECT_EQ(of::writePast(*db_, archive_.string()), 0);
    EXPECT_FALSE(fs::exists(root_));
}

// ── every store site calls the writer ────────────────────────────────────────

TEST(OximetryFilesSites, EveryRecordingStoreCallsTheFilesWriterAfterItsSave) {
    // The store sites that save a recording. Each must call the folder writer
    // within a few lines of the save, as the outbox test requires for its own.
    const std::vector<std::string> sites = {
        "src/services/OximetryService.cpp",   // the ring over Bluetooth
        "src/services/OximetryImport.cpp",    // .vld/.o2s upload, card-folder scan, CSV upload
        "src/services/GarminService.cpp",     // Garmin
    };
    const std::regex save(R"(saveOximetrySession(From)?\s*\()");
    const std::regex files(R"(oximetry_files::stored\s*\()");
    int saves = 0;
    std::set<std::string> found;
    for (const auto& rel : sites) {
        std::ifstream in(sourceDir() / rel);
        ASSERT_TRUE(in) << rel;
        std::vector<std::string> lines;
        for (std::string l; std::getline(in, l);) lines.push_back(l);
        for (size_t i = 0; i < lines.size(); ++i) {
            if (!std::regex_search(lines[i], save)) continue;
            ++saves;
            found.insert(rel);
            bool written = false;
            for (size_t j = i; j < std::min(lines.size(), i + 14); ++j)
                if (std::regex_search(lines[j], files)) written = true;
            EXPECT_TRUE(written) << rel << ":" << i + 1 << " saves a recording without the folder writer";
        }
    }
    EXPECT_EQ(found, std::set<std::string>(sites.begin(), sites.end()));
    EXPECT_EQ(saves, 4) << "the BLE pull, importVldFile (upload and scan), the CSV upload, Garmin";
}

TEST(OximetryFilesSites, WatchReadingsAndLiveSamplesNeverReachTheFolder) {
    // SDD-098: a watch's readings stay in the install's database; a live sample
    // is not a whole recording. Neither calls the folder writer.
    for (const char* rel : {"src/services/WatchStore.cpp", "src/services/BurstCollectorService.cpp"}) {
        std::ifstream in(sourceDir() / rel);
        ASSERT_TRUE(in) << rel;
        for (std::string l; std::getline(in, l);)
            EXPECT_EQ(l.find("oximetry_files::"), std::string::npos) << rel << " must not write the folder";
    }
}
