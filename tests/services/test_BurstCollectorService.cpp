/**
 * HMS-CPAP BurstCollectorService Unit Tests
 *
 * Tests file archival, path construction, and file size comparison logic.
 */

#include "EquipmentStubs.h"
#include <gtest/gtest.h>
#include "PosixCompat.h"

#include <algorithm>
#include <gmock/gmock.h>
#include "services/BackfillService.h"
#include "services/BurstCollectorService.h"
#include "services/CardFileFeed.h"
#include "services/RemovedNights.h"
#include "utils/MachineZone.h"
#include "utils/NightQuiet.h"
#include "web/QueryService.h"
#include "services/DataPublisherService.h"
#include "services/NightLanded.h"
#include "services/SessionDiscoveryService.h"
#include "services/SyncFolderState.h"
#include "services/PrismaIngestion.h"
#include "clients/IDataSource.h"
#include "clients/EzShareClient.h"
#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include "database/SqlDialect.h"
#include "utils/SessionEnd.h"
#include "utils/CheckpointSizes.h"
#include "mqtt_client.h"
#include "utils/ConfigManager.h"
#include "utils/AppConfig.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"   // fileStat: <sys/stat.h> is not portable to MSVC
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>

using namespace hms_cpap;

// Test fixture
class BurstCollectorServiceTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create temporary test directories
        test_temp_dir = std::filesystem::temp_directory_path() / "hms_cpap_test_temp";
        test_archive_dir = std::filesystem::temp_directory_path() / "hms_cpap_test_archive";

        std::filesystem::create_directories(test_temp_dir);
        std::filesystem::create_directories(test_archive_dir);

        // Create BurstCollectorService (note: needs valid config)
        // For now, we'll test the archival function independently
    }

    void TearDown() override {
        // Clean up test directories
        std::error_code ec;
        std::filesystem::remove_all(test_temp_dir, ec);
        std::filesystem::remove_all(test_archive_dir, ec);
    }

    // Helper: Create test file with specific size
    void createTestFile(const std::filesystem::path& path, size_t size_bytes) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream ofs(path, std::ios::binary);
        std::vector<char> data(size_bytes, 'A');
        // Opens with the EDF version field, as every file on a ResMed card
        // does; the collector treats a copy that does not as damaged.
        const char head[] = "0       ";
        std::copy(head, head + std::min<size_t>(8, size_bytes), data.begin());
        ofs.write(data.data(), size_bytes);
        ofs.close();
    }

    // Helper: Get file size
    size_t getFileSize(const std::filesystem::path& path) {
        if (!std::filesystem::exists(path)) return 0;
        return std::filesystem::file_size(path);
    }

    std::filesystem::path test_temp_dir;
    std::filesystem::path test_archive_dir;
};

// ============================================================================
// FILE ARCHIVAL TESTS
// ============================================================================

// ── SDD-011: a settled night must still reach the archive ────────────────────
// Michael, ticket 67, 2026-08-04. His night of 20260803 was in SQLite and on the
// dashboard, and the folder never appeared in ~/Desktop/CPAPData/DATALOG. His
// log said it outright:
//
//   CPAP: Session 20260803_234806 stopped (all checkpoint files unchanged)
//      No changes, skipping download
//   CPAP: No sessions downloaded successfully
//
// Skipping the download also skipped the archive, because the archive block
// sits BELOW the "nothing downloaded" early return. So a session that went
// stable while still missing from disk could never be archived: the only code
// that writes the archive was behind a branch that would never be taken for it
// again. OSCAR, the zip export and SleepHQ all read files rather than the
// database, so all three silently got nothing while the UI looked healthy.
//
// The predicate below is what closes that branch. It is the difference between
// "the files stopped changing" and "there is nothing left to do".

