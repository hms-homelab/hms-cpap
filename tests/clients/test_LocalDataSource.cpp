//
// test_LocalDataSource.cpp: SDD-040, a local card root behind IDataSource.
//
// This is the half that lets the burst's second branch be deleted, so it is
// pinned against the contract the ez Share path already relies on: sizes in KB,
// date folders under DATALOG, a range that appends from an offset, and the two
// answers that make the no-op rule possible (filesAreInPlace/rootPath).
//
#include <gtest/gtest.h>

#include "clients/LocalDataSource.h"
#include "services/SessionDiscoveryService.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

class LocalDataSourceTest : public ::testing::Test {
protected:
    fs::path root;

    void SetUp() override {
        root = fs::temp_directory_path() / ("hms_lds_" + std::to_string(::getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "DATALOG" / "20260328");
        fs::create_directories(root / "DATALOG" / "20260329");
        fs::create_directories(root / "SETTINGS");
        write(root / "DATALOG" / "20260328" / "20260328_220000_BRP.edf", 3 * 1024);
        write(root / "DATALOG" / "20260328" / "20260328_220000_CSL.edf", 800);   // under 1 KB
        write(root / "DATALOG" / "20260329" / "20260329_213000_BRP.edf", 2 * 1024);
        write(root / "STR.edf", 5 * 1024);
        write(root / "SETTINGS" / "SET1.tgt", 64);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    static void write(const fs::path& p, size_t bytes, char fill = 'a') {
        std::ofstream o(p, std::ios::binary);
        o << std::string(bytes, fill);
    }

};

}  // namespace

TEST_F(LocalDataSourceTest, ItSaysItsFilesAreAlreadyWhereTheArchiveWouldPutThem) {
    LocalDataSource src(root.string());
    // SDD-040 D1: this is what lets the cycle skip staging, the archive mirror
    // and the residual walk for a local source instead of copying a user's card
    // onto itself.
    EXPECT_TRUE(src.filesAreInPlace());
    EXPECT_EQ(src.rootPath(), root.string());
    EXPECT_TRUE(src.supportsRange());
}

// Ticket 129: one cycle serves every transport (SDD-040), so the shared
// discovery line asks the source what to call it. Hardcoded, it told a local
// user it was reading an ez Share and sent them looking for HTTP calls.
TEST_F(LocalDataSourceTest, ItNamesItselfForTheLog) {
    LocalDataSource src(root.string());
    EXPECT_EQ(src.sourceName(), "the local folder");
    EXPECT_EQ(EzShareClient().sourceName(), "ez Share");
}

TEST_F(LocalDataSourceTest, DateFoldersComeFromDatalogSortedAndNothingElseDoes) {
    LocalDataSource src(root.string());
    const auto folders = src.listDateFolders();
    ASSERT_EQ(folders.size(), 2u);
    EXPECT_EQ(folders[0], "20260328");
    EXPECT_EQ(folders[1], "20260329");   // SETTINGS and STR.edf are not nights
}

TEST_F(LocalDataSourceTest, FilesAreListedWithKilobyteSizesLikeTheCard) {
    LocalDataSource src(root.string());
    const auto files = src.listFiles("20260328");
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files[0].name, "20260328_220000_BRP.edf");
    EXPECT_EQ(files[0].size_kb, 3);
    EXPECT_FALSE(files[0].is_dir);
    // Under a kilobyte reads as 0, exactly as an ez Share listing reports it.
    EXPECT_EQ(files[1].name, "20260328_220000_CSL.edf");
    EXPECT_EQ(files[1].size_kb, 0);
}

