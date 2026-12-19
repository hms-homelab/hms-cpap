// hms-cpap SDD-104, T3 and the pure parts of T4: the listing's bytes against the
// client's own parser, the card path rules, the hidden files, and the range rules.

#include <gtest/gtest.h>

#include "CardTreeFixture.h"
#include "clients/EzShareClient.h"
#include "services/CardTree.h"

#include <cstdint>
#include <ctime>
#include <set>
#include <string>
#include <vector>

using namespace hms_cpap;
using namespace hms_cpap::cardtree;
using cardtree_test::TempDir;
using cardtree_test::buildCard;
using cardtree_test::patternBytes;
using cardtree_test::writeFile;
namespace fs = std::filesystem;

namespace {

std::chrono::system_clock::time_point localStamp(int y, int mo, int d, int h, int mi, int s) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    tm.tm_isdst = -1;
    return std::chrono::system_clock::from_time_t(std::mktime(&tm));
}

Row fileRow(const std::string& name, uint64_t size, const std::string& card_path = "") {
    Row r;
    r.name = name;
    r.size = size;
    r.stamp = localStamp(2026, 2, 4, 1, 18, 9);
    r.href = "/download?file=" + card_path;
    return r;
}

Row dirRow(const std::string& name, const std::string& href = "") {
    Row r;
    r.name = name;
    r.is_dir = true;
    r.stamp = localStamp(2026, 2, 3, 20, 50, 32);
    r.href = href;
    return r;
}

}  // namespace

// ── T3: the listing bytes, read back by the client's own parser ─────────────

TEST(CardTreeListing, ARowIsTheCardsSpacingWithAKbSizeAndAnAnchor) {
    const std::string row = renderRow(fileRow("20260204_011809_BRP.edf", 535 * 1024,
                                              "DATALOG%5C20260204%5C20260204_011809_BRP.edf"));
    EXPECT_EQ(row,
              "2026- 2- 4   01:18:09         535KB   <a href=\"/download?file=DATALOG%5C20260204%5C"
              "20260204_011809_BRP.edf\"> 20260204_011809_BRP.edf</a>");
}

TEST(CardTreeListing, AFolderIsEscapedDirAndNeverALiteralDir) {
    const std::string row = renderRow(dirRow("20260203", "/dir?dir=A:DATALOG%5C20260203"));
    EXPECT_EQ(row,
              "2026- 2- 3   20:50:32         &lt;DIR&gt;   <a href=\"/dir?dir=A:DATALOG%5C20260203\">"
              " 20260203</a>");
    EXPECT_EQ(row.find("<DIR>"), std::string::npos);
}

TEST(CardTreeListing, SizesRoundUpToKbAsTheCardDoes) {
    EXPECT_EQ(sizeKb(0), 0u);
    EXPECT_EQ(sizeKb(1), 1u);
    EXPECT_EQ(sizeKb(1023), 1u);
    EXPECT_EQ(sizeKb(1024), 1u);
    EXPECT_EQ(sizeKb(1025), 2u);
    EXPECT_EQ(sizeKb(4294967297ULL), 4194305u);   // over 4 GB
}

TEST(CardTreeListing, TheClientReadsEverySizeWeList) {
    EzShareClient client;
    const std::vector<uint64_t> sizes = {0, 1, 1023, 1024, 1025, 4294967297ULL};
    std::vector<Row> rows;
    for (const auto size : sizes) rows.push_back(fileRow("F" + std::to_string(size) + ".edf", size));
    const auto entries = client.parseDirectoryListing(renderPage(rows));
    ASSERT_EQ(entries.size(), sizes.size());
    for (size_t i = 0; i < sizes.size(); ++i) {
        EXPECT_EQ(entries[i].name, rows[i].name);
        EXPECT_FALSE(entries[i].is_dir);
        EXPECT_EQ(entries[i].size_kb, static_cast<int>(sizeKb(sizes[i])));
    }
}

TEST(CardTreeListing, NamesWithSpacesAndNonAsciiAreListedAsWritten) {
    EzShareClient client;
    std::vector<Row> rows = {fileRow("SESSION 01.edf", 1), fileRow("Caf\xc3\xa9 2026.edf", 1),
                             fileRow("\xe4\xb8\xad\xe6\x96\x87.edf", 1)};
    const auto entries = client.parseDirectoryListing(renderPage(rows));
    ASSERT_EQ(entries.size(), 3u);
    EXPECT_EQ(entries[0].name, "SESSION 01.edf");
    EXPECT_EQ(entries[1].name, "Caf\xc3\xa9 2026.edf");
    EXPECT_EQ(entries[2].name, "\xe4\xb8\xad\xe6\x96\x87.edf");
}