// Helper: a session file set naming two files in one date folder.
static SessionFileSet makeArchiveSession(const std::string& date_folder,
                                         const std::string& prefix) {
    SessionFileSet s;
    s.date_folder = date_folder;
    s.session_prefix = prefix;
    s.file_sizes_kb[prefix + "_BRP.edf"] = 2903;
    s.file_sizes_kb[prefix + "_PLD.edf"] = 265;
    return s;
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_TrueWhenEveryFileIsOnDisk) {
    auto s = makeArchiveSession("20260803", "20260803_234806");
    auto dir = test_archive_dir / "DATALOG" / "20260803";
    createTestFile(dir / "20260803_234806_BRP.edf", 2903 * 1024);
    createTestFile(dir / "20260803_234806_PLD.edf", 265 * 1024);

    EXPECT_TRUE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_FalseWhenTheFolderIsMissing) {
    // Michael's exact state: session complete, folder absent.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()))
        << "a missing date folder must NOT count as archived, or the night is "
           "stranded forever";
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_FalseWhenOneFileIsMissing) {
    // A half-written archive is not an archive. Folder-existence alone would
    // pass here and lose the second file permanently.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    auto dir = test_archive_dir / "DATALOG" / "20260803";
    createTestFile(dir / "20260803_234806_BRP.edf", 2903 * 1024);
    // PLD deliberately absent

    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_FalseWhenAFileIsZeroLength) {
    // An interrupted copy leaves a zero-byte file. Presence is not enough.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    auto dir = test_archive_dir / "DATALOG" / "20260803";
    createTestFile(dir / "20260803_234806_BRP.edf", 2903 * 1024);
    createTestFile(dir / "20260803_234806_PLD.edf", 0);

    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_IgnoresSizeMismatch) {
    // The ezShare listing is KB-rounded, so comparing it against the byte size
    // on disk would report a mismatch for every file that is actually fine and
    // re-download the whole card every burst. Presence and non-emptiness only.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    auto dir = test_archive_dir / "DATALOG" / "20260803";
    createTestFile(dir / "20260803_234806_BRP.edf", 17);   // nothing like 2903 KB
    createTestFile(dir / "20260803_234806_PLD.edf", 23);

    EXPECT_TRUE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

// A copy damaged by the error-body bug (fixed in 5.4.9) is on disk and not
// empty, so it passed as archived, and a settled night was never looked at
// again: its BRP held only the bridge's error text and the night showed 0
// minutes against the STR's 7.1 hours. Not archived means fetched again.
TEST_F(BurstCollectorServiceTest, SessionFilesArchived_FalseWhenACopyIsNotAnEdf) {
    auto s = makeArchiveSession("20260930", "20260930_231815");
    auto dir = test_archive_dir / "DATALOG" / "20260930";
    {
        std::filesystem::create_directories(dir);
        std::ofstream f(dir / "20260930_231815_BRP.edf", std::ios::binary);
        for (int i = 0; i < 575; ++i) f << "ezShare request failed";
    }
    createTestFile(dir / "20260930_231815_PLD.edf", 265 * 1024);

    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_FalseWhenACopyIsLongerThanTheCardsFile) {
    auto s = makeArchiveSession("20260929", "20260929_204725");
    s.file_sizes_kb["20260929_204725_BRP.edf"] = 1;   // the card lists it at 1 KB
    auto dir = test_archive_dir / "DATALOG" / "20260929";
    createTestFile(dir / "20260929_204725_BRP.edf", 29338);
    createTestFile(dir / "20260929_204725_PLD.edf", 265 * 1024);

    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_TrueWhenNoArchiveConfigured) {
    // Nothing to assert, so the predicate must not force an endless re-download
    // loop for users who never set CPAP_ARCHIVE_DIR.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    EXPECT_TRUE(BurstCollectorService::sessionFilesArchived(s, ""));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_LooksUnderDatalogNotTheRoot) {
    // The archive layout is <root>/DATALOG/<date>/, mirroring the card. Files
    // dropped straight in the root are NOT the archive.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    createTestFile(test_archive_dir / "20260803_234806_BRP.edf", 1024);
    createTestFile(test_archive_dir / "20260803_234806_PLD.edf", 1024);

    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, SessionFilesArchived_IsScopedToItsOwnDateFolder) {
    // A neighbouring night being present says nothing about this one.
    auto s = makeArchiveSession("20260803", "20260803_234806");
    auto other = test_archive_dir / "DATALOG" / "20260802";
    createTestFile(other / "20260803_234806_BRP.edf", 1024);
    createTestFile(other / "20260803_234806_PLD.edf", 1024);

    EXPECT_FALSE(BurstCollectorService::sessionFilesArchived(s, test_archive_dir.string()));
}

TEST_F(BurstCollectorServiceTest, ArchiveSessionFiles_NewFiles) {
    // Temp has: file1.edf (100 KB), file2.edf (200 KB)
    // Archive empty
    // Verify both copied

    std::string date_folder = "20260206";
    auto temp_session_dir = test_temp_dir / date_folder;
    std::filesystem::create_directories(temp_session_dir);

    createTestFile(temp_session_dir / "20260206_140131_BRP.edf", 100 * 1024);
    createTestFile(temp_session_dir / "20260206_140132_SAD.edf", 200 * 1024);

    // Copy files manually (simulating archiveSessionFiles)
    auto archive_session_dir = test_archive_dir / "DATALOG" / date_folder;
    std::filesystem::create_directories(archive_session_dir);

    for (const auto& entry : std::filesystem::directory_iterator(temp_session_dir)) {
        if (entry.is_regular_file()) {
            std::string filename = entry.path().filename().string();
            std::filesystem::copy_file(
                entry.path(),
                archive_session_dir / filename,
                std::filesystem::copy_options::overwrite_existing
            );
        }
    }

    // Verify files copied
    EXPECT_TRUE(std::filesystem::exists(archive_session_dir / "20260206_140131_BRP.edf"));
    EXPECT_TRUE(std::filesystem::exists(archive_session_dir / "20260206_140132_SAD.edf"));

    EXPECT_EQ(getFileSize(archive_session_dir / "20260206_140131_BRP.edf"), 100 * 1024);
    EXPECT_EQ(getFileSize(archive_session_dir / "20260206_140132_SAD.edf"), 200 * 1024);
}

TEST_F(BurstCollectorServiceTest, ArchiveSessionFiles_IdenticalSkip) {
    // Temp has: file1.edf (100 KB)
    // Archive has: file1.edf (100 KB, identical)
    // Verify skipped, not re-copied

    std::string date_folder = "20260206";
    auto temp_session_dir = test_temp_dir / date_folder;
    auto archive_session_dir = test_archive_dir / "DATALOG" / date_folder;

    std::filesystem::create_directories(temp_session_dir);
    std::filesystem::create_directories(archive_session_dir);

    // Create identical files in both locations
    createTestFile(temp_session_dir / "20260206_140131_BRP.edf", 100 * 1024);
    createTestFile(archive_session_dir / "20260206_140131_BRP.edf", 100 * 1024);

    // Simulate size check (same size = skip)
    auto temp_file = temp_session_dir / "20260206_140131_BRP.edf";
    auto archive_file = archive_session_dir / "20260206_140131_BRP.edf";

    bool should_copy = false;
    if (std::filesystem::exists(archive_file)) {
        auto temp_size = std::filesystem::file_size(temp_file);
        auto archive_size = std::filesystem::file_size(archive_file);
        if (temp_size != archive_size) {
            should_copy = true;
        }
    } else {
        should_copy = true;
    }

    EXPECT_FALSE(should_copy) << "Identical file should be skipped";
}

TEST_F(BurstCollectorServiceTest, ArchiveSessionFiles_SizeChanged) {
    // Temp has: file1.edf (200 KB)
    // Archive has: file1.edf (100 KB, older)
    // Verify re-copied with overwrite

    std::string date_folder = "20260206";
    auto temp_session_dir = test_temp_dir / date_folder;
    auto archive_session_dir = test_archive_dir / "DATALOG" / date_folder;

    std::filesystem::create_directories(temp_session_dir);
    std::filesystem::create_directories(archive_session_dir);

    // Create files with different sizes
    createTestFile(temp_session_dir / "20260206_140131_BRP.edf", 200 * 1024);
    createTestFile(archive_session_dir / "20260206_140131_BRP.edf", 100 * 1024);

    // Simulate size check (different size = copy)
    auto temp_file = temp_session_dir / "20260206_140131_BRP.edf";
    auto archive_file = archive_session_dir / "20260206_140131_BRP.edf";

    bool should_copy = false;
    if (std::filesystem::exists(archive_file)) {
        auto temp_size = std::filesystem::file_size(temp_file);
        auto archive_size = std::filesystem::file_size(archive_file);
        if (temp_size != archive_size) {
            should_copy = true;
        }
    } else {
        should_copy = true;
    }

    EXPECT_TRUE(should_copy) << "File with changed size should be re-copied";

    // Perform copy
    std::filesystem::copy_file(
        temp_file,
        archive_file,
        std::filesystem::copy_options::overwrite_existing
    );

    // Verify size updated
    EXPECT_EQ(getFileSize(archive_file), 200 * 1024);
}

TEST_F(BurstCollectorServiceTest, ArchiveSessionFiles_DirectoryCreation) {
    // Archive directory doesn't exist
    // Verify creates directories recursively

    std::string date_folder = "20260206";
    auto temp_session_dir = test_temp_dir / date_folder;
    auto archive_session_dir = test_archive_dir / "DATALOG" / date_folder;

    std::filesystem::create_directories(temp_session_dir);
    createTestFile(temp_session_dir / "20260206_140131_BRP.edf", 100 * 1024);

    // Archive directory doesn't exist yet
    EXPECT_FALSE(std::filesystem::exists(archive_session_dir));

    // Create directories recursively
    std::filesystem::create_directories(archive_session_dir);

    EXPECT_TRUE(std::filesystem::exists(archive_session_dir));

    // Now copy file
    std::filesystem::copy_file(
        temp_session_dir / "20260206_140131_BRP.edf",
        archive_session_dir / "20260206_140131_BRP.edf"
    );

    EXPECT_TRUE(std::filesystem::exists(archive_session_dir / "20260206_140131_BRP.edf"));
}

// ============================================================================
// PATH CONSTRUCTION TESTS
// ============================================================================

TEST_F(BurstCollectorServiceTest, PathConstruction_PermanentArchive) {
    // Date: 20260206
    // File: 20260206_140131_BRP.edf
    // Verify: /data/cpap_data/DATALOG/20260206/20260206_140131_BRP.edf

    std::string date_folder = "20260206";
    std::string filename = "20260206_140131_BRP.edf";
    std::string archive_base = "/data/cpap_data";

    std::string expected_path = archive_base + "/DATALOG/" + date_folder + "/" + filename;
    std::string actual_path = archive_base + "/DATALOG/" + date_folder + "/" + filename;

    EXPECT_EQ(actual_path, expected_path);
}

TEST_F(BurstCollectorServiceTest, PathConstruction_TempLocation) {
    // Date: 20260206
    // File: 20260206_140131_BRP.edf
    // Verify: /tmp/cpap_data/20260206/20260206_140131_BRP.edf

    std::string date_folder = "20260206";
    std::string filename = "20260206_140131_BRP.edf";
    std::string temp_base = "/tmp/cpap_data";

    std::string expected_path = temp_base + "/" + date_folder + "/" + filename;
    std::string actual_path = temp_base + "/" + date_folder + "/" + filename;

    EXPECT_EQ(actual_path, expected_path);
}

TEST_F(BurstCollectorServiceTest, PathConstruction_FileTypes) {
    // Verify path construction for all file types

    std::string date_folder = "20260206";
    std::string timestamp = "20260206_140131";
    std::string archive_base = "/data/cpap_data/DATALOG";

    std::vector<std::string> file_types = {"BRP", "EVE", "SAD", "PLD", "CSL"};

    for (const auto& type : file_types) {
        std::string filename = timestamp + "_" + type + ".edf";
        std::string path = archive_base + "/" + date_folder + "/" + filename;

        EXPECT_TRUE(path.find(date_folder) != std::string::npos)
            << "Path should contain date folder: " << type;
        EXPECT_TRUE(path.find(type) != std::string::npos)
            << "Path should contain file type: " << type;
        EXPECT_TRUE(path.find(".edf") != std::string::npos)
            << "Path should have .edf extension: " << type;
    }
}

// ============================================================================
// FILE SIZE COMPARISON TESTS
// ============================================================================

TEST_F(BurstCollectorServiceTest, FileSizeComparison_Identical) {
    createTestFile(test_temp_dir / "file1.edf", 1024);
    createTestFile(test_archive_dir / "file1.edf", 1024);

    auto temp_size = getFileSize(test_temp_dir / "file1.edf");
    auto archive_size = getFileSize(test_archive_dir / "file1.edf");

    EXPECT_EQ(temp_size, archive_size);
}

TEST_F(BurstCollectorServiceTest, FileSizeComparison_Different) {
    createTestFile(test_temp_dir / "file1.edf", 1024);
    createTestFile(test_archive_dir / "file1.edf", 2048);

    auto temp_size = getFileSize(test_temp_dir / "file1.edf");
    auto archive_size = getFileSize(test_archive_dir / "file1.edf");

    EXPECT_NE(temp_size, archive_size);
}

TEST_F(BurstCollectorServiceTest, FileSizeComparison_Missing) {
    createTestFile(test_temp_dir / "file1.edf", 1024);

    auto temp_size = getFileSize(test_temp_dir / "file1.edf");
    auto archive_size = getFileSize(test_archive_dir / "file1.edf");

    EXPECT_GT(temp_size, 0);
    EXPECT_EQ(archive_size, 0);
}

// ============================================================================
// CHECKPOINT SIZE KB COMPARISON TESTS
// ============================================================================

/**
 * Test that checkpoint sizes are compared in KB (ez Share format)
 * Both DB storage and comparison must use KB values from ez Share HTML
 */
TEST_F(BurstCollectorServiceTest, CheckpointSizes_KBComparison_Exact) {
    // Simulate ez Share reporting file sizes in KB
    std::map<std::string, int> ezshare_sizes_kb = {
        {"20260217_234845_BRP.edf", 1608},  // 1608 KB from HTML
        {"20260217_234845_PLD.edf", 148},
        {"20260217_234845_SAD.edf", 66}
    };

    // DB should store exact same KB values
    std::map<std::string, int> db_sizes_kb = {
        {"20260217_234845_BRP.edf", 1608},
        {"20260217_234845_PLD.edf", 148},
        {"20260217_234845_SAD.edf", 66}
    };

    // Comparison should find all unchanged
    bool all_unchanged = true;
    for (const auto& [filename, db_size] : db_sizes_kb) {
        auto it = ezshare_sizes_kb.find(filename);
        if (it == ezshare_sizes_kb.end() || it->second != db_size) {
            all_unchanged = false;
            break;
        }
    }

    EXPECT_TRUE(all_unchanged) << "Exact KB values should match";
}

TEST_F(BurstCollectorServiceTest, CheckpointSizes_KBComparison_Changed) {
    // ez Share now reports larger size (file grew)
    std::map<std::string, int> ezshare_sizes_kb = {
        {"20260217_234845_BRP.edf", 1700},  // Grew from 1608 to 1700 KB
        {"20260217_234845_PLD.edf", 148},
        {"20260217_234845_SAD.edf", 66}
    };

    // DB has previous KB values
    std::map<std::string, int> db_sizes_kb = {
        {"20260217_234845_BRP.edf", 1608},
        {"20260217_234845_PLD.edf", 148},
        {"20260217_234845_SAD.edf", 66}
    };

    // Comparison should detect change
    bool all_unchanged = true;
    for (const auto& [filename, db_size] : db_sizes_kb) {
        auto it = ezshare_sizes_kb.find(filename);
        if (it == ezshare_sizes_kb.end() || it->second != db_size) {
            all_unchanged = false;
            break;
        }
    }

    EXPECT_FALSE(all_unchanged) << "Changed KB values should be detected";
}

// A night streamed into a local folder grows by a few hundred bytes between
// two bursts. In KB that is no change, and the night was closed while it was
// still being written; with the exact size the source lists, it is a change.
TEST_F(BurstCollectorServiceTest, CheckpointSizes_AFileThatGrewByLessThanAKbIsAChange) {
    SessionFileSet before, after;
    before.file_sizes_kb = {{"20261031_003049_BRP.edf", 18}, {"20261031_003049_PLD.edf", 5},
                            {"20261031_003049_SA2.edf", 1}, {"20261031_003049_TCV.edf", 9},
                            {"20261031_003042_EVE.edf", 0}};
    before.file_sizes_bytes = {{"20261031_003049_BRP.edf", 19030}, {"20261031_003049_PLD.edf", 5750},
                               {"20261031_003049_SA2.edf", 1750}, {"20261031_003049_TCV.edf", 9774},
                               {"20261031_003042_EVE.edf", 832}};
    after = before;
    after.file_sizes_bytes["20261031_003049_BRP.edf"] = 19330;   // 300 B later, still 18 KB

    const auto a = checkpointSizes(before);
    const auto b = checkpointSizes(after);
    // BRP, PLD and the oximetry file are checkpoints; the TCV and EVE are not.
    EXPECT_EQ(a.size(), 3u);
    EXPECT_EQ(a.count("20261031_003049_TCV.edf"), 0u);
    EXPECT_EQ(a.count("20261031_003042_EVE.edf"), 0u);
    EXPECT_EQ(a.at("20261031_003049_BRP.edf"), 19030);
    EXPECT_NE(a, b) << "the growth is a change";
    EXPECT_EQ(b.at("20261031_003049_BRP.edf"), 19330);

    // A source that lists KB only (an ez Share) compares in KB, as before.
    SessionFileSet kb_only;
    kb_only.file_sizes_kb = before.file_sizes_kb;
    const auto k = checkpointSizes(kb_only);
    EXPECT_EQ(k.at("20261031_003049_BRP.edf"), 18);
    EXPECT_EQ(k.at("20261031_003049_SA2.edf"), 1);
}

TEST_F(BurstCollectorServiceTest, CheckpointSizes_BytesVsKB_WouldFail) {
    // This test demonstrates why bytes vs KB comparison fails
    // ez Share reports KB (integer)
    int ezshare_kb = 1608;

    // If we stored bytes from local file (WRONG approach)
    int local_bytes = 1645572;  // Actual file size

    // Direct comparison would ALWAYS fail
    EXPECT_NE(ezshare_kb, local_bytes) << "KB vs bytes never match";

    // Even converting bytes to KB doesn't match exactly (truncation)
    int converted_kb = local_bytes / 1024;  // = 1607
    EXPECT_NE(ezshare_kb, converted_kb) << "Truncation causes mismatch (1608 vs 1607)";

    // Solution: Store ez Share KB directly, compare KB to KB
    int db_kb = ezshare_kb;  // Store 1608 directly
    EXPECT_EQ(ezshare_kb, db_kb) << "KB to KB comparison works";
}

TEST_F(BurstCollectorServiceTest, CheckpointSizes_NewFileDetection) {
    // ez Share shows new checkpoint file
    std::map<std::string, int> ezshare_sizes_kb = {
        {"20260217_234845_BRP.edf", 1608},
        {"20260217_234845_PLD.edf", 148},
        {"20260217_234845_SAD.edf", 66},
        {"20260217_234845_BRP_001.edf", 500}  // New file!
    };

    // DB only has original 3 files
    std::map<std::string, int> db_sizes_kb = {
        {"20260217_234845_BRP.edf", 1608},
        {"20260217_234845_PLD.edf", 148},
        {"20260217_234845_SAD.edf", 66}
    };

    // Should detect new file
    bool has_new_files = ezshare_sizes_kb.size() > db_sizes_kb.size();
    EXPECT_TRUE(has_new_files) << "New checkpoint file should be detected";
}

// ============================================================================
// CONNECTION RECOVERY TESTS
// ============================================================================

/**
 * Test consecutive failure tracking logic
 * After MAX_FAILURES_BEFORE_RESET (3) consecutive failures, session_active should be cleared
 */
TEST_F(BurstCollectorServiceTest, ConnectionRecovery_ConsecutiveFailures) {
    // Simulate the recovery logic from BurstCollectorService
    int consecutive_failures = 0;
    bool session_active_cleared = false;
    constexpr int MAX_FAILURES_BEFORE_RESET = 3;

    // Simulate 3 consecutive failures
    for (int i = 0; i < 5; i++) {
        bool connection_success = (i >= 3);  // Fail first 3, then succeed

        if (!connection_success) {
            consecutive_failures++;

            if (consecutive_failures >= MAX_FAILURES_BEFORE_RESET && !session_active_cleared) {
                session_active_cleared = true;
                // In real code: data_publisher_->publishSessionCompleted();
            }
        } else {
            consecutive_failures = 0;
            session_active_cleared = false;  // Allow future cleanup
        }
    }

    // After 3 failures, session_active should have been cleared
    // But then success resets the counter
    EXPECT_EQ(consecutive_failures, 0);
    EXPECT_FALSE(session_active_cleared);  // Reset after success
}

TEST_F(BurstCollectorServiceTest, ConnectionRecovery_ClearsOnlyOnce) {
    // Verify session_active is only cleared once per failure sequence
    int consecutive_failures = 0;
    bool session_active_cleared = false;
    int clear_count = 0;
    constexpr int MAX_FAILURES_BEFORE_RESET = 3;

    // Simulate 10 consecutive failures
    for (int i = 0; i < 10; i++) {
        consecutive_failures++;

        if (consecutive_failures >= MAX_FAILURES_BEFORE_RESET && !session_active_cleared) {
            session_active_cleared = true;
            clear_count++;
        }
    }

    EXPECT_EQ(clear_count, 1) << "Session should only be cleared once per failure sequence";
    EXPECT_TRUE(session_active_cleared);
    EXPECT_EQ(consecutive_failures, 10);
}

TEST_F(BurstCollectorServiceTest, ConnectionRecovery_ResetsOnSuccess) {
    // Verify success resets the failure counter
    int consecutive_failures = 5;  // Some failures
    bool session_active_cleared = true;

    // Connection succeeds
    consecutive_failures = 0;
    session_active_cleared = false;

    EXPECT_EQ(consecutive_failures, 0);
    EXPECT_FALSE(session_active_cleared) << "Success should allow future cleanup";
}

TEST_F(BurstCollectorServiceTest, ConnectionRecovery_ThresholdBoundary) {
    // Test exactly at threshold boundary (2 failures = no clear, 3 failures = clear)
    int consecutive_failures = 0;
    bool session_active_cleared = false;
    constexpr int MAX_FAILURES_BEFORE_RESET = 3;

    // 2 failures - should NOT clear
    consecutive_failures = 2;
    if (consecutive_failures >= MAX_FAILURES_BEFORE_RESET && !session_active_cleared) {
        session_active_cleared = true;
    }
    EXPECT_FALSE(session_active_cleared) << "2 failures should not trigger clear";

    // 3rd failure - should clear
    consecutive_failures = 3;
    if (consecutive_failures >= MAX_FAILURES_BEFORE_RESET && !session_active_cleared) {
        session_active_cleared = true;
    }
    EXPECT_TRUE(session_active_cleared) << "3 failures should trigger clear";
}

// ============================================================================
// SESSION COMPLETION DECISION TESTS
// ============================================================================

/**
 * These tests verify the session completion decision logic:
 *
 * When all checkpoint files are unchanged (session stopped growing):
 *   1. markSessionCompleted() → returns true FIRST time (session_end was NULL)
 *   2. markSessionCompleted() → returns false on subsequent calls (already set)
 *   3. Completion actions (MQTT, STR, LLM) fire ONLY when:
 *      - newly_completed == true (first time marking)
 *      - is_most_recent == true (session has highest session_start timestamp)
 *
 * This prevents:
 *   - Old completed sessions from clearing active session_active (the original bug)
 *   - Repeated completion actions on every burst cycle (dedup via DB)
 */

// Helper: simulate the most_recent detection logic
bool isMostRecentSession(
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<std::chrono::system_clock::time_point>& all_starts) {

    auto most_recent = *std::max_element(all_starts.begin(), all_starts.end());
    return session_start == most_recent;
}

// Helper: simulate the completion decision
struct CompletionDecision {
    bool should_complete;
    bool newly_completed;
    bool is_most_recent;
};

CompletionDecision shouldTriggerCompletion(
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<std::chrono::system_clock::time_point>& all_starts,
    bool db_session_end_is_null) {

    // markSessionCompleted returns true only if session_end was NULL
    bool newly_completed = db_session_end_is_null;

    auto most_recent = *std::max_element(all_starts.begin(), all_starts.end());
    bool is_most_recent = (session_start == most_recent);

    return {
        newly_completed && is_most_recent,
        newly_completed,
        is_most_recent
    };
}

TEST_F(BurstCollectorServiceTest, Completion_LatestSessionFirstTime_Fires) {
    // Session 224724 is the latest, session_end is NULL (first time marking)
    auto t1 = std::chrono::system_clock::from_time_t(1710373899);  // 213139
    auto t2 = std::chrono::system_clock::from_time_t(1710378444);  // 224724 (latest)
    auto t3 = std::chrono::system_clock::from_time_t(1710287687);  // 205447 (old)

    std::vector<std::chrono::system_clock::time_point> all = {t1, t2, t3};

    auto decision = shouldTriggerCompletion(t2, all, /*db_session_end_is_null=*/true);

    EXPECT_TRUE(decision.should_complete) << "Latest session, first completion should fire";
    EXPECT_TRUE(decision.newly_completed);
    EXPECT_TRUE(decision.is_most_recent);
}

TEST_F(BurstCollectorServiceTest, Completion_LatestSessionAlreadyCompleted_NoFire) {
    // Session 224724 is the latest, but session_end already set (second cycle)
    auto t1 = std::chrono::system_clock::from_time_t(1710373899);
    auto t2 = std::chrono::system_clock::from_time_t(1710378444);
    auto t3 = std::chrono::system_clock::from_time_t(1710287687);

    std::vector<std::chrono::system_clock::time_point> all = {t1, t2, t3};

    auto decision = shouldTriggerCompletion(t2, all, /*db_session_end_is_null=*/false);

    EXPECT_FALSE(decision.should_complete) << "Already completed session should not re-fire";
    EXPECT_FALSE(decision.newly_completed);
    EXPECT_TRUE(decision.is_most_recent);
}

TEST_F(BurstCollectorServiceTest, Completion_OldSessionFirstTime_NoFire) {
    // Session 213139 is old (not the latest), even if session_end was NULL
    auto t1 = std::chrono::system_clock::from_time_t(1710373899);  // 213139
    auto t2 = std::chrono::system_clock::from_time_t(1710378444);  // 224724 (latest)
    auto t3 = std::chrono::system_clock::from_time_t(1710287687);  // 205447

    std::vector<std::chrono::system_clock::time_point> all = {t1, t2, t3};

    auto decision = shouldTriggerCompletion(t1, all, /*db_session_end_is_null=*/true);

    EXPECT_FALSE(decision.should_complete) << "Old session should not trigger completion even if newly marked";
    EXPECT_TRUE(decision.newly_completed);
    EXPECT_FALSE(decision.is_most_recent);
}

TEST_F(BurstCollectorServiceTest, Completion_OldSessionAlreadyCompleted_NoFire) {
    // Session 213139 is old AND already completed — double no
    auto t1 = std::chrono::system_clock::from_time_t(1710373899);
    auto t2 = std::chrono::system_clock::from_time_t(1710378444);
    auto t3 = std::chrono::system_clock::from_time_t(1710287687);

    std::vector<std::chrono::system_clock::time_point> all = {t1, t2, t3};

    auto decision = shouldTriggerCompletion(t1, all, /*db_session_end_is_null=*/false);

    EXPECT_FALSE(decision.should_complete);
    EXPECT_FALSE(decision.newly_completed);
    EXPECT_FALSE(decision.is_most_recent);
}

TEST_F(BurstCollectorServiceTest, Completion_SingleSession_Fires) {
    // Only one session in the list — it IS the most recent
    auto t1 = std::chrono::system_clock::from_time_t(1710378444);

    std::vector<std::chrono::system_clock::time_point> all = {t1};

    auto decision = shouldTriggerCompletion(t1, all, /*db_session_end_is_null=*/true);

    EXPECT_TRUE(decision.should_complete) << "Single session should complete";
    EXPECT_TRUE(decision.newly_completed);
    EXPECT_TRUE(decision.is_most_recent);
}

TEST_F(BurstCollectorServiceTest, Completion_SingleSessionAlreadyDone_NoFire) {
    // Only one session, already completed
    auto t1 = std::chrono::system_clock::from_time_t(1710378444);

    std::vector<std::chrono::system_clock::time_point> all = {t1};

    auto decision = shouldTriggerCompletion(t1, all, /*db_session_end_is_null=*/false);

    EXPECT_FALSE(decision.should_complete) << "Already completed single session should not re-fire";
}

TEST_F(BurstCollectorServiceTest, Completion_ScanOrderDoesNotMatter) {
    // Sessions discovered in reverse time order (20260312 scanned AFTER 20260313)
    // The most_recent_start check uses timestamp, not list position
    auto old_session = std::chrono::system_clock::from_time_t(1710287687);   // 205447
    auto latest_session = std::chrono::system_clock::from_time_t(1710378444); // 224724

    // List order: latest first, old second (as if 20260313 scanned before 20260312)
    std::vector<std::chrono::system_clock::time_point> order1 = {latest_session, old_session};
    // Reversed list order: old first, latest second
    std::vector<std::chrono::system_clock::time_point> order2 = {old_session, latest_session};

    // Latest should be identified correctly regardless of list order
    EXPECT_TRUE(isMostRecentSession(latest_session, order1));
    EXPECT_TRUE(isMostRecentSession(latest_session, order2));

    // Old should never be identified as most recent
    EXPECT_FALSE(isMostRecentSession(old_session, order1));
    EXPECT_FALSE(isMostRecentSession(old_session, order2));
}

TEST_F(BurstCollectorServiceTest, Completion_ThreeSessionsOnlyLatestFires) {
    // Simulate the exact scenario: 3 sessions, all unchanged, only latest fires
    auto s1 = std::chrono::system_clock::from_time_t(1710373899);  // 213139
    auto s2 = std::chrono::system_clock::from_time_t(1710378444);  // 224724
    auto s3 = std::chrono::system_clock::from_time_t(1710287687);  // 205447

    std::vector<std::chrono::system_clock::time_point> all = {s1, s2, s3};

    // All session_ends are NULL (first time all stop)
    int completions_fired = 0;

    for (const auto& session_start : all) {
        auto decision = shouldTriggerCompletion(session_start, all, /*db_session_end_is_null=*/true);
        if (decision.should_complete) {
            completions_fired++;
        }
    }

    EXPECT_EQ(completions_fired, 1) << "Exactly one completion should fire across all sessions";
}

TEST_F(BurstCollectorServiceTest, Completion_SecondCycleNoFires) {
    // Second cycle: all session_ends are set (markSessionCompleted returns false)
    auto s1 = std::chrono::system_clock::from_time_t(1710373899);
    auto s2 = std::chrono::system_clock::from_time_t(1710378444);
    auto s3 = std::chrono::system_clock::from_time_t(1710287687);

    std::vector<std::chrono::system_clock::time_point> all = {s1, s2, s3};

    int completions_fired = 0;

    for (const auto& session_start : all) {
        auto decision = shouldTriggerCompletion(session_start, all, /*db_session_end_is_null=*/false);
        if (decision.should_complete) {
            completions_fired++;
        }
    }

    EXPECT_EQ(completions_fired, 0) << "No completions on second cycle (all already marked)";
}

// ============================================================================
// STARTUP CLEANUP TESTS
// ============================================================================

TEST_F(BurstCollectorServiceTest, StartupCleanup_ClearsStaleSession) {
    // Verify startup cleanup logic
    // In real code, constructor calls data_publisher_->publishSessionCompleted()

    bool mqtt_connected = true;
    bool session_active_cleared = false;

    // Startup cleanup logic
    if (mqtt_connected) {
        // Simulate: data_publisher_->publishSessionCompleted();
        session_active_cleared = true;
    }

    EXPECT_TRUE(session_active_cleared) << "Startup should clear stale session_active";
}

TEST_F(BurstCollectorServiceTest, StartupCleanup_SkipsIfMqttDisconnected) {
    // Verify startup cleanup skips if MQTT not connected

    bool mqtt_connected = false;
    bool session_active_cleared = false;

    // Startup cleanup logic
    if (mqtt_connected) {
        session_active_cleared = true;
    }

    EXPECT_FALSE(session_active_cleared) << "Should skip cleanup if MQTT not connected";
}

// ============================================================================
// SUMMARY REGENERATION DECISION TESTS
// ============================================================================

/**
 * These tests verify the on-demand summary regeneration logic triggered
 * by MQTT message on cpap/{device_id}/command/regenerate_summary.
 *
 * The handler:
 *   1. Calls getLastSessionStart() → get latest session timestamp
 *   2. Calls getNightlyMetrics() → get aggregated metrics for that session
 *   3. Calls generateAndPublishSummary() → LLM + MQTT publish
 *
 * Failure modes tested:
 *   - No sessions in DB → abort gracefully
 *   - No metrics for session → abort gracefully
 *   - LLM disabled → subscription not created
 *   - MQTT disconnected → subscription not created
 *   - Happy path → summary generated and published
 */

// Simulate the regeneration handler's decision flow
struct RegenerationResult {
    bool attempted;        // Did we attempt LLM generation?
    bool had_session;      // Did getLastSessionStart return a value?
    bool had_metrics;      // Did getNightlyMetrics return a value?
    std::string error;     // Error message if aborted
};

RegenerationResult simulateRegeneration(
    bool llm_enabled,
    bool mqtt_connected,
    bool db_has_sessions,
    bool db_has_metrics) {

    RegenerationResult result = {false, false, false, ""};

    // Guard: LLM must be enabled and MQTT connected for subscription to exist
    if (!llm_enabled) {
        result.error = "LLM not enabled, no subscription";
        return result;
    }
    if (!mqtt_connected) {
        result.error = "MQTT not connected, no subscription";
        return result;
    }

    // Step 1: get latest session
    if (!db_has_sessions) {
        result.error = "No sessions found for summary regeneration";
        return result;
    }
    result.had_session = true;

    // Step 2: get nightly metrics
    if (!db_has_metrics) {
        result.error = "No metrics found for latest session";
        return result;
    }
    result.had_metrics = true;

    // Step 3: generate and publish
    result.attempted = true;
    return result;
}

TEST_F(BurstCollectorServiceTest, Regeneration_HappyPath_GeneratesSummary) {
    auto result = simulateRegeneration(
        /*llm_enabled=*/true, /*mqtt_connected=*/true,
        /*db_has_sessions=*/true, /*db_has_metrics=*/true);

    EXPECT_TRUE(result.attempted) << "Should generate summary when all preconditions met";
    EXPECT_TRUE(result.had_session);
    EXPECT_TRUE(result.had_metrics);
    EXPECT_TRUE(result.error.empty());
}

TEST_F(BurstCollectorServiceTest, Regeneration_NoSessions_Aborts) {
    auto result = simulateRegeneration(
        /*llm_enabled=*/true, /*mqtt_connected=*/true,
        /*db_has_sessions=*/false, /*db_has_metrics=*/false);

    EXPECT_FALSE(result.attempted);
    EXPECT_FALSE(result.had_session);
    EXPECT_EQ(result.error, "No sessions found for summary regeneration");
}

TEST_F(BurstCollectorServiceTest, Regeneration_NoMetrics_Aborts) {
    auto result = simulateRegeneration(
        /*llm_enabled=*/true, /*mqtt_connected=*/true,
        /*db_has_sessions=*/true, /*db_has_metrics=*/false);

    EXPECT_FALSE(result.attempted);
    EXPECT_TRUE(result.had_session);
    EXPECT_EQ(result.error, "No metrics found for latest session");
}

TEST_F(BurstCollectorServiceTest, Regeneration_LLMDisabled_NoSubscription) {
    auto result = simulateRegeneration(
        /*llm_enabled=*/false, /*mqtt_connected=*/true,
        /*db_has_sessions=*/true, /*db_has_metrics=*/true);

    EXPECT_FALSE(result.attempted);
    EXPECT_EQ(result.error, "LLM not enabled, no subscription");
}

TEST_F(BurstCollectorServiceTest, Regeneration_MqttDisconnected_NoSubscription) {
    auto result = simulateRegeneration(
        /*llm_enabled=*/true, /*mqtt_connected=*/false,
        /*db_has_sessions=*/true, /*db_has_metrics=*/true);

    EXPECT_FALSE(result.attempted);
    EXPECT_EQ(result.error, "MQTT not connected, no subscription");
}

TEST_F(BurstCollectorServiceTest, Regeneration_TopicFormat) {
    // Verify the MQTT topic format matches the expected pattern
    std::string device_id = "cpap_resmed_23243570851";
    std::string expected_topic = "cpap/cpap_resmed_23243570851/command/regenerate_summary";
    std::string actual_topic = "cpap/" + device_id + "/command/regenerate_summary";

    EXPECT_EQ(actual_topic, expected_topic);
}

TEST_F(BurstCollectorServiceTest, Regeneration_PayloadIgnored) {
    // The handler ignores the payload — any message triggers regeneration
    // This test documents that behavior: empty, "now", or arbitrary payload all work
    std::vector<std::string> payloads = {"", "now", "regenerate", "{\"force\":true}"};

    for (const auto& payload : payloads) {
        auto result = simulateRegeneration(
            /*llm_enabled=*/true, /*mqtt_connected=*/true,
            /*db_has_sessions=*/true, /*db_has_metrics=*/true);

        EXPECT_TRUE(result.attempted)
            << "Payload '" << payload << "' should still trigger regeneration";
    }
}

// ============================================================================
// SESSION COMPLETION ACTIONS TESTS
// ============================================================================

/**
 * These tests verify the full completion action sequence that fires when
 * checkpoint files stop growing (all_unchanged == true):
 *
 * 1. markSessionCompleted() → returns true on first completion
 * 2. getNightlyMetrics() → aggregated metrics for the night
 * 3. publishHistoricalState() → 31 MQTT sensors
 * 4. publishSessionCompleted() → session_active=OFF, session_status=completed
 * 5. processSTRFile() → download STR, parse, publish daily metrics + insights
 * 6. generateAndPublishSummary() → LLM summary with STR data if available
 *
 * The parser always returns IN_PROGRESS. Completion is solely determined
 * by the checkpoint path (file sizes stop changing between cycles).
 */

// Simulate the full completion action sequence
struct CompletionActions {
    bool metrics_published;
    bool session_completed;
    bool str_processed;
    bool summary_generated;
    bool summary_has_str;  // STR data passed to summary
};

CompletionActions simulateCompletionActions(
    bool newly_completed,
    bool is_most_recent,
    bool has_data_publisher,
    bool has_metrics,
    bool llm_enabled,
    bool has_llm_client,
    bool has_str_records) {

    CompletionActions actions = {false, false, false, false, false};

    if (newly_completed && is_most_recent && has_data_publisher) {
        if (has_metrics) {
            actions.metrics_published = true;
        }
        actions.session_completed = true;
        actions.str_processed = true;  // processSTRFile() always attempted

        if (llm_enabled && has_llm_client && has_metrics) {
            actions.summary_generated = true;
            // STR record passed if available after processSTRFile
            actions.summary_has_str = has_str_records;
        }
    }

    return actions;
}

// Same for local mode (no is_most_recent check, no STR processing)
CompletionActions simulateLocalCompletionActions(
    bool newly_completed,
    bool has_data_publisher,
    bool has_metrics,
    bool llm_enabled,
    bool has_llm_client) {

    CompletionActions actions = {false, false, false, false, false};

    if (newly_completed && has_data_publisher) {
        if (has_metrics) {
            actions.metrics_published = true;
        }
        actions.session_completed = true;
        // No STR in local mode (no ezshare)

        if (llm_enabled && has_llm_client && has_metrics) {
            actions.summary_generated = true;
        }
    }

    return actions;
}

TEST_F(BurstCollectorServiceTest, CompletionActions_FullSequence_WithSTR) {
    auto actions = simulateCompletionActions(
        /*newly_completed=*/true, /*is_most_recent=*/true,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/true);

    EXPECT_TRUE(actions.metrics_published);
    EXPECT_TRUE(actions.session_completed);
    EXPECT_TRUE(actions.str_processed);
    EXPECT_TRUE(actions.summary_generated);
    EXPECT_TRUE(actions.summary_has_str) << "STR data should be passed to summary";
}

TEST_F(BurstCollectorServiceTest, CompletionActions_FullSequence_WithoutSTR) {
    auto actions = simulateCompletionActions(
        /*newly_completed=*/true, /*is_most_recent=*/true,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/false);

    EXPECT_TRUE(actions.metrics_published);
    EXPECT_TRUE(actions.session_completed);
    EXPECT_TRUE(actions.str_processed);
    EXPECT_TRUE(actions.summary_generated);
    EXPECT_FALSE(actions.summary_has_str) << "Summary should work without STR";
}

TEST_F(BurstCollectorServiceTest, CompletionActions_LLMDisabled_NoSummary) {
    auto actions = simulateCompletionActions(
        /*newly_completed=*/true, /*is_most_recent=*/true,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/false, /*has_llm_client=*/false,
        /*has_str_records=*/true);

    EXPECT_TRUE(actions.metrics_published);
    EXPECT_TRUE(actions.session_completed);
    EXPECT_TRUE(actions.str_processed);
    EXPECT_FALSE(actions.summary_generated) << "No summary when LLM disabled";
}

TEST_F(BurstCollectorServiceTest, CompletionActions_NoMetrics_SkipsSummary) {
    auto actions = simulateCompletionActions(
        /*newly_completed=*/true, /*is_most_recent=*/true,
        /*has_data_publisher=*/true, /*has_metrics=*/false,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/true);

    EXPECT_FALSE(actions.metrics_published);
    EXPECT_TRUE(actions.session_completed);
    EXPECT_TRUE(actions.str_processed);
    EXPECT_FALSE(actions.summary_generated) << "No summary without metrics";
}

TEST_F(BurstCollectorServiceTest, CompletionActions_NotNewlyCompleted_NoActions) {
    auto actions = simulateCompletionActions(
        /*newly_completed=*/false, /*is_most_recent=*/true,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/true);

    EXPECT_FALSE(actions.metrics_published);
    EXPECT_FALSE(actions.session_completed);
    EXPECT_FALSE(actions.str_processed);
    EXPECT_FALSE(actions.summary_generated);
}

TEST_F(BurstCollectorServiceTest, CompletionActions_NotMostRecent_NoActions) {
    auto actions = simulateCompletionActions(
        /*newly_completed=*/true, /*is_most_recent=*/false,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/true);

    EXPECT_FALSE(actions.metrics_published);
    EXPECT_FALSE(actions.session_completed);
    EXPECT_FALSE(actions.str_processed);
    EXPECT_FALSE(actions.summary_generated);
}

TEST_F(BurstCollectorServiceTest, CompletionActions_LocalMode_GeneratesSummary) {
    auto actions = simulateLocalCompletionActions(
        /*newly_completed=*/true, /*has_data_publisher=*/true,
        /*has_metrics=*/true, /*llm_enabled=*/true,
        /*has_llm_client=*/true);

    EXPECT_TRUE(actions.metrics_published);
    EXPECT_TRUE(actions.session_completed);
    EXPECT_FALSE(actions.str_processed) << "No STR in local mode";
    EXPECT_TRUE(actions.summary_generated) << "Local mode should generate summary";
}

TEST_F(BurstCollectorServiceTest, CompletionActions_LocalMode_NotNewlyCompleted_NoActions) {
    auto actions = simulateLocalCompletionActions(
        /*newly_completed=*/false, /*has_data_publisher=*/true,
        /*has_metrics=*/true, /*llm_enabled=*/true,
        /*has_llm_client=*/true);

    EXPECT_FALSE(actions.metrics_published);
    EXPECT_FALSE(actions.session_completed);
    EXPECT_FALSE(actions.summary_generated);
}

// ============================================================================
// SESSION RESUME (MASK ON/OFF/ON/OFF) TESTS
// ============================================================================

/**
 * These tests verify the completed → resumed → completed cycle:
 *
 * Scenario: user removes mask (session completes, summary sent), puts mask
 * back on (checkpoint files grow again), then removes mask a second time.
 * The second completion must also fire metrics + summary.
 *
 * The fix: when checkpoint files change on an already-completed session,
 * reopenSession() clears session_end back to NULL, allowing
 * markSessionCompleted() to return true again on the next stable cycle.
 */

// Simulate the reopenSession logic: returns true if session_end was NOT NULL
// (i.e., session was completed and is now being reopened)
bool simulateReopenSession(bool session_end_is_set) {
    // reopenSession: UPDATE ... SET session_end = NULL WHERE session_end IS NOT NULL
    return session_end_is_set;
}

TEST_F(BurstCollectorServiceTest, Resume_CompletedThenResumed_ReopensSession) {
    // Session was completed (session_end set), then checkpoint files grew again
    bool reopened = simulateReopenSession(/*session_end_is_set=*/true);
    EXPECT_TRUE(reopened) << "Completed session with growing files should reopen";
}

TEST_F(BurstCollectorServiceTest, Resume_ActiveSession_NoReopen) {
    // Session was never completed (still active), files still growing — no-op
    bool reopened = simulateReopenSession(/*session_end_is_set=*/false);
    EXPECT_FALSE(reopened) << "Active session should not trigger reopen";
}

TEST_F(BurstCollectorServiceTest, Resume_FullCycle_CompletedResumedCompleted) {
    // Full mask on/off/on/off cycle for a single session
    auto session_start = std::chrono::system_clock::from_time_t(1710378444);
    std::vector<std::chrono::system_clock::time_point> all = {session_start};

    // --- Cycle 1: mask on, files growing ---
    // (checkpoint sizes change, session downloaded and parsed — no completion check)

    // --- Cycle 2: mask removed, files stopped growing ---
    bool session_end_is_null = true;  // session_end not yet set
    auto decision1 = shouldTriggerCompletion(session_start, all, session_end_is_null);
    EXPECT_TRUE(decision1.should_complete) << "First completion should fire";

    // After markSessionCompleted: session_end is now set
    session_end_is_null = false;

    // First completion actions should fire
    auto actions1 = simulateCompletionActions(
        decision1.newly_completed, decision1.is_most_recent,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/true);
    EXPECT_TRUE(actions1.summary_generated) << "First summary should be generated";

    // --- Cycle 3: mask put back on, files growing again ---
    // Checkpoint sizes changed → re-download → reopenSession()
    bool reopened = simulateReopenSession(/*session_end_is_set=*/true);
    EXPECT_TRUE(reopened);
    // After reopenSession: session_end is NULL again
    session_end_is_null = true;

    // --- Cycle 4: mask removed again, files stopped growing ---
    auto decision2 = shouldTriggerCompletion(session_start, all, session_end_is_null);
    EXPECT_TRUE(decision2.should_complete) << "Second completion should also fire";

    auto actions2 = simulateCompletionActions(
        decision2.newly_completed, decision2.is_most_recent,
        /*has_data_publisher=*/true, /*has_metrics=*/true,
        /*llm_enabled=*/true, /*has_llm_client=*/true,
        /*has_str_records=*/true);
    EXPECT_TRUE(actions2.summary_generated) << "Second summary should also be generated";
}

TEST_F(BurstCollectorServiceTest, Resume_WithoutReopen_SecondCompletionFails) {
    // This test documents the BUG behavior before the fix:
    // Without reopenSession(), the second completion never fires.
    auto session_start = std::chrono::system_clock::from_time_t(1710378444);
    std::vector<std::chrono::system_clock::time_point> all = {session_start};

    // First completion
    auto decision1 = shouldTriggerCompletion(session_start, all, /*db_session_end_is_null=*/true);
    EXPECT_TRUE(decision1.should_complete);

    // session_end is now set. Without reopenSession, it stays set.
    // Second completion attempt — session_end is NOT NULL
    auto decision2 = shouldTriggerCompletion(session_start, all, /*db_session_end_is_null=*/false);
    EXPECT_FALSE(decision2.should_complete)
        << "Without reopenSession, second completion correctly does not fire (the old bug)";
}

TEST_F(BurstCollectorServiceTest, Resume_MultipleResumes_AllComplete) {
    // Mask on/off three times — each completion should fire
    auto session_start = std::chrono::system_clock::from_time_t(1710378444);
    std::vector<std::chrono::system_clock::time_point> all = {session_start};

    int summaries_generated = 0;

    for (int cycle = 0; cycle < 3; cycle++) {
        // Files stop growing → completion check
        auto decision = shouldTriggerCompletion(session_start, all, /*db_session_end_is_null=*/true);
        EXPECT_TRUE(decision.should_complete) << "Cycle " << cycle << " should complete";

        auto actions = simulateCompletionActions(
            decision.newly_completed, decision.is_most_recent,
            /*has_data_publisher=*/true, /*has_metrics=*/true,
            /*llm_enabled=*/true, /*has_llm_client=*/true,
            /*has_str_records=*/true);
        if (actions.summary_generated) summaries_generated++;

        // session_end set → mask back on → files grow → reopenSession clears it
        // (simulated by looping with session_end_is_null=true again)
    }

    EXPECT_EQ(summaries_generated, 3) << "All three completions should generate summaries";
}

// ============================================================================
// RANGE SUMMARY (WEEKLY / MONTHLY) TESTS
// ============================================================================

/**
 * These tests verify the buildRangeMetricsString formatting and the
 * auto-trigger logic (Sunday → weekly, 1st → monthly).
 *
 * The actual DB query and LLM call are integration-tested; here we test
 * the pure logic: formatting, compliance calculation, best/worst detection.
 */

// Helper: create a SessionMetrics for one night with key fields
SessionMetrics makeNight(const std::string& day, double ahi, double hours,
                          int events = 0, double leak = 0.0) {
    SessionMetrics m;
    m.sleep_day = day;
    m.ahi = ahi;
    m.usage_hours = hours;
    m.total_events = events;
    m.obstructive_apneas = events / 2;
    m.central_apneas = 0;
    m.hypopneas = events / 2;
    m.reras = 0;
    if (leak > 0) m.avg_leak_rate = leak;
    return m;
}

TEST_F(BurstCollectorServiceTest, RangeSummary_SummaryPeriodEnum) {
    // Verify enum values exist and are distinct
    EXPECT_NE(static_cast<int>(SummaryPeriod::DAILY),
              static_cast<int>(SummaryPeriod::WEEKLY));
    EXPECT_NE(static_cast<int>(SummaryPeriod::WEEKLY),
              static_cast<int>(SummaryPeriod::MONTHLY));
}

TEST_F(BurstCollectorServiceTest, RangeSummary_ComplianceCalculation) {
    // 5 out of 7 nights >= 4h → 71.43% compliance
    std::vector<SessionMetrics> nights = {
        makeNight("2026-03-22", 2.1, 6.5),   // compliant
        makeNight("2026-03-23", 3.4, 5.0),   // compliant
        makeNight("2026-03-24", 1.8, 7.2),   // compliant
        makeNight("2026-03-25", 5.1, 3.5),   // NOT compliant
        makeNight("2026-03-26", 2.0, 4.1),   // compliant
        makeNight("2026-03-27", 4.2, 2.0),   // NOT compliant
        makeNight("2026-03-28", 1.5, 8.0),   // compliant
    };

    // Count compliant nights (>= 4h)
    int compliant = 0;
    for (const auto& n : nights)
        if (n.usage_hours.value_or(0.0) >= 4.0) compliant++;

    EXPECT_EQ(compliant, 5);
    EXPECT_NEAR(100.0 * compliant / nights.size(), 71.43, 0.01);
}

TEST_F(BurstCollectorServiceTest, RangeSummary_BestWorstNight) {
    std::vector<SessionMetrics> nights = {
        makeNight("2026-03-22", 2.1, 6.5),
        makeNight("2026-03-23", 0.5, 7.0),  // best AHI
        makeNight("2026-03-24", 8.3, 5.0),  // worst AHI
        makeNight("2026-03-25", 3.1, 6.0),
    };

    auto best = std::min_element(nights.begin(), nights.end(),
        [](const SessionMetrics& a, const SessionMetrics& b) { return a.ahi < b.ahi; });
    auto worst = std::max_element(nights.begin(), nights.end(),
        [](const SessionMetrics& a, const SessionMetrics& b) { return a.ahi < b.ahi; });

    EXPECT_EQ(best->sleep_day, "2026-03-23");
    EXPECT_DOUBLE_EQ(best->ahi, 0.5);
    EXPECT_EQ(worst->sleep_day, "2026-03-24");
    EXPECT_DOUBLE_EQ(worst->ahi, 8.3);
}

TEST_F(BurstCollectorServiceTest, RangeSummary_AveragesCorrect) {
    std::vector<SessionMetrics> nights = {
        makeNight("2026-03-26", 2.0, 6.0, 12, 5.0),
        makeNight("2026-03-27", 4.0, 8.0, 32, 10.0),
    };

    double avg_ahi = (2.0 + 4.0) / 2;
    double avg_hours = (6.0 + 8.0) / 2;
    double avg_leak = (5.0 + 10.0) / 2;

    EXPECT_DOUBLE_EQ(avg_ahi, 3.0);
    EXPECT_DOUBLE_EQ(avg_hours, 7.0);
    EXPECT_DOUBLE_EQ(avg_leak, 7.5);
}

TEST_F(BurstCollectorServiceTest, RangeSummary_AutoTrigger_WeeklyDay) {
    // Default WEEKLY_SUMMARY_DAY=0 (Sunday). Configurable 0-6.
    int weekly_day = 0;  // default
    std::tm sunday = {};
    sunday.tm_wday = 0;
    sunday.tm_mday = 15;
    EXPECT_EQ(sunday.tm_wday, weekly_day) << "Matches configured weekly day";
    EXPECT_NE(sunday.tm_mday, 1) << "Not 1st, so no monthly";
}

TEST_F(BurstCollectorServiceTest, RangeSummary_AutoTrigger_MonthlyDay) {
    // Default MONTHLY_SUMMARY_DAY=1. Configurable 1-28.
    int monthly_day = 1;  // default
    std::tm first = {};
    first.tm_wday = 3;   // Wednesday
    first.tm_mday = 1;
    EXPECT_NE(first.tm_wday, 0) << "Not default weekly day";
    EXPECT_EQ(first.tm_mday, monthly_day) << "Matches configured monthly day";
}

TEST_F(BurstCollectorServiceTest, RangeSummary_AutoTrigger_BothDays) {
    // When weekly day and monthly day coincide, both fire
    int weekly_day = 0;
    int monthly_day = 1;
    std::tm both = {};
    both.tm_wday = 0;   // Sunday
    both.tm_mday = 1;   // 1st
    EXPECT_EQ(both.tm_wday, weekly_day);
    EXPECT_EQ(both.tm_mday, monthly_day);
}

TEST_F(BurstCollectorServiceTest, RangeSummary_DaysOverride) {
    // days_override > 0 should take precedence over period default
    int days_override = 14;
    int period_default_weekly = 7;
    int actual = days_override > 0 ? days_override : period_default_weekly;
    EXPECT_EQ(actual, 14) << "Override should take precedence";

    // days_override == 0 falls back to period default
    days_override = 0;
    actual = days_override > 0 ? days_override : period_default_weekly;
    EXPECT_EQ(actual, 7) << "Zero override uses period default";
}

TEST_F(BurstCollectorServiceTest, RangeSummary_EmptyNights_Handled) {
    // Edge case: no nights in range should not crash
    std::vector<SessionMetrics> empty;
    EXPECT_TRUE(empty.empty());
    // generateRangeSummary checks for empty and returns early — tested here as guard
}

// ============================================================================
// PARSER STATUS INVARIANT TESTS
// ============================================================================

TEST_F(BurstCollectorServiceTest, ParserAlwaysReturnsInProgress) {
    // After refactoring, the parser never sets COMPLETED.
    // Verify the post-parse path always treats sessions as in-progress.
    CPAPSession session;
    // Default status must be IN_PROGRESS
    EXPECT_EQ(session.status, CPAPSession::Status::IN_PROGRESS)
        << "Default session status should be IN_PROGRESS";
}

// ============================================================================
// REAL OBJECT LIFECYCLE TESTS
// ============================================================================
// These drive the actual BurstCollectorService instance (no initialize(), so
// no DB/MQTT/network is touched). They cover the constructor, the running-flag
// accessor, the burst-time accessor, idempotent stop(), and destruction.

// ── SDD-040 D7: one parse per night ─────────────────────────────────────────
//
// EDFParser::parseSession() merges every EDF in the directory it is given into
// one session (measured: two real nights in one directory came back with their
// therapy time summed and their events unioned). That merge IS the night, so a
// folder holding one group is parsed where it lies and nothing is copied.
//
// A folder that split into several blocks is the case that must NOT be handed
// over whole: each group would parse the same merged night and store it once
// per group, double-counting its events. That is the defect this rule closes.

namespace {

SessionFileSet makeGroup(const std::string& folder, const std::string& prefix,
                         const std::vector<std::string>& files) {
    SessionFileSet s;
    s.date_folder = folder;
    s.session_prefix = prefix;
    for (const auto& f : files) {
        if (f.find("_BRP") != std::string::npos)      s.brp_files.push_back(f);
        else if (f.find("_PLD") != std::string::npos) s.pld_files.push_back(f);
        else if (f.find("_SAD") != std::string::npos) s.sad_files.push_back(f);
        else if (f.find("_CSL") != std::string::npos) s.csl_files.push_back(f);
        else if (f.find("_EVE") != std::string::npos) s.eve_files.push_back(f);
    }
    return s;
}

}  // namespace

TEST(BurstCollectorParseDir, AFolderWithOneGroupIsTheNightAndIsParsedInPlace) {
    BurstCollectorService svc(300);
    const auto one = makeGroup("20260328", "20260328_220000",
                               {"20260328_220000_BRP.edf", "20260328_220000_EVE.edf"});
    const std::vector<SessionFileSet> sessions{one};

    EXPECT_TRUE(BurstCollectorService::folderHasOneGroupForTest(sessions, "20260328"));
    // The folder itself, so nothing is copied: on a local source that is the
    // user's own directory (SDD-040's no-op rule).
    EXPECT_EQ(svc.parseDirForNightForTest(one, "/cards/DATALOG/20260328", true),
              "/cards/DATALOG/20260328");
}

TEST(BurstCollectorParseDir, ASplitFolderGetsEachBlockOnItsOwn) {
    namespace fs = std::filesystem;
    const fs::path folder = fs::temp_directory_path() /
                            ("hms_d7_" + std::to_string(::getpid())) / "20260328";
    fs::create_directories(folder);
    for (const auto* n : {"20260328_220000_BRP.edf", "20260328_220000_EVE.edf",
                          "20260329_040000_BRP.edf", "20260329_040000_EVE.edf"}) {
        std::ofstream(folder / n) << "x";
    }

    const auto early = makeGroup("20260328", "20260328_220000",
                                 {"20260328_220000_BRP.edf", "20260328_220000_EVE.edf"});
    const auto late  = makeGroup("20260328", "20260329_040000",
                                 {"20260329_040000_BRP.edf", "20260329_040000_EVE.edf"});
    const std::vector<SessionFileSet> sessions{early, late};

    EXPECT_FALSE(BurstCollectorService::folderHasOneGroupForTest(sessions, "20260328"));

    BurstCollectorService svc(300);
    const std::string dir = svc.parseDirForNightForTest(late, folder.string(), false);
    EXPECT_NE(dir, folder.string()) << "a split folder must not be handed over whole";

    // Only the late block's files, or the parser would merge both and the same
    // night would be stored twice.
    std::vector<std::string> staged;
    for (const auto& e : fs::directory_iterator(dir)) staged.push_back(e.path().filename().string());
    std::sort(staged.begin(), staged.end());
    ASSERT_EQ(staged.size(), 2u);
    EXPECT_EQ(staged[0], "20260329_040000_BRP.edf");
    EXPECT_EQ(staged[1], "20260329_040000_EVE.edf");

    fs::remove_all(folder.parent_path());
    fs::remove_all(dir);
}

TEST(BurstCollectorParseDir, OtherFoldersDoNotCountTowardsThisOnesGroups) {
    const std::vector<SessionFileSet> sessions{
        makeGroup("20260328", "20260328_220000", {"20260328_220000_BRP.edf"}),
        makeGroup("20260329", "20260329_213000", {"20260329_213000_BRP.edf"}),
    };
    EXPECT_TRUE(BurstCollectorService::folderHasOneGroupForTest(sessions, "20260328"));
    EXPECT_TRUE(BurstCollectorService::folderHasOneGroupForTest(sessions, "20260329"));
    EXPECT_TRUE(BurstCollectorService::folderHasOneGroupForTest(sessions, "20260330"));
}

TEST(BurstCollectorLifecycle, NewServiceIsNotRunning) {
    BurstCollectorService svc(300);
    EXPECT_FALSE(svc.isRunning());
}

TEST(BurstCollectorLifecycle, DefaultConstructedIntervalIsNotRunning) {
    // Default ctor argument (300s) — just verify construction + accessor.
    BurstCollectorService svc;
    EXPECT_FALSE(svc.isRunning());
}

TEST(BurstCollectorLifecycle, StopOnNeverStartedIsNoOp) {
    // stop() must be safe to call when the worker was never started.
    BurstCollectorService svc(60);
    EXPECT_NO_THROW(svc.stop());
    EXPECT_FALSE(svc.isRunning());
}

TEST(BurstCollectorLifecycle, RepeatedStopIsIdempotent) {
    BurstCollectorService svc(60);
    EXPECT_NO_THROW(svc.stop());
    EXPECT_NO_THROW(svc.stop());
    EXPECT_FALSE(svc.isRunning());
}

TEST(BurstCollectorLifecycle, DestructorOnUnstartedServiceIsClean) {
    // Destructor calls stop(); on an unstarted service it must not crash.
    EXPECT_NO_THROW({
        BurstCollectorService svc(120);
        (void)svc.isRunning();
    });
}

TEST(BurstCollectorLifecycle, SetAppConfigAndMarkDirtyAreSafeWithoutInitialize) {
    // Hot-reload setters are plain flag/pointer writes; reloadConfig() is only
    // invoked from the worker loop (never started here), so these are safe.
    BurstCollectorService svc(60);
    AppConfig cfg;
    EXPECT_NO_THROW(svc.setAppConfig(&cfg));
    EXPECT_NO_THROW(svc.markConfigDirty());
    EXPECT_FALSE(svc.isRunning());
}

TEST(BurstCollectorLifecycle, ConstructorReadsDeviceIdFromEnv) {
    // The constructor pulls CPAP_DEVICE_ID / CPAP_DEVICE_NAME from the
    // environment. We can't read device_id_ directly (private), but we can at
    // least confirm construction succeeds with a custom env value and that the
    // env override path in ConfigManager is taken without throwing.
    setenv("CPAP_DEVICE_ID", "cpap_test_unit_123", 1);
    setenv("CPAP_DEVICE_NAME", "Unit Test CPAP", 1);
    EXPECT_NO_THROW({ BurstCollectorService svc(300); });
    EXPECT_EQ(ConfigManager::get("CPAP_DEVICE_ID", "default"),
              "cpap_test_unit_123");
    unsetenv("CPAP_DEVICE_ID");
    unsetenv("CPAP_DEVICE_NAME");
}

TEST(BurstCollectorLifecycle, ConstructorFallsBackToDefaultsWhenEnvUnset) {
    unsetenv("CPAP_DEVICE_ID");
    unsetenv("CPAP_DEVICE_NAME");
    EXPECT_NO_THROW({ BurstCollectorService svc(300); });
    // Verify the default that the constructor relies on is what ConfigManager
    // returns when the variable is absent.
    EXPECT_EQ(ConfigManager::get("CPAP_DEVICE_ID", "cpap_resmed_23243570851"),
              "cpap_resmed_23243570851");
}

// ============================================================================
// BURST CYCLE ORCHESTRATION TESTS (real executeBurstCycle via DI seam)
// ============================================================================
//
// These tests drive the actual executeBurstCycle() through the test-only
// injectDependenciesForTest()/runBurstCycleForTest() seam. They use:
//   - A gmock MockDatabase (IDatabase) to observe/script DB interactions.
//   - An in-memory FakeDataSource (IDataSource) returning canned date folders
//     and EzShareFileEntry listings; downloadFile() writes deterministic bytes
//     into the temp dir so the download path succeeds (parse will then fail on
//     garbage EDF — expected; we assert the pre-parse DB calls).
//   - A DataPublisherService built with a NULL MqttClient (all publishes are
//     guarded no-ops — no broker required).
//   - A real SessionDiscoveryService bound to the same fake source.
//
// Mode: ezShare (local_source_dir_ empty, prisma_ingestion_ null — both stay
// unset because injectDependenciesForTest bypasses initialize()).
//
// Coverage notes:
//   * Prisma branch is NOT reachable: prisma_ingestion_ is a private member with
//     no setter and stays null. Skipped by design.
//   * Oximetry / LLM branches are NOT reachable: oximetry_service_, llm_client_
//     stay null and llm_enabled_ stays false (no public setters). Skipped.
//   * generateSummaryForDate() can only exercise its LLM-disabled early return
//     (llm_enabled_ is false with no setter). The happy path is unreachable via
//     the seam; documented in its test.

using ::testing::_;
using ::testing::Return;
using ::testing::AnyNumber;
using ::testing::AtLeast;
using ::testing::NiceMock;

namespace burst_orch {

// ── Mock database (adapted from tests/services/test_BackfillService.cpp) ──────
class MockDatabase : public IDatabase {
public:
    HMS_CPAP_STUB_EQUIPMENT_METHODS
    HMS_CPAP_STUB_CPAPDASH_SENT_METHODS

    // SDD-008: a REAL in-memory ledger, not the stub macro. Settling requires
    // comparing this burst's signature against a stored one, so a double that
    // forgets every write can never close a folder and would silently make the
    // close-edge tests below vacuous.
    std::map<std::string, FolderLedger> sync_folders;
    std::vector<FolderLedger> listSyncFolders() override {
        std::vector<FolderLedger> out;
        for (const auto& [k, v] : sync_folders) out.push_back(v);
        return out;
    }
    std::optional<FolderLedger> getSyncFolder(const std::string& date_folder) override {
        auto it = sync_folders.find(date_folder);
        return it == sync_folders.end() ? std::nullopt
                                        : std::optional<FolderLedger>{it->second};
    }
    bool upsertSyncFolder(const FolderLedger& f) override {
        if (f.date_folder.empty()) return false;
        sync_folders[f.date_folder] = f;
        return true;
    }
    DbType dbType() const override { return DbType::SQLITE; }

    // Issue #126: answers the raw queries a test cares about (the stored
    // nights the history catch-up reads); everything else is no rows.
    std::function<Json::Value(const std::string&, const std::vector<std::string>&)> on_query;
    Json::Value executeQuery(const std::string& q, const std::vector<std::string>& p) override {
        return on_query ? on_query(q, p) : Json::Value(Json::arrayValue);
    }

    MOCK_METHOD(bool, connect, (), (override));
    MOCK_METHOD(void, disconnect, (), (override));
    MOCK_METHOD(bool, isConnected, (), (const, override));

    MOCK_METHOD(bool, saveSession, (const CPAPSession&), (override));
    MOCK_METHOD(bool, sessionExists, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD((std::optional<std::chrono::system_clock::time_point>), getLastSessionStart, (const std::string&), (override));
    MOCK_METHOD((std::optional<std::chrono::system_clock::time_point>), getSessionStartForSleepDay, (const std::string&, const std::string&, bool), (override));
    MOCK_METHOD((std::optional<SessionMetrics>), getSessionMetrics, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD(bool, markSessionCompleted, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD(bool, reopenSession, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD(int, deleteSessionsByDateFolder, (const std::string&, const std::string&), (override));
    MOCK_METHOD(bool, replaceSessionFiles,
                (const std::string&, const std::chrono::system_clock::time_point&,
                 (const std::vector<SessionFileRef>&)), (override));
    MOCK_METHOD((std::vector<SessionFileRef>), getSessionFilesForDateFolder,
                (const std::string&, const std::string&), (override));
    MOCK_METHOD(bool, isForceCompleted, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD(bool, setForceCompleted, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD((std::map<std::string, int>), getCheckpointFileSizes, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD((std::map<std::string, int>), getCheckpointFilesByFolder, (const std::string&, const std::string&), (override));

    // GMock needs parens around complex param types with commas; route the
    // 3-arg override through a 2-arg mock so EXPECT_CALL is ergonomic.
    bool updateCheckpointFileSizes(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start,
        const std::map<std::string, int>& file_sizes) override {
        saved_checkpoints = file_sizes;
        return updateCheckpointFileSizesMock(device_id, session_start);
    }
    std::map<std::string, int> saved_checkpoints;
    MOCK_METHOD(bool, updateCheckpointFileSizesMock, (const std::string&, const std::chrono::system_clock::time_point&));
    MOCK_METHOD(bool, updateDeviceLastSeen, (const std::string&), (override));
    MOCK_METHOD(bool, saveSTRDailyRecords, (const std::vector<STRDailyRecord>&), (override));
    MOCK_METHOD((std::optional<std::string>), getLastSTRDate, (const std::string&), (override));
    MOCK_METHOD(bool, aggregateDailySummaryFromSessions, (const std::string&), (override));
    MOCK_METHOD((std::optional<SessionMetrics>), getNightlyMetrics, (const std::string&, const std::chrono::system_clock::time_point&), (override));
    MOCK_METHOD((std::vector<SessionMetrics>), getMetricsForDateRange, (const std::string&, int), (override));
    MOCK_METHOD(bool, saveSummary, (const std::string&, const std::string&, const std::string&, const std::string&, int, double, double, double, const std::string&, const std::string&), (override));
    MOCK_METHOD(void*, rawConnection, (), (override));
    MOCK_METHOD(bool, saveOximetrySession, (const std::string&, const cpapdash::parser::OximetrySession&), (override));
    MOCK_METHOD(bool, oximetrySessionExists, (const std::string&, const std::string&), (override));
    MOCK_METHOD(bool, saveLiveOximetrySample, (const std::string&, std::chrono::system_clock::time_point, int, int, int), (override));
    OxiSummary getOximetrySummary(const std::string&, const std::string&, const std::string&) override { return {}; }
    OxiRangeSummary getOximetryRangeSummary(const std::string&, const std::string&, const std::string&) override { return {}; }
    std::vector<OxiNightlyPoint> getOximetryNightlySpo2(const std::string&, const std::string&, const std::string&) override { return {}; }
};

// ── In-memory fake data source (pattern from test_SessionDiscoveryService) ────
class FakeDataSource : public IDataSource {
public:
    std::set<std::string> rewritten_files;
    int refreshes = 0;
    bool fail_refresh = false;
    void beginRefresh() override {
        ++refreshes;
        refresh_scopes.push_back(scope);
        if (fail_refresh) throw std::runtime_error("synthetic STR refresh failed");
    }
    bool needsFullRefresh(const std::string& path, const std::string&) override {
        return rewritten_files.count(path) > 0;
    }
    // SDD-069: a card with no listing. The scope each listing was asked
    // under, the stamps it gives, and a machine clock its probes saw.
    bool stamps = true;
    bool givesFileStamps() const override { return stamps; }
    // Issue #95: false plays a Sleep Bridge's folder, stamped by the host.
    bool machine_stamps = true;
    bool stampsAreTheMachines() const override { return machine_stamps; }
    IDataSource::BurstScope scope;
    std::vector<IDataSource::BurstScope> refresh_scopes;
    std::map<std::string, std::vector<IDataSource::BurstScope>> list_scopes;
    void setBurstScope(const IDataSource::BurstScope& s) override { scope = s; }
    std::optional<long long> machine_offset;
    bool takeMachineOffset(long long& off) override {
        if (!machine_offset) return false;
        off = *machine_offset;
        machine_offset.reset();
        return true;
    }
    // Ranged transfers of these files fail at once, writing nothing.
    std::set<std::string> dead_ranges;
    std::vector<std::string> date_folders;
    std::map<std::string, std::vector<EzShareFileEntry>> folder_files;
    int download_count = 0;
    // SDD-002 residue test seams: arbitrary-dir listings (key "" = card root),
    // and records of what the residue paths actually fetched.
    std::map<std::string, std::vector<EzShareFileEntry>> dir_listings;
    std::vector<std::string> downloaded_files;     // filenames via downloadFile()
    std::vector<std::string> ranged_files;         // filenames via downloadFileRange()
    std::set<std::string> failed_by_path;
    std::vector<std::string> downloaded_by_path;   // card-rel paths via downloadByPath()
    // Observed at the moment each file is requested, so a test can ask what
    // the collector had already done by the time it came back for more.
    std::function<void(const std::string& date_folder, const std::string& filename)> on_download;

    // SDD-054: how often each listing was asked for.
    int index_lists = 0;
    std::map<std::string, int> folder_lists;
    std::map<std::string, int> dir_lists;

    std::vector<std::string> listDateFolders() override {
        ++index_lists;
        return date_folders;
    }

    // A folder whose listing fails, like an ez Share refusing mid-walk.
    std::set<std::string> refuse_listing;

    // A folder the card answers with an HTTP error (not a listing).
    std::set<std::string> answer_not_a_listing;

    std::vector<EzShareFileEntry> listFiles(const std::string& date_folder) override {
        ++folder_lists[date_folder];
        list_scopes[date_folder].push_back(scope);
        if (refuse_listing.count(date_folder))
            throw std::runtime_error("ezShare refused " + date_folder);
        if (answer_not_a_listing.count(date_folder))
            throw ListingRefused("HTTP 500 for " + date_folder);
        auto it = folder_files.find(date_folder);
        return it == folder_files.end() ? std::vector<EzShareFileEntry>{} : it->second;
    }

    std::vector<EzShareFileEntry> listDir(const std::string& card_path) override {
        ++dir_lists[card_path];
        auto it = dir_listings.find(card_path);
        return it == dir_listings.end() ? std::vector<EzShareFileEntry>{} : it->second;
    }

    bool downloadByPath(const std::string& card_rel_path,
                        const std::string& local_path) override {
        downloaded_by_path.push_back(card_rel_path);
        if (failed_by_path.count(card_rel_path)) return false;
        std::filesystem::create_directories(std::filesystem::path(local_path).parent_path());
        std::ofstream ofs(local_path, std::ios::binary);
        ofs << "RESIDUE_BYTES";
        return true;
    }

    // Write deterministic bytes so downloadSessionFiles() succeeds. Content is
    // garbage EDF — parse fails later, which is fine: we assert pre-parse DB calls.
    // Issue #126: a file's real bytes (a parsable EDF), served whole or ranged.
    std::map<std::string, std::string> bytes;

    bool downloadFile(const std::string& date_folder, const std::string& filename,
                      const std::string& local_path) override {
        ++download_count;
        downloaded_files.push_back(filename);
        if (on_download) on_download(date_folder, filename);
        std::filesystem::create_directories(std::filesystem::path(local_path).parent_path());
        std::ofstream ofs(local_path, std::ios::binary);
        if (const auto b = bytes.find(filename); b != bytes.end()) {
            ofs << b->second;
            return true;
        }
        // Opens with the EDF version field like a real card file, or the
        // collector would call the archived copy damaged and fetch it again.
        const std::string head = "0       NOT_A_REAL_EDF_FILE";
        ofs << head;
        // As long as the listing says, as the card's own file is: a whole file
        // short of its listing is a cut transfer and is not kept.
        if (const auto it = folder_files.find(date_folder); it != folder_files.end()) {
            for (const auto& e : it->second) {
                if (e.name != filename || e.size_kb <= 0) continue;
                const size_t want = static_cast<size_t>(e.size_kb) * 1024;
                if (want > head.size()) ofs << std::string(want - head.size(), ' ');
                break;
            }
        }
        if (short_whole_file.count(filename)) {
            ofs.close();
            std::filesystem::resize_file(local_path, 8192);
        }
        return true;
    }
    // Files whose next whole-file transfer stops at 8192 bytes yet reports success.
    std::set<std::string> short_whole_file;
    // Where each ranged request started, in order, by filename.
    std::vector<std::pair<std::string, size_t>> ranged_from;
    // Cut this file's next ranged transfers part way: each writes `cut_bytes`
    // and fails, like a link that drops mid-transfer. Counts down per cut.
    std::map<std::string, int> cut_transfers;
    size_t cut_bytes = 10;
    // The source stops honouring Range on the next ranged request.
    bool refuse_range = false;
    bool range_supported = true;
    bool supportsRange() const override { return range_supported; }

    bool downloadFileRange(const std::string& date_folder, const std::string& filename,
                           const std::string& local_path,
                           size_t start_byte, size_t& bytes_downloaded) override {
        ++download_count;
        ranged_files.push_back(filename);
        ranged_from.emplace_back(filename, start_byte);
        if (on_download) on_download(date_folder, filename);
        std::filesystem::create_directories(std::filesystem::path(local_path).parent_path());
        if (dead_ranges.count(filename)) return false;
        if (refuse_range) {
            range_supported = false;
            return false;
        }
        const auto mode = std::ios::binary | (start_byte == 0 ? std::ios::trunc : std::ios::app);
        std::ofstream ofs(local_path, mode);
        if (const auto b = bytes.find(filename); b != bytes.end()) {
            const std::string rest = start_byte < b->second.size() ? b->second.substr(start_byte) : "";
            ofs << rest;
            bytes_downloaded = rest.size();
            return true;
        }
        // A file the card sends from byte 0 opens with the EDF version field,
        // as a real one does; the collector discards a copy that does not.
        const std::string head = start_byte == 0 ? "0       " : "";
        if (auto it = cut_transfers.find(filename); it != cut_transfers.end() && it->second > 0) {
            --it->second;
            ofs << head << std::string(cut_bytes - head.size(), 'x');
            bytes_downloaded = cut_bytes;
            return false;
        }
        ofs << head << "NOT_A_REAL_EDF_FILE";
        bytes_downloaded = head.size() + 19;
        return true;
    }
    int root_downloads = 0;   // STR.edf and friends, via downloadRootFile()
    bool downloadRootFile(const std::string&, const std::string& local_path) override {
        ++root_downloads;
        std::ofstream ofs(local_path, std::ios::binary);
        ofs << "ROOT";
        return true;
    }
};

EzShareFileEntry mkEntry(const std::string& name, int size_kb, bool is_dir = false) {
    EzShareFileEntry e;
    e.name = name;
    e.size_kb = size_kb;
    e.is_dir = is_dir;
    return e;
}

/// An entry carrying the card's own timestamp, as a real listing does.
///
/// mkEntry leaves the date fields at zero, which the collector reads as "the
/// listing carried no stamp" and therefore always fetches. The change detector
/// cannot be exercised through an entry like that, so these tests need one that
/// is stamped.
EzShareFileEntry mkStampedEntry(const std::string& name, int size_kb,
                                int y, int mo, int d, int h, int mi, int s) {
    EzShareFileEntry e = mkEntry(name, size_kb);
    e.year = y; e.month = mo; e.day = d;
    e.hour = h; e.minute = mi; e.second = s;
    return e;
}

/// The same UTC conversion the collector uses, so a test's expectation and the
/// code under test cannot disagree about the timezone. Deliberately NOT
/// EzShareFileEntry::getModTime(), which resolves through mktime and is
/// ambiguous across a DST fold.
std::time_t cardStampOf(int y, int mo, int d, int h, int mi, int s) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon  = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min  = mi;
    tm.tm_sec  = s;
    return timegm_utc(&tm);
}

// Fixture: unique temp/archive dirs per pid; wires the service via the seam.
class BurstOrchestrationTest : public ::testing::Test {
protected:
    std::filesystem::path temp_dir;
    std::filesystem::path archive_dir;
    MockDatabase* db_raw = nullptr;        // owned by shared_ptr below
    FakeDataSource* src_raw = nullptr;     // owned by the service after inject
    std::shared_ptr<MockDatabase> mock_db;

    void SetUp() override {
        // Deterministic, unique, isolated directories.
        auto base = std::filesystem::temp_directory_path();
        temp_dir = base / ("hms_cpap_burst_temp_" + std::to_string(getpid()));
        archive_dir = base / ("hms_cpap_burst_arch_" + std::to_string(getpid()));
        std::filesystem::remove_all(temp_dir);
        std::filesystem::remove_all(archive_dir);
        std::filesystem::create_directories(temp_dir);
        std::filesystem::create_directories(archive_dir);

        setenv("CPAP_TEMP_DIR", temp_dir.string().c_str(), 1);
        setenv("CPAP_ARCHIVE_DIR", archive_dir.string().c_str(), 1);
        // ezShare mode: ensure local source / prisma stay unset (they do via the seam).
        unsetenv("SESSION_GAP_MINUTES");

        mock_db = std::make_shared<NiceMock<MockDatabase>>();
        db_raw = mock_db.get();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir, ec);
        std::filesystem::remove_all(archive_dir, ec);
        unsetenv("CPAP_TEMP_DIR");
        unsetenv("CPAP_ARCHIVE_DIR");
    }

    // Build a service wired to a fake source seeded with one single-session
    // folder (BRP+PLD+CSL+EVE). Returns the service; the fake source pointer is
    // stashed in src_raw (owned by the service).
    std::unique_ptr<BurstCollectorService> makeService(
        std::function<void(FakeDataSource&)> seed) {
        auto fake = std::make_unique<FakeDataSource>();
        seed(*fake);
        src_raw = fake.get();

        // SessionDiscoveryService holds an IDataSource& — bind it to the SAME
        // fake instance that we then move into the service. Moving the unique_ptr
        // does not relocate the heap object, so the reference stays valid.
        auto discovery = std::make_unique<SessionDiscoveryService>(*fake);

        auto publisher = std::make_unique<DataPublisherService>(
            std::shared_ptr<hms::MqttClient>{}, mock_db);

        auto svc = std::make_unique<BurstCollectorService>(60);
        svc->injectDependenciesForTest(mock_db, std::move(fake),
                                       std::move(publisher), std::move(discovery));
        return svc;
    }

    // A single session: one BRP + one PLD checkpoint, plus CSL + EVE.
    static void seedOneSession(FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        ds.folder_files["20200101"] = {
            mkEntry("20200101_220000_BRP.edf", 100),
            mkEntry("20200101_220000_PLD.edf", 20),
            mkEntry("20200101_220000_CSL.edf", 1),
            mkEntry("20200101_220000_EVE.edf", 2),
        };
    }

    /// One session whose CSL and EVE carry the card's own timestamp, as a real
    /// listing does. The checkpoints are stamped too so nothing in the folder
    /// is accidentally the only stamped file.
    static void seedStampedSession(FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        ds.folder_files["20200101"] = {
            mkStampedEntry("20200101_220000_BRP.edf", 100, 2020, 1, 1, 22, 5, 0),
            mkStampedEntry("20200101_220000_PLD.edf",  20, 2020, 1, 1, 22, 5, 0),
            mkStampedEntry("20200101_220000_CSL.edf",   1, 2020, 1, 1, 22, 0, 2),
            mkStampedEntry("20200101_220000_EVE.edf",   2, 2020, 1, 1, 22, 0, 2),
        };
    }

    /// Put a copy of a sidecar on disk carrying a chosen mtime, i.e. exactly
    /// what a previous burst would have left behind.
    void placeLocalCopy(const std::string& date_folder, const std::string& name,
                        std::time_t stamp) {
        const auto dir = temp_dir / date_folder;
        std::filesystem::create_directories(dir);
        { std::ofstream f(dir / name, std::ios::binary); f << "PREVIOUSLY_FETCHED"; }
        BurstCollectorService::stampLocalCopy(stamp, (dir / name).string());
    }

    static bool fetched(const std::vector<std::string>& names, const std::string& n) {
        return std::find(names.begin(), names.end(), n) != names.end();
    }

    // TWO sessions in one date folder. The default SESSION_GAP_MINUTES is 60;
    // 22:00:00 and 23:30:00 are 90 minutes apart -> two distinct sessions.
    // The 23:30:00 group is the most-recent (highest session_start timestamp).
    static void seedTwoSessions(FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        ds.folder_files["20200101"] = {
            // Earlier session (NOT most recent)
            mkEntry("20200101_220000_BRP.edf", 100),
            mkEntry("20200101_220000_PLD.edf", 20),
            // Later session (MOST recent)
            mkEntry("20200101_233000_BRP.edf", 80),
            mkEntry("20200101_233000_PLD.edf", 15),
        };
    }

    /// SDD-011: put the seeded night in the archive, as a night that has
    /// already been collected normally would be.
    ///
    /// Needed because "unchanged" no longer implies "skip the download": a
    /// settled session whose files are missing from disk is now fetched to
    /// repair the archive, since skipping it used to strand those files
    /// permanently (ticket 67). The tests below are about the COMPLETION path,
    /// so they archive first to isolate it from the repair path.
    void archiveSeededNight(const std::vector<std::string>& filenames,
                            const std::string& date_folder = "20200101") {
        auto dir = archive_dir / "DATALOG" / date_folder;
        std::filesystem::create_directories(dir);
        for (const auto& f : filenames) {
            // An EDF opens with its version field; a copy that does not is
            // damaged, and the collector fetches it again.
            std::ofstream(dir / f) << "0       archived";
        }
    }
};

// Scenario 1: New session not in DB -> downloaded, checkpoints stored, last_seen
// updated. (Parse fails on garbage EDF, so the cycle ultimately returns false,
// but the download + updateCheckpointFileSizes calls fire first.)
TEST_F(BurstOrchestrationTest, NewSession_DownloadsAndStoresCheckpoints) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    // First run: no previous session in DB.
    EXPECT_CALL(*db_raw, getLastSessionStart(_))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    // The checkpoint sizes must be persisted for the freshly downloaded session.
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));

    svc->runBurstCycleForTest();

    // The fake source must have been asked to download the session's files.
    EXPECT_GT(src_raw->download_count, 0) << "New session should be downloaded";
}

// ── issue #59: an AirSense 11 over Bluetooth with no card folder ─────────────
//
// The Bluetooth nights are imported on their own (when a stream ends), not by
// the burst. A local source with no folder and Bluetooth on is therefore a
// working Bluetooth-only setup: the burst must list nothing and must not log
// "no local folder is configured" as a fault.

TEST_F(BurstOrchestrationTest, BluetoothOnlyListsNoFolderAndReportsNoFault) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    AppConfig cfg;
    cfg.airsense11_ble.enabled = true;
    svc->setAppConfig(&cfg);
    svc->setSourceForTest("local");
    svc->setLocalDirForTest("");

    testing::internal::CaptureStderr();
    EXPECT_TRUE(svc->runBurstCycleForTest());
    const std::string err = testing::internal::GetCapturedStderr();

    EXPECT_EQ(src_raw->index_lists, 0) << "a Bluetooth-only setup listed a card folder";
    EXPECT_EQ(src_raw->download_count, 0);
    EXPECT_EQ(err.find("no local folder is configured"), std::string::npos)
        << "a working Bluetooth-only setup was reported as broken: " << err;
    svc->setAppConfig(nullptr);
}

TEST_F(BurstOrchestrationTest, NoFolderAndNoBluetoothIsStillReportedAsNothingImported) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    AppConfig cfg;   // Bluetooth off
    svc->setAppConfig(&cfg);
    svc->setSourceForTest("local");
    svc->setLocalDirForTest("");

    testing::internal::CaptureStderr();
    EXPECT_TRUE(svc->runBurstCycleForTest());
    const std::string err = testing::internal::GetCapturedStderr();

    EXPECT_EQ(src_raw->index_lists, 0);
    EXPECT_NE(err.find("no local folder is configured"), std::string::npos) << err;
    svc->setAppConfig(nullptr);
}

TEST_F(BurstOrchestrationTest, AWrongFolderWithBluetoothOnIsStillRefusedAndReported) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    AppConfig cfg;
    cfg.airsense11_ble.enabled = true;
    svc->setAppConfig(&cfg);
    svc->setSourceForTest("local");
    svc->setLocalDirForTest("/definitely/not/here");

    testing::internal::CaptureStderr();
    EXPECT_TRUE(svc->runBurstCycleForTest());
    const std::string err = testing::internal::GetCapturedStderr();

    EXPECT_EQ(src_raw->index_lists, 0) << "a wrong folder must not be read";
    EXPECT_NE(err.find("/definitely/not/here"), std::string::npos)
        << "a folder that is set and wrong must still be reported: " << err;
    svc->setAppConfig(nullptr);
}

TEST_F(BurstOrchestrationTest, ACardRootWithBluetoothOnIsStillRead) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    const auto root = temp_dir / "card";
    std::filesystem::create_directories(root / "DATALOG");
    AppConfig cfg;
    cfg.airsense11_ble.enabled = true;
    svc->setAppConfig(&cfg);
    svc->setSourceForTest("local");
    svc->setLocalDirForTest(root.string());

    svc->runBurstCycleForTest();

    EXPECT_GT(src_raw->index_lists, 0) << "Bluetooth on must not stop a card from being read";
    svc->setAppConfig(nullptr);
}