// SDD-056 D2 (b): the exact size rides beside the KB, so a file this folder is
// still being written into (a Sleep Bridge's rebuilt night) counts as changed
// when it grew by less than a KB; in KB alone the night read as stopped.
TEST_F(LocalDataSourceTest, FilesAreListedWithTheirExactSizeToo) {
    LocalDataSource src(root.string());
    const auto files = src.listFiles("20260328");
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files[0].size_bytes, std::filesystem::file_size(root / "DATALOG/20260328" / files[0].name));
    EXPECT_GE(files[0].size_bytes, static_cast<uint64_t>(files[0].size_kb) * 1024);
    EXPECT_GT(files[1].size_bytes, 0u);   // under a KB, but not nothing
    for (const auto& e : src.listDir(""))
        if (e.name == "STR.edf") EXPECT_EQ(e.size_bytes, std::filesystem::file_size(root / "STR.edf"));
}

TEST_F(LocalDataSourceTest, AnUnknownFolderIsEmptyNotAnError) {
    LocalDataSource src(root.string());
    EXPECT_TRUE(src.listFiles("20991231").empty());
    EXPECT_TRUE(LocalDataSource((root / "nope").string()).listDateFolders().empty());
}

TEST_F(LocalDataSourceTest, TheCardRootAndItsSubdirectoriesWalkLikeACard) {
    LocalDataSource src(root.string());
    const auto at_root = src.listDir("");      // SDD-002: "" is the card root
    bool saw_str = false, saw_settings_dir = false;
    for (const auto& e : at_root) {
        if (e.name == "STR.edf") { saw_str = true; EXPECT_EQ(e.size_kb, 5); }
        if (e.name == "SETTINGS") saw_settings_dir = e.is_dir;
    }
    EXPECT_TRUE(saw_str);
    EXPECT_TRUE(saw_settings_dir);

    const auto in_settings = src.listDir("SETTINGS");
    ASSERT_EQ(in_settings.size(), 1u);
    EXPECT_EQ(in_settings[0].name, "SET1.tgt");
}

TEST_F(LocalDataSourceTest, AFileIsReadOutWhereverTheCallerAsksForIt) {
    LocalDataSource src(root.string());
    const auto dest = root.parent_path() / ("hms_lds_out_" + std::to_string(::getpid()) + ".edf");
    fs::remove(dest);

    EXPECT_TRUE(src.downloadFile("20260329", "20260329_213000_BRP.edf", dest.string()));
    EXPECT_EQ(fs::file_size(dest), 2u * 1024);

    EXPECT_TRUE(src.downloadRootFile("STR.edf", dest.string()));
    EXPECT_EQ(fs::file_size(dest), 5u * 1024);

    EXPECT_TRUE(src.downloadByPath("SETTINGS\\SET1.tgt", dest.string()));
    EXPECT_EQ(fs::file_size(dest), 64u);

    EXPECT_FALSE(src.downloadFile("20260329", "missing.edf", dest.string()));
    fs::remove(dest);
}

TEST_F(LocalDataSourceTest, CopyingAFileOntoItselfLeavesItAlone) {
    // The cycle will not ask (filesAreInPlace), but a caller that does must not
    // truncate the user's own card.
    LocalDataSource src(root.string());
    const auto self = root / "DATALOG" / "20260329" / "20260329_213000_BRP.edf";
    EXPECT_TRUE(src.downloadFile("20260329", "20260329_213000_BRP.edf", self.string()));
    EXPECT_EQ(fs::file_size(self), 2u * 1024);
}

// SDD-040: the whole point of this class is that ONE cycle can serve every
// transport. That is only true if the same folder groups into the same sessions
// whether it is read as a card or as a directory, so the two paths are compared
// on the same bytes. estimateCheckpointEnd() widens a checkpoint to its
// modification time, which is why listFiles() carries one.
TEST_F(LocalDataSourceTest, TheSameFolderGroupsTheSameWayThroughEitherPath) {
    const std::string datalog = (root / "DATALOG").string();

    LocalDataSource src(root.string());
    SessionDiscoveryService via_source(src);

    const auto through_the_interface = via_source.groupSessionsInFolder("20260328");
    const auto through_the_filesystem =
        SessionDiscoveryService::groupLocalFolder(datalog + "/20260328", "20260328");

    ASSERT_EQ(through_the_interface.size(), through_the_filesystem.size())
        << "a folder must resolve to the same number of nights on either path";
    for (size_t i = 0; i < through_the_interface.size(); ++i) {
        const auto& a = through_the_interface[i];
        const auto& b = through_the_filesystem[i];
        EXPECT_EQ(a.session_prefix, b.session_prefix);
        EXPECT_EQ(a.date_folder, b.date_folder);
        EXPECT_EQ(a.brp_files, b.brp_files);
        EXPECT_EQ(a.pld_files, b.pld_files);
        EXPECT_EQ(a.sad_files, b.sad_files);
        EXPECT_EQ(a.csl_files, b.csl_files);
        EXPECT_EQ(a.eve_files, b.eve_files);
        EXPECT_EQ(a.session_start, b.session_start);
    }
}