TEST(CardTreeListing, FoldersParseAsDirectoriesWithTheEscapedForm) {
    EzShareClient client;
    const auto page = renderPage({dirRow("DATALOG", "/dir?dir=A:DATALOG"), dirRow("SETTINGS", "/dir?dir=A:SETTINGS")});
    EXPECT_EQ(page.find("<DIR>"), std::string::npos);
    const auto entries = client.parseDirectoryListing(page);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_TRUE(entries[0].is_dir);
    EXPECT_TRUE(entries[1].is_dir);
}

TEST(CardTreeListing, AStampIsTheLocalTimeTheClientReads) {
    EzShareClient client;
    Row r = fileRow("20261216_010203_BRP.edf", 12);
    r.stamp = localStamp(2026, 12, 16, 9, 5, 7);
    const auto entries = client.parseDirectoryListing(renderPage({r}));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].year, 2026);
    EXPECT_EQ(entries[0].month, 12);
    EXPECT_EQ(entries[0].day, 16);
    EXPECT_EQ(entries[0].hour, 9);
    EXPECT_EQ(entries[0].minute, 5);
    EXPECT_EQ(entries[0].second, 7);
}

TEST(CardTreeListing, ADirectoryListsItsDotRowsAndTheRootDoesNot) {
    TempDir tmp;
    buildCard(tmp.path());
    EzShareClient client;

    const auto root = fs::canonical(tmp.path());
    const auto sub = listFolder(root, fs::canonical(tmp.path() / "DATALOG" / "20261216"), "DATALOG\\20261216",
                                true);
    ASSERT_GE(sub.size(), 2u);
    EXPECT_EQ(sub[0].name, ".");
    EXPECT_EQ(sub[1].name, "..");
    const auto page = renderPage(sub);
    EXPECT_NE(page.find("> .</a>"), std::string::npos);
    EXPECT_NE(page.find("> ..</a>"), std::string::npos);
    EXPECT_EQ(client.parseDirectoryListing(page).size(), 1u);   // the client skips . and ..

    const auto top = listFolder(root, root, "", false);
    for (const auto& r : top) EXPECT_NE(r.name, ".");
}

TEST(CardTreeListing, AnEmptyFolderIsTheHeaderAndItsTwoDotRows) {
    TempDir tmp;
    fs::create_directories(tmp.path() / "EMPTY");
    const auto root = fs::canonical(tmp.path());
    const auto rows = listFolder(root, fs::canonical(tmp.path() / "EMPTY"), "EMPTY", true);
    ASSERT_EQ(rows.size(), 2u);
    const auto page = renderPage(rows);
    EXPECT_NE(page.find("<pre>\n"), std::string::npos);
    EXPECT_NE(page.find("> ..</a>"), std::string::npos);
}

TEST(CardTreeListing, AMissingFolderIsTheEmptyPage) {
    const std::string page = renderPage({});
    EXPECT_NE(page.find("<pre>\n</pre>"), std::string::npos);
    EXPECT_EQ(EzShareClient().parseDirectoryListing(page).size(), 0u);
}

TEST(CardTreeListing, RowsComeInNameOrder) {
    TempDir tmp;
    // Byte order: capitals before small letters. (Names differing only in case
    // would be one file on a case-insensitive volume, so none do.)
    for (const char* n : {"alpha.edf", "Zeta.edf", "Beta.edf"}) writeFile(tmp.path() / n, "x");
    const auto rows = listFolder(fs::canonical(tmp.path()), fs::canonical(tmp.path()), "", false);
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].name, "Beta.edf");
    EXPECT_EQ(rows[1].name, "Zeta.edf");
    EXPECT_EQ(rows[2].name, "alpha.edf");
}

TEST(CardTreeListing, AFileRowCarriesItsModificationTime) {
    TempDir tmp;
    writeFile(tmp.path() / "STR.edf", "abc");
    // Set the file's time to a known local time, half a second on so the
    // whole-second listing reads that second whatever the clocks' rounding.
    const auto want = localStamp(2026, 11, 2, 22, 16, 26);
    const auto ft = fs::file_time_type::clock::now() +
                    std::chrono::duration_cast<fs::file_time_type::duration>(
                        want + std::chrono::milliseconds(500) - std::chrono::system_clock::now());
    fs::last_write_time(tmp.path() / "STR.edf", ft);
    const auto rows = listFolder(fs::canonical(tmp.path()), fs::canonical(tmp.path()), "", false);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(std::chrono::system_clock::to_time_t(rows[0].stamp), std::chrono::system_clock::to_time_t(want));
}