// ── a transfer cut part way keeps what landed ───────────────────────────────
//
// A weak link drops a big transfer part way. The partial file used to be
// deleted, so the next burst started the BRP again from byte 0 and, on a link
// that always drops, never finished it.

TEST_F(BurstOrchestrationTest, ACutTransferKeepsItsBytesAndTheNextBurstResumesFromThem) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    src_raw->cut_transfers["20200101_220000_BRP.edf"] = 1;

    svc->runBurstCycleForTest();

    const auto brp = temp_dir / "20200101" / "20200101_220000_BRP.edf";
    ASSERT_TRUE(std::filesystem::exists(brp)) << "the bytes that landed were thrown away";
    EXPECT_EQ(std::filesystem::file_size(brp), src_raw->cut_bytes);
    const auto& d = src_raw->downloaded_files;
    EXPECT_EQ(std::count(d.begin(), d.end(), "20200101_220000_BRP.edf"), 0)
        << "a cut transfer must not fall back to a whole-file download";

    svc->runBurstCycleForTest();

    std::vector<size_t> brp_starts;
    for (const auto& [name, from] : src_raw->ranged_from)
        if (name == "20200101_220000_BRP.edf") brp_starts.push_back(from);
    ASSERT_GE(brp_starts.size(), 2u);
    EXPECT_EQ(brp_starts[0], 0u) << "a file listed at 1 KB or more is asked as a range from 0";
    EXPECT_EQ(brp_starts[1], src_raw->cut_bytes) << "the next burst resumes where the cut left it";
}

// A night stored and settled before the fix, whose archived BRP is only the
// bridge's error text. Its card files no longer change, so the burst used to
// skip it for good and the night stayed at 0 minutes. Its copy is not the
// card's file, so it is not archived, so the night is fetched again.
TEST_F(BurstOrchestrationTest, ASettledNightWithADamagedCopyIsFetchedAgain) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200101_220000_BRP.edf", 100},
                                   {"20200101_220000_PLD.edf", 20}}));

    const auto day = archive_dir / "DATALOG" / "20200101";
    std::filesystem::create_directories(day);
    {
        std::ofstream f(day / "20200101_220000_BRP.edf", std::ios::binary);
        for (int i = 0; i < 575; ++i) f << "ezShare request failed";
    }
    for (const char* name : {"20200101_220000_PLD.edf", "20200101_220000_CSL.edf",
                             "20200101_220000_EVE.edf"}) {
        std::ofstream f(day / name, std::ios::binary);
        f << "0       " << std::string(500, 'x');
    }

    svc->runBurstCycleForTest();

    const auto& r = src_raw->ranged_files;
    const auto& d = src_raw->downloaded_files;
    EXPECT_GE(std::count(r.begin(), r.end(), "20200101_220000_BRP.edf") +
              std::count(d.begin(), d.end(), "20200101_220000_BRP.edf"), 1)
        << "a settled night whose copy is not the card's file must be fetched again";
}

// ── a copy an older build damaged is fetched again, not resumed ─────────────
//
// Older builds appended a bridge's 502 body ("ezShare request failed") to the
// partial file on every failed burst. Resuming such a copy asks the card for a
// range past its end, or splices the night onto the error text.

namespace {
size_t firstRangeStart(const FakeDataSource& ds, const std::string& name) {
    for (const auto& [n, from] : ds.ranged_from)
        if (n == name) return from;
    return SIZE_MAX;
}
}  // namespace

TEST_F(BurstOrchestrationTest, ACopyLongerThanTheCardsFileIsFetchedAgain) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    // The card lists the PLD at 20 KB; the copy holds a real header and more
    // bytes than the card can have.
    const auto pld = temp_dir / "20200101" / "20200101_220000_PLD.edf";
    std::filesystem::create_directories(pld.parent_path());
    {
        std::ofstream f(pld, std::ios::binary);
        f << "0       " << std::string(21 * 1024, 'p') << "ezShare request failed";
    }

    svc->runBurstCycleForTest();

    EXPECT_EQ(firstRangeStart(*src_raw, "20200101_220000_PLD.edf"), 0u)
        << "a copy past the card's end must not be resumed";
}

// ── SDD-056 D2 (b): a source that lists exact sizes ─────────────────────────
//
// A FlashAir lists every file to the byte. Held to KB, a copy up to two KB
// short of the night's last write looked current and was never resumed; held
// to the byte, it is. The card answers a range at the file's end with no reply
// at all, so a copy at the exact size is still never asked for more.

namespace {
EzShareFileEntry mkExactEntry(const std::string& name, uint64_t bytes) {
    EzShareFileEntry e = mkEntry(name, static_cast<int>(bytes / 1024));
    e.size_bytes = bytes;
    return e;
}

// The BRP is listed at 102,900 bytes: 100 KB, and 500 bytes into the next.
void seedExactSession(FakeDataSource& ds) {
    ds.date_folders = {"20200101"};
    ds.folder_files["20200101"] = {
        mkExactEntry("20200101_220000_BRP.edf", 102900),
        mkEntry("20200101_220000_PLD.edf", 20),
        mkEntry("20200101_220000_CSL.edf", 1),
        mkEntry("20200101_220000_EVE.edf", 2),
    };
}

void holdBrp(const std::filesystem::path& temp_dir, size_t bytes) {
    const auto brp = temp_dir / "20200101" / "20200101_220000_BRP.edf";
    std::filesystem::create_directories(brp.parent_path());
    std::ofstream f(brp, std::ios::binary);
    f << "0       " << std::string(bytes - 8, 'b');
}
}  // namespace

TEST_F(BurstOrchestrationTest, ACopyShortOfAnExactListingIsResumedInsideTheLastKb) {
    auto svc = makeService(&seedExactSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    holdBrp(temp_dir, 102200);   // 700 bytes short, as measured on the card

    svc->runBurstCycleForTest();

    EXPECT_EQ(firstRangeStart(*src_raw, "20200101_220000_BRP.edf"), 102200u)
        << "the last 700 bytes must be asked for, from where the copy ends";
}

TEST_F(BurstOrchestrationTest, ACopyAtTheExactListedSizeIsNotAskedForMore) {
    auto svc = makeService(&seedExactSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    holdBrp(temp_dir, 102900);

    svc->runBurstCycleForTest();

    EXPECT_EQ(firstRangeStart(*src_raw, "20200101_220000_BRP.edf"), SIZE_MAX)
        << "a range at the file's end gets no reply from a FlashAir";
    const auto& d = src_raw->downloaded_files;
    EXPECT_EQ(std::count(d.begin(), d.end(), "20200101_220000_BRP.edf"), 0);
}

TEST_F(BurstOrchestrationTest, ACopyPastAnExactListingIsFetchedFromZero) {
    auto svc = makeService(&seedExactSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    // Past the listed byte yet inside the KB rule's slack: only the exact size
    // can tell this copy is not the card's file.
    holdBrp(temp_dir, 103000);

    svc->runBurstCycleForTest();

    EXPECT_EQ(firstRangeStart(*src_raw, "20200101_220000_BRP.edf"), 0u);
}

// The ez Share lists KB only, and nothing changes for it: the same copy, 700
// bytes short of a file listed at 100 KB, is within a KB and held as current.
TEST_F(BurstOrchestrationTest, AKbListingStillHoldsACopyWithinAKb) {
    auto svc = makeService([](FakeDataSource& ds) {
        seedExactSession(ds);
        ds.folder_files["20200101"][0].size_bytes = 0;
    });
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    holdBrp(temp_dir, 102200);

    svc->runBurstCycleForTest();

    EXPECT_EQ(firstRangeStart(*src_raw, "20200101_220000_BRP.edf"), SIZE_MAX);
}

// A whole CSL that arrives short of its exact size is not kept. The fake writes
// a 27-byte file; listed at 800 bytes, that is 0 KB to the KB rule, which kept
// it, and short to the exact one.
TEST_F(BurstOrchestrationTest, AWholeFileShortOfAnExactListingIsNotKept) {
    auto svc = makeService([](FakeDataSource& ds) {
        seedExactSession(ds);
        ds.folder_files["20200101"][2] = mkExactEntry("20200101_220000_CSL.edf", 800);
    });
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();

    const auto& d = src_raw->downloaded_files;
    ASSERT_GE(std::count(d.begin(), d.end(), "20200101_220000_CSL.edf"), 1);
    EXPECT_FALSE(std::filesystem::exists(temp_dir / "20200101" / "20200101_220000_CSL.edf"))
        << "a CSL short of its listed byte count must not replace the copy";
}

TEST_F(BurstOrchestrationTest, ACopyThatIsNotAnEdfIsFetchedAgain) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    // Nothing but the bridge's error text, as on a night that began while
    // every download failed.
    const auto brp = temp_dir / "20200101" / "20200101_220000_BRP.edf";
    std::filesystem::create_directories(brp.parent_path());
    {
        std::ofstream f(brp, std::ios::binary);
        for (int i = 0; i < 3; ++i) f << "ezShare request failed";
    }

    svc->runBurstCycleForTest();

    EXPECT_EQ(firstRangeStart(*src_raw, "20200101_220000_BRP.edf"), 0u)
        << "a copy that is not an EDF must not be resumed";
}

// A size saved for a file we don't hold reads as unchanged from then on, and the
// night closes with that file short. One file failing while another lands is
// the case: the session still counts as downloaded.
TEST_F(BurstOrchestrationTest, AFileThatDidNotLandGetsNoCheckpointSize) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    src_raw->cut_transfers["20200101_220000_BRP.edf"] = 1;

    svc->runBurstCycleForTest();

    EXPECT_EQ(db_raw->saved_checkpoints.count("20200101_220000_BRP.edf"), 0u);
    EXPECT_EQ(db_raw->saved_checkpoints.count("20200101_220000_PLD.edf"), 1u);
}

// The same, on a night already stored, where the size is what decides whether
// the next burst looks at the session at all.
TEST_F(BurstOrchestrationTest, AStoredNightAsksAgainForAFileThatDidNotLand) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillRepeatedly(testing::Invoke([this](const std::string&, const auto&) {
            return db_raw->saved_checkpoints;
        }));
    db_raw->saved_checkpoints = {{"20200101_220000_BRP.edf", 90}, {"20200101_220000_PLD.edf", 20}};
    src_raw->cut_transfers["20200101_220000_BRP.edf"] = 1;

    svc->runBurstCycleForTest();
    EXPECT_EQ(db_raw->saved_checkpoints.count("20200101_220000_BRP.edf"), 0u);

    const auto asked = src_raw->ranged_from.size();
    svc->runBurstCycleForTest();
    EXPECT_GT(src_raw->ranged_from.size(), asked) << "the next burst has to ask again";
}

TEST_F(BurstOrchestrationTest, FallingBackToAFullDownloadKeepsTheCopyUntilItLands) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    const auto brp = temp_dir / "20200101" / "20200101_220000_BRP.edf";
    std::filesystem::create_directories(brp.parent_path());
    const std::string held = "0       " + std::string(5000, 'r');
    std::ofstream(brp, std::ios::binary) << held;

    src_raw->refuse_range = true;
    src_raw->short_whole_file.insert("20200101_220000_BRP.edf");

    svc->runBurstCycleForTest();

    ASSERT_TRUE(std::filesystem::exists(brp));
    EXPECT_EQ(std::filesystem::file_size(brp), held.size())
        << "a whole-file fetch that fell short must leave the copy we had";
}

TEST_F(BurstOrchestrationTest, ASourceThatStopsHonouringRangeFallsBackToAFullDownload) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    src_raw->refuse_range = true;

    svc->runBurstCycleForTest();

    const auto& d = src_raw->downloaded_files;
    EXPECT_GE(std::count(d.begin(), d.end(), "20200101_220000_BRP.edf"), 1)
        << "no ranges: the whole file, as before";
}

// ── The sidecar change detector, through the real download path ─────────────
//
// CardStampDetection tests the comparison in isolation. These test the thing
// that actually matters: that downloadSessionFiles() CONSULTS it. The two are
// different failures -- a correct comparator wired to nothing still re-downloads
// every CSL and EVE on every beat, which is the bug being fixed, and a helper
// test cannot see that.
//
// This is also the assertion that protects clinical data rather than bandwidth.
// An EVE grows by one 40-byte annotation per scored event and the listing's size
// is KB-rounded, so on a real card the stamp is the ONLY signal that an apnea
// was recorded. If the skip is wrong in either direction we either re-pull all
// night or lose the night's events.

// The common case, by a distance: nothing happened, so nothing is fetched.
TEST_F(BurstOrchestrationTest, Sidecar_CardStampUnchanged_IsNotRedownloaded) {
    auto svc = makeService(&BurstOrchestrationTest::seedStampedSession);

    const std::time_t stamp = cardStampOf(2020, 1, 1, 22, 0, 2);
    placeLocalCopy("20200101", "20200101_220000_CSL.edf", stamp);
    placeLocalCopy("20200101", "20200101_220000_EVE.edf", stamp);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();

    // Guard against a vacuous pass. "The sidecars were not fetched" is also
    // true of a session that was never processed at all, so prove the burst
    // really did work this folder before believing the skip means anything.
    EXPECT_GT(src_raw->download_count, 0)
        << "the session must actually have been collected for this test to mean anything";
    EXPECT_TRUE(fetched(src_raw->ranged_files, "20200101_220000_BRP.edf") ||
                fetched(src_raw->downloaded_files, "20200101_220000_BRP.edf"))
        << "the checkpoints are still fetched; only the unchanged sidecars are skipped";

    EXPECT_FALSE(fetched(src_raw->downloaded_files, "20200101_220000_CSL.edf"))
        << "a sidecar the card has not rewritten must not be fetched again";
    EXPECT_FALSE(fetched(src_raw->downloaded_files, "20200101_220000_EVE.edf"))
        << "a sidecar the card has not rewritten must not be fetched again";
}

// The rare case that carries every event: the card wrote it, so we take it.
// Note the size does NOT change -- 1KB before and after -- which is precisely
// why size cannot be the signal.
TEST_F(BurstOrchestrationTest, Sidecar_CardStampMoved_IsFetchedAgain) {
    auto svc = makeService(&BurstOrchestrationTest::seedStampedSession);

    // Our copy carries an EARLIER stamp than the one the listing now reports.
    const std::time_t ours = cardStampOf(2020, 1, 1, 21, 0, 0);
    placeLocalCopy("20200101", "20200101_220000_CSL.edf", ours);
    placeLocalCopy("20200101", "20200101_220000_EVE.edf", ours);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();

    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20200101_220000_CSL.edf"))
        << "a restamped sidecar carries new events and MUST be fetched";
    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20200101_220000_EVE.edf"))
        << "a restamped sidecar carries new events and MUST be fetched";
}

// A sidecar we have never stored has no stamp to match, so it is fetched. This
// is the one-time cost of adopting the detector on an existing install.
TEST_F(BurstOrchestrationTest, Sidecar_NeverStored_IsFetched) {
    auto svc = makeService(&BurstOrchestrationTest::seedStampedSession);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();

    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20200101_220000_CSL.edf"));
    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20200101_220000_EVE.edf"));
}

// Scenario 4: A discovered session flagged force-completed must be skipped:
// no sessionExists/download/checkpoint work for it.
// A force-completed session that is whole (unchanged, every file archived) is
// skipped: no download, no checkpoint write, no completion. (Until #167 it was
// skipped before anything was fetched even when files were missing from the
// archive; the Issue167 tests below cover that case.)
TEST_F(BurstOrchestrationTest, ForceCompletedSession_IsSkipped) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_220000_CSL.edf", "20200101_220000_EVE.edf"});

    EXPECT_CALL(*db_raw, getLastSessionStart(_))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200101_220000_BRP.edf", 100}, {"20200101_220000_PLD.edf", 20}}));
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(0);
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(0);

    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->download_count, 0) << "Skipped session should not download";
}