// ── a Sleep Bridge's rebuilt card: its files' stamps are ours ───────────────

namespace {

/// An EDF with `records` records of `record_secs` seconds, two signals of 25
/// and 1 samples a record (52 bytes a record), no real data.
void writeEdf(const fs::path& p, int records, int record_secs = 60) {
    const int ns = 2;
    std::string h(256 + ns * 256, ' ');
    auto put = [&h](std::size_t at, const std::string& v) { h.replace(at, v.size(), v); };
    put(0, "0");
    put(184, std::to_string(256 + ns * 256));
    put(236, "-1");   // a file still being written does not count its records
    put(244, std::to_string(record_secs));
    put(252, std::to_string(ns));
    put(256 + ns * 216, "25");
    put(256 + ns * 216 + 8, "1");
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << h << std::string(static_cast<std::size_t>(records) * 52, '\0');
}

}  // namespace

TEST_F(LocalDataSourceTest, AnEdfsLengthIsReadFromItsRecordsAndItsSize) {
    const fs::path p = root / "a.edf";
    writeEdf(p, 181);
    EXPECT_EQ(LocalDataSource::edfContentSeconds(p.string()), 181 * 60);
    writeEdf(p, 3, 2);
    EXPECT_EQ(LocalDataSource::edfContentSeconds(p.string()), 6);
    writeEdf(p, 0);
    EXPECT_EQ(LocalDataSource::edfContentSeconds(p.string()), 0);

    write(root / "junk.edf", 4096);
    EXPECT_EQ(LocalDataSource::edfContentSeconds((root / "junk.edf").string()), -1);
    write(root / "short.edf", 100);
    EXPECT_EQ(LocalDataSource::edfContentSeconds((root / "short.edf").string()), -1);
    EXPECT_EQ(LocalDataSource::edfContentSeconds((root / "none.edf").string()), -1);
}

TEST_F(LocalDataSourceTest, OnlyABridgesFilesSayTheirStampIsOurs) {
    const fs::path night = root / "DATALOG" / "20260328";
    writeEdf(night / "20260328_230000_PLD.edf", 5);
    std::error_code ec;
    for (const auto& e : LocalDataSource::listFolder(night.string(), ec))
        EXPECT_FALSE(e.stamp_is_ours) << e.name << ": a card's own folder";

    fs::create_directories(root / "batches");   // what makes it a bridge's
    bool seen = false;
    for (const auto& e : LocalDataSource::listFolder(night.string(), ec)) {
        EXPECT_TRUE(e.stamp_is_ours) << e.name;
        if (e.name == "20260328_230000_PLD.edf") {
            seen = true;
            EXPECT_EQ(e.content_seconds, 300);
        }
        if (e.name == "20260328_220000_BRP.edf") EXPECT_EQ(e.content_seconds, -1) << "not an EDF";
    }
    EXPECT_TRUE(seen);
}