// ── D1 paths: dir= and file= ────────────────────────────────────────────────

TEST(CardTreeDirParameter, TheRootIsA_ColonAndBackslashAndAFolderIsAPath) {
    EXPECT_EQ(dirParameter("A:").value_or("?"), "");
    EXPECT_EQ(dirParameter("A:\\").value_or("?"), "");
    EXPECT_EQ(dirParameter("A:DATALOG\\20261216").value_or("?"), "DATALOG\\20261216");
    EXPECT_EQ(dirParameter("A:\\DATALOG").value_or("?"), "DATALOG");
    EXPECT_EQ(dirParameter("a:datalog").value_or("?"), "datalog");   // the drive letter is not case-sensitive
}

TEST(CardTreeDirParameter, OtherDrivesForwardSlashesAndEscapesAreRefused) {
    EXPECT_FALSE(dirParameter("C:DATALOG").has_value());
    EXPECT_FALSE(dirParameter("DATALOG").has_value());
    EXPECT_FALSE(dirParameter("A:DATALOG/20261216").has_value());
    EXPECT_FALSE(dirParameter("A:/DATALOG").has_value());
    EXPECT_FALSE(dirParameter("A:..\\..\\etc").has_value());
    EXPECT_FALSE(dirParameter("A:\\\\DATALOG").has_value());
    EXPECT_FALSE(dirParameter("A:DATALOG\\").has_value());
    EXPECT_FALSE(dirParameter("A").has_value());
}

TEST(CardTreeNames, ServableNamesAreTextWithoutSeparatorsOrMarkup) {
    EXPECT_TRUE(isServableName("20261216_010203_BRP.edf"));
    EXPECT_TRUE(isServableName("SESSION 01.edf"));
    EXPECT_TRUE(isServableName("Caf\xc3\xa9.edf"));
    EXPECT_FALSE(isServableName(""));
    EXPECT_FALSE(isServableName("."));
    EXPECT_FALSE(isServableName(".."));
    EXPECT_FALSE(isServableName("a/b"));
    EXPECT_FALSE(isServableName("a\\b"));
    EXPECT_FALSE(isServableName("a<b"));
    EXPECT_FALSE(isServableName("a\"b"));
    EXPECT_FALSE(isServableName("C:x"));
    EXPECT_FALSE(isServableName(" lead"));
    EXPECT_FALSE(isServableName("trail "));
    EXPECT_FALSE(isServableName(std::string("a\x01", 2)));
}

TEST(CardTreeHidden, TheNotCardFilesAreHiddenByName) {
    for (const char* f : {"batches", "stream", "cards", "bmc", "ds2", "oximetry"})
        EXPECT_TRUE(isHiddenName(f, true)) << f;
    for (const char* f : {"cursor.json", "gaps.jsonl", "tree.json", "b1.cys", "B1.CYS"})
        EXPECT_TRUE(isHiddenName(f, false)) << f;
    EXPECT_FALSE(isHiddenName("DATALOG", true));
    EXPECT_FALSE(isHiddenName("STR.edf", false));
    EXPECT_FALSE(isHiddenName("SETTINGS", true));
}

// ── D1 ranges ───────────────────────────────────────────────────────────────

TEST(CardTreeRange, NoRangeIsTheWholeFile) {
    const Span s = planSpan(1000, "");
    EXPECT_EQ(s.status, 200);
    EXPECT_EQ(s.first, 0u);
    EXPECT_EQ(s.length, 1000u);
    EXPECT_FALSE(s.ranged);
}

TEST(CardTreeRange, OpenEndedFromAMiddleByteIsA206ToTheEnd) {
    const Span s = planSpan(1000, "bytes=10-");
    EXPECT_EQ(s.status, 206);
    EXPECT_EQ(s.first, 10u);
    EXPECT_EQ(s.length, 990u);
    EXPECT_TRUE(s.ranged);
}

TEST(CardTreeRange, ClosedRangeIsA206ForItsBytes) {
    const Span s = planSpan(1000, "bytes=100-199");
    EXPECT_EQ(s.status, 206);
    EXPECT_EQ(s.first, 100u);
    EXPECT_EQ(s.length, 100u);
}