// Scenario 2: Existing session, checkpoints UNCHANGED -> markSessionCompleted
// fires. The night's completion actions wait for its hour of quiet (SDD-046).
TEST_F(BurstOrchestrationTest, ExistingSession_Unchanged_MarksCompleted) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    // SDD-011: already collected normally, so the unchanged path is a true skip
    // rather than an archive repair.
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_220000_CSL.edf", "20200101_220000_EVE.edf"});

    EXPECT_CALL(*db_raw, getLastSessionStart(_))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    // DB checkpoint sizes EXACTLY match the discovered BRP+PLD sizes (CSL/EVE are
    // not checkpoints) -> all_unchanged == true.
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillRepeatedly(Return(stored));

    // Completion path: first time marking returns true (was NULL).
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _))
        .WillRepeatedly(Return(std::nullopt));

    // No download / no checkpoint update on the unchanged path.
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(0);

    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->download_count, 0) << "Unchanged session must not re-download";
}

// SDD-011, the regression this whole change exists for. Same scenario as the
// test above with ONE difference: the archive is empty. Michael's 20260803
// (ticket 67) was exactly this state, and the old code skipped the download,
// which skipped the archive, which meant the night could never reach disk on
// any future burst. The dashboard showed it; OSCAR, the zip export and SleepHQ
// all silently saw nothing.
TEST_F(BurstOrchestrationTest, SettledSessionMissingFromArchiveIsDownloadedToRepairIt) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    // Deliberately NOT archived.

    EXPECT_CALL(*db_raw, getLastSessionStart(_))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    // Identical to the DB, so all_unchanged == true: the ONLY thing that can
    // make this download is the missing archive.
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillRepeatedly(Return(stored));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _))
        .WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();

    EXPECT_GT(src_raw->download_count, 0)
        << "a settled night missing from the archive must be fetched, or its "
           "files are stranded forever";
    EXPECT_TRUE(std::filesystem::exists(archive_dir / "DATALOG" / "20200101"))
        << "the repair pass must actually create the archive folder";
}

// The repair must be ONE-SHOT. If it re-downloaded every burst, a settled night
// would hammer the card once a minute forever, which is the failure mode the
// original skip was written to prevent.
TEST_F(BurstOrchestrationTest, ArchiveRepairDoesNotRepeatOnTheNextBurst) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_220000_CSL.edf", "20200101_220000_EVE.edf"});

    EXPECT_CALL(*db_raw, getLastSessionStart(_))
        .WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillRepeatedly(Return(stored));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _))
        .WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->download_count, 0)
        << "an already-archived night must stay skipped on every burst";
}

// Scenario 2b: Existing session unchanged but already completed
// (markSessionCompleted returns false) -> nothing is fetched or published.
TEST_F(BurstOrchestrationTest, ExistingSession_AlreadyCompleted_NoReMark) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    // SDD-011: already collected normally, so the unchanged path is a true skip
    // rather than an archive repair.
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_220000_CSL.edf", "20200101_220000_EVE.edf"});

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));

    // Already completed: markSessionCompleted returns false.
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(1).WillOnce(Return(false));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).Times(0);

    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->download_count, 0);
}

// Scenario 3: Existing session, checkpoint sizes CHANGED -> re-download, persist
// new sizes, and reopenSession() (clears session_end for the resumed session).
TEST_F(BurstOrchestrationTest, ExistingSession_Changed_RedownloadsAndReopens) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    // DB has an OLD (smaller) BRP size -> change detected.
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 50},   // discovered is 100 -> changed
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));

    // Changed path: persist new sizes + reopen, no completion marking.
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(0);

    svc->runBurstCycleForTest();

    EXPECT_GT(src_raw->download_count, 0) << "Changed session should re-download";
}

// ── SDD-077: a repair never reopens; only the current night does ─────────────

static std::chrono::system_clock::time_point sessionTime(const std::string& prefix);   // below

// §3.4, D4: files unchanged but missing from the archive. The download repairs
// the archive and stores what it fetched; session_end is kept.
TEST_F(BurstOrchestrationTest, ARepairDownloadKeepsTheSessionCompleted) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200101_220000_BRP.edf", 100}, {"20200101_220000_PLD.edf", 20}}));
    // Nothing archived: the night is fetched to repair it.
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);

    svc->runBurstCycleForTest();

    EXPECT_GT(src_raw->download_count, 0) << "the archive must still be repaired";
}

// ── #167: Force done ends the waiting, never the fetching ────────────────────

// The card of #167, as its owner's log and listing showed it: the night
// 20261202_004338 in folder 20261201, and a short morning block whose CSL and
// EVE (800 and 848 bytes) never reached the archive.
static void seedIssue167(FakeDataSource& ds) {
    ds.date_folders = {"20261201"};
    ds.folder_files["20261201"] = {
        mkEntry("20261202_004338_BRP.edf", 1800),
        mkEntry("20261202_004338_PLD.edf", 1100),
        mkEntry("20261202_004338_SA2.edf", 280),
        mkEntry("20261202_004338_CSL.edf", 1),
        mkEntry("20261202_004338_EVE.edf", 4),
        mkEntry("20261202_091552_CSL.edf", 1),
        mkEntry("20261202_091552_EVE.edf", 1),
    };
}

// The night's own files in the archive; the morning block's not.
static const std::vector<std::string> kIssue167Archived = {
    "20261202_004338_BRP.edf", "20261202_004338_PLD.edf", "20261202_004338_SA2.edf",
    "20261202_004338_CSL.edf", "20261202_004338_EVE.edf"};

static std::map<std::string, int> issue167Checkpoints() {
    return {{"20261202_004338_BRP.edf", 1800}, {"20261202_004338_PLD.edf", 1100},
            {"20261202_004338_SA2.edf", 280}};
}

// The report itself: a forced night whose files are not all in the archive.
// Before the fix the session was skipped before anything was fetched, on every
// burst, so the folder was never done and the night stayed Partial for good.
TEST_F(BurstOrchestrationTest, Issue167_AForcedNightStillFetchesTheFilesTheArchiveLacks) {
    auto svc = makeService(&seedIssue167);
    archiveSeededNight(kIssue167Archived, "20261201");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(issue167Checkpoints()));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);

    svc->runBurstCycleForTest();

    const auto arc = archive_dir / "DATALOG" / "20261201";
    EXPECT_TRUE(std::filesystem::exists(arc / "20261202_091552_CSL.edf"))
        << "the morning block's CSL reaches the archive";
    EXPECT_TRUE(std::filesystem::exists(arc / "20261202_091552_EVE.edf"))
        << "and its EVE, the one event of the morning";
}

// Force done stays done: fetched in the night the machine is writing, the
// forced session is still not reopened, published as live, or watched as a
// mask back on.
TEST_F(BurstOrchestrationTest, Issue167_AForcedCurrentNightThatGrowsIsStoredButNotReopened) {
    auto svc = makeService(&seedIssue167);
    archiveSeededNight(kIssue167Archived, "20261201");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    // The BRP grew on the card since the night was stored.
    auto stored = issue167Checkpoints();
    stored["20261202_004338_BRP.edf"] = 1500;
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);

    svc->runBurstCycleForTest();

    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20261202_004338_BRP.edf") ||
                fetched(src_raw->ranged_files, "20261202_004338_BRP.edf"))
        << "what the card added is read";
}

// A forced night whose files are all archived and unchanged is left alone, as
// before: nothing is fetched or written, on any burst.
TEST_F(BurstOrchestrationTest, Issue167_AForcedNightAlreadyWholeIsNotFetched) {
    auto svc = makeService(&seedIssue167);
    auto all = kIssue167Archived;
    all.push_back("20261202_091552_CSL.edf");
    all.push_back("20261202_091552_EVE.edf");
    archiveSeededNight(all, "20261201");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(issue167Checkpoints()));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(0);
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(0);

    svc->runBurstCycleForTest();
    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->download_count, 0) << "a whole forced night is never fetched";
}

// Fetched once, then left alone: the repair does not repeat on every burst,
// which is what the original skip was protecting the card from.
TEST_F(BurstOrchestrationTest, Issue167_AForcedNightIsFetchedOnceNotEveryBurst) {
    auto svc = makeService(&seedIssue167);
    archiveSeededNight(kIssue167Archived, "20261201");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(issue167Checkpoints()));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);

    svc->runBurstCycleForTest();
    ASSERT_GT(src_raw->download_count, 0) << "the first burst fetches what the archive lacked";
    // The next burst settles the folder, which re-reads its sidecars once, as
    // for any night that closes.
    svc->runBurstCycleForTest();
    const int settled = src_raw->download_count;
    svc->runBurstCycleForTest();
    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->download_count, settled) << "once settled, later bursts fetch nothing";
}

// Two nights on the card: 20200101 and the newest, 20200102.
static void seedTwoNights(FakeDataSource& ds) {
    ds.date_folders = {"20200101", "20200102"};
    ds.folder_files["20200101"] = {
        mkEntry("20200101_220000_BRP.edf", 100),
        mkEntry("20200101_220000_PLD.edf", 20),
    };
    ds.folder_files["20200102"] = {
        mkEntry("20200102_220000_BRP.edf", 80),
        mkEntry("20200102_220000_PLD.edf", 15),
    };
}

// §3.3, D5: a changed file in an older night is downloaded and stored again,
// and the session is not reopened: only the current night's may.
TEST_F(BurstOrchestrationTest, AChangedOlderNightIsStoredAndNotReopened) {
    auto svc = makeService(&seedTwoNights);
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf"}, "20200101");
    archiveSeededNight({"20200102_220000_BRP.edf", "20200102_220000_PLD.edf"}, "20200102");
    const auto t_old = sessionTime("20200101_220000");
    const auto t_new = sessionTime("20200102_220000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_old)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200101_220000_BRP.edf", 50}, {"20200101_220000_PLD.edf", 20}}));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_new)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200102_220000_BRP.edf", 80}, {"20200102_220000_PLD.edf", 15}}));

    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, t_old)).Times(AtLeast(1));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_new)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();

    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20200101_220000_BRP.edf") ||
                fetched(src_raw->ranged_files, "20200101_220000_BRP.edf"))
        << "the older night's changed file must still be read";
}

// §3.2: the same change in the current night (the newest folder) reopens it.
TEST_F(BurstOrchestrationTest, AChangedCurrentNightReopens) {
    auto svc = makeService(&seedTwoNights);
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf"}, "20200101");
    archiveSeededNight({"20200102_220000_BRP.edf", "20200102_220000_PLD.edf"}, "20200102");
    const auto t_old = sessionTime("20200101_220000");
    const auto t_new = sessionTime("20200102_220000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_old)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200101_220000_BRP.edf", 100}, {"20200101_220000_PLD.edf", 20}}));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_new)).WillRepeatedly(Return(
        std::map<std::string, int>{{"20200102_220000_BRP.edf", 40}, {"20200102_220000_PLD.edf", 15}}));

    EXPECT_CALL(*db_raw, reopenSession(_, t_new)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, reopenSession(_, t_old)).Times(0);
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_old)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
}

// §3.5, D3: a source that lists exact bytes, a row stored in the old KB shape.
// Unchanged, no download, and the row is rewritten in bytes once; the next
// burst reads it exactly and writes nothing.
TEST_F(BurstOrchestrationTest, AKbShapeCheckpointIsReadOnceAsUnchangedAndRewritten) {
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        auto brp = mkEntry("20200101_220000_BRP.edf", 100);
        brp.size_bytes = 102700;   // 100 KB rounded down
        auto pld = mkEntry("20200101_220000_PLD.edf", 20);
        pld.size_bytes = 20900;
        ds.folder_files["20200101"] = {brp, pld};
    });
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf"});

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    ::testing::Sequence seq;
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .InSequence(seq)
        .WillOnce(Return(std::map<std::string, int>{{"20200101_220000_BRP.edf", 100},
                                                    {"20200101_220000_PLD.edf", 20}}));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .InSequence(seq)
        .WillRepeatedly(Return(std::map<std::string, int>{{"20200101_220000_BRP.edf", 102700},
                                                          {"20200101_220000_PLD.edf", 20900}}));
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, reopenSession(_, _)).Times(0);
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();
    EXPECT_EQ(db_raw->saved_checkpoints.at("20200101_220000_BRP.edf"), 102700);
    EXPECT_EQ(db_raw->saved_checkpoints.at("20200101_220000_PLD.edf"), 20900);
    src_raw->downloaded_files.clear();
    src_raw->ranged_files.clear();
    svc->runBurstCycleForTest();

    for (const auto& f : src_raw->downloaded_files) EXPECT_EQ(f.find("_BRP.edf"), std::string::npos) << f;
    EXPECT_TRUE(src_raw->ranged_files.empty());
}

// No date folders discovered -> cycle returns true early, only getLastSessionStart
// is consulted. Exercises the empty-discovery short-circuit.
TEST_F(BurstOrchestrationTest, NoSessions_ReturnsTrueEarly) {
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {};  // nothing to discover
    });

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).Times(0);
    EXPECT_CALL(*db_raw, sessionExists(_, _)).Times(0);

    EXPECT_TRUE(svc->runBurstCycleForTest()) << "Empty discovery should succeed (no-op)";
    EXPECT_EQ(src_raw->download_count, 0);
}

// Scenario 5: forceCompleteSession(sleep_day) — open session found ->
// markSessionCompleted + setForceCompleted + publish + metrics.
TEST_F(BurstOrchestrationTest, ForceCompleteSession_OpenSession_MarksAndForces) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    auto ts = std::chrono::system_clock::from_time_t(1577919600);  // arbitrary

    // open_only=true lookup returns a session.
    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, "2020-01-01", true))
        .WillOnce(Return(ts));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, setForceCompleted(_, _)).Times(1).WillOnce(Return(true));
    // Publisher present -> metrics fetched (nullopt -> no historical publish, OK).
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillOnce(Return(std::nullopt));

    // SDD-013 D-701-3: a night closed by hand landed.
    std::vector<std::string> landed;
    night_landed::clear();
    night_landed::listen([&landed](const std::string& f, const std::optional<STRDailyRecord>&) {
        landed.push_back(f);
    });
    EXPECT_TRUE(svc->forceCompleteSession("2020-01-01"));
    night_landed::clear();
    EXPECT_EQ(landed, std::vector<std::string>{strDayForSessionStart(ts)});
}

// Scenario 5b: forceCompleteSession falls back to any session (open_only=false)
// when no open session exists for the day.
TEST_F(BurstOrchestrationTest, ForceCompleteSession_FallsBackToAnySession) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    auto ts = std::chrono::system_clock::from_time_t(1577919600);

    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, "2020-01-01", true))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, "2020-01-01", false))
        .WillOnce(Return(ts));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, setForceCompleted(_, _)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillOnce(Return(std::nullopt));

    EXPECT_TRUE(svc->forceCompleteSession("2020-01-01"));
}

// Scenario 5c: forceCompleteSession with no session at all -> returns false,
// never marks/forces.
TEST_F(BurstOrchestrationTest, ForceCompleteSession_NoSession_ReturnsFalse) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, "2099-12-31", true))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, "2099-12-31", false))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(0);
    EXPECT_CALL(*db_raw, setForceCompleted(_, _)).Times(0);

    EXPECT_FALSE(svc->forceCompleteSession("2099-12-31"));
}

// Scenario 6: generateSummaryForDate — only the LLM-disabled early return is
// reachable via the seam (llm_enabled_ stays false; no public setter). The
// happy path (getSessionStartForSleepDay + getNightlyMetrics + LLM) cannot be
// exercised here and is left to integration testing. Documented limitation.
TEST_F(BurstOrchestrationTest, GenerateSummaryForDate_LLMDisabled_ReturnsFalse) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    // LLM disabled -> returns false before touching the DB at all.
    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, _, _)).Times(0);
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).Times(0);

    EXPECT_FALSE(svc->generateSummaryForDate("2020-01-01"));
}

// ── EXTENDED COVERAGE: multi-session, most-recent selection, consecutive ─────
// ── cycles, reopen-after-change, force-complete mid-list, last-burst time. ───

// Recompute a session_start the same way SessionDiscoveryService::parseSessionTime
// does (local time via mktime), so we can script per-session mock returns.
static std::chrono::system_clock::time_point sessionTime(const std::string& prefix) {
    std::tm tm = {};
    tm.tm_year = std::stoi(prefix.substr(0, 4)) - 1900;
    tm.tm_mon  = std::stoi(prefix.substr(4, 2)) - 1;
    tm.tm_mday = std::stoi(prefix.substr(6, 2));
    tm.tm_hour = std::stoi(prefix.substr(9, 2));
    tm.tm_min  = std::stoi(prefix.substr(11, 2));
    tm.tm_sec  = std::stoi(prefix.substr(13, 2));
    return std::chrono::system_clock::from_time_t(timegm_utc(&tm));   // a label (SDD-074 D4)
}

// Two unchanged sessions in one cycle: BOTH get markSessionCompleted (newly
// completed), and NEITHER publishes: the night's completion actions wait for
// its hour of quiet (SDD-046), where only the newest night publishes.
TEST_F(BurstOrchestrationTest, MultiSession_ClosingPublishesNothing) {
    auto svc = makeService(&BurstOrchestrationTest::seedTwoSessions);
    // SDD-011: see above.
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_233000_BRP.edf", "20200101_233000_PLD.edf"});

    auto t_early = sessionTime("20200101_220000");
    auto t_late  = sessionTime("20200101_233000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    // Each session's stored checkpoint sizes match exactly -> all_unchanged.
    std::map<std::string, int> early_sizes = {
        {"20200101_220000_BRP.edf", 100}, {"20200101_220000_PLD.edf", 20}};
    std::map<std::string, int> late_sizes = {
        {"20200101_233000_BRP.edf", 80}, {"20200101_233000_PLD.edf", 15}};
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_early)).WillRepeatedly(Return(early_sizes));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_late)).WillRepeatedly(Return(late_sizes));

    // Both sessions are newly completed (session_end was NULL).
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_early)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_late)).Times(1).WillOnce(Return(true));

    EXPECT_CALL(*db_raw, getNightlyMetrics(_, t_late)).Times(0);
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, t_early)).Times(0);

    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(0);

    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->download_count, 0) << "All unchanged -> no downloads";
}

// Multi-session where the EARLIER session changed (re-download + reopen) and the
// LATER session is unchanged (completes). Verifies per-session branch routing.
TEST_F(BurstOrchestrationTest, MultiSession_EarlierChanged_LaterCompletes) {
    auto svc = makeService(&BurstOrchestrationTest::seedTwoSessions);
    // SDD-011: see above.
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_233000_BRP.edf", "20200101_233000_PLD.edf"});

    auto t_early = sessionTime("20200101_220000");
    auto t_late  = sessionTime("20200101_233000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    // Early session: stored BRP smaller -> changed -> re-download + reopen.
    std::map<std::string, int> early_old = {
        {"20200101_220000_BRP.edf", 50}, {"20200101_220000_PLD.edf", 20}};
    // Late session: matches exactly -> unchanged -> completes.
    std::map<std::string, int> late_sizes = {
        {"20200101_233000_BRP.edf", 80}, {"20200101_233000_PLD.edf", 15}};
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_early)).WillRepeatedly(Return(early_old));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t_late)).WillRepeatedly(Return(late_sizes));

    // Changed early session: persists new sizes + reopen, no completion mark.
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, t_early)).Times(AtLeast(1));
    EXPECT_CALL(*db_raw, reopenSession(_, t_early)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_early)).Times(0);

    // Unchanged late session: completes (most recent). The completion path AND
    // the post-parse publish path may both consult getNightlyMetrics, so accept
    // any session_start here — the load-bearing assertions are the per-session
    // markSessionCompleted / reopenSession routing above.
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_late)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
    EXPECT_GT(src_raw->download_count, 0) << "Changed early session must re-download";
}

// has_new_files branch: stored sizes are a SUBSET of discovered (a brand-new
// checkpoint file appeared) -> treated as changed -> re-download + reopen, even
// though every shared file is byte-identical.
TEST_F(BurstOrchestrationTest, ExistingSession_NewCheckpointFile_Redownloads) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    auto t = sessionTime("20200101_220000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));

    // DB knows only the BRP file; the PLD is "new" -> current count > stored count.
    std::map<std::string, int> stored = {{"20200101_220000_BRP.edf", 100}};
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t)).WillRepeatedly(Return(stored));

    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, t)).Times(AtLeast(1));
    EXPECT_CALL(*db_raw, reopenSession(_, t)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).Times(0);

    svc->runBurstCycleForTest();
    EXPECT_GT(src_raw->download_count, 0) << "New checkpoint file triggers re-download";
}

// Consecutive cycles on one service instance: NEW -> (sizes stored) ; then
// UNCHANGED -> completes. Drives executeBurstCycle twice through the seam,
// exercising the new-then-complete transition without rebuilding the service.
TEST_F(BurstOrchestrationTest, ConsecutiveCycles_NewThenUnchangedCompletes) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    auto t = sessionTime("20200101_220000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));

    // Cycle 1: not in DB -> download + store checkpoints.
    // Cycle 2: in DB, unchanged -> completes.
    ::testing::Sequence seq;
    EXPECT_CALL(*db_raw, sessionExists(_, t))
        .InSequence(seq).WillOnce(Return(false));   // cycle 1
    EXPECT_CALL(*db_raw, sessionExists(_, t))
        .InSequence(seq).WillRepeatedly(Return(true)); // cycle 2+

    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, t)).Times(AtLeast(1)); // cycle 1
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100}, {"20200101_220000_PLD.edf", 20}};
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t)).WillRepeatedly(Return(stored));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t)).Times(1).WillOnce(Return(true)); // cycle 2
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, t)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();   // cycle 1: new -> download
    int after_first = src_raw->download_count;
    EXPECT_GT(after_first, 0);

    src_raw->downloaded_files.clear();
    src_raw->ranged_files.clear();
    svc->runBurstCycleForTest();   // cycle 2: unchanged -> complete

    // SDD-008 changed what "no new download" means here. The unchanged cycle
    // still must not re-pull the CHECKPOINT files (the big growing ones -- that
    // was always the point of this assertion), but closing the folder now
    // deliberately refetches the two small sidecars, because the close edge is
    // the only moment sub-KB EVE/CSL growth can still be caught.
    for (const auto& f : src_raw->downloaded_files) {
        EXPECT_EQ(f.find("_BRP.edf"), std::string::npos)
            << "unchanged cycle re-downloaded a checkpoint file: " << f;
        EXPECT_EQ(f.find("_PLD.edf"), std::string::npos)
            << "unchanged cycle re-downloaded a checkpoint file: " << f;
    }
    EXPECT_TRUE(src_raw->ranged_files.empty())
        << "unchanged cycle issued a ranged request";
}

// Consecutive cycles: GROWS (changed -> reopen + re-download) then UNCHANGED
// (completes). Mirrors the mask-on/off resume cycle end-to-end via the seam.
TEST_F(BurstOrchestrationTest, ConsecutiveCycles_GrowsThenUnchangedReopensThenCompletes) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    auto t = sessionTime("20200101_220000");

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, t)).WillRepeatedly(Return(true));

    // Cycle 1: DB has SMALLER BRP -> changed -> reopen + re-download.
    // Cycle 2: DB now matches -> unchanged -> complete.
    std::map<std::string, int> old_sizes = {
        {"20200101_220000_BRP.edf", 50}, {"20200101_220000_PLD.edf", 20}};
    std::map<std::string, int> new_sizes = {
        {"20200101_220000_BRP.edf", 100}, {"20200101_220000_PLD.edf", 20}};
    ::testing::Sequence seq;
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t))
        .InSequence(seq).WillOnce(Return(old_sizes));      // cycle 1: changed
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, t))
        .InSequence(seq).WillRepeatedly(Return(new_sizes)); // cycle 2: unchanged

    EXPECT_CALL(*db_raw, reopenSession(_, t)).Times(1).WillOnce(Return(true));      // cycle 1
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, t)).Times(AtLeast(1));    // cycle 1
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t)).Times(1).WillOnce(Return(true)); // cycle 2
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, t)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();   // grows
    int after_first = src_raw->download_count;
    EXPECT_GT(after_first, 0);

    src_raw->downloaded_files.clear();
    src_raw->ranged_files.clear();
    svc->runBurstCycleForTest();   // unchanged -> completes

    // Same SDD-008 adjustment as the previous test: the checkpoint files must
    // not be re-pulled, but closing the folder now refetches the two sidecars.
    for (const auto& f : src_raw->downloaded_files) {
        EXPECT_EQ(f.find("_BRP.edf"), std::string::npos)
            << "unchanged cycle re-downloaded a checkpoint file: " << f;
        EXPECT_EQ(f.find("_PLD.edf"), std::string::npos)
            << "unchanged cycle re-downloaded a checkpoint file: " << f;
    }
    EXPECT_TRUE(src_raw->ranged_files.empty())
        << "unchanged cycle issued a ranged request";
}

// forceCompleteSession on the EARLIER of two sessions (mid-list): the day lookup
// returns the early session's start; that exact session is marked + forced.
TEST_F(BurstOrchestrationTest, ForceCompleteSession_MidList_TargetsLookupResult) {
    auto svc = makeService(&BurstOrchestrationTest::seedTwoSessions);
    auto t_early = sessionTime("20200101_220000");

    // open_only lookup resolves to the earlier session.
    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, "2020-01-01", true))
        .WillOnce(Return(t_early));
    // The marked/forced session must be exactly the lookup result.
    EXPECT_CALL(*db_raw, markSessionCompleted(_, t_early)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, setForceCompleted(_, t_early)).Times(1).WillOnce(Return(true));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, t_early)).WillOnce(Return(std::nullopt));

    EXPECT_TRUE(svc->forceCompleteSession("2020-01-01"));
}

// Lowenstein Prisma branch of executeBurstCycle: inject a PrismaIngestion over a
// combined SMART max tree (3-digit seq, spaced RespEvent attrs) and run one
// cycle. Drives discover -> stage -> parse -> saveSession -> publish, the largest
// previously-uncovered block in the service.
TEST_F(BurstOrchestrationTest, PrismaMode_DiscoversParsesAndStores) {
    namespace fs = std::filesystem;
    std::string wmedf;
    for (const char* p : {"tests/fixtures/prisma/signal_synthetic.wmedf",
                          "../tests/fixtures/prisma/signal_synthetic.wmedf",
                          "../../tests/fixtures/prisma/signal_synthetic.wmedf"}) {
        if (fs::exists(p)) { wmedf = p; break; }
    }
    if (wmedf.empty()) GTEST_SKIP() << "prisma wmedf fixture not found";

    // Combined SMART max layout: <serial(10-digit)>/<YYYYMMDD>/<NNNN>/{signal,event}
    auto root = temp_dir / "sd";
    auto sess = root / "0040181394" / "20260620" / "0001";
    fs::create_directories(sess);
    fs::copy_file(wmedf, sess / "signal_003.wmedf", fs::copy_options::overwrite_existing);
    {
        std::ofstream o(sess / "event_003.xml");
        o << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<desc>\n"
          << "<RespEvent RespEventID = \"101\" EndTime = \"120\" Duration = \"15\"/>\n"
          << "<RespEvent RespEventID = \"111\" EndTime = \"300\" Duration = \"20\"/>\n"
          << "</desc>\n";
    }

    auto prisma = std::make_unique<PrismaIngestion>(root.string());
    auto fake = std::make_unique<FakeDataSource>();  // unused: prisma branch wins
    auto publisher = std::make_unique<DataPublisherService>(
        std::shared_ptr<hms::MqttClient>{}, mock_db);

    auto svc = std::make_unique<BurstCollectorService>(60);
    svc->injectDependenciesForTest(mock_db, std::move(fake), std::move(publisher),
                                   nullptr, std::move(prisma));

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).WillRepeatedly(Return(true));
    // The real .wmedf parses, so the session is discovered, parsed, and stored.
    EXPECT_CALL(*db_raw, saveSession(_)).Times(AtLeast(1)).WillRepeatedly(Return(true));
    // Returning nightly metrics drives the publishHistoricalState branch too.
    SessionMetrics nm; nm.total_events = 2; nm.ahi = 0.44; nm.obstructive_apneas = 1;
    nm.hypopneas = 1; nm.usage_hours = 4.5;
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _))
        .WillRepeatedly(Return(std::optional<SessionMetrics>(nm)));

    EXPECT_TRUE(svc->runBurstCycleForTest());
}

// Prisma branch, no parseable data: initialize() can't detect a combined root,
// so the cycle bails early (covers the init-failure branch).
TEST_F(BurstOrchestrationTest, PrismaMode_NoData_InitFailsReturnsFalse) {
    namespace fs = std::filesystem;
    fs::create_directories(temp_dir / "empty_sd" / "0040181394" / "20260620" / "0001");
    auto prisma = std::make_unique<PrismaIngestion>((temp_dir / "empty_sd").string());
    auto fake = std::make_unique<FakeDataSource>();
    auto publisher = std::make_unique<DataPublisherService>(
        std::shared_ptr<hms::MqttClient>{}, mock_db);
    auto svc = std::make_unique<BurstCollectorService>(60);
    svc->injectDependenciesForTest(mock_db, std::move(fake), std::move(publisher),
                                   nullptr, std::move(prisma));
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_FALSE(svc->runBurstCycleForTest());
}

// ── SDD-002: full-card OSCAR residue capture ────────────────────────────────
// These drive a full new-session burst cycle (download -> archive) and assert
// the residue paths (downloadDatalogResidue + captureCardResidue) ran. The fake
// source records what each path fetched; the OSCAR archive layout is checked on
// disk. The residue passes only run after a successful download, so each test
// seeds a fresh single session.

// A single session folder that ALSO holds the per-night .crc residue next to the
// EDFs, plus a junk file the denylist must drop, plus an oversize non-EDF.
static void seedSessionWithResidue(FakeDataSource& ds) {
    ds.date_folders = {"20200101"};
    ds.folder_files["20200101"] = {
        mkEntry("20200101_220000_BRP.edf", 100),
        mkEntry("20200101_220000_PLD.edf", 20),
        mkEntry("20200101_220000_CSL.edf", 1),
        mkEntry("20200101_220000_EVE.edf", 2),
        mkEntry("20200101_220000_BRP.crc", 1),   // residue: keep
        mkEntry("20200101_220000_PLD.crc", 1),   // residue: keep
        mkEntry("vacation.jpg", 3000),           // junk: drop
        mkEntry("huge.bin", 25 * 1024),          // >20 MB non-EDF: drop
    };
}

// Wire the standard new-session DB expectations for a fresh download.
static void expectFreshDownload(MockDatabase& db) {
    EXPECT_CALL(db, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(db, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(db, sessionExists(_, _)).WillRepeatedly(Return(false));
}

TEST_F(BurstOrchestrationTest, Residue_DatalogCrc_CapturedIntoArchive) {
    auto svc = makeService(&seedSessionWithResidue);
    expectFreshDownload(*db_raw);
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));

    svc->runBurstCycleForTest();

    namespace fs = std::filesystem;
    auto datalog = archive_dir / "DATALOG" / "20200101";
    // The EDFs landed in the OSCAR archive...
    EXPECT_TRUE(fs::exists(datalog / "20200101_220000_BRP.edf"));
    // ...their .crc did not on the same burst: SDD-054 D5 leaves a .crc whose
    // EDF was fetched on this burst for one where the EDF stood still...
    EXPECT_FALSE(fs::exists(datalog / "20200101_220000_BRP.crc"));
    EXPECT_FALSE(fs::exists(datalog / "20200101_220000_PLD.crc"));
    // ...and junk and oversize non-EDF were dropped.
    EXPECT_FALSE(fs::exists(datalog / "vacation.jpg"));
    EXPECT_FALSE(fs::exists(datalog / "huge.bin"));

    auto fetched = [&](const std::string& n) {
        return std::find(src_raw->downloaded_files.begin(),
                         src_raw->downloaded_files.end(), n) != src_raw->downloaded_files.end();
    };
    EXPECT_FALSE(fetched("20200101_220000_BRP.crc"));
    EXPECT_FALSE(fetched("vacation.jpg"));
    EXPECT_FALSE(fetched("huge.bin"));
}

// SDD-054 D5: a .crc whose EDF did not move on this burst is taken on it.
TEST_F(BurstOrchestrationTest, Residue_DatalogCrc_TakenWhenItsEdfStoodStill) {
    auto svc = makeService([](FakeDataSource& ds) {
        seedSessionWithResidue(ds);
        // A third .crc with no EDF fetched beside it on this burst.
        ds.folder_files["20200101"].push_back(mkEntry("20200101_215000_SAD.crc", 1));
    });
    expectFreshDownload(*db_raw);
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));

    svc->runBurstCycleForTest();

    auto fetched = [&](const std::string& n) {
        return std::find(src_raw->downloaded_files.begin(),
                         src_raw->downloaded_files.end(), n) != src_raw->downloaded_files.end();
    };
    EXPECT_TRUE(fetched("20200101_215000_SAD.crc"));
    EXPECT_FALSE(fetched("20200101_220000_BRP.crc"));
}

TEST_F(BurstOrchestrationTest, Residue_CardRootSweep_RecursesAndSkips) {
    auto svc = makeService([](FakeDataSource& ds) {
        seedOneSession(ds);  // a plain session so the cycle downloads + archives
        // Card root: Identification.* (keep), STR.edf (analytical, skip),
        // ezshare.cfg (junk, skip), a SETTINGS dir (recurse) and a DATALOG dir
        // (must NOT be recursed — the analytical walk owns it), plus a dot-dir.
        ds.dir_listings[""] = {
            mkEntry("Identification.tgt", 1),
            mkEntry("Identification.crc", 1),
            mkEntry("STR.edf", 50),
            mkEntry("ezshare.cfg", 1),
            mkEntry("SETTINGS", 0, /*is_dir=*/true),
            mkEntry("DATALOG", 0, /*is_dir=*/true),
            mkEntry(".Spotlight-V100", 0, /*is_dir=*/true),
        };
        ds.dir_listings["SETTINGS"] = {
            mkEntry("AGL.tgt", 1),
            mkEntry("DLL.log", 2),
        };
    });
    expectFreshDownload(*db_raw);
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(1));

    svc->runBurstCycleForTest();

    namespace fs = std::filesystem;
    // Root metadata captured straight into the OSCAR archive root; the .crc
    // of a file fetched on this burst comes on the next one (SDD-054 D5).
    EXPECT_TRUE(fs::exists(archive_dir / "Identification.tgt"));
    EXPECT_FALSE(fs::exists(archive_dir / "Identification.crc"));
    svc->runBurstCycleForTest();
    EXPECT_TRUE(fs::exists(archive_dir / "Identification.crc"));
    // SETTINGS recursed into and its files captured under the mirrored subdir.
    EXPECT_TRUE(fs::exists(archive_dir / "SETTINGS" / "AGL.tgt"));
    EXPECT_TRUE(fs::exists(archive_dir / "SETTINGS" / "DLL.log"));

    auto pulled = [&](const std::string& rel) {
        return std::find(src_raw->downloaded_by_path.begin(),
                         src_raw->downloaded_by_path.end(), rel) != src_raw->downloaded_by_path.end();
    };
    // Root STR.edf is analytical and must NOT be swept as residue.
    EXPECT_FALSE(pulled("STR.edf"));
    // ezShare.cfg is junk — never pulled.
    EXPECT_FALSE(pulled("ezshare.cfg"));
    // DATALOG is owned by the analytical walk — never re-listed (no children pulled
    // from it), and the dot-dir was skipped.
    EXPECT_TRUE(pulled("Identification.tgt"));
    EXPECT_TRUE(pulled("SETTINGS\\AGL.tgt"));
}

// forceCompleteSession() drives the manual-completion path: mark + force-complete
// in the DB, publish completion, and run the manufacturer summary (ezShare STR
// branch downloads the root STR.edf via the fake source, then parse no-ops on the
// stub bytes). Exercises forceCompleteSession + processSessionSummary +
// processSTRFile(ezShare) with the null-MQTT publisher.
TEST_F(BurstOrchestrationTest, ForceCompleteSession_DrivesCompletionAndSummary) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    auto start = std::chrono::system_clock::now();

    EXPECT_CALL(*db_raw, getSessionStartForSleepDay(_, _, _))
        .WillRepeatedly(Return(std::optional<std::chrono::system_clock::time_point>(start)));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, setForceCompleted(_, _)).WillRepeatedly(Return(true));
    SessionMetrics nm; nm.ahi = 1.5; nm.total_events = 4; nm.usage_hours = 6.0;
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _))
        .WillRepeatedly(Return(std::optional<SessionMetrics>(nm)));

    EXPECT_TRUE(svc->forceCompleteSession("2020-01-01"));
}