TEST_F(LocalDataSourceTest, ABridgesRewrittenEveningTestIsNotGroupedWithTheNight) {
    // A two-minute test at 17:45 and the night from 21:51, as the machine
    // wrote them. The rebuild wrote the test's files again hours later.
    const fs::path night = root / "DATALOG" / "20261208";
    writeEdf(night / "20261208_174517_BRP.edf", 2);
    writeEdf(night / "20261208_174518_PLD.edf", 2);
    writeEdf(night / "20261208_215143_BRP.edf", 181);
    writeEdf(night / "20261208_215144_PLD.edf", 400);
    // Stamps inside the day after each file's start, as a rewrite's are.
    for (const auto& e : fs::directory_iterator(night)) {
        std::tm tm{};
        tm.tm_year = 2026 - 1900; tm.tm_mon = 11; tm.tm_mday = 9; tm.tm_hour = 0; tm.tm_min = 52;
        const std::time_t t = std::mktime(&tm);
        fs::last_write_time(e.path(), fs::file_time_type::clock::now() +
                                          (std::chrono::system_clock::from_time_t(t) -
                                           std::chrono::system_clock::now()));
    }

    // A card's own folder: the stamp is the machine's, and it says the test's
    // files were written until 00:52, so the two are one stretch.
    auto groups = SessionDiscoveryService::groupLocalFolder(night.string(), "20261208");
    ASSERT_EQ(groups.size(), 1u);

    // A bridge's: the stamp is ours, the records say two minutes.
    fs::create_directories(root / "batches");
    groups = SessionDiscoveryService::groupLocalFolder(night.string(), "20261208");
    ASSERT_EQ(groups.size(), 2u);
    EXPECT_EQ(groups[0].session_prefix, "20261208_174517");
    EXPECT_EQ(groups[0].brp_files.size(), 1u);
    EXPECT_EQ(groups[1].session_prefix, "20261208_215143");
    EXPECT_EQ(groups[1].pld_files.size(), 1u);
}

TEST_F(LocalDataSourceTest, ABridgesNightWithAShortBreakStaysOneSession) {
    // Three hours, off for ten minutes, on again: the PLD's records carry the
    // first stretch to 01:00, so the 01:10 files are the same session.
    const fs::path night = root / "DATALOG" / "20261208";
    writeEdf(night / "20261208_220000_BRP.edf", 180);
    writeEdf(night / "20261208_220001_PLD.edf", 180);
    writeEdf(night / "20261209_011000_BRP.edf", 60);
    writeEdf(night / "20261209_011001_PLD.edf", 60);
    fs::create_directories(root / "batches");
    const auto groups = SessionDiscoveryService::groupLocalFolder(night.string(), "20261208");
    ASSERT_EQ(groups.size(), 1u);
    EXPECT_EQ(groups[0].brp_files.size(), 2u);
}

TEST_F(LocalDataSourceTest, ARangeAppendsFromTheOffsetAndEofIsNothingNew) {
    LocalDataSource src(root.string());
    const auto dest = root.parent_path() / ("hms_lds_range_" + std::to_string(::getpid()) + ".edf");
    fs::remove(dest);

    // The collector's shape: it holds the first bytes and asks for the rest.
    write(dest, 1024, 'a');
    size_t got = 0;
    ASSERT_TRUE(src.downloadFileRange("20260329", "20260329_213000_BRP.edf",
                                      dest.string(), 1024, got));
    EXPECT_EQ(got, 1024u);
    EXPECT_EQ(fs::file_size(dest), 2u * 1024);

    // From byte 0 the local copy is REPLACED, not appended to. Pinned against
    // EzShareClient, which opens with trunc for a zero offset: a LocalDataSource
    // that always appended would double the file.
    got = 0;
    ASSERT_TRUE(src.downloadFileRange("20260329", "20260329_213000_BRP.edf",
                                      dest.string(), 0, got));
    EXPECT_EQ(got, 2u * 1024);
    EXPECT_EQ(fs::file_size(dest), 2u * 1024);

    // At EOF: true, nothing appended. That is what the collector reads as
    // "unchanged", the signal a night settles on.
    got = 12345;
    ASSERT_TRUE(src.downloadFileRange("20260329", "20260329_213000_BRP.edf",
                                      dest.string(), 2 * 1024, got));
    EXPECT_EQ(got, 0u);
    EXPECT_EQ(fs::file_size(dest), 2u * 1024);

    fs::remove(dest);
}