TEST(CardTreeRange, FromByteZeroIsA206NotA200) {
    const Span s = planSpan(1000, "bytes=0-");
    EXPECT_EQ(s.status, 206);
    EXPECT_EQ(s.first, 0u);
    EXPECT_EQ(s.length, 1000u);
}

TEST(CardTreeRange, AnEndPastTheFileIsCutToIt) {
    const Span s = planSpan(1000, "bytes=990-5000");
    EXPECT_EQ(s.status, 206);
    EXPECT_EQ(s.first, 990u);
    EXPECT_EQ(s.length, 10u);
}

TEST(CardTreeRange, AFirstByteAtTheSizeIsA416) {
    EXPECT_EQ(planSpan(1000, "bytes=1000-").status, 416);
    EXPECT_EQ(planSpan(1000, "bytes=1000-1100").status, 416);
    EXPECT_EQ(planSpan(0, "bytes=0-").status, 416);
}

TEST(CardTreeRange, AFirstByteBeyondTheSizeIsA416) {
    EXPECT_EQ(planSpan(1000, "bytes=2000-").status, 416);
    EXPECT_EQ(planSpan(1000, "bytes=2000-2100").status, 416);
    EXPECT_EQ(planSpan(1000, "bytes=99999999999999999999999-").status, 416);   // saturates, no wrap
}

TEST(CardTreeRange, SuffixMalformedAndMultipleRangesAreTheWholeFile) {
    for (const char* h : {"bytes=-5", "bytes=5-2", "bytes=a-b", "bytes=1-2,4-5", "items=1-2", "bytes="}) {
        const Span s = planSpan(1000, h);
        EXPECT_EQ(s.status, 200) << h;
        EXPECT_EQ(s.length, 1000u) << h;
    }
    EXPECT_EQ(planSpan(0, "").status, 200);
}

// ── D7: the card the install serves ─────────────────────────────────────────

TEST(CardTreeLookup, TheRootAndFoldersAreFoundCaseInsensitively) {
    TempDir tmp;
    buildCard(tmp.path());
    const auto root = tmp.path();

    const Lookup top = lookup(root, "");
    EXPECT_EQ(top.kind, Found::Yes);
    EXPECT_TRUE(top.is_dir);

    const Lookup day = lookup(root, "datalog\\20261216");
    EXPECT_EQ(day.kind, Found::Yes);
    EXPECT_TRUE(day.is_dir);
    EXPECT_EQ(day.path.filename().string(), "20261216");

    const Lookup str = lookup(root, "str.EDF");
    EXPECT_EQ(str.kind, Found::Yes);
    EXPECT_FALSE(str.is_dir);
    EXPECT_EQ(str.path.filename().string(), "STR.edf");
}

TEST(CardTreeLookup, NoCardRootMeansNothingIsServedNotTheWorkingFolder) {
    // canonical("") would name the working folder; an empty root must name nothing.
    EXPECT_EQ(lookup("", "").kind, Found::Missing);
    EXPECT_EQ(lookup("", "STR.edf").kind, Found::Missing);
    EXPECT_TRUE(listFolder("", "", "", true).empty());
}

TEST(CardTreeLookup, AMissingNameIsMissingNotRefused) {
    TempDir tmp;
    buildCard(tmp.path());
    EXPECT_EQ(lookup(tmp.path(), "missing.edf").kind, Found::Missing);
    EXPECT_EQ(lookup(tmp.path(), "DATALOG\\nope").kind, Found::Missing);
    EXPECT_EQ(lookup(tmp.path() / "no-such-root", "").kind, Found::Missing);
}

TEST(CardTreeLookup, PathsThatLeaveTheRootAreRefused) {
    TempDir tmp;
    buildCard(tmp.path());
    for (const char* p : {"..", "DATALOG\\..\\..", "..\\STR.edf", "\\STR.edf", "DATALOG\\", "DATALOG\\\\x",
                          "STR.edf/", "DATALOG/20261216", "C:STR.edf", "STR.edf\\child"})
        EXPECT_EQ(lookup(tmp.path(), p).kind, Found::Refused) << p;
}

TEST(CardTreeLookup, HiddenFilesAndFoldersAreNeverFound) {
    TempDir tmp;
    buildCard(tmp.path());
    for (const char* p : {"batches", "stream", "cards", "bmc", "ds2", "cursor.json", "gaps.jsonl", "tree.json",
                          "top.cys", "batches\\b1.cys", "stream\\2026-12-16\\s.cds1s"})
        EXPECT_EQ(lookup(tmp.path(), p).kind, Found::Refused) << p;
}