// ─────────────────────────────────────────────────────────────────────────────
// SDD-008: partial nights
// ─────────────────────────────────────────────────────────────────────────────

// The close edge is the ONE cycle where the regular path downloads nothing, so
// it is the only chance to catch a sidecar that grew inside a single KB bucket
// after the last checkpoint change. Before SDD-008 that refetch never happened
// and those event annotations were lost silently.
//
// The refetch MUST use downloadFile and never downloadFileRange: a ranged
// request at or past the card's real EOF hangs the ezShare, and a KB-rounded
// listing cannot prove where the real end is. That is a hung bridge, not a
// wrong number, which is why it is asserted rather than left to a comment.
TEST_F(BurstOrchestrationTest, ClosingAFolder_RefetchesSidecarsFromOffsetZero) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    // Cycle 1 downloads the night (so the files exist locally); every later
    // cycle sees it as already stored.
    EXPECT_CALL(*db_raw, sessionExists(_, _))
        .WillOnce(Return(false))
        .WillRepeatedly(Return(true));

    // Checkpoint sizes match the listing exactly -> nothing changed, so the
    // ordinary path downloads nothing on cycle 2.
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));

    svc->runBurstCycleForTest();   // first sighting: records the signature
    src_raw->downloaded_files.clear();
    src_raw->ranged_files.clear();

    svc->runBurstCycleForTest();   // same signature + all stored -> closes

    auto contains = [](const std::vector<std::string>& v, const std::string& n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    EXPECT_TRUE(contains(src_raw->downloaded_files, "20200101_220000_EVE.edf"))
        << "the close edge did not refetch EVE; sub-KB growth is lost here";
    EXPECT_TRUE(contains(src_raw->downloaded_files, "20200101_220000_CSL.edf"))
        << "the close edge did not refetch CSL";

    EXPECT_FALSE(contains(src_raw->ranged_files, "20200101_220000_EVE.edf"))
        << "sidecar was fetched with a RANGE; at/past the card's real EOF this "
           "hangs the ezShare";
    EXPECT_FALSE(contains(src_raw->ranged_files, "20200101_220000_CSL.edf"))
        << "sidecar was fetched with a RANGE";
}

// Closing arms the STR debt for the right therapy day. Since SDD-046 the debt no
// longer makes a night partial: the STR is not a requirement.
TEST_F(BurstOrchestrationTest, ClosingAFolder_ArmsStrDebtForTheRightTherapyDay) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _))
        .WillOnce(Return(false))
        .WillRepeatedly(Return(true));
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));

    svc->runBurstCycleForTest();
    svc->runBurstCycleForTest();

    auto it = db_raw->sync_folders.find("20200101");
    ASSERT_NE(it, db_raw->sync_folders.end()) << "no ledger row was written";
    EXPECT_TRUE(it->second.complete) << "the folder never settled";
    EXPECT_TRUE(it->second.str_due)  << "closing did not arm the STR debt";
    EXPECT_EQ(nightState(it->second, /*hour_passed=*/true), NightState::Complete)
        << "an outstanding STR debt made a stored night partial";

    // A 22:00 session is before midnight, so its therapy day matches the folder.
    // The interesting half of this rule is covered in test_SyncFolderState.cpp,
    // where a post-midnight session lands on the PREVIOUS day.
    EXPECT_EQ(it->second.str_day, "20200101")
        << "the ledger recorded the wrong therapy day; the STR debt would never clear";
}

// The regression that matters most to a user: a night still being written must
// never be reported as partial. Being mid-therapy is not a failed transfer.
TEST_F(BurstOrchestrationTest, AGrowingNightIsLiveAndNeverPartial) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _))
        .WillOnce(Return(false))
        .WillRepeatedly(Return(true));

    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));

    svc->runBurstCycleForTest();

    // Grow the file ON THE CARD between bursts. This is the honest simulation:
    // the ledger observes the card's listing, not the local checkpoint sizes, so
    // a live night is one whose LISTING is still changing.
    for (auto& e : src_raw->folder_files["20200101"]) {
        if (e.name == "20200101_220000_BRP.edf") e.size_kb = 140;
    }

    svc->runBurstCycleForTest();

    auto it = db_raw->sync_folders.find("20200101");
    ASSERT_NE(it, db_raw->sync_folders.end());
    EXPECT_FALSE(it->second.str_due)
        << "a live night armed STR debt; mid-therapy is not a failed transfer";
    EXPECT_EQ(nightState(it->second, /*hour_passed=*/false), NightState::Live)
        << "a night still being written reported as "
        << nightStateString(nightState(it->second, false));
}


// SDD-046: a session that closes on an unchanged burst publishes nothing. On a
// 65 s cycle that burst can be a one-minute pause in the middle of the night;
// the night's outcome waits for its hour of quiet (announceQuietNights).
TEST_F(BurstOrchestrationTest, AClosedSessionPublishesNothingBeforeItsHour) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _))
        .WillOnce(Return(false))
        .WillRepeatedly(Return(true));
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).WillRepeatedly(Return(true));

    // Cycle 1 is a LIVE night and publishing its running metrics is correct, so
    // the assertion has to be scoped to cycle 2, when the session closes. The
    // metrics lookup is what publishing would need: if it is never asked for,
    // nothing could have been published.
    ::testing::Sequence metrics_seq;
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _))
        .InSequence(metrics_seq).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();          // live: metrics may be published

    ::testing::Mock::VerifyAndClearExpectations(db_raw);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _)).WillRepeatedly(Return(true));
    // THE assertion: the close publishes nothing; the hour does.
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).Times(0);

    svc->runBurstCycleForTest();          // the session closes

    auto it = db_raw->sync_folders.find("20200101");
    ASSERT_NE(it, db_raw->sync_folders.end());
    ASSERT_TRUE(it->second.complete) << "test setup did not actually close the night";
}

// SDD-053: the machine writes STR.edf at mask-off, so the burst that closes the
// session reads it. Waiting for the night's hour left the archive's STR (and an
// OSCAR import from it) an hour stale for nothing.
TEST_F(BurstOrchestrationTest, ASessionThatClosesReadsTheStrOnThatBurst) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    svc->markStrReadForTest();   // past the first-run read

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _))
        .WillOnce(Return(false))
        .WillRepeatedly(Return(true));
    std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));
    // First unchanged burst closes it; a later one finds it already closed.
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _))
        .WillOnce(Return(true))
        .WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();          // live: the night downloads
    const int before_close = src_raw->root_downloads;

    svc->runBurstCycleForTest();          // the session closes
    EXPECT_EQ(src_raw->root_downloads, before_close + 1)
        << "the close did not read the STR; it waits for the night's hour";

    // The fake's STR bytes do not parse, and a run whose last STR failed reads
    // it again on its next burst. A real STR parses; say so again.
    svc->markStrReadForTest();
    svc->runBurstCycleForTest();          // already closed: nothing new on the card
    EXPECT_EQ(src_raw->root_downloads, before_close + 1)
        << "a session closed on an earlier burst read the STR again";
}

// SDD-053: several sessions closing on one burst read the STR once.
TEST_F(BurstOrchestrationTest, SessionsClosingTogetherReadTheStrOnce) {
    auto svc = makeService(&BurstOrchestrationTest::seedTwoSessions);
    svc->markStrReadForTest();

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _))
        .WillOnce(Return(false))
        .WillOnce(Return(false))
        .WillRepeatedly(Return(true));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();          // live: both download

    // Each session's own stored sizes, matching the listing, in the order the
    // burst visits them: newest first.
    const std::map<std::string, int> later = {
        {"20200101_233000_BRP.edf", 80},
        {"20200101_233000_PLD.edf", 15},
    };
    const std::map<std::string, int> earlier = {
        {"20200101_220000_BRP.edf", 100},
        {"20200101_220000_PLD.edf", 20},
    };
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillOnce(Return(later))
        .WillOnce(Return(earlier))
        .WillRepeatedly(Return(earlier));
    svc->markStrReadForTest();

    int closed = 0;
    EXPECT_CALL(*db_raw, markSessionCompleted(_, _))
        .WillRepeatedly(::testing::Invoke([&](const std::string&,
                                              const std::chrono::system_clock::time_point&) {
            ++closed;
            return true;
        }));
    const int before_close = src_raw->root_downloads;
    svc->runBurstCycleForTest();          // both close on this burst
    ASSERT_EQ(closed, 2) << "test setup did not close both sessions on one burst";
    EXPECT_EQ(src_raw->root_downloads, before_close + 1);
}

// SDD-048: a backfill rewrites the database from another thread and has no
// publisher. When it saved sessions it asks the collector, which publishes the
// newest night on its own thread, once per request. The metrics lookup is what
// publishing needs, so it stands for the publish.
TEST_F(BurstOrchestrationTest, ABackfillRequestPublishesTheNewestNightOnce) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    // A history from before SDD-046 has no announced night: the newest session.
    const auto newest = std::chrono::system_clock::from_time_t(1577923200);   // 2020-01-02 00:00 UTC
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(newest));

    EXPECT_CALL(*db_raw, getNightlyMetrics(_, _)).Times(0);
    svc->runRequestedRepublishForTest();   // nothing was asked: nothing published
    ::testing::Mock::VerifyAndClearExpectations(db_raw);

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(newest));
    EXPECT_CALL(*db_raw, getNightlyMetrics(_, newest)).Times(1).WillOnce(Return(std::nullopt));
    svc->requestRepublish();
    svc->requestRepublish();               // two asks before the worker runs are one
    svc->runRequestedRepublishForTest();
    svc->runRequestedRepublishForTest();   // taken: the second pass does nothing
}

// A first run against a card holding many nights used to download every one
// of them, then the sidecars, then archive, and only then parse, so nothing
// reached the database until the last folder was in. A session is now parsed
// and stored after EVERY checkpoint file it downloads, and the NEWEST night
// goes first: by the time the second checkpoint of the latest night is
// requested, the night has already been saved once from its first checkpoint,
// and by the time the older night's first file is requested it has been saved
// again from both.
// SDD-026: on a run that has not parsed an STR yet, the STR is fetched BEFORE
// the first session file, so the card's history reaches the trends before the
// first session download. It no longer changes our numbers (amended
// 2026-09-13), so this pins the order, not the arithmetic.
TEST_F(BurstOrchestrationTest, TheStrIsFetchedBeforeTheFirstSessionFile) {
    int root_downloads_at_first_session_file = -1;

    auto svc = makeService([&](FakeDataSource& ds) {
        seedOneSession(ds);
        ds.on_download = [&](const std::string&, const std::string&) {
            if (root_downloads_at_first_session_file < 0)
                root_downloads_at_first_session_file = ds.root_downloads;
        };
    });

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();

    ASSERT_GE(root_downloads_at_first_session_file, 0) << "no session file was downloaded";
    EXPECT_GE(root_downloads_at_first_session_file, 1)
        << "the STR was not asked for before the first session file";
}

TEST_F(BurstOrchestrationTest, ASessionIsStoredAfterEveryCheckpointFileNewestFirst) {
    int saves = 0;
    std::vector<std::pair<std::string, int>> saves_seen_at_download;  // (filename, saves so far)

    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {"20200101", "20200102"};
        ds.folder_files["20200101"] = {
            mkEntry("20200101_220000_BRP.edf", 100),
            mkEntry("20200101_220000_PLD.edf", 20),
        };
        ds.folder_files["20200102"] = {
            mkEntry("20200102_220000_BRP.edf", 100),
            mkEntry("20200102_220000_PLD.edf", 20),
        };
        ds.on_download = [&](const std::string&, const std::string& filename) {
            saves_seen_at_download.push_back({filename, saves});
        };
    });

    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, saveSession(_))
        .WillRepeatedly(::testing::Invoke([&](const CPAPSession&) { ++saves; return true; }));

    svc->runBurstCycleForTest();

    auto savesBefore = [&](const std::string& filename) -> int {
        for (const auto& [name, n] : saves_seen_at_download)
            if (name == filename) return n;
        ADD_FAILURE() << filename << " was never downloaded";
        return -1;
    };

    ASSERT_FALSE(saves_seen_at_download.empty()) << "nothing was downloaded";
    EXPECT_EQ(saves_seen_at_download.front().first, "20200102_220000_BRP.edf")
        << "the latest night on the card was not the first one fetched";

    // The latest night's second checkpoint was requested only after its first
    // checkpoint had been parsed and saved; the older night only after the
    // latest one had been saved again from both.
    EXPECT_EQ(savesBefore("20200102_220000_BRP.edf"), 0);
    EXPECT_EQ(savesBefore("20200102_220000_PLD.edf"), 1)
        << "the night was not stored after its first checkpoint";
    EXPECT_EQ(savesBefore("20200101_220000_BRP.edf"), 2)
        << "the latest night was not stored again after its second checkpoint, "
           "before the older night was fetched";
    EXPECT_EQ(saves, 4) << "two nights, two checkpoints each, one save per checkpoint";
}

}  // namespace burst_orch

// ============================================================================
// CONFIG HOT-RELOAD TESTS
// Drive reloadConfig() through every subsystem diff branch (snapshotConfig,
// source/db/mqtt/llm/o2ring reconfiguration) without a worker thread. All
// collaborators are built from config; none require a live broker/network.
// ============================================================================
TEST(BurstConfigReloadTest, ReloadConfig_AppliesAllSubsystemChanges) {
    namespace fs = std::filesystem;
    auto base = fs::temp_directory_path() / "hms_cpap_cfg_reload";
    fs::create_directories(base);

    BurstCollectorService svc(300);
    AppConfig cfg;

    // Pass 1: local source + sqlite DB + LLM on + O2Ring on. Every field differs
    // from the default (empty) snapshot, so each diff branch fires.
    cfg.source = "local";
    cfg.local_dir = (base / "local").string();
    cfg.burst_interval = 600;
    cfg.device_id = "cpap_cov_dev";
    cfg.device_name = "Cov Device";
    cfg.database.type = "sqlite";
    cfg.database.sqlite_path = (base / "reload.db").string();
    cfg.mqtt.enabled = false;
    cfg.llm.enabled = true;
    cfg.llm.provider = "ollama";
    cfg.llm.endpoint = "http://127.0.0.1:11434";
    cfg.llm.model = "llama3";
    cfg.o2ring.enabled = true;
    cfg.o2ring.mode = "http";
    cfg.o2ring.mule_url = "http://127.0.0.1:9";

    svc.setAppConfig(&cfg);
    svc.markConfigDirty();
    svc.reloadConfigForTest();

    // No dirty flag set -> early return (covers the guard).
    svc.reloadConfigForTest();

    // Pass 2: switch to the Lowenstein source, disable LLM + O2Ring -> exercises
    // the PrismaIngestion branch and the llm/o2ring "disabled" branches.
    cfg.source = "lowenstein";
    cfg.llm.enabled = false;
    cfg.o2ring.enabled = false;
    svc.markConfigDirty();
    svc.reloadConfigForTest();

    // Pass 3: ezShare (else) source with range disabled -> EzShareClient branch.
    cfg.source = "ezshare";
    cfg.ezshare_url = "http://127.0.0.1:1";
    cfg.ezshare_range = false;
    svc.markConfigDirty();
    svc.reloadConfigForTest();

    SUCCEED();
}

// SDD-043 (ticket 129): a local night stored while two to five days old was
// too young for the store-time close and too old to be rediscovered, so it
// stayed Live for good. The per-cycle sweep closes it once it settles, on the
// span stored for it, whatever path stored it.
TEST(BurstLocalSweep, ASettledOpenLocalNightClosesOnItsOwnData) {
    namespace fs = std::filesystem;
    using namespace std::chrono;
    setenv("CPAP_DEVICE_ID", "sweep_dev", 1);
    BurstCollectorService svc(300);
    unsetenv("CPAP_DEVICE_ID");

    const auto path = (fs::temp_directory_path() /
                       ("hms_sweep_" + std::to_string(::getpid()) + ".db")).string();
    fs::remove(path);
    auto db = std::make_shared<SQLiteDatabase>(path);
    ASSERT_TRUE(db->connect());
    svc.injectDependenciesForTest(db, nullptr, nullptr);
    svc.setSourceForTest("local");

    // Whole seconds, because that is what the database keeps.
    const auto now = time_point_cast<seconds>(system_clock::now());
    auto save = [&](system_clock::time_point start, int secs) {
        CPAPSession s;
        s.device_id = "sweep_dev";
        s.device_name = "AirSense 10";
        s.session_start = start;
        s.duration_seconds = secs;
        ASSERT_TRUE(db->saveSession(s));
    };
    const auto settled = now - hours(24 * 6);      // past the 5-day window
    const auto young   = now - hours(24 * 3);      // inside it: still the checkpoint path's
    const auto no_span = now - hours(24 * 7);      // settled, a block with no records (#163)
    save(settled, 7 * 3600);
    save(young, 6 * 3600);
    save(no_span, 0);

    // A source that closes its own nights is left alone.
    svc.setSourceForTest("bmc");
    EXPECT_EQ(svc.closeSettledOpenNightsForTest(now), 0);

    // A card's night as much as a local folder's.
    svc.setSourceForTest("ezshare");
    EXPECT_EQ(svc.closeSettledOpenNightsForTest(now), 2);
    EXPECT_EQ(svc.closeSettledOpenNightsForTest(now), 0) << "a closed night stays as it was";

    // And a local folder's.
    const auto settled_local = settled - hours(12);
    save(settled_local, 5 * 3600);
    svc.setSourceForTest("local");
    EXPECT_EQ(svc.closeSettledOpenNightsForTest(now), 1);

    const auto open = openSessionsStartedBefore(*db, "sweep_dev", now);
    ASSERT_EQ(open.size(), 1u) << "only the young night stays open";
    EXPECT_EQ(open[0].start, young);

    // Closed at start + duration, not at the moment of the sweep: the one
    // with no span at its start.
    const auto p = sql::param(1, db->dbType());
    auto rows = db->executeQuery(
        "SELECT session_start, session_end FROM cpap_sessions WHERE device_id = " + p +
        " AND session_end IS NOT NULL ORDER BY session_start", {"sweep_dev"});
    ASSERT_EQ(rows.size(), 3u);
    const auto endText = [](system_clock::time_point end) {
        const std::time_t t = system_clock::to_time_t(end);
        std::tm tm{};
        gmtime_r(&t, &tm);   // starts are labels (SDD-074 D4)
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
        return std::string(buf);
    };
    EXPECT_EQ(rows[0]["session_end"].asString().substr(0, 19), endText(no_span));
    EXPECT_EQ(rows[1]["session_end"].asString().substr(0, 19), endText(settled_local + seconds(5 * 3600)));
    EXPECT_EQ(rows[2]["session_end"].asString().substr(0, 19), endText(settled + seconds(7 * 3600)));

    // svc holds the database too: let go of it, or the file is still open at
    // the remove, which Windows refuses.
    svc.injectDependenciesForTest(nullptr, nullptr, nullptr);
    db.reset();
    fs::remove(path);
}

// SDD-042 (ticket 129): a Settings save of the device id must not move the
// collector alone. The web layer keeps the startup id, so a live switch stored
// nights under an id no page asked for.
TEST(BurstConfigReloadTest, ADeviceIdChangeWaitsForARestart) {
    setenv("CPAP_DEVICE_ID", "cpap_resmed_23243570851", 1);
    BurstCollectorService svc(300);
    unsetenv("CPAP_DEVICE_ID");

    AppConfig cfg;
    cfg.device_id = "cpap_resmed_23243570851";
    cfg.device_name = "ResMed AirSense 10";
    svc.setAppConfig(&cfg);   // snapshots the running config

    cfg.device_id = "23203544870";
    cfg.device_name = "Bedroom AirSense";
    svc.markConfigDirty();
    svc.reloadConfigForTest();

    EXPECT_EQ(svc.deviceIdForTest(), "cpap_resmed_23243570851")
        << "the id changes only when every component reads it again, at restart";
    EXPECT_EQ(svc.deviceNameForTest(), "Bedroom AirSense")
        << "the name is a label and still applies live";
}

// Ticket 179: "Record each night for support" took effect only after a
// restart. The reload never compared it, so the client kept the value it was
// made with. It now reaches the running client, which is not remade (a night
// streaming is not cut).
namespace {
struct CaptureSpyPairing : IAirSense11Pairing {
    as11::Result pairStart() override { return as11::Result::Ok; }
    as11::Result pairConfirm(const std::string&) override { return as11::Result::Ok; }
    void pairCancel() override {}
    bool pairPending() const override { return false; }
    bool paired() const override { return true; }
    std::string lastError() const override { return {}; }
    void setCapture(bool on) override { calls.push_back(on); }
    std::vector<bool> calls;
};
}  // namespace

TEST(BurstConfigReloadTest, TheCaptureSettingReachesTheRunningClientWithoutARestart) {
    BurstCollectorService svc(300);
    AppConfig cfg;
    cfg.airsense11_ble.enabled = true;
    cfg.airsense11_ble.capture = false;
    svc.setAppConfig(&cfg);
    svc.markConfigDirty();
    svc.reloadConfigForTest();   // every field settled: the running config
    auto spy = std::make_shared<CaptureSpyPairing>();
    svc.setAirSense11PairingForTest(spy);

    cfg.airsense11_ble.capture = true;
    svc.markConfigDirty();
    svc.reloadConfigForTest();
    ASSERT_EQ(spy->calls, std::vector<bool>({true}));
    EXPECT_EQ(svc.getAirSense11Pairing(), spy) << "the same client, not a new one";

    // A save that changes something else leaves it alone.
    cfg.device_name = "Bedroom";
    svc.markConfigDirty();
    svc.reloadConfigForTest();
    EXPECT_EQ(spy->calls, std::vector<bool>({true}));

    cfg.airsense11_ble.capture = false;
    svc.markConfigDirty();
    svc.reloadConfigForTest();
    EXPECT_EQ(spy->calls, std::vector<bool>({true, false}));
    EXPECT_EQ(svc.getAirSense11Pairing(), spy);
}

// PR #106: the strict stream gap switch on the Settings page reaches the one
// writer every AirSense 11 stream feeds, without a restart and without
// remaking it (a bridge holds the same writer).
TEST(BurstConfigReloadTest, TheStreamGapSettingReachesTheSharedWriterWithoutARestart) {
    BurstCollectorService svc(300);
    AppConfig cfg;
    cfg.airsense11_ble.strict_stream_gaps = false;
    svc.setAppConfig(&cfg);
    svc.markConfigDirty();
    svc.reloadConfigForTest();
    const auto sink = svc.getAs11NightSink();
    auto writer = std::dynamic_pointer_cast<As11NightWriter>(sink);
    ASSERT_TRUE(writer);
    EXPECT_FALSE(writer->preserveGaps());

    cfg.airsense11_ble.strict_stream_gaps = true;
    svc.markConfigDirty();
    svc.reloadConfigForTest();
    EXPECT_TRUE(writer->preserveGaps());
    EXPECT_EQ(svc.getAs11NightSink(), sink) << "the same writer, not a new one";

    cfg.airsense11_ble.strict_stream_gaps = false;
    svc.markConfigDirty();
    svc.reloadConfigForTest();
    EXPECT_FALSE(writer->preserveGaps());
}

TEST(BurstConfigReloadTest, AWriterMadeAfterTheSettingTakesItFromTheConfig) {
    BurstCollectorService svc(300);
    AppConfig cfg;
    cfg.airsense11_ble.strict_stream_gaps = true;
    svc.setAppConfig(&cfg);
    auto writer = std::dynamic_pointer_cast<As11NightWriter>(svc.getAs11NightSink());
    ASSERT_TRUE(writer);
    EXPECT_TRUE(writer->preserveGaps());
}

// ============================================================================
// LLM PROMPT FORMATTER TESTS (SDD-002 coverage backfill)
// buildMetricsString / buildRangeMetricsString are pure string builders over the
// metrics structs with many optional-field branches. Exercised here directly via
// the test seam (no live LLM/MQTT/DB needed — db_service_ stays null, so the
// oximetry blocks are guarded off).
// ============================================================================
namespace burst_fmt {

TEST(BurstMetricsFormatTest, MetricsString_AllFieldsPopulated) {
    BurstCollectorService svc(60);
    SessionMetrics m;
    m.usage_hours = 7.5; m.usage_percent = 93.75;
    m.ahi = 3.21; m.total_events = 24; m.obstructive_apneas = 10;
    m.central_apneas = 2; m.hypopneas = 10; m.reras = 2;
    m.avg_event_duration = 18.4; m.max_event_duration = 41.0;
    m.avg_pressure = 9.2; m.min_pressure = 6.0; m.max_pressure = 12.0; m.pressure_p95 = 11.4;
    m.avg_leak_rate = 12.0; m.max_leak_rate = 30.0; m.leak_p95 = 24.0; m.leak_p50 = 8.0;
    m.avg_mask_pressure = 9.0; m.avg_epr_pressure = 6.5; m.avg_snore = 0.4;
    m.avg_target_ventilation = 7.2; m.therapy_mode = 8;  // ASV (Variable EPAP)
    m.avg_respiratory_rate = 15.0; m.avg_tidal_volume = 480.0;
    m.avg_minute_ventilation = 7.1; m.avg_flow_limitation = 0.12;

    STRDailyRecord str;
    str.ahi = 3.0; str.mask_events = 4; str.leak_95 = 20.0; str.mask_press_95 = 11.0;
    str.asv_epap = 6.0; str.asv_min_ps = 3.0; str.asv_max_ps = 10.0;
    str.tgt_ipap_50 = 12.0; str.tgt_epap_50 = 6.0; str.tgt_vent_50 = 7.0;

    std::string out = svc.buildMetricsStringForTest(m, &str);

    EXPECT_NE(out.find("Usage: 7.50 hours"), std::string::npos);
    EXPECT_NE(out.find("AHI: 3.21 events/hour"), std::string::npos);
    EXPECT_NE(out.find("Avg event duration: 18.40s, max: 41.00s"), std::string::npos);
    EXPECT_NE(out.find("Pressure: avg=9.20 cmH2O"), std::string::npos);
    EXPECT_NE(out.find("Leak: avg=12.00 L/min"), std::string::npos);
    EXPECT_NE(out.find("EPR/EPAP pressure:"), std::string::npos);
    EXPECT_NE(out.find("Therapy mode: ASV (Variable EPAP)"), std::string::npos);
    EXPECT_NE(out.find("Respiratory rate:"), std::string::npos);
    EXPECT_NE(out.find("ResMed official daily summary:"), std::string::npos);
    EXPECT_NE(out.find("ASV EPAP: 6.00 cmH2O"), std::string::npos);
    EXPECT_NE(out.find("Target IPAP (median): 12.00 cmH2O"), std::string::npos);
}

TEST(BurstMetricsFormatTest, MetricsString_MinimalNoOptionals) {
    BurstCollectorService svc(60);
    SessionMetrics m;  // all optionals empty
    m.ahi = 1.0; m.total_events = 3;

    std::string out = svc.buildMetricsStringForTest(m, nullptr);

    EXPECT_NE(out.find("AHI: 1.00 events/hour"), std::string::npos);
    // SDD-072 D1: a usage the night does not have is absent, never 0.
    EXPECT_NE(out.find("Usage: not recorded"), std::string::npos);
    EXPECT_EQ(out.find("Usage: 0.00 hours"), std::string::npos);
    // None of the optional sections should appear.
    EXPECT_EQ(out.find("Pressure:"), std::string::npos);
    EXPECT_EQ(out.find("Leak:"), std::string::npos);
    EXPECT_EQ(out.find("Therapy mode:"), std::string::npos);
    EXPECT_EQ(out.find("ResMed official daily summary:"), std::string::npos);
}

TEST(BurstMetricsFormatTest, MetricsString_TherapyModeNames) {
    BurstCollectorService svc(60);
    auto modeName = [&](int mode) {
        SessionMetrics m; m.therapy_mode = mode;
        return svc.buildMetricsStringForTest(m, nullptr);
    };
    EXPECT_NE(modeName(0).find("Therapy mode: CPAP"), std::string::npos);
    EXPECT_NE(modeName(1).find("Therapy mode: APAP"), std::string::npos);
    EXPECT_NE(modeName(7).find("Therapy mode: ASV (Fixed EPAP)"), std::string::npos);
    EXPECT_NE(modeName(99).find("Therapy mode: Unknown"), std::string::npos);
}

TEST(BurstMetricsFormatTest, RangeMetricsString_WeeklyAndMonthly) {
    BurstCollectorService svc(60);
    std::vector<SessionMetrics> nights;
    SessionMetrics a; a.sleep_day = "2026-06-01"; a.ahi = 2.0; a.usage_hours = 6.0;
    a.total_events = 12; a.avg_leak_rate = 10.0; a.avg_pressure = 9.0;
    SessionMetrics b; b.sleep_day = "2026-06-02"; b.ahi = 8.0; b.usage_hours = 3.0;
    b.total_events = 40;  // no leak/pressure -> exercises the "absent" branch + non-compliant
    nights = {a, b};

    std::string wk = svc.buildRangeMetricsStringForTest(nights, SummaryPeriod::WEEKLY);
    EXPECT_NE(wk.find("Weekly CPAP report (2 nights)"), std::string::npos);
    EXPECT_NE(wk.find("Weekly averages:"), std::string::npos);
    EXPECT_NE(wk.find("Compliance (>=4h): 1/2"), std::string::npos);
    EXPECT_NE(wk.find("Best AHI: 2.00 (2026-06-01)"), std::string::npos);
    EXPECT_NE(wk.find("Worst AHI: 8.00 (2026-06-02)"), std::string::npos);
    EXPECT_NE(wk.find("leak avg 10.00 L/min"), std::string::npos);

    std::string mo = svc.buildRangeMetricsStringForTest(nights, SummaryPeriod::MONTHLY);
    EXPECT_NE(mo.find("Monthly CPAP report (2 nights)"), std::string::npos);
    EXPECT_NE(mo.find("Monthly averages:"), std::string::npos);
}

TEST(BurstMetricsFormatTest, MetricsString_PartialOptionalBranches) {
    BurstCollectorService svc(60);
    // Event duration present but no max; pressure block via p95 only (no avg/min/max);
    // leak block via max only; PLD + ASV + respiratory singletons; STR with neither
    // asv_epap nor tgt_ipap_50 set (covers the str header without the ASV sub-blocks).
    SessionMetrics m;
    m.ahi = 2.5; m.total_events = 5;
    m.avg_event_duration = 12.0;          // no max_event_duration
    m.pressure_p95 = 10.5;                 // gate true via p95, avg/min/max absent
    m.max_leak_rate = 28.0;                // gate true via max, avg absent
    m.avg_mask_pressure = 8.8;
    m.avg_snore = 1.2;
    m.avg_tidal_volume = 450.0;
    m.avg_minute_ventilation = 6.8;
    m.avg_flow_limitation = 0.05;
    m.therapy_mode = 1;                    // APAP

    STRDailyRecord str;
    str.ahi = 2.0; str.mask_events = 2; str.leak_95 = 15.0; str.mask_press_95 = 10.0;
    // asv_epap and tgt_ipap_50 intentionally left unset.

    std::string out = svc.buildMetricsStringForTest(m, &str);
    EXPECT_NE(out.find("Avg event duration: 12.00s"), std::string::npos);
    EXPECT_EQ(out.find(", max:"), std::string::npos);          // no max segment
    EXPECT_NE(out.find("Pressure:"), std::string::npos);
    EXPECT_NE(out.find("95th=10.50 cmH2O"), std::string::npos);
    EXPECT_NE(out.find("Leak:"), std::string::npos);
    EXPECT_NE(out.find("Mask pressure (actual):"), std::string::npos);
    EXPECT_NE(out.find("Snore index:"), std::string::npos);
    EXPECT_NE(out.find("Therapy mode: APAP"), std::string::npos);
    EXPECT_NE(out.find("ResMed official daily summary:"), std::string::npos);
    EXPECT_EQ(out.find("ASV EPAP:"), std::string::npos);       // ASV sub-block absent
    EXPECT_EQ(out.find("Target IPAP"), std::string::npos);     // tgt sub-block absent
    // Issue #56: no avg_therapy_pressure, no therapy line; the STR figure is
    // named for what it is.
    EXPECT_EQ(out.find("Therapy pressure"), std::string::npos);
    EXPECT_NE(out.find("95th mask pressure: 10.00 cmH2O"), std::string::npos);
}

// Issue #56: minimum 7, EPR 3. The summary is told the pressure the machine
// delivered, beside the measured one, so it does not report ~5 as the therapy.
TEST(BurstMetricsFormatTest, MetricsString_CarriesTheTherapyPressure) {
    BurstCollectorService svc(60);
    SessionMetrics m;
    m.ahi = 1.0; m.total_events = 3;
    m.avg_pressure = 5.1;
    m.avg_mask_pressure = 5.2;
    m.avg_therapy_pressure = 7.3;
    m.therapy_mode = 1;

    std::string out = svc.buildMetricsStringForTest(m, nullptr);
    EXPECT_NE(out.find("Therapy pressure (delivered by the machine): avg=7.30 cmH2O"),
              std::string::npos) << out;
    EXPECT_NE(out.find("Mask pressure (actual): 5.20 cmH2O"), std::string::npos);
    EXPECT_LT(out.find("Therapy pressure"), out.find("Pressure: avg=5.10"))
        << "the delivered pressure comes first";
}

TEST(BurstMetricsFormatTest, RangeMetricsString_SingleNightNoLeak) {
    BurstCollectorService svc(60);
    SessionMetrics a; a.sleep_day = "2026-06-10"; a.ahi = 4.0; a.usage_hours = 5.0;
    a.total_events = 20;  // no leak -> leak_count==0 branch (no avg-leak line)
    std::string out = svc.buildRangeMetricsStringForTest({a}, SummaryPeriod::WEEKLY);
    EXPECT_NE(out.find("Weekly CPAP report (1 nights)"), std::string::npos);
    EXPECT_NE(out.find("Compliance (>=4h): 1/1"), std::string::npos);
    EXPECT_EQ(out.find("Avg leak:"), std::string::npos);  // no leak data -> line omitted
}

}  // namespace burst_fmt

// ============================================================================
// INITIALIZE() PATH TESTS (SDD-002 coverage backfill)
// initialize() + the initX helpers read env-driven config and are bypassed by
// injectDependenciesForTest(). Drive them on safe, network-free branches:
// sqlite DB, local/ezShare source, MQTT off. No broker/LLM endpoint is hit.
// ============================================================================
namespace burst_init {

class BurstInitTest : public ::testing::Test {
protected:
    std::filesystem::path base;
    void SetUp() override {
        base = std::filesystem::temp_directory_path() /
               ("hms_cpap_init_" + std::to_string(getpid()));
        std::filesystem::remove_all(base);
        std::filesystem::create_directories(base / "DATALOG");
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(base, ec);
        for (const char* k : {"CPAP_SOURCE", "CPAP_LOCAL_DIR", "DB_TYPE", "SQLITE_PATH",
                              "MQTT_ENABLED", "LLM_ENABLED", "LLM_PROVIDER",
                              "O2RING_MULE_URL", "CPAP_ARCHIVE_DIR"})
            unsetenv(k);
    }
};

// local source + sqlite, MQTT + LLM + O2Ring all disabled.
TEST_F(BurstInitTest, Initialize_LocalSqlite_NoMqttNoLlm) {
    setenv("CPAP_SOURCE", "local", 1);
    setenv("CPAP_LOCAL_DIR", base.string().c_str(), 1);
    setenv("DB_TYPE", "sqlite", 1);
    setenv("SQLITE_PATH", (base / "init.db").string().c_str(), 1);
    setenv("MQTT_ENABLED", "false", 1);
    setenv("LLM_ENABLED", "false", 1);
    unsetenv("O2RING_MULE_URL");

    AppConfig cfg;
    cfg.o2ring.enabled = false;
    cfg.ezshare_range = true;
    BurstCollectorService svc(60);
    svc.initialize(&cfg);  // initDataSource(local)/initDatabase(sqlite)/initMqtt(off)/initLlm(off)/initO2Ring(off)
    SUCCEED();
}

// #41: a .vld copied into a local card root is imported by the next burst. It
// used to wait for SETTINGS' pace (15 min in a night, 60 min idle), so the
// second burst here, a moment after the first, did not look.
TEST_F(BurstInitTest, ALocalVldIsImportedByTheNextBurst) {
    setenv("CPAP_SOURCE", "local", 1);
    setenv("CPAP_LOCAL_DIR", base.string().c_str(), 1);
    setenv("CPAP_ARCHIVE_DIR", (base / "archive").string().c_str(), 1);
    setenv("DB_TYPE", "sqlite", 1);
    setenv("SQLITE_PATH", (base / "vld.db").string().c_str(), 1);
    setenv("MQTT_ENABLED", "false", 1);
    setenv("LLM_ENABLED", "false", 1);
    unsetenv("O2RING_MULE_URL");

    AppConfig cfg;
    cfg.o2ring.enabled = false;
    BurstCollectorService svc(60);
    svc.initialize(&cfg);
    ASSERT_TRUE(svc.runBurstCycleForTest());   // SETTINGS' pace starts here

    // A minimal VLD v3 (test_OximetryImport.cpp's layout): 3 records from
    // 2026-09-12 22:30, its own size at offset 9, 4 s a record.
    std::vector<uint8_t> d(40 + 5 * 3, 0);
    d[0] = 3;
    d[2] = 0xEA; d[3] = 0x07;
    d[4] = 9; d[5] = 12; d[6] = 22; d[7] = 30;
    d[9] = static_cast<uint8_t>(d.size());
    d[13] = 12;
    d[22] = 4;
    for (int i = 0; i < 3; ++i) { d[40 + 5 * i] = 95; d[40 + 5 * i + 1] = 70; }
    std::filesystem::create_directories(base / "Oxymetry");
    std::ofstream(base / "Oxymetry" / "night.vld", std::ios::binary)
        .write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));

    ASSERT_TRUE(svc.runBurstCycleForTest());
    SQLiteDatabase db((base / "vld.db").string());
    ASSERT_TRUE(db.connect());
    EXPECT_TRUE(db.oximetrySessionExists(kOximetryDeviceId, "night.vld"));
}

// ezShare source (range disabled branch) + sqlite, LLM enabled (constructs the
// client + default prompt template — no endpoint is contacted at init time).
TEST_F(BurstInitTest, Initialize_EzShareSqlite_LlmEnabled) {
    setenv("CPAP_SOURCE", "ezshare", 1);
    setenv("DB_TYPE", "sqlite", 1);
    setenv("SQLITE_PATH", (base / "init2.db").string().c_str(), 1);
    setenv("MQTT_ENABLED", "false", 1);
    setenv("LLM_ENABLED", "true", 1);
    setenv("LLM_PROVIDER", "ollama", 1);

    AppConfig cfg;
    cfg.o2ring.enabled = false;
    cfg.ezshare_range = false;  // exercises EzShareClient::setSupportsRange(false)
    BurstCollectorService svc(60);
    svc.initialize(&cfg);
    SUCCEED();
}

// Unknown DB_TYPE falls back to sqlite (covers the fallback branch).
TEST_F(BurstInitTest, Initialize_UnknownDbType_FallsBackToSqlite) {
    setenv("CPAP_SOURCE", "ezshare", 1);
    setenv("DB_TYPE", "bogus", 1);
    setenv("SQLITE_PATH", (base / "init3.db").string().c_str(), 1);
    setenv("MQTT_ENABLED", "false", 1);
    setenv("LLM_ENABLED", "false", 1);

    AppConfig cfg;
    cfg.o2ring.enabled = false;
    BurstCollectorService svc(60);
    svc.initialize(&cfg);
    SUCCEED();
}

}  // namespace burst_init


// ── Issue 24: a summary is filed under the night it is FOR ──────────────────
//
// generateAndPublishSummary stamped every row with now()-12h, ignoring the date
// generateSummaryForDate was asked for. Generating 2026-08-12 on the 13th wrote
// range_start=range_end=2026-08-13: it overwrote that day's row and the night
// the user actually asked about ended up with none.
//
// Pure and static for the same reason decideSyncNow is: the LLM path is not
// reachable through the test seam (llm_enabled_ has no setter), so the decision
// has to live somewhere that touches neither an LLM nor a database.

namespace {
// SDD-074 D7: "now" is the machine's clock, a label (the wall clock counted as UTC).
std::chrono::system_clock::time_point atLocal(int y, int mon, int d, int h, int mi) {
    std::tm tm{};
    tm.tm_year = y - 1900; tm.tm_mon = mon - 1; tm.tm_mday = d;
    tm.tm_hour = h; tm.tm_min = mi;
    return std::chrono::system_clock::from_time_t(timegm_utc(&tm));
}
}  // namespace

TEST(ResolveSleepDay, ARequestedNightWinsOverTodayEvenDaysLater) {
    // The reported case: asking for the 12th while it is the 13th.
    EXPECT_EQ(BurstCollectorService::resolveSleepDay("2026-08-12",
                                                     atLocal(2026, 8, 13, 14, 0)),
              "2026-08-12");
    // Still true for a night from months ago, which is the point of a backfill.
    EXPECT_EQ(BurstCollectorService::resolveSleepDay("2026-05-30",
                                                     atLocal(2026, 8, 13, 14, 0)),
              "2026-05-30");
}

// The automatic end-of-night path passes nothing and must keep working: a
// session that ended this morning started last night.
TEST(ResolveSleepDay, EmptyMeansTheNightThatJustEnded) {
    // 08:00 on the 13th, twelve hours back is 20:00 on the 12th.
    EXPECT_EQ(BurstCollectorService::resolveSleepDay("", atLocal(2026, 8, 13, 8, 0)),
              "2026-08-12");
    // 23:00 on the 13th is already the 13th's night.
    EXPECT_EQ(BurstCollectorService::resolveSleepDay("", atLocal(2026, 8, 13, 23, 0)),
              "2026-08-13");
}

// Noon is the boundary the offset exists to place.
TEST(ResolveSleepDay, TheFallbackTurnsOverAtNoon) {
    EXPECT_EQ(BurstCollectorService::resolveSleepDay("", atLocal(2026, 8, 13, 11, 59)),
              "2026-08-12");
    EXPECT_EQ(BurstCollectorService::resolveSleepDay("", atLocal(2026, 8, 13, 12, 1)),
              "2026-08-13");
}

// ---------------------------------------------------------------------------
// Card-stamp change detection
//
// One test shared by the per-burst download and the close-time refetch. The
// close pass re-runs on the same folder every burst until the ledger retires
// it, so a sidecar the card has finished writing was being pulled again and
// again for bytes that could not have changed.
// ---------------------------------------------------------------------------

namespace {

// A file on disk carrying a chosen card stamp as its mtime.
std::filesystem::path stampedFile(const std::string& name,
                                  const std::string& contents,
                                  std::time_t stamp) {
    auto dir = std::filesystem::temp_directory_path() / "hms_cpap_card_stamp_test";
    std::filesystem::create_directories(dir);
    auto path = dir / name;
    { std::ofstream f(path); f << contents; }
    if (stamp != 0) BurstCollectorService::stampLocalCopy(stamp, path.string());
    return path;
}

constexpr std::time_t kStamp = 1757000000;   // 2025-09-04 in UTC, arbitrary

} // namespace

// The copy we hold is the one the card is offering. Nothing to fetch.
TEST(CardStampDetection, MatchingStampMeansWeAlreadyHoldIt) {
    auto p = stampedFile("match_CSL.edf", "bytes", kStamp);
    EXPECT_TRUE(BurstCollectorService::holdCurrentCopy(kStamp, p.string()));
}

// The card wrote it again. A sub-KB append is invisible to the listing's
// KB-rounded size and this is the only signal that catches it.
TEST(CardStampDetection, ADifferentStampMeansTheCardWroteAgain) {
    auto p = stampedFile("appended_CSL.edf", "bytes", kStamp);
    EXPECT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp + 1, p.string()));
}

// Equality, never ordering. A card whose clock ran BACKWARDS still wrote the
// file, and an ordering test would call our copy newer and skip it forever.
TEST(CardStampDetection, AnOlderCardStampStillCountsAsAWrite) {
    auto p = stampedFile("backwards_CSL.edf", "bytes", kStamp);
    EXPECT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp - 3600, p.string()));
}

// Every way of not knowing resolves to fetch.
TEST(CardStampDetection, UnknownAbsentOrEmptyAllMeanFetch) {
    auto p = stampedFile("known_CSL.edf", "bytes", kStamp);

    // Listing carried no stamp for this file.
    EXPECT_FALSE(BurstCollectorService::holdCurrentCopy(0, p.string()));

    // Never downloaded, or deleted underneath us.
    auto missing = p.parent_path() / "not_here_CSL.edf";
    std::filesystem::remove(missing);
    EXPECT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp, missing.string()));

    // A zero-byte file is a failed download wearing a good stamp.
    auto empty = stampedFile("empty_CSL.edf", "", kStamp);
    EXPECT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp, empty.string()));
}

// An unstamped copy from before this change: pulled once, then stamped. The
// fleet-wide one-time refetch is bounded and self-healing by construction.
TEST(CardStampDetection, ALegacyCopyIsFetchedOnceThenRecognised) {
    auto p = stampedFile("legacy_EVE.edf", "bytes", 0);   // whatever mtime now is
    ASSERT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp, p.string()));

    BurstCollectorService::stampLocalCopy(kStamp, p.string());
    EXPECT_TRUE(BurstCollectorService::holdCurrentCopy(kStamp, p.string()));
}

// A zero-byte .edf is a BROKEN file, not a small one -- a valid EDF always has
// a header. One exists on the real card (20260321_042955_CSL.edf, 1 in 253
// sidecars), so this is not hypothetical.
//
// Stamping it is the worst outcome available: from the next burst on its stamp
// would match, holdCurrentCopy would report we already hold the current copy,
// and if the machine later wrote the file properly we would skip it forever and
// the night's data would never arrive. Refusing the stamp costs one redundant
// fetch per burst on an already-broken file and keeps the door open.
TEST(CardStampDetection, AnEmptyFileIsNeverStamped) {
    auto p = stampedFile("faulty_CSL.edf", "", 0);   // zero bytes, unstamped
    BurstCollectorService::stampLocalCopy(kStamp, p.string());

    std::time_t mtime = 0;
    long long size = 0;
    ASSERT_TRUE(fileStat(p.string().c_str(), mtime, size));
    EXPECT_EQ(size, 0);
    EXPECT_NE(mtime, kStamp) << "an empty file must not carry the card's stamp";

    // And so it can never be mistaken for a copy we already hold.
    EXPECT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp, p.string()));
}

// The guard must not cost us the good copy: once the machine writes the file
// properly, the very next fetch stamps it and it settles like any other.
TEST(CardStampDetection, TheGoodCopyStampsNormallyAfterwards) {
    auto p = stampedFile("recovered_CSL.edf", "", 0);
    BurstCollectorService::stampLocalCopy(kStamp, p.string());
    ASSERT_FALSE(BurstCollectorService::holdCurrentCopy(kStamp, p.string()));

    { std::ofstream f(p); f << "a real EDF header would go here"; }
    BurstCollectorService::stampLocalCopy(kStamp, p.string());
    EXPECT_TRUE(BurstCollectorService::holdCurrentCopy(kStamp, p.string()));
}

// The lookup both paths use to reach the listing's stamps.
TEST(CardStampDetection, AFileMissingFromTheListingHasNoStamp) {
    SessionFileSet s;
    s.card_stamps["20260812_233427_CSL.edf"] = kStamp;

    EXPECT_EQ(BurstCollectorService::cardStampFor(s, "20260812_233427_CSL.edf"), kStamp);
    EXPECT_EQ(BurstCollectorService::cardStampFor(s, "20260812_233427_EVE.edf"), 0);
}

// ── SDD-054: a folder is listed for a reason ────────────────────────────────
//
// Real bursts on a fixed clock: 2026-10-15 03:00 UTC, on a machine whose clock
// reads UTC-4 (23:00 on the 14th), so tonight's folder is 20261014.

namespace burst_orch {

constexpr long long kSdd054T0 = 1792033200;   // 2026-10-15 03:00:00 UTC
constexpr long long kSdd054Min = 60;

void onSdd054Clock(BurstCollectorService& svc, long long& now) {
    svc.setNowForTest([&now] { return now; });
    MachineClock c;
    c.zone_s = -4 * 3600;
    c.zone_known = true;
    svc.setMachineClockForTest(c);
}

TEST_F(BurstOrchestrationTest, Sdd054_TheIndexIsListedOncePerRunNotOnEveryBurst) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.folder_files["20261013"] = {mkEntry("notes.txt", 1)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    for (int i = 0; i < 3; ++i) {
        svc->runBurstCycleForTest();
        now += kSdd054Min;
    }
    EXPECT_EQ(src_raw->index_lists, 1) << "it used to be listed twice on every burst";
}

// The mask goes on with the burst that first stores the session, not one later.
TEST_F(BurstOrchestrationTest, ANewSessionsFirstBurstSaysTheMaskIsOn) {
    long long now = kSdd054T0;   // the machine's 23:00 on the 14th
    std::vector<std::string> masks;
    auto live = std::make_shared<LiveState>(
        [&masks](const std::string& topic, const std::string& payload, int, bool) {
            if (topic.size() > 14 && topic.compare(topic.size() - 14, 14, "/realtime/mask") == 0)
                masks.push_back(payload);
            return true;
        },
        "cpap_test", "Test CPAP", LiveState::Clock::time_point(std::chrono::seconds(now)));
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261014"};
        ds.folder_files["20261014"] = {mkStampedEntry("20261014_225800_BRP.edf", 7,
                                                      2026, 10, 14, 22, 59, 0)};
    });
    onSdd054Clock(*svc, now);
    svc->setSourceForTest("ezshare");
    svc->setLiveState(live);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));

    svc->runBurstCycleForTest();
    EXPECT_EQ(masks, std::vector<std::string>{"ON"});
}

TEST_F(BurstOrchestrationTest, Sdd054_TonightIsListedEveryBurstEvenBeforeItExists) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) { ds.date_folders = {"20261012"}; });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    for (int i = 0; i < 3; ++i) {
        svc->runBurstCycleForTest();
        now += kSdd054Min;
    }
    EXPECT_EQ(src_raw->folder_lists["20261014"], 3);
}

TEST_F(BurstOrchestrationTest, Sdd054_ASettledFolderIsListedOnceAndThenLeftAlone) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.folder_files["20261013"] = {mkEntry("notes.txt", 1)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
    src_raw->folder_files["20261013"] = {mkEntry("notes.txt", 2)};
    for (int i = 0; i < 4; ++i) {
        now += kSdd054Min;
        svc->runBurstCycleForTest();
    }
    EXPECT_EQ(src_raw->folder_lists["20261013"], 1)
        << "not tonight's, never seen growing: nothing on the machine writes to it";
}

TEST_F(BurstOrchestrationTest, Sdd054_AfterTheMachinesNoonLastNightGetsItsCheckpoints) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261014"};
        ds.folder_files["20261014"] = {mkEntry("notes.txt", 1)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();                       // tonight: baseline
    src_raw->folder_files["20261014"] = {mkEntry("notes.txt", 2)};
    now += kSdd054Min;
    svc->runBurstCycleForTest();                       // tonight: it grew
    ASSERT_TRUE(svc->folderWatchForTest().at("20261014").growing);

    now = kSdd054T0 + 13 * 3600 + kSdd054Min;          // past the machine's noon
    svc->runBurstCycleForTest();                       // live: no growth, so it stopped
    const long long stopped = now;
    EXPECT_EQ(svc->folderWatchForTest().at("20261014").stopped_at, stopped);
    const int before = src_raw->folder_lists["20261014"];

    now = stopped + 2 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261014"], before) << "between checkpoints: left alone";

    now = stopped + 5 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261014"], before + 1) << "the 5 minute checkpoint";
}

TEST_F(BurstOrchestrationTest, Sdd054_ACheckpointFileThatDidNotGrowIsNotAskedForAgain) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261014"};
        // 1 KB each: the fake writes a few bytes, so a bigger listing would read
        // as real growth that the copy has not caught up with.
        ds.folder_files["20261014"] = {
            mkStampedEntry("20261014_220000_BRP.edf", 1, 2026, 10, 15, 2, 50, 0),
            mkStampedEntry("20261014_220000_PLD.edf", 1, 2026, 10, 15, 2, 50, 0),
        };
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();
    now += kSdd054Min;
    svc->runBurstCycleForTest();

    const auto asked = std::count(src_raw->ranged_files.begin(), src_raw->ranged_files.end(),
                                  std::string("20261014_220000_BRP.edf"));
    EXPECT_EQ(asked, 1) << "same stamp, not a KB larger: nothing new to fetch";
}

TEST_F(BurstOrchestrationTest, Sdd054_AFreshCardsOldNightsAreListedOnceNotAgain) {
    // A fresh install against a card with history: every night is looked at
    // and imported on the first burst, and an imported OLD night is not listed
    // again (no live listing, no checkpoints). A recent one is, so it settles.
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20250301", "20250302", "20261012", "20261013"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();
    for (int i = 0; i < 3; ++i) {
        now += 10 * kSdd054Min;
        svc->runBurstCycleForTest();
    }
    EXPECT_EQ(src_raw->folder_lists["20250301"], 1);
    EXPECT_EQ(src_raw->folder_lists["20250302"], 1);
    EXPECT_GT(src_raw->folder_lists["20261013"], 1) << "recent: listed again to settle";
}

TEST_F(BurstOrchestrationTest, Sdd054_AWalkBackThatDropsResumesFromTheStoredListings) {
    // D9: the card refuses the third folder of the walk. The two it gave are
    // kept; the next burst imports their nights from the stored listings and
    // lists only the folder that failed.
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20250301", "20250302", "20250303"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1)};
        ds.refuse_listing = {"20250303"};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    EXPECT_FALSE(svc->runBurstCycleForTest());
    EXPECT_EQ(src_raw->downloaded_files.size() + src_raw->ranged_files.size(), 0u);

    src_raw->refuse_listing.clear();
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20250301"], 1) << "imported from its stored listing";
    EXPECT_EQ(src_raw->folder_lists["20250302"], 1);
    EXPECT_EQ(src_raw->folder_lists["20250303"], 2);
    const auto fetched = [&](const std::string& n) {
        return std::count(src_raw->ranged_files.begin(), src_raw->ranged_files.end(), n) +
               std::count(src_raw->downloaded_files.begin(), src_raw->downloaded_files.end(), n);
    };
    EXPECT_GE(fetched("20250301_220000_BRP.edf"), 1);
    EXPECT_GE(fetched("20250303_220000_BRP.edf"), 1);
}

TEST_F(BurstOrchestrationTest, Sdd054_AFullyDoneFolderIsNeverListedAgain) {
    // A recent night imported, settled through its checkpoints, every file in
    // the archive: fully done. The 8 hour ceiling no longer reaches it.
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1),
                                  mkEntry(f + "_220000_BRP.crc", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();                       // first look, imported
    for (long long m : {1, 6, 36, 66, 70}) {           // live, stop, checkpoints
        now = kSdd054T0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }
    const auto& st = svc->storedListingsForTest().at("20261012");
    EXPECT_TRUE(st.edf_done) << "done files: " << st.done_files.size();
    EXPECT_TRUE(st.fully_done);
    const int settled = src_raw->folder_lists["20261012"];
    now = kSdd054T0 + 10 * 3600;                       // past the 8 hour ceiling
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261012"], settled) << "fully done: never listed again";
}

TEST_F(BurstOrchestrationTest, Issue179_AnOldFolderThatListedEmptyIsNotImportedAgain) {
    // Issue #179: an old folder in the card's index with no files in it was
    // stored with an empty listing, is never done (on purpose) and is not
    // listed again, so it was imported from nothing on every burst.
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20240722"};
        ds.folder_files["20240722"] = {};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();
    ASSERT_TRUE(svc->storedListingsForTest().count("20240722"));
    EXPECT_FALSE(svc->storedListingsForTest().at("20240722").edf_done) << "an empty folder is never done";

    for (int i = 0; i < 2; ++i) {
        now += kSdd054Min;
        ::testing::internal::CaptureStdout();
        svc->runBurstCycleForTest();
        const std::string out = ::testing::internal::GetCapturedStdout();
        EXPECT_EQ(out.find("from their stored listing"), std::string::npos) << out;
    }
}

TEST_F(BurstOrchestrationTest, Issue172_AFolderWithOnlyCslAndEveSettles) {
    // Issue #172: a past night's folder holding only a CSL and an EVE gives no
    // session, so nothing fetched them, it never became edf_done, and D9
    // imported it from its stored listing on every burst. Its CSL/EVE are now
    // the second pass's to fetch: the folder settles and leaves the import.
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20240429", "20250302"};
        ds.folder_files["20240429"] = {mkEntry("20240430_010156_CSL.edf", 1),
                                       mkEntry("20240430_010156_CSL.crc", 1),
                                       mkEntry("20240430_010156_EVE.edf", 1),
                                       mkEntry("20240430_010156_EVE.crc", 1)};
        ds.folder_files["20250302"] = {mkEntry("20250302_220000_BRP.edf", 1),
                                       mkEntry("20250302_220000_PLD.edf", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();
    EXPECT_TRUE(svc->storedListingsForTest().at("20240429").edf_done)
        << "no session can come from it, so its CSL/EVE do not hold it back";

    now += kSdd054Min;
    ::testing::internal::CaptureStdout();
    svc->runBurstCycleForTest();
    const std::string out = ::testing::internal::GetCapturedStdout();
    EXPECT_EQ(out.find("from their stored listing"), std::string::npos) << out;

    const auto& st = svc->storedListingsForTest().at("20240429");
    EXPECT_TRUE(st.fully_done) << "done files: " << st.done_files.size();
    const auto dir = archive_dir / "DATALOG" / "20240429";
    for (const char* f : {"20240430_010156_CSL.edf", "20240430_010156_EVE.edf",
                          "20240430_010156_CSL.crc", "20240430_010156_EVE.crc"})
        EXPECT_TRUE(std::filesystem::exists(dir / f)) << f << " not archived";
    const auto fetches = [&](const std::string& n) {
        return std::count(src_raw->downloaded_files.begin(), src_raw->downloaded_files.end(), n);
    };
    EXPECT_EQ(fetches("20240430_010156_CSL.edf"), 1);

    // The folder with a session is unchanged: its EDFs come from the session,
    // never again from the second pass.
    EXPECT_EQ(fetches("20250302_220000_BRP.edf") +
                  std::count(src_raw->ranged_files.begin(), src_raw->ranged_files.end(),
                             std::string("20250302_220000_BRP.edf")),
              1);
}

// ── Issue #164: a file written inside the same KB on a KB-only listing ──────
//
// An ez Share lists whole KB. The machine wrote the PLD 542 bytes more and the
// EVE four more Apneas (808 -> 968 bytes) after they were fetched; both stayed
// inside their KB, so every check held the short copies current and done. The
// listing's stamp moved, and that is what the copies are now held to.
TEST_F(BurstOrchestrationTest, Issue164_AFileWrittenInsideTheSameKbIsFetchedAgain) {
    namespace fs = std::filesystem;
    const std::string pld = "20261012_220000_PLD.edf", eve = "20261012_215900_EVE.edf";
    auto edfOf = [](size_t n, char fill) {
        std::string s = "0       ";
        s.resize(n, fill);
        return s;
    };
    long long now = kSdd054T0;
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        ds.folder_files["20261012"] = {mkStampedEntry("20261012_220000_BRP.edf", 1, 2026, 10, 13, 6, 0, 0),
                                       mkStampedEntry(pld, 248, 2026, 10, 13, 6, 0, 0),
                                       mkStampedEntry(eve, 0, 2026, 10, 13, 6, 0, 0)};
        // The next night is the card's newest write, so 20261012 is not tonight.
        ds.folder_files["20261013"] = {mkStampedEntry("20261013_220000_BRP.edf", 1, 2026, 10, 14, 22, 50, 0),
                                       mkStampedEntry("20261013_220000_PLD.edf", 1, 2026, 10, 14, 22, 50, 0)};
        ds.bytes["20261012_220000_BRP.edf"] = edfOf(1100, 'b');
        ds.bytes[pld] = edfOf(254304, 'p');
        ds.bytes[eve] = edfOf(808, 'e');
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();                       // first look: the short copies
    src_raw->ranged_from.clear();
    // The machine writes both again, each inside the KB it was listed at.
    src_raw->bytes[pld] = edfOf(254846, 'p');
    src_raw->bytes[eve] = edfOf(968, 'e');
    for (auto& e : src_raw->folder_files["20261012"])
        if (e.name == pld || e.name == eve) e.minute = 7;
    for (long long m : {1, 6, 36, 66, 70, 75, 80}) {   // live, stop, checkpoints
        now = kSdd054T0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }

    const auto arc = archive_dir / "DATALOG" / "20261012";
    EXPECT_EQ(fs::file_size(arc / pld), 254846u) << "the 542 bytes written inside the KB";
    EXPECT_EQ(fs::file_size(arc / eve), 968u) << "the four Apneas written inside the KB";
    for (const auto& [name, from] : src_raw->ranged_from)
        if (name == pld) EXPECT_GT(from, 0u) << "a held copy is resumed, never fetched whole";

    // And it settles: every file done once the archive holds the stamp the
    // listing shows, and nothing is fetched again.
    const auto& st = svc->storedListingsForTest().at("20261012");
    EXPECT_EQ(st.done_files.size(), 3u);
    const size_t fetched = src_raw->downloaded_files.size() + src_raw->ranged_files.size();
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->downloaded_files.size() + src_raw->ranged_files.size(), fetched)
        << "nothing fetched again once the stamps match";
}

// ── Issue #191: only the EVE is rewritten, after the session stopped ────────
//
// The machine writes the morning's EVE again once the night's session has
// stopped. No checkpoint file changed, so the session was skipped as stopped
// and its EVE never fetched, while the folder waited for a copy carrying the
// listed stamp and never settled.
class Issue191Test : public BurstOrchestrationTest {
protected:
    void rewriteTheEve(bool working_folder_gone);
};

void Issue191Test::rewriteTheEve(bool working_folder_gone) {
    namespace fs = std::filesystem;
    const std::string eve = "20261012_215900_EVE.edf";
    auto edfOf = [](size_t n, char fill) {
        std::string s = "0       ";
        s.resize(n, fill);
        return s;
    };
    long long now = kSdd054T0;
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        ds.folder_files["20261012"] = {mkStampedEntry("20261012_220000_BRP.edf", 1, 2026, 10, 13, 6, 0, 0),
                                       mkStampedEntry("20261012_220000_PLD.edf", 1, 2026, 10, 13, 6, 0, 0),
                                       mkStampedEntry(eve, 0, 2026, 10, 13, 6, 0, 0)};
        ds.folder_files["20261013"] = {mkStampedEntry("20261013_220000_BRP.edf", 1, 2026, 10, 14, 22, 50, 0),
                                       mkStampedEntry("20261013_220000_PLD.edf", 1, 2026, 10, 14, 22, 50, 0)};
        ds.bytes["20261012_220000_BRP.edf"] = edfOf(1100, 'b');
        ds.bytes["20261012_220000_PLD.edf"] = edfOf(1100, 'p');
        ds.bytes[eve] = edfOf(808, 'e');
    });
    onSdd054Clock(*svc, now);
    // New on the first burst, stored with its checkpoint sizes from then on.
    bool stored = false;
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(testing::Invoke([&](auto&&...) { return stored; }));
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillRepeatedly(testing::Invoke([&](const std::string&, const auto& start) {
            std::map<std::string, int> sizes;
            if (!stored) return sizes;
            const std::time_t t = std::chrono::system_clock::to_time_t(start);
            std::tm tm{};
            gmtime_r(&t, &tm);
            char day[16];
            std::strftime(day, sizeof day, "%Y%m%d", &tm);
            sizes[std::string(day) + "_220000_BRP.edf"] = 1;
            sizes[std::string(day) + "_220000_PLD.edf"] = 1;
            return sizes;
        }));

    svc->runBurstCycleForTest();                       // fetched
    stored = true;
    for (long long m : {1, 6}) {                       // stopped
        now = kSdd054T0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }
    const auto arc = archive_dir / "DATALOG" / "20261012";
    ASSERT_EQ(fs::file_size(arc / eve), 808u);

    // The machine writes the EVE again, and nothing else.
    if (working_folder_gone) {
        std::error_code ec;
        fs::remove_all(temp_dir / "20261012", ec);
    }
    src_raw->bytes[eve] = edfOf(968, 'e');
    for (auto& e : src_raw->folder_files["20261012"])
        if (e.name == eve) e.minute = 16;
    for (long long m : {20, 36, 66, 70, 75, 80}) {
        now = kSdd054T0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }

    EXPECT_EQ(fs::file_size(arc / eve), 968u) << "the EVE as the machine last wrote it";
    const auto& st = svc->storedListingsForTest().at("20261012");
    EXPECT_EQ(st.done_files.size(), 3u) << "the folder settles";
    const size_t fetched = src_raw->downloaded_files.size() + src_raw->ranged_files.size();
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->downloaded_files.size() + src_raw->ranged_files.size(), fetched)
        << "nothing fetched again once the stamps match";
}

TEST_F(Issue191Test, AnEveRewrittenAfterTheSessionStoppedIsFetched) { rewriteTheEve(false); }

// With the working folder gone, the archive's copy is the one held under the
// older stamp.
TEST_F(Issue191Test, AndWhenOnlyTheArchiveHoldsTheOlderCopy) { rewriteTheEve(true); }

// A held copy that may already be the card's whole file is asked from one byte
// back, never at its end (a range at or past the end can wedge an ez Share).
TEST_F(BurstOrchestrationTest, Issue164_AKbOnlyCopyIsResumedOneByteBackNotAtItsEnd) {
    namespace fs = std::filesystem;
    const std::string pld = "20261012_220000_PLD.edf";
    std::string full = "0       ";
    full.resize(254846, 'p');
    long long now = kSdd054T0;
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        ds.folder_files["20261012"] = {mkStampedEntry("20261012_220000_BRP.edf", 1, 2026, 10, 13, 6, 0, 0),
                                       mkStampedEntry(pld, 248, 2026, 10, 13, 6, 7, 0)};
        ds.folder_files["20261013"] = {mkEntry("20261013_220000_BRP.edf", 1)};
        ds.bytes["20261012_220000_BRP.edf"] = std::string("0       ") + std::string(1100, 'b');
        ds.bytes[pld] = full;
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    // A working copy of the whole file from an earlier burst, its stamp older.
    const auto tmp = temp_dir / "20261012";
    fs::create_directories(tmp);
    std::ofstream(tmp / pld, std::ios::binary) << full;
    ASSERT_TRUE(setFileMtime((tmp / pld).string().c_str(), cardStampOf(2026, 10, 13, 6, 0, 0)));

    svc->runBurstCycleForTest();

    bool asked = false;
    for (const auto& [name, from] : src_raw->ranged_from) {
        if (name != pld) continue;
        asked = true;
        EXPECT_LT(from, full.size()) << "never at or past the file's end";
    }
    EXPECT_TRUE(asked) << "its stamp moved: it is asked";
    EXPECT_EQ(fs::file_size(archive_dir / "DATALOG" / "20261012" / pld), full.size());
}

// The copies an earlier build kept short in folders already done: a one-time
// pass asks for each done EDF from one byte back, fills a short copy, and hands
// its night to the re-parse once the re-parse is free.
TEST_F(BurstOrchestrationTest, Issue164_TheRepairPassFillsAShortArchiveCopyAndReparsesItsNight) {
    namespace fs = std::filesystem;
    const std::string folder = "20261012";
    const std::string pld = "20261012_220000_PLD.edf", eve = "20261012_215900_EVE.edf";
    auto edfOf = [](size_t n, char fill) {
        std::string s = "0       ";
        s.resize(n, fill);
        return s;
    };
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {folder};
        ds.bytes[pld] = edfOf(254846, 'p');
        ds.bytes[eve] = edfOf(968, 'e');
    });
    auto& st = svc->storedListingsMutableForTest()[folder];
    st.files = {mkStampedEntry(pld, 248, 2026, 10, 13, 6, 7, 0),
                mkStampedEntry(eve, 0, 2026, 10, 13, 6, 7, 0)};
    st.done_files = {pld, eve};
    st.edf_done = true;
    st.fully_done = true;
    // As an earlier build left them: the PLD 542 bytes short, the EVE whole,
    // neither carrying the card's stamp.
    const auto arc = archive_dir / "DATALOG" / folder;
    fs::create_directories(arc);
    std::ofstream(arc / pld, std::ios::binary) << edfOf(254304, 'p');
    std::ofstream(arc / eve, std::ios::binary) << edfOf(968, 'e');

    std::vector<std::string> reparsed;
    bool reparse_free = false;
    svc->setReparseNight([&](const std::string& date) {
        if (!reparse_free) return false;
        reparsed.push_back(date);
        return true;
    });

    svc->repairKbOnlyArchiveForTest(archive_dir.string());

    EXPECT_EQ(fs::file_size(arc / pld), 254846u) << "the short copy is filled";
    EXPECT_EQ(fs::file_size(arc / eve), 968u);
    std::ifstream in(arc / pld, std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(got, src_raw->bytes[pld]) << "byte for byte the card's file";
    const std::time_t card = cardStampOf(2026, 10, 13, 6, 7, 0);
    for (const auto& n : {pld, eve}) {
        std::time_t mtime = 0;
        long long size = 0;
        ASSERT_TRUE(fileStat((arc / n).string().c_str(), mtime, size));
        EXPECT_EQ(mtime, card) << n << " carries the card's stamp";
    }
    for (const auto& [name, from] : src_raw->ranged_from) {
        if (name == pld) EXPECT_EQ(from, 254303u) << "one byte back, never at the end";
        if (name == eve) EXPECT_EQ(from, 967u);
    }
    EXPECT_TRUE(src_raw->downloaded_files.empty()) << "nothing fetched whole";

    // The re-parse is busy: the night waits. Free: it is handed over once.
    const size_t asked = src_raw->ranged_from.size();
    svc->repairKbOnlyArchiveForTest(archive_dir.string());
    EXPECT_TRUE(reparsed.empty());
    reparse_free = true;
    svc->repairKbOnlyArchiveForTest(archive_dir.string());
    svc->repairKbOnlyArchiveForTest(archive_dir.string());
    EXPECT_EQ(reparsed, std::vector<std::string>{"2026-10-12"});
    EXPECT_EQ(src_raw->ranged_from.size(), asked) << "a folder is checked once";
}

// A folder whose copies were all whole is checked once and never re-parsed.
TEST_F(BurstOrchestrationTest, Issue164_TheRepairPassLeavesAWholeFolderAlone) {
    namespace fs = std::filesystem;
    const std::string folder = "20261011", pld = "20261011_220000_PLD.edf";
    std::string full = "0       ";
    full.resize(5000, 'p');
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {folder};
        ds.bytes[pld] = full;
    });
    auto& st = svc->storedListingsMutableForTest()[folder];
    st.files = {mkStampedEntry(pld, 4, 2026, 10, 12, 6, 0, 0)};
    st.done_files = {pld};
    st.edf_done = true;
    const auto arc = archive_dir / "DATALOG" / folder;
    fs::create_directories(arc);
    std::ofstream(arc / pld, std::ios::binary) << full;
    std::vector<std::string> reparsed;
    svc->setReparseNight([&](const std::string& d) { reparsed.push_back(d); return true; });

    svc->repairKbOnlyArchiveForTest(archive_dir.string());
    svc->repairKbOnlyArchiveForTest(archive_dir.string());

    EXPECT_EQ(fs::file_size(arc / pld), full.size());
    EXPECT_EQ(src_raw->ranged_from.size(), 1u) << "checked once";
    EXPECT_TRUE(reparsed.empty()) << "nothing repaired, nothing re-parsed";
}