TEST(CardTreeLookup, AFileHasNoNamesUnderIt) {
    TempDir tmp;
    buildCard(tmp.path());
    EXPECT_EQ(lookup(tmp.path(), "STR.edf\\x").kind, Found::Refused);
}

TEST(CardTreeLookup, ALinkOutOfTheRootIsRefusedButALinkInsideIsFollowed) {
    TempDir outside;
    TempDir tmp;
    buildCard(tmp.path());
    writeFile(outside.path() / "secret.edf", "nope");
    std::error_code ec;
    fs::create_directory_symlink(outside.path(), tmp.path() / "out", ec);
    fs::create_directory_symlink(tmp.path() / "SETTINGS", tmp.path() / "alias", ec);
    if (fs::is_symlink(tmp.path() / "out")) {
        EXPECT_EQ(lookup(tmp.path(), "out").kind, Found::Refused);
        EXPECT_EQ(lookup(tmp.path(), "out\\secret.edf").kind, Found::Refused);
        const auto names = listFolder(fs::canonical(tmp.path()), fs::canonical(tmp.path()), "", false);
        for (const auto& r : names) EXPECT_NE(r.name, "out");
    }
    if (fs::is_symlink(tmp.path() / "alias")) {
        EXPECT_EQ(lookup(tmp.path(), "alias").kind, Found::Yes);
    }
}

TEST(CardTreeListing, TheRootListsTheCardNotTheHiddenFiles) {
    TempDir tmp;
    buildCard(tmp.path());
    const auto rows = listFolder(fs::canonical(tmp.path()), fs::canonical(tmp.path()), "", false);
    std::set<std::string> names;
    for (const auto& r : rows) names.insert(r.name);
    EXPECT_EQ(names, (std::set<std::string>{"DATALOG", "SETTINGS", "STR.edf"}));
    for (const auto& r : rows)
        if (r.name == "DATALOG") EXPECT_TRUE(r.is_dir);
    for (const auto& r : rows)
        if (r.name == "STR.edf") {
            EXPECT_FALSE(r.is_dir);
            EXPECT_EQ(r.size, 2048u);
            EXPECT_EQ(r.href, "/download?file=STR.edf");
        }
}

TEST(CardTreeServedRoot, EzShareAndFlashAirServeTheArchive) {
    SourceTrees t;
    t.source = "ezshare";
    t.transport = "ezshare";
    t.archive_dir = "/data/cpap_data";
    EXPECT_EQ(servedRoot(t), "/data/cpap_data");
    t.transport = "flashair";
    EXPECT_EQ(servedRoot(t), "/data/cpap_data");
}

TEST(CardTreeServedRoot, ALocalFolderIsTheCardRootReadInPlace) {
    SourceTrees t;
    t.source = "ezshare";
    t.transport = "local";
    t.archive_dir = "/data/cpap_data";
    t.local_dir = "/cards/resmed";
    EXPECT_EQ(servedRoot(t), "/cards/resmed");
}

TEST(CardTreeServedRoot, ASleepBridgeServesTheSenderThatHoldsACard) {
    TempDir data;
    fs::create_directories(data.path() / "sleepbridge" / "AAA");   // no card yet
    writeFile(data.path() / "sleepbridge" / "BBB" / "DATALOG" / "20261216" / "x.edf", "x");
    SourceTrees t;
    t.source = "bridge";
    t.transport = "ezshare";
    t.archive_dir = (data.path() / "cpap_data").string();
    t.data_dir = data.path().string();
    EXPECT_EQ(fs::path(servedRoot(t)).filename().string(), "BBB");
}

TEST(CardTreeServedRoot, BluetoothServesTheAs11OrTheDs2Tree) {
    TempDir data;
    fs::create_directories(data.path() / "as11" / "SN9");
    fs::create_directories(data.path() / "ds2card" / "DS-1");
    SourceTrees t;
    t.source = "ble";
    t.data_dir = data.path().string();
    t.as11_ble = true;
    EXPECT_EQ(fs::path(servedRoot(t)).filename().string(), "SN9");
    t.as11_ble = false;
    EXPECT_EQ(fs::path(servedRoot(t)).filename().string(), "DS-1");
}

TEST(CardTreeServedRoot, NoCardYetIsEmpty) {
    SourceTrees t;
    t.source = "ezshare";
    t.transport = "ezshare";
    EXPECT_EQ(servedRoot(t), "");
}