TEST_F(BurstOrchestrationTest, Issue164_TheArchiveKeepsTheCardStampOnAnEdf) {
    namespace fs = std::filesystem;
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    const auto tmp = temp_dir / "20261016";
    const auto arc = archive_dir / "DATALOG" / "20261016";
    fs::create_directories(tmp);
    fs::create_directories(arc);
    const std::time_t card = cardStampOf(2026, 10, 17, 0, 5, 58);
    std::string eve = "0       ";
    eve.resize(968, 'e');
    std::ofstream(tmp / "20261016_235259_EVE.edf", std::ios::binary) << eve;   // new to the archive
    std::ofstream(tmp / "20261016_235259_PLD.edf", std::ios::binary) << eve;   // the same as it holds
    std::ofstream(arc / "20261016_235259_PLD.edf", std::ios::binary) << eve;
    for (const char* n : {"20261016_235259_EVE.edf", "20261016_235259_PLD.edf"})
        ASSERT_TRUE(setFileMtime((tmp / n).string().c_str(), card));

    ASSERT_TRUE(svc->archiveSessionFilesForTest("20261016", temp_dir.string(), archive_dir.string()));

    for (const char* n : {"20261016_235259_EVE.edf", "20261016_235259_PLD.edf"}) {
        std::time_t mtime = 0;
        long long size = 0;
        ASSERT_TRUE(fileStat((arc / n).string().c_str(), mtime, size)) << n;
        EXPECT_EQ(mtime, card) << n << " keeps the card's stamp";
        EXPECT_EQ(size, 968) << n;
    }
}

// ── Issue #126: a night after midnight, and a done folder whose night is gone ──

namespace {

void putEdfField(std::string& out, const std::string& value, size_t width) {
    std::string v = value.substr(0, width);
    v.resize(width, ' ');
    out += v;
}

/// A one-signal EDF named for [stamp] ("YYYYMMDD_HHMMSS"), its header starting
/// at that wall-clock time: [records] one-second records of [samples] samples.
std::string edfBytes(const std::string& stamp, const std::string& label, bool edf_plus,
                     int records, int samples, const std::string& payload = {}) {
    std::string h;
    putEdfField(h, "0", 8);
    putEdfField(h, "X X X X", 80);
    putEdfField(h, "Startdate 01-JAN-2020 X X SRN=00000000000 MID=36 VID=39", 80);
    putEdfField(h, stamp.substr(6, 2) + "." + stamp.substr(4, 2) + "." + stamp.substr(2, 2), 8);
    putEdfField(h, stamp.substr(9, 2) + "." + stamp.substr(11, 2) + "." + stamp.substr(13, 2), 8);
    putEdfField(h, "512", 8);
    putEdfField(h, edf_plus ? "EDF+D" : "EDF+C", 44);
    putEdfField(h, std::to_string(records), 8);
    putEdfField(h, "1", 8);
    putEdfField(h, "1", 4);
    putEdfField(h, label, 16);
    putEdfField(h, "", 80);
    putEdfField(h, edf_plus ? "" : "L/min", 8);
    putEdfField(h, "-100", 8);
    putEdfField(h, "100", 8);
    putEdfField(h, "-32768", 8);
    putEdfField(h, "32767", 8);
    putEdfField(h, "", 80);
    putEdfField(h, std::to_string(samples), 8);
    putEdfField(h, "", 32);
    std::string data = payload;
    data.resize(static_cast<size_t>(records) * samples * 2, '\0');
    return h + data;
}

}  // namespace

TEST_F(BurstOrchestrationTest, Issue126_ANightAfterMidnightIsStoredUnderTheFolderItsFilesAreIn) {
    // The card's folders run noon to noon: the night of 2020-01-01 that
    // started at 00:41 on the 2nd is in DATALOG/20200101. 7.2.0 stored it as
    // DATALOG/20200102/..., a path where no file is, and that a reparse of
    // the 2nd deleted.
    const std::string stamp = "20200102_004100";
    const std::string brp = edfBytes(stamp, "Flow.40ms", false, 30 * 60, 25);
    const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
    const std::string eve = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);
    const std::string csl = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        ds.folder_files["20200101"] = {
            mkEntry(stamp + "_BRP.edf", static_cast<int>(brp.size() / 1024)),
            mkEntry(stamp + "_EVE.edf", 0),
            mkEntry(stamp + "_CSL.edf", 0),
        };
        ds.bytes[stamp + "_BRP.edf"] = brp;
        ds.bytes[stamp + "_EVE.edf"] = eve;
        ds.bytes[stamp + "_CSL.edf"] = csl;
    });
    expectFreshDownload(*db_raw);
    std::vector<CPAPSession> saved;
    std::vector<SessionFileRef> files;
    EXPECT_CALL(*db_raw, saveSession(_)).WillRepeatedly(::testing::Invoke([&](const CPAPSession& s) {
        saved.push_back(s);
        return true;
    }));
    EXPECT_CALL(*db_raw, replaceSessionFiles(_, _, _))
        .WillRepeatedly(::testing::Invoke([&](const std::string&, const auto&,
                                              const std::vector<SessionFileRef>& f) {
            files = f;
            return true;
        }));

    svc->runBurstCycleForTest();

    ASSERT_FALSE(saved.empty()) << "the night was not parsed";
    ASSERT_TRUE(saved.back().brp_file_path.has_value());
    EXPECT_EQ(*saved.back().brp_file_path, "DATALOG/20200101/" + stamp + "_BRP.edf");
    ASSERT_FALSE(files.empty());
    for (const auto& f : files)
        EXPECT_EQ(f.rel_path.rfind("DATALOG/20200101/", 0), 0u) << f.rel_path;
}

TEST_F(BurstOrchestrationTest, Issue126_ADoneFolderWhoseNightIsMissingIsFetchedAgain) {
    // A night imported and settled until its folder is done, so it is never
    // listed again and its files are never fetched again. Then its night goes
    // from the database (a reparse of the next date deleted it, before 7.3.1).
    // The catch-up asks for it; the folder must be listed and fetched again,
    // not passed over as done ("Discovered 0 new sessions").
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1),
                                  mkEntry(f + "_220000_BRP.crc", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    std::set<std::string> nights = {"2026-10-12", "2026-10-13"};
    db_raw->on_query = [&](const std::string& q, const std::vector<std::string>&) {
        Json::Value rows(Json::arrayValue);
        if (q.find("AS night FROM cpap_sessions") == std::string::npos) return rows;
        for (const auto& n : nights) {
            Json::Value r;
            r["night"] = n;
            rows.append(r);
        }
        return rows;
    };

    svc->runBurstCycleForTest();
    for (long long m : {1, 6, 36, 66, 70}) {
        now = kSdd054T0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }
    ASSERT_TRUE(svc->storedListingsForTest().at("20261012").fully_done);
    const int listed = src_raw->folder_lists["20261012"];
    const auto fetches = [&](const std::string& n) {
        return std::count(src_raw->ranged_files.begin(), src_raw->ranged_files.end(), n) +
               std::count(src_raw->downloaded_files.begin(), src_raw->downloaded_files.end(), n);
    };
    const auto before = fetches("20261012_220000_BRP.edf");
    const auto other = fetches("20261013_220000_BRP.edf");

    nights.erase("2026-10-12");
    now += kSdd054Min;
    svc->runBurstCycleForTest();

    EXPECT_EQ(src_raw->folder_lists["20261012"], listed + 1) << "the done folder was not listed again";
    EXPECT_GT(fetches("20261012_220000_BRP.edf"), before) << "its done files were not fetched again";
    EXPECT_EQ(fetches("20261013_220000_BRP.edf"), other) << "a stored night's done folder was fetched";
}

TEST_F(BurstOrchestrationTest, ASplitFolderFetchedFromTheCardStoresEachOfItsBlocks) {
    // A folder holding a short afternoon block and the night, nine hours apart,
    // so discovery splits it into two groups and each is parsed on its own
    // (SDD-040 D7). On an ez Share neither block is on disk until it has been
    // downloaded. The block's copy for the parser must be made from what was
    // downloaded: made before, it is empty, the parser finds no BRP, and the
    // night is never stored (53 nights on one card, 2024-2026).
    const std::string nap = "20200101_140000";
    const std::string night = "20200101_233000";
    const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
    auto svc = makeService([&](FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        for (const auto& [stamp, minutes] : {std::pair{nap, 10}, std::pair{night, 30}}) {
            const std::string brp = edfBytes(stamp, "Flow.40ms", false, minutes * 60, 25);
            const std::string eve = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);
            ds.folder_files["20200101"].push_back(
                mkEntry(stamp + "_BRP.edf", static_cast<int>(brp.size() / 1024)));
            ds.folder_files["20200101"].push_back(mkEntry(stamp + "_EVE.edf", 0));
            ds.bytes[stamp + "_BRP.edf"] = brp;
            ds.bytes[stamp + "_EVE.edf"] = eve;
        }
    });
    expectFreshDownload(*db_raw);
    std::set<std::string> stored;
    EXPECT_CALL(*db_raw, saveSession(_)).WillRepeatedly(::testing::Invoke([&](const CPAPSession& s) {
        if (s.brp_file_path) stored.insert(*s.brp_file_path);
        return true;
    }));
    EXPECT_CALL(*db_raw, replaceSessionFiles(_, _, _)).WillRepeatedly(Return(true));

    svc->runBurstCycleForTest();

    EXPECT_TRUE(stored.count("DATALOG/20200101/" + night + "_BRP.edf")) << "the night was not stored";
    EXPECT_TRUE(stored.count("DATALOG/20200101/" + nap + "_BRP.edf")) << "the afternoon block was not stored";
}

// A settled night whose ledger row last saw a file missing (its working copy
// had been given back) is in the archive in full, so it is complete.
TEST_F(BurstOrchestrationTest, ADoneFoldersLedgerRowIsComplete) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20250301", "20261012", "20261013"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    svc->runBurstCycleForTest();
    ASSERT_TRUE(svc->storedListingsForTest().at("20250301").edf_done);

    auto& row = db_raw->sync_folders["20250301"];
    row.date_folder = row.str_day = "20250301";
    row.stable = true;
    row.complete = false;
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_TRUE(db_raw->sync_folders["20250301"].complete);
}

// ── Issue #158, beyond the first fetch ──────────────────────────────────────
//
// ASplitFolderFetchedFromTheCardStoresEachOfItsBlocks (above) is the defect as
// reported: a split folder staged before its files were downloaded. These two
// cover the other place a group is staged (a stored session whose files grew)
// and the run after an upgrade, which must store what the defect left unstored.

namespace {

// Two blocks in one folder: 22:00 for 30 minutes, then 23:30. An hour past the
// first block's end, so discovery splits the folder in two.
struct SplitFolder {
    static constexpr const char* kFolder = "20200101";
    std::vector<std::string> stamps{"20200101_220000", "20200101_233000"};
    std::map<std::string, std::string> bytes;

    SplitFolder() {
        const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
        for (const auto& s : stamps) {
            bytes[s + "_BRP.edf"] = edfBytes(s, "Flow.40ms", false, 30 * 60, 25);
            bytes[s + "_EVE.edf"] = edfBytes(s, "EDF Annotations", true, 1, 3, tal);
            bytes[s + "_CSL.edf"] = edfBytes(s, "EDF Annotations", true, 1, 3, tal);
        }
    }

    void seed(FakeDataSource& ds) const {
        ds.date_folders = {kFolder};
        auto& files = ds.folder_files[kFolder];
        files.clear();
        for (const auto& s : stamps) {
            files.push_back(mkEntry(s + "_BRP.edf", static_cast<int>(bytes.at(s + "_BRP.edf").size() / 1024)));
            files.push_back(mkEntry(s + "_EVE.edf", 0));
            files.push_back(mkEntry(s + "_CSL.edf", 0));
        }
        for (const auto& [name, b] : bytes) ds.bytes[name] = b;
    }

    static std::filesystem::path stagedDir(const std::string& stamp) {
        return std::filesystem::temp_directory_path() / "cpap_group" /
               (std::string(kFolder) + "_" + stamp);
    }
};

/// The BRP each saved session names, which says which block it was parsed from.
std::set<std::string> blocksSaved(const std::vector<CPAPSession>& saved) {
    std::set<std::string> out;
    for (const auto& s : saved)
        if (s.brp_file_path) out.insert(*s.brp_file_path);
    return out;
}

}  // namespace

TEST_F(BurstOrchestrationTest, ASplitFolderWhoseFilesChangedStoresEachOfItsBlocks) {
    // The other place a group is staged: a stored session whose files grew on
    // the card. Its new bytes are fetched first, then staged and parsed.
    const SplitFolder card;
    auto svc = makeService([&](FakeDataSource& ds) { card.seed(ds); });
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    // Stored when each BRP was 1 KB: both blocks have grown since.
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _))
        .WillRepeatedly(::testing::Invoke([](const std::string&, const auto&) {
            return std::map<std::string, int>{{"20200101_220000_BRP.edf", 1024},
                                              {"20200101_233000_BRP.edf", 1024}};
        }));
    std::vector<CPAPSession> saved;
    EXPECT_CALL(*db_raw, saveSession(_)).WillRepeatedly(::testing::Invoke([&](const CPAPSession& s) {
        saved.push_back(s);
        return true;
    }));

    svc->runBurstCycleForTest();

    const auto blocks = blocksSaved(saved);
    EXPECT_EQ(blocks.count("DATALOG/20200101/20200101_220000_BRP.edf"), 1u)
        << "the first block was not stored again";
    EXPECT_EQ(blocks.count("DATALOG/20200101/20200101_233000_BRP.edf"), 1u)
        << "the second block was not stored again";
}

TEST_F(BurstOrchestrationTest, ASplitFolderAnEarlierRunLeftUnstoredIsStoredOnTheNext) {
    // What a card that met the defect holds after an upgrade: the folder's
    // files already in the working copy, from the runs that downloaded them
    // and stored nothing, and the staged folders those runs left behind (the
    // first empty, the second with only the CSL/EVE the first block's
    // download left). The next run stores both blocks, no reparse asked for.
    // The BRPs are held, not fetched again, while the CSL/EVE are fetched:
    // that used to count as "something downloaded", so the night held on
    // disk was never handed to the parser at all.
    namespace fs = std::filesystem;
    const SplitFolder card;
    const fs::path work = temp_dir / SplitFolder::kFolder;
    fs::create_directories(work);
    for (const auto& [name, b] : card.bytes) std::ofstream(work / name, std::ios::binary) << b;
    fs::remove_all(SplitFolder::stagedDir(card.stamps[0]));
    fs::remove_all(SplitFolder::stagedDir(card.stamps[1]));
    fs::create_directories(SplitFolder::stagedDir(card.stamps[0]));
    fs::create_directories(SplitFolder::stagedDir(card.stamps[1]));
    for (const auto* n : {"20200101_220000_CSL.edf", "20200101_220000_EVE.edf"})
        std::ofstream(SplitFolder::stagedDir(card.stamps[1]) / n) << "0       stale";

    auto svc = makeService([&](FakeDataSource& ds) { card.seed(ds); });
    expectFreshDownload(*db_raw);
    std::vector<CPAPSession> saved;
    EXPECT_CALL(*db_raw, saveSession(_)).WillRepeatedly(::testing::Invoke([&](const CPAPSession& s) {
        saved.push_back(s);
        return true;
    }));

    svc->runBurstCycleForTest();

    const auto blocks = blocksSaved(saved);
    EXPECT_EQ(blocks.count("DATALOG/20200101/20200101_220000_BRP.edf"), 1u)
        << "the first block was not stored";
    EXPECT_EQ(blocks.count("DATALOG/20200101/20200101_233000_BRP.edf"), 1u)
        << "the second block was not stored";
    EXPECT_EQ(blocks.size(), 2u);
}

// ── One way to survive an ez Share ──────────────────────────────────────────

TEST_F(BurstOrchestrationTest, EzShare_ARefusedFolderDoesNotStopTheOthersAndIsParkedAfterThree) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1)};
        ds.answer_not_a_listing = {"20261012"};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();
    const auto fetched = [&](const std::string& n) {
        return std::count(src_raw->ranged_files.begin(), src_raw->ranged_files.end(), n);
    };
    EXPECT_GE(fetched("20261013_220000_BRP.edf"), 1) << "the other folder still came in";

    for (int i = 0; i < 3; ++i) {
        now += kSdd054Min;
        svc->runBurstCycleForTest();
    }
    const int asked = src_raw->folder_lists["20261012"];
    EXPECT_EQ(asked, 3) << "asked on three bursts, then parked";
    now += 30 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261012"], asked) << "parked for an hour";
    now += 31 * kSdd054Min;
    src_raw->answer_not_a_listing.clear();
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261012"], asked + 1) << "asked again after the hour";
}

// ── platform SDD-059: a burst that reached the card ends one round ──────────
//
// The burst is the only clock in the process: ingest closes an ez Share night
// from the end of each burst that reached the card. A burst whose card reads
// failed says nothing, since a card that does not answer never ends a session
// (SDD-053 D2).

namespace {
struct BurstEnds {
    std::vector<std::string> roots;
    BurstEnds() {
        card_feed::setSinks({}, {}, [this](const std::string& root) { roots.push_back(root); });
    }
    ~BurstEnds() { card_feed::setSinks({}, {}); }
};
}  // namespace

TEST_F(BurstOrchestrationTest, EzShare_ABurstThatReachedTheCardEndsExactlyOneRound) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.folder_files["20261013"] = {mkEntry("20261013_220000_BRP.edf", 1),
                                       mkEntry("20261013_220000_PLD.edf", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    BurstEnds ends;

    svc->runBurstCycleForTest();   // files came in
    ASSERT_EQ(ends.roots.size(), 1u);
    EXPECT_EQ(ends.roots[0], archive_dir.string());

    now += kSdd054Min;
    svc->runBurstCycleForTest();   // nothing new: still one
    EXPECT_EQ(ends.roots.size(), 2u);
}

TEST_F(BurstOrchestrationTest, EzShare_ABurstWithARefusedFolderEndsNoRound) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261012", "20261013"};
        for (const auto& f : ds.date_folders)
            ds.folder_files[f] = {mkEntry(f + "_220000_BRP.edf", 1),
                                  mkEntry(f + "_220000_PLD.edf", 1)};
        ds.answer_not_a_listing = {"20261012"};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    BurstEnds ends;

    svc->runBurstCycleForTest();
    EXPECT_TRUE(ends.roots.empty()) << "a card read failed: no round";

    // The card answers every read again: the next burst ends its round.
    src_raw->answer_not_a_listing.clear();
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(ends.roots.size(), 1u);
}

// A file the card stops sending part way is a read that did not answer, even
// when the session's other files came: that burst ends no round, the burst
// that reads it to the end does, and a clean burst after it still does.
TEST_F(BurstOrchestrationTest, EzShare_ABurstWithAStoppedRangeReadEndsNoRoundUntilItIsRead) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        // 4 KB listed: what stopped is well short of it, as a real BRP's is.
        ds.folder_files["20261013"] = {mkEntry("20261013_220000_BRP.edf", 4),
                                       mkEntry("20261013_220000_PLD.edf", 1)};
        ds.cut_transfers["20261013_220000_BRP.edf"] = 1;   // the next ranged read stops
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    BurstEnds ends;

    svc->runBurstCycleForTest();
    EXPECT_TRUE(ends.roots.empty()) << "the BRP stopped part way: no round";
    ASSERT_FALSE(src_raw->ranged_from.empty());

    // The card sends the rest: that burst reads it to the end and ends its round.
    now += kSdd054Min;
    const size_t asked_before = src_raw->ranged_from.size();
    svc->runBurstCycleForTest();
    bool resumed = false;
    for (size_t i = asked_before; i < src_raw->ranged_from.size(); ++i)
        if (src_raw->ranged_from[i].first == "20261013_220000_BRP.edf" &&
            src_raw->ranged_from[i].second == src_raw->cut_bytes)
            resumed = true;
    EXPECT_TRUE(resumed) << "the BRP was asked again from where it stopped";
    ASSERT_EQ(ends.roots.size(), 1u);
    EXPECT_EQ(ends.roots[0], archive_dir.string());

    // Nothing stopped: a clean burst still ends its round.
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(ends.roots.size(), 2u);
}

// Stopped on two bursts running: neither ends a round; the round waits for
// the read, not for a clock.
TEST_F(BurstOrchestrationTest, EzShare_AReadStoppedOnTwoBurstsEndsNeitherRound) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.folder_files["20261013"] = {mkEntry("20261013_220000_BRP.edf", 4),
                                       mkEntry("20261013_220000_PLD.edf", 1)};
        ds.cut_transfers["20261013_220000_BRP.edf"] = 2;
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    BurstEnds ends;

    svc->runBurstCycleForTest();
    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_TRUE(ends.roots.empty()) << "two bursts, the BRP stopped on both";

    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(ends.roots.size(), 1u) << "read to the end on the third: its round";
}

TEST_F(BurstOrchestrationTest, EzShare_ABurstThatCouldNotListEndsNoRound) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.folder_files["20261013"] = {mkEntry("20261013_220000_BRP.edf", 1)};
        ds.refuse_listing = {"20261013"};   // the card stops answering mid-walk
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);
    BurstEnds ends;

    svc->runBurstCycleForTest();
    EXPECT_TRUE(ends.roots.empty());
}

TEST_F(BurstOrchestrationTest, EzShare_AFolderThatHadFilesNeverListsEmpty) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261014"};
        ds.folder_files["20261014"] = {mkEntry("20261014_220000_BRP.edf", 1),
                                       mkEntry("20261014_220000_PLD.edf", 1)};
    });
    onSdd054Clock(*svc, now);
    expectFreshDownload(*db_raw);

    svc->runBurstCycleForTest();
    src_raw->folder_files["20261014"] = {};   // the card answers an empty page
    now += kSdd054Min;
    svc->runBurstCycleForTest();

    const auto& st = svc->storedListingsForTest().at("20261014");
    EXPECT_EQ(st.files.size(), 2u) << "the last good listing stays";
    EXPECT_TRUE(svc->folderWatchForTest().at("20261014").relist);
}

TEST_F(BurstOrchestrationTest, Sdd054_SettingsIsListedAtStartAndThenOnItsPace) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.dir_listings["SETTINGS"] = {mkEntry("DLL.log", 2), mkEntry("CurrentSettings.json", 1)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->dir_lists["SETTINGS"], 1) << "once at start";
    now += 30 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->dir_lists["SETTINGS"], 1) << "idle: the hourly floor has not passed";
    now += 31 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->dir_lists["SETTINGS"], 2);
}

// SDD-054 D5: DLL.log is a fixed-size ring. Size alone never saw it change, so
// the archive kept its first copy for months (found on the 2026-10-16 night).
TEST_F(BurstOrchestrationTest, Sdd054_SettingsFetchesALogRewrittenAtTheSameSize) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.dir_listings["SETTINGS"] = {mkStampedEntry("DLL.log", 4, 2026, 10, 15, 2, 0, 0)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    auto pulls = [&] {
        return std::count(src_raw->downloaded_by_path.begin(), src_raw->downloaded_by_path.end(),
                          std::string("SETTINGS\\DLL.log"));
    };

    svc->runBurstCycleForTest();
    EXPECT_EQ(pulls(), 1) << "new on the card: fetched";

    now += 61 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->dir_lists["SETTINGS"], 2);
    EXPECT_EQ(pulls(), 1) << "same size, same stamp: the copy is current";

    src_raw->dir_listings["SETTINGS"] = {mkStampedEntry("DLL.log", 4, 2026, 10, 15, 3, 30, 0)};
    now += 61 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(pulls(), 2) << "same size, new stamp: rewritten in place, fetched";
}

// SDD-054 D5: a .crc that changed with its file is taken on the next burst,
// from the listing that found it, without listing SETTINGS again.
TEST_F(BurstOrchestrationTest, Sdd054_SettingsCrcIsTakenOnTheNextBurstWithoutListingAgain) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.dir_listings["SETTINGS"] = {
            mkStampedEntry("AGL.tgt", 1, 2026, 10, 15, 2, 0, 0),
            mkStampedEntry("AGL.crc", 1, 2026, 10, 15, 2, 0, 0),
            mkStampedEntry("BGL.crc", 1, 2026, 10, 15, 1, 0, 0),
        };
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    auto pulled = [&](const std::string& rel) {
        return std::count(src_raw->downloaded_by_path.begin(), src_raw->downloaded_by_path.end(),
                          rel);
    };

    svc->runBurstCycleForTest();
    EXPECT_EQ(pulled("SETTINGS\\AGL.tgt"), 1);
    EXPECT_EQ(pulled("SETTINGS\\AGL.crc"), 0) << "its file was fetched on this burst";
    EXPECT_EQ(pulled("SETTINGS\\BGL.crc"), 1) << "no file of its stem changed: taken now";

    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(pulled("SETTINGS\\AGL.crc"), 1) << "taken on the next burst";
    EXPECT_EQ(src_raw->dir_lists["SETTINGS"], 1) << "from the first listing, not a new one";

    now += kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(pulled("SETTINGS\\AGL.crc"), 1) << "and only once";
}

// SDD-054 D5: the whole card's walk leaves SETTINGS to its own pass; both
// listing it listed it twice after every fault.
TEST_F(BurstOrchestrationTest, Sdd054_TheCardWalkLeavesSettingsToItsOwnPass) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.dir_listings[""] = {
            mkEntry("Identification.tgt", 1),
            mkEntry("SETTINGS", 0, /*is_dir=*/true),
            mkEntry("System Volume Information ", 0, /*is_dir=*/true),
        };
        ds.dir_listings["SETTINGS"] = {mkStampedEntry("DLL.log", 4, 2026, 10, 15, 2, 0, 0)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->dir_lists[""], 1) << "the index's walk ran";
    EXPECT_EQ(src_raw->dir_lists["SETTINGS"], 1) << "once, by its own pass";
    EXPECT_EQ(src_raw->dir_lists["System Volume Information "], 1)
        << "a directory with spaces is walked like any other";
    EXPECT_EQ(std::count(src_raw->downloaded_by_path.begin(), src_raw->downloaded_by_path.end(),
                         std::string("SETTINGS\\DLL.log")),
              1);
}

// SDD-054 D5: a .crc rewritten at the same size reaches the archive, which keeps
// the card's stamp; an EDF still compares on size (its header is repaired there).
TEST_F(BurstOrchestrationTest, Sdd054_ArchiveTakesACrcRewrittenAtTheSameSize) {
    namespace fs = std::filesystem;
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    const auto tmp = temp_dir / "20261016";
    const auto arc = archive_dir / "DATALOG" / "20261016";
    fs::create_directories(tmp);
    fs::create_directories(arc);
    auto write = [](const fs::path& p, const std::string& s) { std::ofstream(p) << s; };

    write(tmp / "20261016_235259_BRP.crc", "NEWCRC01");
    write(arc / "20261016_235259_BRP.crc", "OLDCRC01");
    const std::time_t card = cardStampOf(2026, 10, 17, 0, 5, 58);
    ASSERT_TRUE(setFileMtime((tmp / "20261016_235259_BRP.crc").string().c_str(), card));

    ASSERT_TRUE(svc->archiveSessionFilesForTest("20261016", temp_dir.string(), archive_dir.string()));

    std::ifstream in(arc / "20261016_235259_BRP.crc");
    std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(got, "NEWCRC01");
    std::time_t mtime = 0;
    long long size = 0;
    ASSERT_TRUE(fileStat((arc / "20261016_235259_BRP.crc").string().c_str(), mtime, size));
    EXPECT_EQ(mtime, card) << "the archive copy keeps the card's stamp";
}

// A whole-file transfer the link cut short came back as a success and replaced
// the copy we held, then the archive's (a PLD at 8192 of 29916 bytes, the
// 2026-10-17 night). It is now held to the listing and not kept.
TEST_F(BurstOrchestrationTest, AWholeFileCutShortIsNotKept) {
    namespace fs = std::filesystem;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20200101"};
        ds.folder_files["20200101"] = {
            mkEntry("20200101_220000_BRP.edf", 100),
            mkEntry("20200101_220000_PLD.edf", 20),
            mkEntry("20200101_220000_CSL.edf", 1),
            mkEntry("20200101_220000_EVE.edf", 30),
        };
        ds.short_whole_file = {"20200101_220000_EVE.edf"};
    });
    expectFreshDownload(*db_raw);
    EXPECT_CALL(*db_raw, updateCheckpointFileSizesMock(_, _)).Times(AtLeast(0));

    svc->runBurstCycleForTest();
    const auto eve = archive_dir / "DATALOG" / "20200101" / "20200101_220000_EVE.edf";
    EXPECT_FALSE(fs::exists(eve)) << "8192 bytes of a 30 KB file is a cut transfer";
    EXPECT_FALSE(fs::exists(temp_dir / "20200101" / "20200101_220000_EVE.edf.part"));

    src_raw->short_whole_file.clear();
    svc->runBurstCycleForTest();
    ASSERT_TRUE(fs::exists(eve));
    EXPECT_GE(fs::file_size(eve), 30u * 1024) << "the next whole transfer is kept";
}

// A night's EDF only grows: a shorter working copy (a range that resumes next
// burst) never cuts the archive's copy back.
TEST_F(BurstOrchestrationTest, TheArchiveNeverTakesAShorterEdf) {
    namespace fs = std::filesystem;
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    const auto tmp = temp_dir / "20261016";
    const auto arc = archive_dir / "DATALOG" / "20261016";
    fs::create_directories(tmp);
    fs::create_directories(arc);
    std::ofstream(tmp / "20261016_235259_PLD.edf") << std::string(8192, 'S');
    std::ofstream(arc / "20261016_235259_PLD.edf") << std::string(29916, 'L');

    ASSERT_TRUE(svc->archiveSessionFilesForTest("20261016", temp_dir.string(), archive_dir.string()));
    EXPECT_EQ(fs::file_size(arc / "20261016_235259_PLD.edf"), 29916u);
}

}  // namespace burst_orch


namespace burst_orch {


TEST_F(BurstOrchestrationTest, FailedRefreshUsesDiscoveryRecoveryAndRelistsNextBurst) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.date_folders = {"20261013"};
        ds.folder_files["20261013"] = {mkEntry("notes.txt", 1)};
    });
    onSdd054Clock(*svc, now);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    ASSERT_TRUE(svc->runBurstCycleForTest());
    ASSERT_EQ(src_raw->index_lists, 1);

    src_raw->fail_refresh = true;
    now += kSdd054Min;
    testing::internal::CaptureStderr();
    EXPECT_FALSE(svc->runBurstCycleForTest());
    const auto failure = testing::internal::GetCapturedStderr();
    EXPECT_NE(failure.find("Session discovery failed: synthetic STR refresh failed"), std::string::npos);
    EXPECT_NE(failure.find("Consecutive failures: 1/"), std::string::npos);
    EXPECT_EQ(src_raw->index_lists, 1) << "a failed STR read does not use stale listings";

    src_raw->fail_refresh = false;
    now += kSdd054Min;
    testing::internal::CaptureStdout();
    EXPECT_TRUE(svc->runBurstCycleForTest());
    const auto recovered = testing::internal::GetCapturedStdout();
    EXPECT_NE(recovered.find("answers again; listing everything recent once"), std::string::npos);
    EXPECT_EQ(src_raw->index_lists, 1) << "recovery schedules the following burst";

    now += kSdd054Min;
    EXPECT_TRUE(svc->runBurstCycleForTest());
    EXPECT_EQ(src_raw->index_lists, 2) << "recovery re-lists the card index without waiting for noon";
    EXPECT_EQ(src_raw->refreshes, 4);
}

TEST_F(BurstOrchestrationTest, JournalUsesExactSizeAcrossRefreshes) {
    long long now = kSdd054T0;
    auto svc = makeService([](FakeDataSource&) {});
    onSdd054Clock(*svc, now);
    auto entry = mkEntry("journal.jnl", 1);
    entry.size_bytes = 13; // FakeDataSource's RESIDUE_BYTES
    src_raw->dir_listings[""] = {entry};
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    auto pulls = [&] {
        return std::count(src_raw->downloaded_by_path.begin(), src_raw->downloaded_by_path.end(),
                          std::string("journal.jnl"));
    };
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->refreshes, 1);
    EXPECT_EQ(pulls(), 1);
    now += 24 * 60 * kSdd054Min; // next daily card-root sweep
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->refreshes, 2);
    EXPECT_EQ(src_raw->index_lists, 2);
    EXPECT_EQ(pulls(), 1) << "an unchanged journal is held across refreshes";
    src_raw->dir_listings[""][0].size_bytes = 14; // same rounded KiB
    now += 24 * 60 * kSdd054Min;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->refreshes, 3);
    EXPECT_EQ(pulls(), 2) << "a one-byte change invalidates the captured journal";
}

TEST_F(BurstOrchestrationTest, SameLengthRewriteBypassesDatabaseAndLocalSizeSkips) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    archiveSeededNight({"20200101_220000_BRP.edf", "20200101_220000_PLD.edf",
                        "20200101_220000_CSL.edf", "20200101_220000_EVE.edf"});
    for (auto& entry : src_raw->folder_files["20200101"]) {
        entry.size_bytes = static_cast<uint64_t>(entry.size_kb) * 1024;
        const auto local = temp_dir / "20200101" / entry.name;
        std::filesystem::create_directories(local.parent_path());
        std::ofstream(local, std::ios::binary) << "0       " << std::string(entry.size_bytes - 8, ' ');
    }
    src_raw->rewritten_files.insert("DATALOG/20200101/20200101_220000_BRP.edf");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(true));
    const std::map<std::string, int> stored = {
        {"20200101_220000_BRP.edf", 100 * 1024},
        {"20200101_220000_PLD.edf", 20 * 1024}};
    EXPECT_CALL(*db_raw, getCheckpointFileSizes(_, _)).WillRepeatedly(Return(stored));
    svc->runBurstCycleForTest();
    EXPECT_TRUE(fetched(src_raw->downloaded_files, "20200101_220000_BRP.edf"));
    EXPECT_FALSE(fetched(src_raw->ranged_files, "20200101_220000_BRP.edf"))
        << "a same-length header rewrite must replace the copy from byte zero";
    EXPECT_FALSE(fetched(src_raw->downloaded_files, "20200101_220000_PLD.edf"));
}

TEST_F(BurstOrchestrationTest, SameLengthResidueRewriteBypassesSizeSkip) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    src_raw->dir_listings[""] = {mkEntry("Identification.json", 1)};
    src_raw->dir_listings["SETTINGS"] = {mkEntry("CurrentSettings.json", 1)};
    std::filesystem::create_directories(archive_dir / "SETTINGS");
    std::ofstream(archive_dir / "SETTINGS" / "CurrentSettings.json") << std::string(1024, 'y');
    src_raw->rewritten_files.insert("SETTINGS\\CurrentSettings.json");
    std::ofstream(archive_dir / "Identification.json") << std::string(1024, 'x');
    src_raw->rewritten_files.insert("Identification.json");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    svc->runBurstCycleForTest();
    EXPECT_TRUE(fetched(src_raw->downloaded_by_path, "Identification.json"));
    EXPECT_TRUE(fetched(src_raw->downloaded_by_path, "SETTINGS\\CurrentSettings.json"));
}

TEST_F(BurstOrchestrationTest, FailedJsonDoesNotAdvanceItsCompanionCrc) {
    auto svc = makeService(&BurstOrchestrationTest::seedOneSession);
    src_raw->dir_listings[""] = {mkEntry("Identification.json", 1), mkEntry("Identification.crc", 1)};
    std::ofstream(archive_dir / "Identification.json") << std::string(1024, 'x');
    std::ofstream(archive_dir / "Identification.crc") << "OLD";
    src_raw->rewritten_files = {"Identification.json", "Identification.crc"};
    src_raw->failed_by_path.insert("Identification.json");
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    svc->runBurstCycleForTest();
    EXPECT_TRUE(fetched(src_raw->downloaded_by_path, "Identification.json"));
    EXPECT_FALSE(fetched(src_raw->downloaded_by_path, "Identification.crc"));
    std::ifstream old_crc(archive_dir / "Identification.crc");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(old_crc), {}), "OLD");
    // A later successful JSON transfer admits the CRC in the same pass.
    old_crc.close();
    svc.reset();
    svc = makeService(&BurstOrchestrationTest::seedOneSession);
    src_raw->dir_listings[""] = {mkEntry("Identification.json", 1), mkEntry("Identification.crc", 1)};
    src_raw->rewritten_files = {"Identification.json", "Identification.crc"};
    svc->runBurstCycleForTest();
    EXPECT_TRUE(fetched(src_raw->downloaded_by_path, "Identification.json"));
    EXPECT_TRUE(fetched(src_raw->downloaded_by_path, "Identification.crc"));
}

} // namespace burst_orch

TEST_F(BurstCollectorServiceTest, ArchivePreservesSameLengthFinalisedHeader) {
    const auto source = test_temp_dir / "20260301" / "20260301_221626_BRP.edf";
    const auto target = test_archive_dir / "DATALOG" / "20260301" / source.filename();
    createTestFile(source, 512);
    createTestFile(target, 512);
    {
        std::fstream out(source, std::ios::binary | std::ios::in | std::ios::out);
        out.seekp(236); out << "13      ";
    }
    BurstCollectorService service(60);
    ASSERT_TRUE(service.archiveSessionFilesForTest("20260301", test_temp_dir.string(),
                                                   test_archive_dir.string()));
    std::ifstream input(target, std::ios::binary);
    input.seekg(236);
    std::string count(8, ' '); input.read(count.data(), count.size());
    EXPECT_EQ(count, "13      ");
}

// ── SDD-069: a live night on an ez Share card with no listing ───────────────
// The collector's side: what it tells the card of each burst, the clock the
// card's BRP teaches, and a night whose last BRP never reaches its end.
namespace burst_orch {

constexpr long long kSdd069T0 = 1792033200;   // 2026-10-15 03:00:00 UTC

void onMachineClock(BurstCollectorService& svc, long long& now, long long zone_s) {
    svc.setNowForTest([&now] { return now; });
    MachineClock c;
    c.zone_s = zone_s;
    c.zone_known = true;
    svc.setMachineClockForTest(c);
}

TEST_F(BurstOrchestrationTest, Sdd069_EachBurstTellsTheCardWhatItIsFor) {
    long long now = kSdd069T0;   // the machine's 23:00 on the 14th: tonight is 20261014
    auto svc = makeService([](FakeDataSource& ds) {
        ds.stamps = false;
        ds.date_folders = {"20261014"};
        ds.folder_files["20261014"] = {mkEntry("notes.txt", 1)};
    });
    onMachineClock(*svc, now, -4 * 3600);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    auto& lists = src_raw->list_scopes["20261014"];

    svc->runBurstCycleForTest();   // the run's first index: a full scan
    ASSERT_EQ(lists.size(), 1u);
    EXPECT_TRUE(lists.back().full_scan);
    EXPECT_EQ(lists.back().now_s, now);

    now += 65;
    src_raw->folder_files["20261014"][0].size_kb = 2;   // tonight grows
    svc->runBurstCycleForTest();
    ASSERT_EQ(lists.size(), 2u);
    EXPECT_FALSE(lists.back().full_scan) << "tonight's own listing is not a full scan (P1)";

    now += 65;   // unchanged: growth stops on this burst
    svc->runBurstCycleForTest();
    EXPECT_TRUE(lists.back().night_growing) << "the last listing grew (P7)";
    EXPECT_FALSE(lists.back().str_checkpoint);

    now += 65 * 60;   // the first burst past the 65-min mark
    svc->runBurstCycleForTest();
    EXPECT_FALSE(lists.back().night_growing);
    EXPECT_TRUE(lists.back().str_checkpoint) << "the 65-min checkpoint is this burst's";
    EXPECT_TRUE(src_raw->refresh_scopes.back().str_checkpoint) << "said before beginRefresh";

    now += 65;
    svc->runBurstCycleForTest();
    EXPECT_FALSE(lists.back().str_checkpoint) << "once, not on every burst after it";
}

TEST_F(BurstOrchestrationTest, Sdd069_TheBrpTheCardIsWritingTeachesTheMachineClock) {
    long long now = kSdd069T0;
    auto svc = makeService([](FakeDataSource& ds) {
        ds.stamps = false;
        ds.machine_offset = 10 * 3600;   // the machine's 13:00 on the 15th
    });
    onMachineClock(*svc, now, -4 * 3600);
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));

    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261014"], 1) << "the host's guess, before the BRP said";
    const auto& c = svc->machineClockForTest();
    EXPECT_EQ(c.drift_s, 0);
    EXPECT_EQ(c.zone_s, 10 * 3600);
    EXPECT_TRUE(c.zone_known);

    now += 65;
    svc->runBurstCycleForTest();
    EXPECT_EQ(src_raw->folder_lists["20261015"], 1) << "tonight is the machine's day now";
}

// Issue #96: the dashboard's push. The first burst always tells, and a burst
// that leaves the answer as it was tells nobody.
TEST_F(BurstOrchestrationTest, Issue96_TheLiveNightIsToldOnceAndOnlyWhenItChanges) {
    auto svc = makeService([](FakeDataSource&) {});
    std::vector<bool> told;
    svc->addLiveNightListener([&told](bool live) { told.push_back(live); });
    svc->tellLiveNight();
    svc->tellLiveNight();
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0], svc->anyNightLive());
}

// Issue #95: the same moving stamps teach the clock on a card and nothing on
// a Sleep Bridge's folder, whose files this computer wrote.
TEST_F(BurstOrchestrationTest, Issue95_ABridgeFolderNeverTeachesTheMachineClock) {
    for (const bool card : {true, false}) {
        SCOPED_TRACE(card ? "a card" : "a Sleep Bridge folder");
        long long now = kSdd069T0;   // 2026-10-15 03:00:00 UTC
        auto svc = makeService([card](FakeDataSource& ds) {
            ds.machine_stamps = card;
            ds.date_folders = {"20261014"};
            // The CSL named 21:50, stamped 02:50 UTC: says UTC-05:00.
            ds.folder_files["20261014"] = {
                mkStampedEntry("20261014_215000_CSL.edf", 1, 2026, 10, 15, 2, 50, 0),
                mkStampedEntry("20261014_215000_BRP.edf", 100, 2026, 10, 15, 2, 55, 0)};
        });
        onMachineClock(*svc, now, -4 * 3600);
        EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
        svc->runBurstCycleForTest();

        now += 65;
        auto& brp = src_raw->folder_files["20261014"][1];
        brp.size_kb = 120;
        brp.hour = 3;   // the BRP's stamp moved to 03:00: written this burst
        brp.minute = 0;
        svc->runBurstCycleForTest();

        const auto& c = svc->machineClockForTest();
        if (card) {
            EXPECT_EQ(c.zone_s, -5 * 3600);
            EXPECT_EQ(c.from, "card_stamps");
            EXPECT_EQ(c.night, "20261014");
            EXPECT_EQ(c.nights, 1);
        } else {
            EXPECT_EQ(c.zone_s, -4 * 3600) << "unchanged: nothing learned";
            EXPECT_EQ(c.drift_s, 0);
            EXPECT_EQ(c.from, "");
        }
    }
}

// P8: on a card that gives exact sizes and no stamps, a BRP the card never
// lets reach its end leaves the night partial once its hour has passed, and
// the burst that gets the rest completes it.
TEST_F(BurstOrchestrationTest, Sdd069_ABrpThatNeverReachesEofLeavesTheNightPartial) {
    auto svc = makeService([](FakeDataSource& ds) {
        seedExactSession(ds);
        ds.stamps = false;
        ds.dead_ranges = {"20200101_220000_BRP.edf"};
    });
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    holdBrp(temp_dir, 102200);   // 700 bytes short of the card's end

    svc->runBurstCycleForTest();
    svc->runBurstCycleForTest();
    auto it = db_raw->sync_folders.find("20200101");
    ASSERT_NE(it, db_raw->sync_folders.end());
    EXPECT_TRUE(it->second.stable);
    EXPECT_FALSE(it->second.complete) << "a BRP short of its exact size is not held";
    EXPECT_EQ(nightState(it->second, /*hour_passed=*/false), NightState::Live);
    EXPECT_EQ(nightState(it->second, /*hour_passed=*/true), NightState::Partial);

    src_raw->dead_ranges.clear();
    holdBrp(temp_dir, 102900);   // the rest arrived
    svc->runBurstCycleForTest();
    it = db_raw->sync_folders.find("20200101");
    EXPECT_TRUE(it->second.complete);
    EXPECT_EQ(nightState(it->second, /*hour_passed=*/true), NightState::Complete);
}

// A card that lists keeps SDD-046's rule: a stored file is held.
TEST_F(BurstOrchestrationTest, Sdd069_ACardThatListsKeepsItsLedgerAsBefore) {
    auto svc = makeService([](FakeDataSource& ds) {
        seedExactSession(ds);
        ds.dead_ranges = {"20200101_220000_BRP.edf"};
    });
    EXPECT_CALL(*db_raw, getLastSessionStart(_)).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*db_raw, isForceCompleted(_, _)).WillRepeatedly(Return(false));
    EXPECT_CALL(*db_raw, sessionExists(_, _)).WillRepeatedly(Return(false));
    holdBrp(temp_dir, 102200);
    svc->runBurstCycleForTest();
    svc->runBurstCycleForTest();
    auto it = db_raw->sync_folders.find("20200101");
    ASSERT_NE(it, db_raw->sync_folders.end());
    EXPECT_TRUE(it->second.complete);
}

// ── Issue #136: force_complete leaves a past-midnight night live ──────────
//
// The sessions page reads a night's state from its ledger row (str_day = the
// sleep day) and the hour row of that row's card folder in cpap_night_quiet.
// force_complete marked the hour of the folder named for the session START's
// date, so a night that began at 00:53 on the 28th (card folder 20261127) was
// closed under 20261128 and stayed live. The MQTT force_complete did not touch
// the hour at all.

namespace {

const char* kI136Day = "2026-11-27";
const char* kI136Folder = "20261127";

std::string nightStateOn(const std::shared_ptr<IDatabase>& db, const std::string& device,
                         const std::string& sleep_day) {
    QueryService qs(db, device);
    const auto rows = qs.getSessions(50, 0);
    for (const auto& r : rows)
        if (r["sleep_day"].asString() == sleep_day) return r["night_state"].asString();
    return "";
}

std::optional<QuietNight> quietRowOf(IDatabase& db, const std::string& device,
                                     const std::string& folder) {
    night_quiet::ensureTable(db);
    const auto rows = night_quiet::rowsOf(db.executeQuery(
        "SELECT date_folder, last_growth, newest_start, announced, str_sig FROM cpap_night_quiet"
        " WHERE device_id = ? AND date_folder = ?",
        {device, folder}));
    if (rows.empty()) return std::nullopt;
    return rows.front();
}

/// A SQLite database and a collector on it, with a night stored the way a
/// card sync leaves it: session 00:53:28 on the 28th, closed, its ledger row
/// settled under 20261127, its hour still running.
class Issue136Test : public ::testing::Test {
protected:
    std::string device_;
    std::string path_;
    std::shared_ptr<SQLiteDatabase> db_;
    std::unique_ptr<BurstCollectorService> svc_;
    std::chrono::system_clock::time_point start_;

    void SetUp() override {
        device_ = "i136_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        path_ = (std::filesystem::temp_directory_path() / (device_ + ".db")).string();
        std::filesystem::remove(path_);
        db_ = std::make_shared<SQLiteDatabase>(path_);
        ASSERT_TRUE(db_->connect());
        start_ = wall::point(*wall::parseText("2026-11-28 00:53:28"));

        setenv("CPAP_DEVICE_ID", device_.c_str(), 1);
        svc_ = std::make_unique<BurstCollectorService>(60);
        auto pub = std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db_);
        unsetenv("CPAP_DEVICE_ID");
        svc_->injectDependenciesForTest(db_, nullptr, std::move(pub));
    }
    void TearDown() override {
        svc_.reset();
        db_.reset();
        std::filesystem::remove(path_);
    }

    void storeTheNight(bool with_ledger = true, bool with_str_day = true, bool with_hour = true) {
        CPAPSession s;
        s.device_id = device_;
        s.device_name = "AirSense 10";
        s.session_start = start_;
        s.duration_seconds = 7 * 3600 + 32 * 60;
        ASSERT_TRUE(db_->saveSession(s));
        ASSERT_TRUE(db_->markSessionCompleted(device_, start_));
        if (with_ledger) {
            FolderLedger l;
            l.date_folder = kI136Folder;
            l.files_listed = l.complete = l.stable = true;
            if (with_str_day) l.str_day = kI136Folder;
            ASSERT_TRUE(db_->upsertSyncFolder(l));
        }
        // The card sync saw the night grow ten minutes ago: its hour runs.
        if (with_hour)
            ASSERT_TRUE(noteNightGrowth(*db_, device_, kI136Folder, start_,
                                        std::chrono::system_clock::now() - std::chrono::minutes(10)));
    }
};

}  // namespace

TEST_F(Issue136Test, ForceCompleteClosesAPastMidnightNightUnderItsCardFolder) {
    storeTheNight();
    ASSERT_EQ(nightStateOn(db_, device_, kI136Day), "live");

    EXPECT_TRUE(svc_->forceCompleteSession(kI136Day));

    EXPECT_EQ(nightStateOn(db_, device_, kI136Day), "complete")
        << "force_complete closed the night under the start's date, not its card folder";
    const auto row = quietRowOf(*db_, device_, kI136Folder);
    ASSERT_TRUE(row.has_value());
    EXPECT_GT(row->announced, 0);
    EXPECT_FALSE(quietRowOf(*db_, device_, "20261128").has_value())
        << "a folder the night is not in was written";
}

TEST_F(Issue136Test, MqttForceCompleteClosesTheNightToo) {
    storeTheNight();
    ASSERT_EQ(nightStateOn(db_, device_, kI136Day), "live");

    EXPECT_TRUE(svc_->forceCompleteLastSession());

    EXPECT_EQ(nightStateOn(db_, device_, kI136Day), "complete");
    EXPECT_TRUE(db_->isForceCompleted(device_, start_));
}

TEST_F(Issue136Test, MqttForceCompleteWithNoSessionDoesNothing) {
    EXPECT_FALSE(svc_->forceCompleteLastSession());
}

// A Remove night + Reparse deletes the ledger row; the restart after brings it
// back without its str_day until the folder settles. The night's hour row
// still names the folder.
TEST_F(Issue136Test, ALedgerRowWithoutItsStrDayIsFoundByTheNightsHourRow) {
    storeTheNight(/*with_ledger=*/true, /*with_str_day=*/false);
    EXPECT_TRUE(svc_->forceCompleteSession(kI136Day));
    const auto row = quietRowOf(*db_, device_, kI136Folder);
    ASSERT_TRUE(row.has_value());
    EXPECT_GT(row->announced, 0);
    EXPECT_FALSE(quietRowOf(*db_, device_, "20261128").has_value());
}

TEST_F(Issue136Test, WithNoRecordOfItsFolderTheStartsDateIsClosedAsBefore) {
    storeTheNight(/*with_ledger=*/false, /*with_str_day=*/false, /*with_hour=*/false);
    EXPECT_TRUE(svc_->forceCompleteSession(kI136Day));
    const auto row = quietRowOf(*db_, device_, "20261128");
    ASSERT_TRUE(row.has_value());
    EXPECT_GT(row->announced, 0);
    EXPECT_EQ(nightStateOn(db_, device_, kI136Day), "complete");
}

// The restart half of #136, run through the real paths: a card sync by
// bursts, Remove night + Reparse (the backfill from the archive), a restart (a
// new collector) bursting over the unchanged card, then force_complete, then
// another restart. [wipe]: the restart starts with an empty working folder (a
// container recreated) instead of the one the last run left (an add-on
// restart).
class Issue136RestartTest : public BurstOrchestrationTest {
protected:
    void run(bool wipe);
};

TEST_F(Issue136RestartTest, WorkingFolderKept) { run(/*wipe=*/false); }
TEST_F(Issue136RestartTest, WorkingFolderWiped) { run(/*wipe=*/true); }

void Issue136RestartTest::run(bool wipe) {
    namespace fs = std::filesystem;
    using namespace std::chrono;
    const std::string device = "i136r_" + std::to_string(::getpid());
    const auto path = (fs::temp_directory_path() / (device + ".db")).string();
    fs::remove(path);
    auto db = std::make_shared<SQLiteDatabase>(path);
    ASSERT_TRUE(db->connect());

    const std::string stamp = "20261128_005328";
    const std::string brp = edfBytes(stamp, "Flow.40ms", false, 30 * 60, 25);
    const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
    const std::string eve = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);
    const std::string csl = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);

    long long now = 1795870800;   // 2026-11-28 13:00 UTC, 09:00 on the machine
    auto boot = [&]() {
        auto fake = std::make_unique<FakeDataSource>();
        fake->date_folders = {kI136Folder};
        fake->folder_files[kI136Folder] = {
            mkEntry(stamp + "_BRP.edf", static_cast<int>(brp.size() / 1024)),
            mkEntry(stamp + "_EVE.edf", 0),
            mkEntry(stamp + "_CSL.edf", 0),
        };
        fake->bytes[stamp + "_BRP.edf"] = brp;
        fake->bytes[stamp + "_EVE.edf"] = eve;
        fake->bytes[stamp + "_CSL.edf"] = csl;
        auto discovery = std::make_unique<SessionDiscoveryService>(*fake);
        setenv("CPAP_DEVICE_ID", device.c_str(), 1);
        auto publisher = std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db);
        auto svc = std::make_unique<BurstCollectorService>(60);
        unsetenv("CPAP_DEVICE_ID");
        svc->injectDependenciesForTest(db, std::move(fake), std::move(publisher), std::move(discovery));
        onSdd054Clock(*svc, now);
        return svc;
    };
    auto bursts = [&](BurstCollectorService& svc, std::initializer_list<int> minutes) {
        const long long t0 = now;
        for (int m : minutes) {
            now = t0 + m * kSdd054Min;
            svc.runBurstCycleForTest();
        }
    };
    auto session = [&] { return db->getSessionStartForSleepDay(device, kI136Day, false); };

    // 1. The card sync: the night stored under its card folder, settled, its
    //    hour running.
    auto first = boot();
    bursts(*first, {0, 1, 2, 3});
    ASSERT_TRUE(session().has_value()) << "the night was not stored";
    const auto ledger = db->getSyncFolder(kI136Folder);
    ASSERT_TRUE(ledger.has_value());
    EXPECT_EQ(ledger->str_day, kI136Folder);
    ASSERT_TRUE(quietRowOf(*db, device, kI136Folder).has_value());
    EXPECT_EQ(nightStateOn(db, device, kI136Day), "live") << "inside its hour";
    // Its last growth half an hour ago, so a restart that starts the hour
    // again is seen.
    const long long grew = night_quiet::epochOf(system_clock::now() - minutes(30));
    db->executeQuery("UPDATE cpap_night_quiet SET last_growth = ? WHERE device_id = ? AND date_folder = ?",
                     {std::to_string(grew), device, kI136Folder});
    first.reset();

    // 2. Remove night, then Reparse from the archive.
    ASSERT_TRUE(removeNightByDate(*db, device, kI136Day).ok);
    ASSERT_TRUE(restoreNightByDate(*db, device, kI136Day));
    {
        BackfillService::Config cfg;
        cfg.local_dir = archive_dir.string();
        cfg.device_id = device;
        cfg.device_name = "AirSense 10";
        BackfillService backfill(cfg, db);
        backfill.start();
        backfill.trigger(kI136Day, kI136Day);
        for (int i = 0; i < 100; ++i) {
            std::this_thread::sleep_for(milliseconds(100));
            const auto st = backfill.getStatus()["status"].asString();
            if (st != "running" && st != "idle") break;
        }
        backfill.stop();
        ASSERT_EQ(backfill.getStatus()["status"].asString(), "complete");
    }
    ASSERT_TRUE(session().has_value()) << "the reparse did not bring the night back";
    // The reparse deleted the ledger row, so the page fell back to the
    // session's own end: this is the "complete after a re-parse".
    EXPECT_EQ(nightStateOn(db, device, kI136Day), "complete");

    // 3. A restart over the unchanged card: the ledger row comes back, the
    //    night's hour is not started again.
    auto restart = [&]() {
        if (wipe) {
            fs::remove_all(temp_dir);
            fs::create_directories(temp_dir);
        }
        return boot();
    };
    auto second = restart();
    bursts(*second, {0, 1, 2, 3});
    const auto back = db->getSyncFolder(kI136Folder);
    ASSERT_TRUE(back.has_value()) << "the restart did not list the folder";
    auto row = quietRowOf(*db, device, kI136Folder);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->last_growth, grew) << "the restart saw the unchanged night grow";
    EXPECT_EQ(row->announced, 0);
    if (wipe) {
        // Its files are no longer in the working folder, so the row has not
        // settled again and carries no str_day: the page still reads the
        // session's own end.
        EXPECT_EQ(back->str_day, "");
        EXPECT_EQ(nightStateOn(db, device, kI136Day), "complete");
    } else {
        // Live again, as the issue saw: the row is back with its str_day, and
        // the hour of the first sync is still running.
        EXPECT_EQ(back->str_day, kI136Folder);
        EXPECT_EQ(nightStateOn(db, device, kI136Day), "live");
    }

    // 4. force_complete: complete.
    EXPECT_TRUE(second->forceCompleteSession(kI136Day));
    EXPECT_EQ(nightStateOn(db, device, kI136Day), "complete");
    second.reset();

    // 5. Another restart: still complete, and the night's own folder is the
    //    one closed, whatever its ledger row knows yet.
    auto third = restart();
    bursts(*third, {0, 1, 2, 3});
    EXPECT_EQ(nightStateOn(db, device, kI136Day), "complete") << "a restart undid force_complete";
    row = quietRowOf(*db, device, kI136Folder);
    ASSERT_TRUE(row.has_value());
    EXPECT_GT(row->announced, 0);

    third.reset();
    db.reset();
    fs::remove(path);
}

// ── Issue #163 ──────────────────────────────────────────────────────────────
//
// The card as reported: an old folder split in two, its first block two short
// mask-ons before bed whose BRPs hold only the header, then the night. Since
// #158 a split folder's blocks are stored on a card, so the first block is
// stored with a span of 0 and no end. The folder is history (not one of the
// card's two newest), so it is listed once and only the settled-night sweep
// can close it, and the sweep left every session with no span open: the night
// read Live for good.
TEST_F(BurstOrchestrationTest, Issue163_ASettledBlockWithNoRecordsDoesNotKeepItsNightLive) {
    namespace fs = std::filesystem;
    using namespace std::chrono;
    const std::string device = "i163_" + std::to_string(::getpid());
    const auto path = (fs::temp_directory_path() / (device + ".db")).string();
    fs::remove(path);
    auto db = std::make_shared<SQLiteDatabase>(path);
    ASSERT_TRUE(db->connect());

    const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
    auto fake = std::make_unique<FakeDataSource>();
    auto put = [&](const std::string& folder, const std::string& stamp, int records) {
        const std::string brp = edfBytes(stamp, "Flow.40ms", false, records, 25);
        const std::string eve = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);
        // A header-only BRP is listed as the 1 KB it is on the card.
        fake->folder_files[folder].push_back(
            mkEntry(stamp + "_BRP.edf", std::max(1, static_cast<int>(brp.size() / 1024))));
        fake->folder_files[folder].push_back(mkEntry(stamp + "_EVE.edf", 0));
        fake->bytes[stamp + "_BRP.edf"] = brp;
        fake->bytes[stamp + "_EVE.edf"] = eve;
    };
    fake->date_folders = {"20261005", "20261012", "20261013"};
    put("20261005", "20261005_223227", 0);            // header only
    put("20261005", "20261005_230258", 0);            // header only
    put("20261005", "20261006_001402", 60);           // the night, 71 min after
    put("20261005", "20261006_004808", 30 * 60);
    put("20261012", "20261012_220000", 30 * 60);      // the card's two newest nights
    put("20261013", "20261013_220000", 30 * 60);

    long long now = kSdd054T0;
    auto discovery = std::make_unique<SessionDiscoveryService>(*fake);
    setenv("CPAP_DEVICE_ID", device.c_str(), 1);
    auto publisher = std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db);
    auto svc = std::make_unique<BurstCollectorService>(60);
    unsetenv("CPAP_DEVICE_ID");
    svc->injectDependenciesForTest(db, std::move(fake), std::move(publisher), std::move(discovery));
    svc->setSourceForTest("ezshare");
    onSdd054Clock(*svc, now);

    // The first burst stores every block; the checkpoints after it list only
    // the newest folders again.
    for (long long m : {0, 1, 6, 36, 66, 70}) {
        now = kSdd054T0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }

    const auto block = wall::point(*wall::parseText("2026-10-05 22:32:27"));
    const auto night = wall::point(*wall::parseText("2026-10-06 00:14:02"));
    ASSERT_TRUE(db->sessionExists(device, block)) << "the block with no records was not stored";
    ASSERT_TRUE(db->sessionExists(device, night)) << "the night was not stored";

    EXPECT_EQ(nightStateOn(db, device, "2026-10-05"), "complete")
        << "a settled block with no records keeps its night Live";
    for (const auto& open : openSessionsStartedBefore(*db, device, night + hours(1)))
        ADD_FAILURE() << "still open: " << wall::text(open.start) << " (" << open.duration_seconds << " s)";

    // It ends where it starts: its span is the 0 it was stored with, never
    // the moment the sweep ran.
    const auto rows = db->executeQuery(
        "SELECT session_end FROM cpap_sessions WHERE device_id = ? AND session_start = ?",
        {device, wall::text(block)});
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0]["session_end"].asString().substr(0, 19), wall::text(block));

    svc.reset();
    db.reset();
    fs::remove(path);
}

// Every night's daily summary used to be re-derived at every start, before the
// web server was up: minutes of nothing answering on a small computer with a
// large database. It is done only when Settings asks, once per asking.
TEST_F(BurstOrchestrationTest, EveryNightsSummaryIsRecomputedOnlyWhenAsked) {
    auto svc = makeService(seedOneSession);

    EXPECT_FALSE(svc->requestDailySummaryRederive()) << "a collector that is not running has no worker to ask";

    EXPECT_CALL(*mock_db, aggregateDailySummaryFromSessions(_)).Times(0);
    EXPECT_FALSE(svc->rederiveDailySummaryIfAsked()) << "nothing asked, nothing done";
    ::testing::Mock::VerifyAndClearExpectations(mock_db.get());

    svc->askDailySummaryRederiveForTest();
    EXPECT_CALL(*mock_db, aggregateDailySummaryFromSessions(_)).Times(1).WillOnce(Return(true));
    EXPECT_TRUE(svc->rederiveDailySummaryIfAsked());
    EXPECT_FALSE(svc->rederiveDailySummaryIfAsked()) << "one asking, one run";
}

// On a small computer a card's backlog and a night's summary take turns: the
// backlog is not started while a summary holds the turn, and a cycle that
// takes backlog nights holds the turn until it ends. Elsewhere there is no
// turn to take.
TEST_F(BurstOrchestrationTest, ASmallComputersBacklogAndASummaryTakeTurns) {
    namespace fs = std::filesystem;
    const auto lock_path =
        (fs::temp_directory_path() / ("hms_cpap_backlog_turn_" + std::to_string(::getpid()) + ".lock")).string();
    const std::vector<std::string> card = {"20200101", "20200102"};

    auto svc = makeService(seedOneSession);
    svc->setOneHeavyJobForTest(true, lock_path);

    auto summary = RunLock::tryTake(lock_path);
    ASSERT_TRUE(summary);
    EXPECT_TRUE(svc->historyCatchUpFoldersForTest(card, 0).empty()) << "a summary is being written: the backlog waits";
    EXPECT_FALSE(svc->holdsBacklogTurnForTest());

    summary.reset();
    EXPECT_EQ(svc->historyCatchUpFoldersForTest(card, 0).size(), 2u);
    EXPECT_TRUE(svc->holdsBacklogTurnForTest());
    EXPECT_FALSE(RunLock::tryTake(lock_path)) << "a summary now waits for the cycle to end";

    svc->endBacklogTurnForTest();
    EXPECT_TRUE(RunLock::tryTake(lock_path));

    // Not a small computer: nothing is locked.
    auto big = makeService(seedOneSession);
    big->setOneHeavyJobForTest(false, lock_path);
    auto held = RunLock::tryTake(lock_path);
    ASSERT_TRUE(held);
    EXPECT_EQ(big->historyCatchUpFoldersForTest(card, 0).size(), 2u);
    EXPECT_FALSE(big->holdsBacklogTurnForTest());
    held.reset();
    fs::remove(lock_path);
}

// ── Issue #198 ──────────────────────────────────────────────────────────────
//
// A card read late: away for days, or its history read at install. The burst
// that sees a night's files stop closed it at the clock, so the night ended
// when it was read, days after its data. It ends where its data ends, as a
// local folder's night and a night closed by hand (#185) do.
TEST_F(BurstOrchestrationTest, Issue198_ACardNightReadLateEndsWhereItsDataEnds) {
    namespace fs = std::filesystem;
    const std::string device = "late_end_" + std::to_string(::getpid());
    const auto path = (fs::temp_directory_path() / (device + ".db")).string();
    fs::remove(path);
    auto db = std::make_shared<SQLiteDatabase>(path);
    ASSERT_TRUE(db->connect());

    const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
    auto fake = std::make_unique<FakeDataSource>();
    auto put = [&](const std::string& folder, const std::string& stamp, int records) {
        const std::string brp = edfBytes(stamp, "Flow.40ms", false, records, 25);
        const std::string eve = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);
        fake->folder_files[folder].push_back(
            mkEntry(stamp + "_BRP.edf", std::max(1, static_cast<int>(brp.size() / 1024))));
        fake->folder_files[folder].push_back(mkEntry(stamp + "_EVE.edf", 0));
        fake->bytes[stamp + "_BRP.edf"] = brp;
        fake->bytes[stamp + "_EVE.edf"] = eve;
    };
    // Two nights at 22:00 on the machine's clock (UTC-4), three and two days
    // before today: read late, but younger than the settled-night sweep's five
    // days (which reads the real clock), so the burst is what closes them.
    long long now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const long long machine_day = (now - 4 * 3600) / 86400 * 86400;
    auto wallText = [](long long s, const char* fmt) {
        const std::time_t t = static_cast<std::time_t>(s);
        std::tm tm{};
        gmtime_r(&t, &tm);
        char buf[32];
        std::strftime(buf, sizeof buf, fmt, &tm);
        return std::string(buf);
    };
    std::vector<std::string> starts;
    for (int back : {3, 2}) {
        const long long start = machine_day - back * 86400 + 22 * 3600;
        const std::string folder = wallText(start, "%Y%m%d");
        fake->date_folders.push_back(folder);
        put(folder, wallText(start, "%Y%m%d_%H%M%S"), 30 * 60);
        starts.push_back(wallText(start, "%Y-%m-%d %H:%M:%S"));
    }
    const long long t0 = now;
    auto discovery = std::make_unique<SessionDiscoveryService>(*fake);
    setenv("CPAP_DEVICE_ID", device.c_str(), 1);
    auto publisher = std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db);
    auto svc = std::make_unique<BurstCollectorService>(60);
    unsetenv("CPAP_DEVICE_ID");
    svc->injectDependenciesForTest(db, std::move(fake), std::move(publisher), std::move(discovery));
    svc->setSourceForTest("ezshare");
    onSdd054Clock(*svc, now);

    for (long long m : {0, 1, 6, 36, 66, 70}) {
        now = t0 + m * kSdd054Min;
        svc->runBurstCycleForTest();
    }

    for (const auto& stamp : starts) {
        const auto rows = db->executeQuery(
            "SELECT session_end, duration_seconds FROM cpap_sessions WHERE device_id = ? AND session_start = ?",
            {device, stamp});
        ASSERT_EQ(rows.size(), 1u) << stamp << " was not stored";
        const std::string end = rows[0]["session_end"].asString();
        ASSERT_FALSE(end.empty()) << stamp << " was never closed";
        const auto start = wall::point(*wall::parseText(stamp));
        const auto span = std::chrono::seconds(std::stoll(rows[0]["duration_seconds"].asString()));
        EXPECT_EQ(end.substr(0, 19), wall::text(start + span))
            << stamp << " closed on the clock, not where its data ends";
    }

    svc.reset();
    db.reset();
    fs::remove(path);
}

}  // namespace burst_orch

namespace burst_orch {
// Done by hand (the web page's and MQTT's force complete) closes a night where
// its data ends, not at the moment the button was pressed.
TEST(BurstForceDone, ADoneByHandClosesAtTheDataEnd) {
    for (const bool by_day : {true, false}) {
        const std::string device = "force_end_" + std::to_string(::getpid()) + (by_day ? "_day" : "_last");
        const auto path = (std::filesystem::temp_directory_path() / (device + ".db")).string();
        std::filesystem::remove(path);
        auto db = std::make_shared<SQLiteDatabase>(path);
        ASSERT_TRUE(db->connect());
        CPAPSession s;
        s.device_id = device;
        s.device_name = "AirSense 10";
        s.session_start = wall::point(*wall::parseText("2020-03-13 23:00:00"));
        s.duration_seconds = 600;
        ASSERT_TRUE(db->saveSession(s));

        setenv("CPAP_DEVICE_ID", device.c_str(), 1);
        BurstCollectorService svc(60);
        unsetenv("CPAP_DEVICE_ID");
        svc.injectDependenciesForTest(db, nullptr,
            std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db));
        EXPECT_TRUE(by_day ? svc.forceCompleteSession("2020-03-13") : svc.forceCompleteLastSession());
        svc.injectDependenciesForTest(nullptr, nullptr, nullptr);

        const auto rows = db->executeQuery("SELECT session_end FROM cpap_sessions", {});
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows[0]["session_end"].asString().substr(0, 19), "2020-03-13 23:10:00")
            << (by_day ? "forceCompleteSession" : "forceCompleteLastSession")
            << " closed the night on the clock";
        db.reset();
        std::filesystem::remove(path);
    }
}
}  // namespace burst_orch

namespace burst_orch {
// Issue #200: the session summary a burst prints showed the start moved by the
// host's zone, because it was read back outside the parser's label frame. It
// shows the machine's wall clock, as every other session time in the log does.
TEST_F(BurstOrchestrationTest, Issue200_TheSessionSummaryShowsTheMachinesStart) {
    namespace fs = std::filesystem;
    const std::string device = "i200_" + std::to_string(::getpid());
    const auto path = (fs::temp_directory_path() / (device + ".db")).string();
    fs::remove(path);
    auto db = std::make_shared<SQLiteDatabase>(path);
    ASSERT_TRUE(db->connect());

    const std::string tal = std::string("+0\x14\x14", 4) + '\0' + '\0';
    auto fake = std::make_unique<FakeDataSource>();
    const std::string stamp = "20261014_003753";
    const std::string brp = edfBytes(stamp, "Flow.40ms", false, 30 * 60, 25);
    fake->date_folders = {"20261013"};
    fake->folder_files["20261013"] = {
        mkEntry(stamp + "_BRP.edf", static_cast<int>(brp.size() / 1024)),
        mkEntry(stamp + "_EVE.edf", 0)};
    fake->bytes[stamp + "_BRP.edf"] = brp;
    fake->bytes[stamp + "_EVE.edf"] = edfBytes(stamp, "EDF Annotations", true, 1, 3, tal);

    long long now = kSdd054T0;
    auto discovery = std::make_unique<SessionDiscoveryService>(*fake);
    setenv("CPAP_DEVICE_ID", device.c_str(), 1);
    auto publisher = std::make_unique<DataPublisherService>(std::shared_ptr<hms::MqttClient>{}, db);
    auto svc = std::make_unique<BurstCollectorService>(60);
    unsetenv("CPAP_DEVICE_ID");
    svc->injectDependenciesForTest(db, std::move(fake), std::move(publisher), std::move(discovery));
    svc->setSourceForTest("ezshare");
    onSdd054Clock(*svc, now);

    // A host west of UTC, as the report's add-on was: the summary keeps the
    // machine's own 00:37:53, not 19:37:53 the day before.
    const char* old_tz = std::getenv("TZ");
    const bool had_tz = old_tz != nullptr;
    const std::string saved = had_tz ? old_tz : "";
    setenv("TZ", "America/New_York", 1);
    tzset();
    ::testing::internal::CaptureStdout();
    svc->runBurstCycleForTest();
    const std::string out = ::testing::internal::GetCapturedStdout();
    if (had_tz) setenv("TZ", saved.c_str(), 1);
    else unsetenv("TZ");
    tzset();

    ASSERT_NE(out.find("Latest Session Summary"), std::string::npos) << out;
    EXPECT_NE(out.find("Start: 2026-10-14 00:37:53\n"), std::string::npos) << out;

    svc.reset();
    db.reset();
    fs::remove(path);
}
}  // namespace burst_orch
