// platform SDD-059: hms-cpap streams the card files it holds to CpapDash.
//
// Two halves. The rules with no network: what is a card file, what of a file
// goes (the growing-file rule, D4), the frames' shape, the install id. Then
// the uploader itself, driven through its real Drogon client against a local
// server that speaks the SDD's frames (FakeCpapDashServer.h), on a real SQLite
// index: acks move the index and nothing else does, a dropped socket resumes
// from the last ack, the switch going off and on clears the index and sends
// everything again, a 401 shows in the status, and CpapDash being unreachable
// changes nothing about what a collector writes.
//
// Every value is made up; no real night, no real account.

#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "health/Health.h"
#include "services/As11NightWriter.h"
#include "services/CardFileFeed.h"
#include "services/CpapDashLink.h"
#include "services/CpapDashStream.h"
#include "services/OximetryOutbox.h"
#include "PosixCompat.h"

#include <algorithm>

#ifdef BUILD_WITH_WEB
#include "FakeCpapDashServer.h"
#endif

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

// A minimal EDF: a 256-byte fixed header plus one 256-byte signal header, the
// header length at 184 and the record count at 236, then [records] records of
// [record_bytes] bytes, record i filled with byte [fill + i].
std::string edf(int records, int record_bytes = 100, char fill = 'a') {
    std::string h(512, ' ');
    h[0] = '0';
    const std::string hb = "512";
    h.replace(184, hb.size(), hb);
    const std::string n = std::to_string(records);
    h.replace(236, n.size(), n);
    std::string out = h;
    for (int i = 0; i < records; ++i) out += std::string(record_bytes, static_cast<char>(fill + i % 20));
    return out;
}

void writeFile(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

IDatabase::CpapDashSent ackedRow(const std::string& name, const std::string& bytes) {
    IDatabase::CpapDashSent r;
    r.root = "/r";
    r.path = name;
    r.machine = "23000000001";
    r.acked_to = static_cast<long long>(bytes.size());
    r.acked_md5 = cdstream::ackedMd5(name, bytes, bytes.size());
    return r;
}

}  // namespace

// ── the rules ────────────────────────────────────────────────────────────────

TEST(CpapDashStreamRules, TheOnlyAddressIsTheGatewaysHmsRoute) {
    // Never poll.cpapdash.com, never the device socket's port.
    const CpapDashEndpoint ep;
    EXPECT_TRUE(ep.tls);
    EXPECT_EQ(ep.host, "api.cpapdash.com");
    EXPECT_EQ(ep.port, 443);
    EXPECT_EQ(ep.path, "/socket/v1/hms");
}

TEST(CpapDashStreamRules, NoSourceNamesTheDeviceSocketHostOrPort) {
    // The hard rule pinned on the tree itself: hms-cpap's code never names the
    // host the devices poll, nor the socket port they hold (SDD-059 D2).
    const std::string poll_host = std::string("poll.") + "cpapdash.com";
    const std::string device_port = std::string("414") + "45";
    for (const char* sub : {"src", "include"}) {
        const fs::path dir = fs::path(HMS_CPAP_SOURCE_DIR) / sub;
        for (const auto& e : fs::recursive_directory_iterator(dir)) {
            if (!e.is_regular_file()) continue;
            const auto text = readFile(e.path());
            EXPECT_EQ(text.find(poll_host), std::string::npos) << e.path();
            EXPECT_EQ(text.find(device_port), std::string::npos) << e.path();
        }
    }
}

TEST(CpapDashStreamRules, EdfHeaderLengthIsReadFromTheHeader) {
    EXPECT_EQ(cdstream::edfHeaderBytes(edf(3)), 512u);
    EXPECT_EQ(cdstream::edfHeaderBytes("not an edf"), 0u);
    EXPECT_EQ(cdstream::edfHeaderBytes(std::string(600, 'x')), 0u);
}

TEST(CpapDashStreamRules, ANewFileGoesWhole) {
    const auto p = cdstream::planSend("x_BRP.edf", edf(10), std::nullopt);
    EXPECT_TRUE(p.send);
    EXPECT_TRUE(p.whole);
    EXPECT_EQ(p.offset, 0u);
}

TEST(CpapDashStreamRules, AnAckedFileUnchangedSendsNothing) {
    const auto bytes = edf(10);
    EXPECT_FALSE(cdstream::planSend("x_BRP.edf", bytes, ackedRow("x_BRP.edf", bytes)).send);
    EXPECT_FALSE(cdstream::planSend("STR.edf", bytes, ackedRow("STR.edf", bytes)).send);
}

TEST(CpapDashStreamRules, AGrowingBrpGoesFromTheAckedOffsetThoughItsHeaderChanged) {
    // The Bluetooth BRP rewritten 10 s later: more records, so a new record
    // count in the header, the records before the end the same (D4).
    const auto first = edf(10);
    const auto later = edf(20);
    ASSERT_NE(first.substr(0, 512), later.substr(0, 512));
    ASSERT_EQ(first.substr(512), later.substr(512, first.size() - 512));
    const auto p = cdstream::planSend("x_BRP.edf", later, ackedRow("x_BRP.edf", first));
    EXPECT_TRUE(p.send);
    EXPECT_FALSE(p.whole);
    EXPECT_EQ(p.offset, first.size());
    // PLD, SAD and SA2 grow the same way.
    EXPECT_EQ(cdstream::planSend("x_PLD.edf", later, ackedRow("x_PLD.edf", first)).offset, first.size());
    EXPECT_EQ(cdstream::planSend("x_SA2.edf", later, ackedRow("x_SA2.edf", first)).offset, first.size());
}

TEST(CpapDashStreamRules, AChangedPrefixSendsTheWholeFile) {
    const auto first = edf(10, 100, 'a');
    auto later = edf(20, 100, 'a');
    later[600] = '#';   // a record before the acked end is not what was acked
    const auto p = cdstream::planSend("x_BRP.edf", later, ackedRow("x_BRP.edf", first));
    EXPECT_TRUE(p.send);
    EXPECT_TRUE(p.whole);
    EXPECT_EQ(p.offset, 0u);
}

TEST(CpapDashStreamRules, EveCslAndStrGoWholeWhenTheyChange) {
    // Appended to or not, they go whole: they change before their end.
    const auto first = edf(3);
    const auto later = edf(4);
    for (const char* name : {"x_EVE.edf", "x_CSL.edf", "STR.edf", "Identification.json"}) {
        const auto p = cdstream::planSend(name, later, ackedRow(name, first));
        EXPECT_TRUE(p.send) << name;
        EXPECT_TRUE(p.whole) << name;
        EXPECT_EQ(p.offset, 0u) << name;
    }
}

TEST(CpapDashStreamRules, AShorterFileGoesWhole) {
    const auto p = cdstream::planSend("x_BRP.edf", edf(5), ackedRow("x_BRP.edf", edf(10)));
    EXPECT_TRUE(p.whole);
}

TEST(CpapDashStreamRules, TheIndexKeepsTheMd5AfterAnEdfHeaderAndOfAllOfAnyOtherFile) {
    const auto bytes = edf(4);
    EXPECT_EQ(cdstream::ackedMd5("x_BRP.edf", bytes, bytes.size()),
              cdstream::md5Hex(bytes, 512, bytes.size()));
    const std::string json = "{\"FlowGenerator\":{}}";
    EXPECT_EQ(cdstream::ackedMd5("Identification.json", json, json.size()),
              cdstream::md5Hex(json, 0, json.size()));
}

TEST(CpapDashStreamRules, OnlyTheCardsOwnFilesAreSent) {
    for (const char* ok : {"STR.edf", "Identification.json", "Identification.crc", "SETTINGS/CurrentSettings.json",
                           "DATALOG/20261116/20261116_221502_BRP.edf", "datalog/20261116/20261116.crc"})
        EXPECT_TRUE(cdstream::isCardPath(ok)) << ok;
    for (const char* no : {"stream/20261116/1792206000000.cds1s", "AS11/summary-2026.as11", "batches/cursor.json",
                           "DATALOG/2026/x_BRP.edf", "DATALOG/20261116/x_BRP.edf.tmp",
                           "DATALOG/20261116/x_BRP.edf.part", ".hidden", "bmc/whatever.dat", "",
                           "Archive.zip", "notes.txt", "backup.tar"})
        EXPECT_FALSE(cdstream::isCardPath(no)) << no;
}

// 7.1.2: an archive root held a 190 MB Archive.zip and a Luna's files beside
// a ResMed card; the stream sent both. Each card sends its own files only.
TEST(CpapDashStreamRules, EachCardSendsItsOwnFilesAndNothingElse) {
    const cdstream::CardLayout resmed{cdstream::CardKind::ResMed, ""};
    for (const char* ok : {"STR.edf", "str.EDF", "Identification.tgt", "Identification.crc", "Identification.json",
                           "journal.jnl", "SETTINGS/CurrentSettings.json", "DATALOG/20261116/20261116_221502_BRP.edf"})
        EXPECT_TRUE(cdstream::isCardPath(ok, resmed)) << ok;
    for (const char* no : {"Archive.zip", "22B39570.000", "22B39570.EVT", "22B39570.USR", "notes.txt",
                           "P-SERIES/1A2B3C4D/PROP.BIN", "DATALOG/x/y.edf", "STR.edf.tmp", ".STR.edf"})
        EXPECT_FALSE(cdstream::isCardPath(no, resmed)) << no;

    const cdstream::CardLayout luna{cdstream::CardKind::Bmc, "22B39570"};
    for (const char* ok : {"22B39570.000", "22B39570.017", "22B39570.EVT", "22B39570.USR", "22B39570.IDX",
                           "22B39570.log"})
        EXPECT_TRUE(cdstream::isCardPath(ok, luna)) << ok;
    for (const char* no : {"11111111.000", "11111111.EVT", "22B39570.zip", "STR.edf", "Identification.json",
                           "Archive.zip", "DATALOG/20261116/x.edf", "x/22B39570.000"})
        EXPECT_FALSE(cdstream::isCardPath(no, luna)) << no;
    EXPECT_FALSE(cdstream::isCardPath("22B39570.000", {cdstream::CardKind::Bmc, ""}))
        << "a Luna card whose files are not there yet sends nothing";

    const cdstream::CardLayout ds2{cdstream::CardKind::Philips, ""};
    EXPECT_TRUE(cdstream::isCardPath("P-SERIES/1A2B3C4D/P0/0000001E.B01", ds2));
    for (const char* no : {"STR.edf", "Identification.json", "Archive.zip", "DATALOG/20261116/x.edf"})
        EXPECT_FALSE(cdstream::isCardPath(no, ds2)) << no;
}

TEST(CpapDashStreamRules, ARootsCardIsKnownByWhatIsOnItTheConfiguredFormatFirst) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_layout_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    // Albin's archive, 2026-11-24: a ResMed card with a Luna's files beside it.
    const fs::path mixed = dir / "mixed";
    writeFile(mixed / "Identification.json", "{}");
    writeFile(mixed / "STR.edf", edf(1));
    writeFile(mixed / "DATALOG/20261116/20261116_221502_EVE.edf", edf(1));
    for (const char* f : {"22B39570.000", "22B39570.EVT", "22B39570.USR"}) writeFile(mixed / f, "x");
    EXPECT_EQ(cdstream::cardLayoutOf(mixed.string(), "resmed").kind, cdstream::CardKind::ResMed);
    EXPECT_EQ(cdstream::cardLayoutOf(mixed.string(), "").kind, cdstream::CardKind::ResMed);
    const auto as_luna = cdstream::cardLayoutOf(mixed.string(), "bmc");
    EXPECT_EQ(as_luna.kind, cdstream::CardKind::Bmc);
    EXPECT_EQ(as_luna.bmc_stem, "22B39570");

    // A Luna's card alone is a Luna's, whatever the format says.
    const fs::path luna = dir / "luna";
    for (const char* f : {"22B39570.000", "22B39570.EVT", "Archive.zip"}) writeFile(luna / f, "x");
    EXPECT_EQ(cdstream::cardLayoutOf(luna.string(), "resmed").kind, cdstream::CardKind::Bmc);

    // A DreamStation's.
    const fs::path ds2 = dir / "ds2";
    writeFile(ds2 / "P-SERIES/1A2B3C4D/PROP.BIN", "x");
    EXPECT_EQ(cdstream::cardLayoutOf(ds2.string(), "resmed").kind, cdstream::CardKind::Philips);

    // Nothing there yet: the configured format's card, ResMed by default.
    const fs::path empty = dir / "empty";
    fs::create_directories(empty);
    EXPECT_EQ(cdstream::cardLayoutOf(empty.string(), "bmc").kind, cdstream::CardKind::Bmc);
    EXPECT_TRUE(cdstream::cardLayoutOf(empty.string(), "bmc").bmc_stem.empty());
    EXPECT_EQ(cdstream::cardLayoutOf(empty.string(), "philips").kind, cdstream::CardKind::Philips);
    EXPECT_EQ(cdstream::cardLayoutOf(empty.string(), "lowenstein").kind, cdstream::CardKind::ResMed);
    EXPECT_EQ(cdstream::cardLayoutOf((dir / "nowhere").string(), "").kind, cdstream::CardKind::ResMed);
    fs::remove_all(dir);
}

TEST(CpapDashStreamRules, TheConfiguredSourcesCardIsTheOnlyCardRoot) {
    // A local card is read in place: the archive beside it is not a card.
    EXPECT_EQ(CpapDashStreamer::cardRootsFor("local", "/a", "/l"), std::vector<std::string>{"/l"});
    // ez Share and FlashAir write the card into the archive.
    EXPECT_EQ(CpapDashStreamer::cardRootsFor("ezshare", "/a", "/l"), std::vector<std::string>{"/a"});
    EXPECT_EQ(CpapDashStreamer::cardRootsFor("flashair", "/a", "/l"), std::vector<std::string>{"/a"});
}

TEST(CpapDashStreamRules, AFilesPlanAndMd5AreTheSameReadInPiecesAsWhole) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_pieces_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    // Bigger than a read piece, so it really is read in several.
    const std::string bytes = edf(3000, 100);
    ASSERT_GT(bytes.size(), 4 * cdstream::kReadPieceBytes);
    const fs::path p = dir / "x_BRP.edf";
    writeFile(p, bytes);
    cdstream::resetLargestFileRead();
    EXPECT_EQ(*cdstream::md5FileHex(p.string(), 0, bytes.size()), cdstream::md5Hex(bytes, 0, bytes.size()));
    EXPECT_EQ(*cdstream::md5FileHex(p.string(), 512, 200000), cdstream::md5Hex(bytes, 512, 200000));
    EXPECT_FALSE(cdstream::md5FileHex(p.string(), 0, bytes.size() + 1)) << "past its end";
    EXPECT_FALSE(cdstream::md5FileHex((dir / "nowhere").string(), 0, 1));
    EXPECT_EQ(cdstream::edfHeaderBytesOfFile(p.string()), 512u);
    EXPECT_EQ(cdstream::edfHeaderBytesOfFile((dir / "nowhere").string()), 0u);

    const std::string name = "x_BRP.edf";
    const auto same = [&](const std::optional<IDatabase::CpapDashSent>& row) {
        const auto a = cdstream::planSend(name, bytes, row);
        const auto b = cdstream::planSendFile(name, p.string(), bytes.size(), row);
        EXPECT_EQ(a.send, b.send);
        EXPECT_EQ(a.offset, b.offset);
        EXPECT_EQ(a.whole, b.whole);
        EXPECT_EQ(a.held, b.held);
        EXPECT_EQ(a.why, b.why);
    };
    same(std::nullopt);                                    // new
    same(ackedRow(name, bytes));                           // acked
    same(ackedRow(name, bytes.substr(0, 100000)));         // grew
    auto other = ackedRow(name, bytes.substr(0, 100000));
    other.acked_md5 = "0";
    same(other);                                           // rewritten
    same(ackedRow(name, bytes + "more"));                  // shorter
    EXPECT_LE(cdstream::largestFileRead(), cdstream::kReadPieceBytes) << "never the whole file";
    fs::remove_all(dir);
}

TEST(CpapDashStreamRules, CardPathsBecomeTheMulesUploadFields) {
    auto h = cdstream::cardHeadersFor("STR.edf");
    ASSERT_TRUE(h);
    EXPECT_EQ(h->date_folder, "STR");
    EXPECT_EQ(h->rel_dir, "");
    EXPECT_EQ(h->filename, "STR.edf");
    h = cdstream::cardHeadersFor("Identification.json");
    EXPECT_EQ(h->date_folder, "STR");
    EXPECT_EQ(h->rel_dir, "\\");
    h = cdstream::cardHeadersFor("DATALOG/20261116/20261116_221502_BRP.edf");
    EXPECT_EQ(h->date_folder, "20261116");
    EXPECT_EQ(h->rel_dir, "");
    EXPECT_EQ(h->filename, "20261116_221502_BRP.edf");
    h = cdstream::cardHeadersFor("SETTINGS/CurrentSettings.json");
    EXPECT_EQ(h->date_folder, "SETTINGS");
    EXPECT_EQ(h->rel_dir, "SETTINGS");
    EXPECT_FALSE(cdstream::cardHeadersFor("DATALOG/../x"));
}

// ingest SDD-067 D6: a DreamStation 2 read over Bluetooth (Ds2Store's folder)
// goes as its plaintext records under DS2/<serial>/, never P-SERIES/.
TEST(CpapDashStreamRules, ADreamStation2BluetoothRootSendsItsRecordsUnderDs2) {
    const cdstream::CardLayout ds2{cdstream::CardKind::Ds2Ble, ""};
    EXPECT_TRUE(cdstream::isCardPath("PROP.TXT", ds2));
    EXPECT_TRUE(cdstream::isCardPath("P0/0000077E.B01", ds2));
    EXPECT_TRUE(cdstream::isCardPath("P0/0000077e.B02", ds2));
    EXPECT_TRUE(cdstream::isCardPath("D/96ec00000107b1cd4a1c.B03", ds2));
    EXPECT_TRUE(cdstream::isCardPath("E/96ec00000107b1cd4a1c.B04", ds2));
    EXPECT_FALSE(cdstream::isCardPath("P0/0000077E.B05", ds2)) << "never read: nothing to send";
    EXPECT_FALSE(cdstream::isCardPath("P0/0000077E.B01.tmp", ds2));
    EXPECT_FALSE(cdstream::isCardPath("P0/77E.B01", ds2));
    EXPECT_FALSE(cdstream::isCardPath("D/x.B04", ds2));
    EXPECT_FALSE(cdstream::isCardPath("P-SERIES/0C3A8100/P0/0000077E.B01", ds2));
    EXPECT_FALSE(cdstream::isCardPath("tree.json", ds2));
    EXPECT_TRUE(cdstream::isCardPath("P0/0000077E.B01")) << "a collector's note passes the union";
    EXPECT_FALSE(cdstream::isCardPath("P0/0000077E.B01", {cdstream::CardKind::ResMed, ""}));

    const fs::path dir = fs::temp_directory_path() / "cdstream_ds2_layout";
    fs::create_directories(dir / "P0");
    EXPECT_EQ(cdstream::cardLayoutOf(dir.string(), cdstream::kFormatDs2Ble).kind, cdstream::CardKind::Ds2Ble);
    fs::remove_all(dir);

    auto h = cdstream::cardHeadersFor("P0/0000077E.B01", ds2, "D131476117885D");
    ASSERT_TRUE(h);
    EXPECT_EQ(h->date_folder, "P0");
    EXPECT_EQ(h->rel_dir, "DS2\\D131476117885D\\P0");
    EXPECT_EQ(h->filename, "0000077E.B01");
    h = cdstream::cardHeadersFor("PROP.TXT", ds2, "D131476117885D");
    ASSERT_TRUE(h);
    EXPECT_EQ(h->date_folder, "D131476117885D");
    EXPECT_EQ(h->rel_dir, "DS2\\D131476117885D");
    EXPECT_FALSE(cdstream::cardHeadersFor("P0/0000077E.B01", ds2, "")) << "no machine, nothing sent";
    // Any other card's fields are as before.
    h = cdstream::cardHeadersFor("STR.edf", {cdstream::CardKind::ResMed, ""}, "x");
    ASSERT_TRUE(h);
    EXPECT_EQ(h->date_folder, "STR");
}

TEST(CpapDashStreamRules, TheBinaryHeaderIsTwelveLittleEndianBytes) {
    const auto h = cdstream::binaryHeader(0x01020304u, 0x0a0b0c0du, true, 3);
    ASSERT_EQ(h.size(), 12u);
    const unsigned char want[12] = {4, 3, 2, 1, 0x0d, 0x0c, 0x0b, 0x0a, 1, 0, 3, 0};
    for (int i = 0; i < 12; ++i) EXPECT_EQ(static_cast<unsigned char>(h[i]), want[i]) << i;
    EXPECT_EQ(static_cast<unsigned char>(cdstream::binaryHeader(1, 0, false, 3)[8]), 0);
}

TEST(CpapDashStreamRules, FileReadyCarriesTheMachineSerial) {
    cdstream::CardHeaders h{"20261116", "", "x_BRP.edf"};
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::istringstream in(cdstream::fileReadyFrame(7, h, 100, 300, 2, 200, "abc", "23000000001"));
    ASSERT_TRUE(Json::parseFromStream(rb, in, &v, nullptr));
    EXPECT_EQ(v["t"].asString(), "file_ready");
    EXPECT_EQ(v["req_id"].asUInt(), 7u);
    EXPECT_EQ(v["date_folder"].asString(), "20261116");
    EXPECT_EQ(v["rel_dir"].asString(), "");
    EXPECT_EQ(v["filename"].asString(), "x_BRP.edf");
    EXPECT_EQ(v["offset"].asUInt64(), 100u);
    EXPECT_EQ(v["total_size"].asUInt64(), 300u);
    EXPECT_TRUE(v["eof"].asBool());
    EXPECT_EQ(v["chunks"].asUInt(), 2u);
    EXPECT_EQ(v["size"].asUInt64(), 200u);
    EXPECT_EQ(v["md5"].asString(), "abc");
    EXPECT_EQ(v["machine_serial"].asString(), "23000000001");
}

TEST(CpapDashStreamRules, TheSourceIsOneOfEzshareBridgeOrBle) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_src_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    // Nothing else configured: a card source (ez Share, FlashAir, a folder).
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string()), "ezshare");
    // A bridge folder with no card yet is not a bridge source.
    fs::create_directories(dir / "sleepbridge" / "bridge-1" / "batches");
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string()), "ezshare");
    // A bridge that has rebuilt a card.
    fs::create_directories(dir / "sleepbridge" / "bridge-1" / "DATALOG");
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string()), "bridge");
    // The receiver switched off: not a bridge source.
    EXPECT_EQ(cdstream::sourceKind(false, false, dir.string()), "ezshare");
    // A Bluetooth reader switched on wins: one source per install.
    EXPECT_EQ(cdstream::sourceKind(true, true, dir.string()), "ble");
    fs::remove_all(dir);
}

// 2026-11-18: a new install reading a bridge's card folder said "ezshare"
// until the bridge's first rebuild, so its first nights closed by the card
// rule and came out partial.
TEST(CpapDashStreamRules, ALocalFolderThatIsABridgesCardIsABridgeFromTheFirstHello) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_lb_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path card = dir / "sleepbridge" / "TAP-S3-00000041";
    fs::create_directories(card);   // no DATALOG yet: nothing rebuilt
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string(), card.string()), "bridge");
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string(), (card / ".." / "TAP-S3-00000041").string()),
              "bridge") << "the same folder written another way";

    const fs::path copy = dir / "my-card-copy";
    fs::create_directories(copy);
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string(), copy.string()), "ezshare")
        << "a card copied to a folder keeps the card rule";
    EXPECT_EQ(cdstream::sourceKind(false, true, dir.string(), (dir / "sleepbridge").string()), "ezshare")
        << "the receiver's own root is no one bridge's card";
    EXPECT_EQ(cdstream::sourceKind(false, false, dir.string(), card.string()), "ezshare")
        << "the receiver off: not a bridge source";
    EXPECT_EQ(cdstream::sourceKind(true, true, dir.string(), card.string()), "ble");
    fs::remove_all(dir);
}

TEST(CpapDashStreamRules, TheInstallIdIsMadeOnceAndKept) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_id_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto a = CpapDashStreamer::loadOrCreateInstallId(dir.string());
    const auto b = CpapDashStreamer::loadOrCreateInstallId(dir.string());
    EXPECT_EQ(a.size(), 36u);
    EXPECT_EQ(a, b);
    EXPECT_TRUE(fs::exists(dir / "cpapdash_install_id"));
    fs::remove_all(dir);
}

TEST(CpapDashStreamRules, RootsAreFoundUnderTheDataFolder) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_roots_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "as11" / "23000000001");
    fs::create_directories(dir / "as11" / "unknown");
    fs::create_directories(dir / "sleepbridge" / "bridge-1");
    fs::create_directories(dir / "cpap_data");
    const auto roots = CpapDashStreamer::discoverRoots(
        dir.string(), {(dir / "cpap_data").string(), (dir / "nowhere").string(), ""});
    ASSERT_EQ(roots.size(), 3u);
    EXPECT_EQ(roots[0].path, (dir / "cpap_data").string());
    EXPECT_EQ(roots[1].machine, "23000000001");
    EXPECT_EQ(roots[2].path, (dir / "sleepbridge" / "bridge-1").string());
    EXPECT_EQ(roots[2].machine, "");
    fs::remove_all(dir);
}

TEST(CpapDashStreamRules, ADreamStation2BluetoothFolderIsARootOfItsMachine) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_ds2roots_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "ds2" / "D131476117885D" / "P0");
    fs::create_directories(dir / "ds2" / ".hidden");
    const auto roots = CpapDashStreamer::discoverRoots(dir.string(), {});
    ASSERT_EQ(roots.size(), 1u);
    EXPECT_EQ(roots[0].path, (dir / "ds2" / "D131476117885D").string());
    EXPECT_EQ(roots[0].machine, "D131476117885D");
    EXPECT_EQ(roots[0].source, "ble-ds2");
    EXPECT_EQ(roots[0].format, cdstream::kFormatDs2Ble);
    fs::remove_all(dir);
}

// ── the uploader, against a local server ─────────────────────────────────────

#ifdef BUILD_WITH_WEB

namespace {

constexpr const char* kSerial = "23000000001";
constexpr const char* kToken = "cpd_hms_testtokentesttokentesttokentesttokentesttokentes";

class StreamTest : public ::testing::Test {
protected:
    fs::path dir_;
    std::shared_ptr<SQLiteDatabase> db_;
    std::unique_ptr<cdfake::FakeCpapDashServer> server_;
    std::shared_ptr<CpapDashStreamer> streamer_;
    uint16_t port_ = 0;
    // The configured source the roots provider answers for (set before
    // startStreamer).
    std::string transport_ = "ezshare";
    std::string local_dir_;
    std::string format_ = "resmed";
    // SDD-084: the health the hello and the state frames carry (set before
    // startStreamer); empty: none, as before.
    std::function<Json::Value()> health_;

    void SetUp() override {
        // The process id too: steady_clock is the machine's, so two test
        // processes at once (a parallel run) could pick the same folder and
        // one's TearDown remove the other's files.
        dir_ = fs::temp_directory_path() /
               ("cdstream_" + std::to_string(::getpid()) + "_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
        db_ = std::make_shared<SQLiteDatabase>((dir_ / "hms.db").string());
        ASSERT_TRUE(db_->connect());
        server_ = std::make_unique<cdfake::FakeCpapDashServer>();
        port_ = server_->port();
    }

    void TearDown() override {
        card_feed::setSinks({}, {});
        if (streamer_) streamer_->stop();
        streamer_.reset();
        server_.reset();
        db_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    fs::path root() const { return dir_ / "as11" / kSerial; }

    void startStreamer(bool on = true, uint16_t port = 0, double ping_s = 30.0) {
        const uint16_t p = port ? port : port_;
        streamer_ = std::make_shared<CpapDashStreamer>(
            db_,
            [p, ping_s] {
                CpapDashEndpoint ep;
                ep.tls = false;
                ep.host = "127.0.0.1";
                ep.port = p;
                ep.ping_every_s = ping_s;
                return makeCpapDashLink(ep);
            },
            "11111111-2222-4333-8444-555555555555", "6.3.1-test");
        CpapDashStreamer::Timing t;
        t.connect_timeout = std::chrono::milliseconds(3000);
        t.hello_timeout = std::chrono::milliseconds(3000);
        t.ack_timeout = std::chrono::milliseconds(5000);
        t.backoff_min = std::chrono::milliseconds(50);
        t.backoff_max = std::chrono::milliseconds(200);
        t.chunk_bytes = 4096;
        streamer_->setTiming(t);
        const std::string data_dir = dir_.string();
        // An ez Share install: its archive (cpap_data) is the card root.
        streamer_->setRootsProvider([data_dir, this] {
            return CpapDashStreamer::discoverRoots(
                data_dir,
                CpapDashStreamer::cardRootsFor(transport_, (fs::path(data_dir) / "cpap_data").string(), local_dir_),
                format_);
        });
        if (health_) streamer_->setHealthProvider(health_);
        streamer_->apply({on, kToken});
        card_feed::setSinks(
            [s = streamer_](const std::string& r, const std::string& rel, const std::string& m,
                            const std::string& src) { s->fileWritten(r, rel, m, src); },
            [s = streamer_](const std::string& r, const std::string& m, const std::string& src) {
                s->rootWritten(r, m, src);
            },
            [s = streamer_](const std::string& r) { s->burstEnded(r); });
        streamer_->start();
    }

    bool waitState(const std::string& state, int ms = 10000) {
        const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < by) {
            if (streamer_->status().state == state) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }

    bool waitReadies(size_t n, int ms = 10000) {
        return server_->waitFor([&] { return server_->readiesLocked() >= n; }, ms);
    }

    // The index row for a path under root(), polled until it reaches [to].
    bool waitAcked(const std::string& rel, long long to, int ms = 10000) {
        const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < by) {
            auto r = db_->getCpapDashSent(root().string(), rel);
            if (r && r->acked_to == to) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }

    // Any ack of [rel] under another root, polled.
    bool waitAcked2(const fs::path& under, const std::string& rel, int ms = 10000) {
        const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < by) {
            auto r = db_->getCpapDashSent(under.string(), rel);
            if (r && r->acked_to > 0) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }

    std::string landedFor(const std::string& date, const std::string& name) {
        return server_->landed()[cdfake::FakeCpapDashServer::keyOf(kSerial, date, "", name)];
    }
};

const std::string kBrp = "DATALOG/20261116/20261116_220000_BRP.edf";
const std::string kEve = "DATALOG/20261116/20261116_220000_EVE.edf";

}  // namespace

TEST_F(StreamTest, ItConnectsToTheHmsRouteWithTheTokenAndSaysHelloAsHms) {
    writeFile(root() / kEve, edf(2));
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    EXPECT_EQ(server_->lastPath(), "/socket/v1/hms");
    const auto h = server_->lastHeaders();
    EXPECT_EQ(h.at("authorization"), std::string("Bearer ") + kToken);
    EXPECT_EQ(h.at("x-hms-install"), "11111111-2222-4333-8444-555555555555");
    const auto hello = server_->lastHello();
    EXPECT_EQ(hello["t"].asString(), "hello");
    EXPECT_EQ(hello["mode"].asString(), "hms");
    EXPECT_EQ(hello["fw"].asString(), "6.3.1-test");
}

TEST_F(StreamTest, EveryHelloCarriesTheInstallsSourceAsItIsNow) {
    std::string source = "ezshare";
    std::mutex m;
    startStreamer();
    streamer_->setSourceProvider([&] {
        std::lock_guard<std::mutex> lk(m);
        return source;
    });
    int n = 0;
    for (const char* want : {"ezshare", "bridge", "ble"}) {
        {
            std::lock_guard<std::mutex> lk(m);
            source = want;
        }
        // A new token reconnects: the next hello says the source as it is now.
        streamer_->apply({true, std::string(kToken) + std::to_string(++n)});
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        // In the hello's `state`, which the socket hands ingest unchanged;
        // never at the top level.
        while (server_->lastHello()["state"]["source"].asString() != want &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto hello = server_->lastHello();
        EXPECT_EQ(hello["state"]["source"].asString(), want);
        EXPECT_FALSE(hello.isMember("source"));
        EXPECT_EQ(hello["mode"].asString(), "hms");
    }
    streamer_->stop();   // before `source` goes
}

// ── a burst's end (ez Share) ─────────────────────────────────────────────────

namespace {
// The ez Share archive: the card's own Identification names the machine.
fs::path archiveWithIdentity(const fs::path& dir) {
    const fs::path a = dir / "cpap_data";
    writeFile(a / "Identification.json",
              R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":"22000000009"}}}})");
    return a;
}
std::vector<std::string> since(const std::vector<std::string>& all, size_t from) {
    return std::vector<std::string>(all.begin() + static_cast<long>(std::min(from, all.size())), all.end());
}
}  // namespace

TEST_F(StreamTest, ABurstSendsItsFilesThenItsRound) {
    const auto archive = archiveWithIdentity(dir_);
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    // The burst collector's first pass: the root as it stands, then its end.
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::burstEnded(archive.string());
    ASSERT_TRUE(server_->waitFor([&] { return server_->roundsLocked() >= 1; }));
    const size_t mark = server_->events().size();

    // A burst that brought two files of tonight.
    writeFile(archive / "DATALOG/20261116/20261116_221502_BRP.edf", edf(40));
    writeFile(archive / "DATALOG/20261116/20261116_221502_EVE.edf", edf(3));
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::burstEnded(archive.string());
    ASSERT_TRUE(server_->waitFor([&] { return server_->roundsLocked() >= 2; }));
    const auto ev = since(server_->events(), mark);
    ASSERT_EQ(ev.size(), 3u);
    EXPECT_EQ(ev[0], "ready:20261116_221502_BRP.edf:kept");
    EXPECT_EQ(ev[1], "ready:20261116_221502_EVE.edf:kept");
    EXPECT_EQ(ev[2], "round");   // {"t":"round","done":true}, exactly
}

TEST_F(StreamTest, AnEmptyBurstStillSendsItsRound) {
    const auto archive = archiveWithIdentity(dir_);
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::burstEnded(archive.string());
    ASSERT_TRUE(server_->waitFor([&] { return server_->roundsLocked() >= 1; }));
    const size_t mark = server_->events().size();

    // Nothing new on the card: the pass still ends, and says so.
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::burstEnded(archive.string());
    ASSERT_TRUE(server_->waitFor([&] { return server_->roundsLocked() >= 2; }));
    EXPECT_EQ(since(server_->events(), mark), std::vector<std::string>{"round"});
}

TEST_F(StreamTest, ARoundStaysBehindItsFilesAcrossAReconnect) {
    const auto archive = archiveWithIdentity(dir_);
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::burstEnded(archive.string());
    ASSERT_TRUE(server_->waitFor([&] { return server_->roundsLocked() >= 1; }));
    const size_t mark = server_->events().size();

    // The link drops in the middle of the burst's second file.
    const auto brp = edf(40);   // 4 KB+ : two chunks
    const auto pld = edf(200);  // six chunks
    writeFile(archive / "DATALOG/20261116/20261116_221502_BRP.edf", brp);
    writeFile(archive / "DATALOG/20261116/20261116_221502_PLD.edf", pld);
    server_->drop_after_chunks = static_cast<int>((brp.size() + 4095) / 4096) + 3;
    const int hellos = server_->hellos();
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::burstEnded(archive.string());
    ASSERT_TRUE(server_->waitFor([&] { return server_->roundsLocked() >= 2; }, 15000));
    EXPECT_GT(server_->hellos(), hellos);   // it came back

    const auto ev = since(server_->events(), mark);
    // The round went once, last, after both files were kept, counting both.
    ASSERT_FALSE(ev.empty());
    EXPECT_EQ(ev.back(), "round");
    EXPECT_EQ(std::count_if(ev.begin(), ev.end(), [](const std::string& e) { return e.rfind("round", 0) == 0; }), 1);
    const auto kept = [&](const std::string& name) {
        return std::find(ev.begin(), ev.end(), "ready:" + name + ":kept") != ev.end();
    };
    EXPECT_TRUE(kept("20261116_221502_BRP.edf"));
    EXPECT_TRUE(kept("20261116_221502_PLD.edf"));
}

TEST_F(StreamTest, ABridgeOrBluetoothInstallSendsNoRound) {
    const auto archive = archiveWithIdentity(dir_);
    std::string source = "bridge";
    std::mutex m;
    startStreamer();
    streamer_->setSourceProvider([&] {
        std::lock_guard<std::mutex> lk(m);
        return source;
    });
    ASSERT_TRUE(waitState("connected"));
    for (const char* s : {"bridge", "ble"}) {
        {
            std::lock_guard<std::mutex> lk(m);
            source = s;
        }
        writeFile(archive / "DATALOG/20261116" / (std::string(s) + "_EVE.edf"), edf(2));
        card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
        card_feed::burstEnded(archive.string());
        ASSERT_TRUE(waitAcked2(archive, std::string("DATALOG/20261116/") + s + "_EVE.edf"));
    }
    // Give a wrongly queued round every chance to arrive.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(server_->waitFor([&] { return server_->roundsLocked() > 0; }, 1), false);
    streamer_->stop();   // before `source` goes
}

TEST_F(StreamTest, AnAckMovesTheIndexAndTheFileLandsWhole) {
    const auto bytes = edf(100);   // 10 KB: three 4 KB chunks
    writeFile(root() / kBrp, bytes);
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(bytes.size())));
    const auto row = db_->getCpapDashSent(root().string(), kBrp);
    EXPECT_EQ(row->machine, kSerial);
    EXPECT_EQ(row->acked_md5, cdstream::md5Hex(bytes, 512, bytes.size()));
    EXPECT_EQ(landedFor("20261116", "20261116_220000_BRP.edf"), bytes);
    const auto r = server_->readies();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].frame["machine_serial"].asString(), kSerial);
    EXPECT_GT(r[0].frame["chunks"].asUInt(), 1u);
}

TEST_F(StreamTest, NoAckMovesNothing) {
    server_->ack_ok = false;
    writeFile(root() / kEve, edf(2));
    startStreamer();
    ASSERT_TRUE(waitReadies(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // ok:false: nothing acked; the row only says "from 0 next time".
    const auto row = db_->getCpapDashSent(root().string(), kEve);
    EXPECT_TRUE(!row || row->acked_to == 0);
    // A refused WHOLE file is not sent again until it is noted again.
    EXPECT_EQ(server_->readies().size(), 1u);
}

TEST_F(StreamTest, ARefusedRangeIsSentAgainWholeFromZeroThenAdvances) {
    // Ingest: ok:false is nothing kept (a range past what it holds, after a
    // purge). The next attempt goes whole from 0, never the same range.
    const auto first = edf(10);
    writeFile(root() / kBrp, first);
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(first.size())));

    server_->refuse_range_once = true;
    const auto later = edf(25);
    writeFile(root() / kBrp, later);
    card_feed::fileWritten(root().string(), kBrp, kSerial, card_feed::kSourceBleAs11);
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(later.size())));

    const auto r = server_->readies();
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[1].frame["offset"].asUInt64(), first.size());   // the range, refused
    EXPECT_FALSE(r[1].whole);
    EXPECT_EQ(r[2].frame["offset"].asUInt64(), 0u);             // then whole, kept
    EXPECT_TRUE(r[2].whole);
    EXPECT_EQ(landedFor("20261116", "20261116_220000_BRP.edf"), later);
}

TEST_F(StreamTest, TheIndexMovesOnlyWhenTheAckArrives) {
    // file_ack comes once ingest has handled the file_ready, which can take a while.
    server_->ack_delay_ms = 800;
    const auto bytes = edf(20);
    writeFile(root() / kEve, bytes);
    startStreamer();
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (server_->chunkBytes() < static_cast<long long>(bytes.size()) &&
           std::chrono::steady_clock::now() < by)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ASSERT_EQ(server_->chunkBytes(), static_cast<long long>(bytes.size()));
    // Every byte is there and file_ready went; ingest has not answered yet.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(db_->getCpapDashSent(root().string(), kEve).has_value());
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(bytes.size())));
}

TEST_F(StreamTest, ARefusedInstallWaitsItsRetryAndShowsTheReason) {
    // The socket opens, then bye {retry_in_s, reason} and a 1008 close.
    server_->bye_reason = "this account cannot stream";
    server_->bye_retry_s = 1;
    startStreamer();
    ASSERT_TRUE(waitState("closed"));
    EXPECT_EQ(streamer_->status().reason, "this account cannot stream");
    ASSERT_TRUE(server_->waitFor([&] { return server_->upgradesLocked() >= 2; }, 5000));
    const auto t = server_->upgradeTimes();
    // Waited out as asked (1 s), not the 50 ms backoff.
    EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(t[1] - t[0]).count(), 900);
}

TEST_F(StreamTest, ARevokedTokenStopsLikeA401UntilTheTokenChanges) {
    writeFile(root() / kEve, edf(2));
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(edf(2).size())));
    server_->closeWith(1008, "hms token revoked: regenerated");
    ASSERT_TRUE(waitState("revoked"));
    EXPECT_EQ(streamer_->status().reason, "hms token revoked: regenerated");
    const int tries = server_->upgrades();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));   // several backoffs' worth
    EXPECT_EQ(server_->upgrades(), tries);

    streamer_->apply({true, std::string(kToken) + "new"});
    EXPECT_TRUE(waitState("connected"));
}

TEST_F(StreamTest, ItPingsSoAnIdleSocketIsNeverSilent) {
    startStreamer(true, 0, 0.2);
    ASSERT_TRUE(waitState("connected"));
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (server_->pings() < 2 && std::chrono::steady_clock::now() < by)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_GE(server_->pings(), 2);
}

TEST_F(StreamTest, ADeployByeReconnectsAndResumesFromTheIndex) {
    const auto eve = edf(3);
    writeFile(root() / kEve, eve);
    startStreamer();
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(eve.size())));
    const size_t before = server_->readies().size();

    // The socket's deploy: bye with a retry and no reason. A night's file
    // lands while hms-cpap is away.
    server_->sendText(R"({"t":"bye","retry_in_s":1})");
    server_->dropNow();
    const auto brp = edf(40);
    writeFile(root() / kBrp, brp);
    ASSERT_TRUE(server_->waitFor([&] { return server_->hellosLocked() >= 2; }, 5000));
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(brp.size())));
    // Only the new file went: the acked one was resumed past, not resent.
    const auto r = server_->readies();
    ASSERT_EQ(r.size(), before + 1);
    EXPECT_EQ(r.back().frame["filename"].asString(), "20261116_220000_BRP.edf");
}

TEST_F(StreamTest, AGrowingBrpSendsOnlyItsNewRecordsAfterTheAck) {
    const auto first = edf(10);
    writeFile(root() / kBrp, first);
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(first.size())));

    const auto later = edf(25);
    writeFile(root() / kBrp, later);
    card_feed::fileWritten(root().string(), kBrp, kSerial, card_feed::kSourceBleAs11);
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(later.size())));

    const auto r = server_->readies();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[1].frame["offset"].asUInt64(), first.size());
    EXPECT_EQ(r[1].frame["size"].asUInt64(), later.size() - first.size());
    // What landed is the first header and every record, as a mule's ranges.
    const auto landed = landedFor("20261116", "20261116_220000_BRP.edf");
    EXPECT_EQ(landed.size(), later.size());
    EXPECT_EQ(landed.substr(512), later.substr(512));
}

TEST_F(StreamTest, AChangedPrefixResendsTheWholeFile) {
    const auto first = edf(10);
    writeFile(root() / kBrp, first);
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(first.size())));

    auto later = edf(12);
    later[700] = '#';
    writeFile(root() / kBrp, later);
    card_feed::fileWritten(root().string(), kBrp, kSerial, card_feed::kSourceBleAs11);
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(later.size())));
    const auto r = server_->readies();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[1].frame["offset"].asUInt64(), 0u);
    EXPECT_EQ(landedFor("20261116", "20261116_220000_BRP.edf"), later);
}

TEST_F(StreamTest, ADroppedSocketResumesFromTheLastAckAndEveryByteArrivesOnce) {
    // The walk goes in path order, so the BRP goes before the EVE.
    const auto brp = edf(200);   // 20 KB+, six chunks
    const auto eve = edf(3);
    writeFile(root() / kBrp, brp);
    writeFile(root() / kEve, eve);
    // The BRP's chunks: drop on the fourth, mid-file.
    server_->drop_after_chunks = 4;
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(brp.size()), 15000));
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(eve.size()), 15000));
    EXPECT_GE(server_->hellos(), 2);   // it came back

    // Each file was taken whole exactly once, and what landed is what is on disk.
    int brp_whole = 0, eve_whole = 0;
    for (const auto& r : server_->readies()) {
        if (!r.whole) continue;
        if (r.frame["filename"].asString() == "20261116_220000_BRP.edf") ++brp_whole;
        if (r.frame["filename"].asString() == "20261116_220000_EVE.edf") ++eve_whole;
    }
    EXPECT_EQ(brp_whole, 1);
    EXPECT_EQ(eve_whole, 1);
    EXPECT_EQ(landedFor("20261116", "20261116_220000_BRP.edf"), brp);
    EXPECT_EQ(landedFor("20261116", "20261116_220000_EVE.edf"), eve);
}

TEST_F(StreamTest, ADroppedSocketMidRangeResendsOnlyPastTheLastAck) {
    const auto first = edf(10);
    writeFile(root() / kBrp, first);
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(first.size())));

    const auto later = edf(150);   // the range is ~14 KB: four chunks
    writeFile(root() / kBrp, later);
    server_->drop_after_chunks = 2 + static_cast<int>((first.size() + 4095) / 4096);
    card_feed::fileWritten(root().string(), kBrp, kSerial, card_feed::kSourceBleAs11);
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(later.size()), 15000));

    // After the reconnect the range went again from the acked offset, not 0.
    const auto r = server_->readies();
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(r.back().frame["offset"].asUInt64(), first.size());
    EXPECT_TRUE(r.back().whole);
    const auto landed = landedFor("20261116", "20261116_220000_BRP.edf");
    EXPECT_EQ(landed.size(), later.size());
    EXPECT_EQ(landed.substr(512), later.substr(512));
}

TEST_F(StreamTest, SwitchOffAndOnClearsTheIndexAndSendsEverythingAgain) {
    const auto eve = edf(3);
    writeFile(root() / kEve, eve);
    writeFile(root() / "STR.edf", edf(5));
    startStreamer();
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(eve.size())));
    ASSERT_TRUE(waitAcked("STR.edf", static_cast<long long>(edf(5).size())));
    const size_t before = server_->readies().size();

    streamer_->apply({false, kToken});
    ASSERT_TRUE(waitState("off"));
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!db_->listCpapDashSent("").empty() && std::chrono::steady_clock::now() < by)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_TRUE(db_->listCpapDashSent("").empty());

    streamer_->apply({true, kToken});
    ASSERT_TRUE(waitReadies(before + 2));
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(eve.size())));
    const auto r = server_->readies();
    for (size_t i = before; i < r.size(); ++i) EXPECT_EQ(r[i].frame["offset"].asUInt64(), 0u);
}

TEST_F(StreamTest, BackfillSendsEveryNightHeldAtSwitchOn) {
    // Nights written while the switch was off.
    for (const char* night : {"20261110", "20261111", "20261112"})
        writeFile(root() / "DATALOG" / night / (std::string(night) + "_220000_EVE.edf"), edf(2));
    writeFile(dir_ / "sleepbridge" / "bridge-1" / "Identification.json",
              R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":"22000000002"}}}})");
    writeFile(dir_ / "sleepbridge" / "bridge-1" / "DATALOG" / "20261109" / "20261109_230000_EVE.edf", edf(2));
    startStreamer(false);
    ASSERT_TRUE(waitState("off"));
    streamer_->apply({true, kToken});
    ASSERT_TRUE(waitReadies(5));
    const auto landed = server_->landed();
    EXPECT_EQ(landed.count(cdfake::FakeCpapDashServer::keyOf(kSerial, "20261110", "", "20261110_220000_EVE.edf")), 1u);
    EXPECT_EQ(landed.count(cdfake::FakeCpapDashServer::keyOf(kSerial, "20261112", "", "20261112_220000_EVE.edf")), 1u);
    // The bridge's card names its own machine: each machine kept apart (D4).
    EXPECT_EQ(landed.count(cdfake::FakeCpapDashServer::keyOf("22000000002", "20261109", "", "20261109_230000_EVE.edf")), 1u);
    EXPECT_EQ(landed.count(cdfake::FakeCpapDashServer::keyOf("22000000002", "STR", "\\", "Identification.json")), 1u);
}

TEST_F(StreamTest, A401ShowsInTheStatusAndNothingIsRetriedUntilTheTokenChanges) {
    server_->refuse_status = 401;
    startStreamer();
    ASSERT_TRUE(waitState("refused"));
    EXPECT_EQ(streamer_->status().http_status, 401);
    const int tries = server_->upgrades();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));   // several backoffs' worth
    EXPECT_EQ(server_->upgrades(), tries);

    // A new token is tried at once.
    server_->refuse_status = 0;
    streamer_->apply({true, std::string(kToken) + "x"});
    EXPECT_TRUE(waitState("connected"));
}

TEST_F(StreamTest, AByeWithAReasonShowsInTheStatus) {
    server_->bye_reason = "streaming is off for this account";
    startStreamer();
    ASSERT_TRUE(waitState("closed"));
    EXPECT_EQ(streamer_->status().reason, "streaming is off for this account");
}

// SDD-105 edge case 1: Disconnect's pause holds the link closed and keeps the
// index, so a cloud call that is not confirmed does not send the card again.
TEST_F(StreamTest, APauseKeepsTheIndexAndResumingSendsNothingAgain) {
    const auto eve = edf(3);
    writeFile(root() / kEve, eve);
    startStreamer();
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(eve.size())));
    const size_t readies_before = server_->readies().size();
    const int upgrades_before   = server_->upgrades();

    streamer_->setPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_FALSE(db_->listCpapDashSent("").empty()) << "a pause must not clear the index";
    const int upgrades_paused = server_->upgrades();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(server_->upgrades(), upgrades_paused) << "nothing dials while paused";

    streamer_->setPaused(false);
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (server_->upgrades() <= upgrades_before && std::chrono::steady_clock::now() < by)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_GT(server_->upgrades(), upgrades_before) << "resuming dials again";
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(server_->readies().size(), readies_before) << "the acked file must not be sent again";
}

TEST_F(StreamTest, SwitchedOffItHoldsNoConnection) {
    writeFile(root() / kEve, edf(2));
    startStreamer(false);
    ASSERT_TRUE(waitState("off"));
    card_feed::fileWritten(root().string(), kEve, kSerial, card_feed::kSourceBleAs11);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(server_->upgrades(), 0);
}

TEST_F(StreamTest, CpapDashUnreachableLeavesCollectionUnchanged) {
    // Nothing listens on this port.
    uint16_t dead = 0;
    {
        cdfake::FakeCpapDashServer gone;
        dead = gone.port();
    }
    startStreamer(true, dead);

    // A Bluetooth night written with the uploader attached and failing...
    const fs::path with = dir_;
    As11NightWriter w(with.string(), fixedOffsetClock(-300));
    // ...and the same night with no uploader at all.
    const fs::path without = dir_ / "reference";
    As11NightWriter ref(without.string(), fixedOffsetClock(-300));
    constexpr int64_t kT0 = 1792206000000LL;   // 2026-10-17 03:00 UTC, 22:00 UTC-5
    auto block = [&](int64_t start) {
        as11::StreamBlock b;
        b.start_ms = start;
        b.serial = kSerial;
        b.channels.push_back({as11::kFlow, 0, std::vector<int16_t>(25, 300)});
        b.channels.push_back({as11::kMaskPressure, 0, std::vector<int16_t>(25, 900)});
        b.channels.push_back({as11::kLeak, 1, {200}});
        return b;
    };
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 40; ++i) w.onBlock(block(kT0 + i * 1000));
    w.onStreamEnd(kSerial);
    const auto spent = std::chrono::steady_clock::now() - t0;
    card_feed::setSinks({}, {});
    for (int i = 0; i < 40; ++i) ref.onBlock(block(kT0 + i * 1000));
    ref.onStreamEnd(kSerial);

    const fs::path a = with / "as11" / kSerial / "DATALOG" / "20261016";
    const fs::path b = without / "as11" / kSerial / "DATALOG" / "20261016";
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(b)) names.push_back(e.path().filename().string());
    ASSERT_FALSE(names.empty());
    bool differ = false;
    for (const auto& n : names) {
        EXPECT_EQ(readFile(a / n), readFile(b / n)) << n;
        if (readFile(a / n) != readFile(b / n)) differ = true;
    }
    if (differ) {
        // A rare CI failure (1 of 3 runs on 2026-11-29) left the uploader's
        // night with only its first two seconds. What each tree holds, so the
        // next one says why.
        std::string trees;
        for (const auto& root : {with / "as11", without / "as11"}) {
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator();
                 it.increment(ec))
                if (it->is_regular_file())
                    trees += it->path().string() + " " + std::to_string(it->file_size()) + "\n";
        }
        ADD_FAILURE() << "the two trees:\n" << trees;
    }
    // The writer never waited on the uploader's connection attempts.
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(spent).count(), 2000);
    EXPECT_TRUE(waitState("unreachable"));
    EXPECT_TRUE(db_->listCpapDashSent("").empty());
}

TEST_F(StreamTest, TheBluetoothWriterFeedsTheUploaderAsItWrites) {
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    As11NightWriter w(dir_.string(), fixedOffsetClock(-300));
    constexpr int64_t kT0 = 1792206000000LL;
    auto block = [&](int64_t start) {
        as11::StreamBlock b;
        b.start_ms = start;
        b.serial = kSerial;
        b.channels.push_back({as11::kFlow, 0, std::vector<int16_t>(25, 300)});
        b.channels.push_back({as11::kMaskPressure, 0, std::vector<int16_t>(25, 900)});
        return b;
    };
    for (int i = 0; i < 10; ++i) w.onBlock(block(kT0 + i * 1000));   // the first live write
    const std::string rel = "DATALOG/20261016/20261016_220000_BRP.edf";
    const auto first = readFile(root() / rel);
    ASSERT_FALSE(first.empty());
    ASSERT_TRUE(waitAcked(rel, static_cast<long long>(first.size())));
    for (int i = 10; i < 30; ++i) w.onBlock(block(kT0 + i * 1000));   // two more live writes
    w.onStreamEnd(kSerial);
    const auto last = readFile(root() / rel);
    ASSERT_GT(last.size(), first.size());
    ASSERT_TRUE(waitAcked(rel, static_cast<long long>(last.size())));
    // After the first, the BRP only ever went as ranges.
    bool first_seen = false;
    for (const auto& r : server_->readies()) {
        if (r.frame["filename"].asString() != "20261016_220000_BRP.edf") continue;
        if (!first_seen) {
            EXPECT_EQ(r.frame["offset"].asUInt64(), 0u);
            first_seen = true;
        } else {
            EXPECT_GT(r.frame["offset"].asUInt64(), 0u);
        }
    }
    const auto landed = landedFor("20261016", "20261016_220000_BRP.edf");
    const auto h = cdstream::edfHeaderBytes(last);
    EXPECT_EQ(landed.size(), last.size());
    EXPECT_EQ(landed.substr(h), last.substr(h));
}

#ifndef _WIN32
// A connection that fails leaves no descriptor open behind it. A loop made and
// ended per connection left one each time on Linux, and wrote 8 bytes to a
// descriptor number it had already closed: into a night's stream file when
// another thread had just opened it, which is how the night of
// CpapDashUnreachableLeavesCollectionUnchanged lost all but 2 s of its BRP.
TEST(CpapDashLinkTest, AFailedConnectionLeavesNoDescriptorOpen) {
    uint16_t dead = 0;
    {
        cdfake::FakeCpapDashServer gone;
        dead = gone.port();
    }
    CpapDashEndpoint ep;
    ep.tls = false;
    ep.host = "127.0.0.1";
    ep.port = dead;
    auto open = [] {
        int n = 0;
        for (const auto& e : fs::directory_iterator("/dev/fd")) { (void)e; ++n; }
        return n;
    };
    auto link = makeCpapDashLink(ep);
    ASSERT_TRUE(link);
    auto fail = [&] {
        EXPECT_FALSE(link->connect("t", "i", "hms-cpap-test", std::chrono::milliseconds(3000)).ok);
        link->close();
    };
    fail();   // the loop every link shares starts here, once
    const int before = open();
    for (int i = 0; i < 20; ++i) fail();
    EXPECT_EQ(open(), before);
}
#endif

// ── SDD-079: each file says its source, and oximetry goes too ───────────────

namespace {

bool waitRow(IDatabase& db, const fs::path& under, const std::string& rel, long long to, int ms = 10000) {
    const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < by) {
        auto r = db.getCpapDashSent(under.string(), rel);
        if (r && r->acked_to == to) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

size_t indexOf(const std::vector<std::string>& ev, const std::string& prefix) {
    for (size_t i = 0; i < ev.size(); ++i)
        if (ev[i].rfind(prefix, 0) == 0) return i;
    return ev.size();
}

size_t lastIndexOf(const std::vector<std::string>& ev, const std::string& prefix) {
    size_t at = ev.size();
    for (size_t i = 0; i < ev.size(); ++i)
        if (ev[i].rfind(prefix, 0) == 0) at = i;
    return at;
}

// A row the uploader of an hms-cpap before 7.0.0 wrote: no source.
void preRow(IDatabase& db, const fs::path& root, const std::string& rel, const std::string& acked_bytes,
            const std::string& machine) {
    IDatabase::CpapDashSent r;
    r.root = root.string();
    r.path = rel;
    r.machine = machine;
    r.acked_to = static_cast<long long>(acked_bytes.size());
    r.acked_md5 = cdstream::ackedMd5(fs::path(rel).filename().string(), acked_bytes, acked_bytes.size());
    r.updated_at = "2026-11-01T00:00:00Z";
    ASSERT_TRUE(db.upsertCpapDashSent(r));
}

struct OutboxRoot {
    explicit OutboxRoot(const fs::path& data_dir) { oximetry_outbox::setRoot(oximetry_outbox::rootFor(data_dir.string())); }
    ~OutboxRoot() { oximetry_outbox::setRoot(""); }
};

cpapdash::parser::OximetrySession garminRow(const std::string& name, int samples) {
    cpapdash::parser::OximetrySession s;
    s.filename = name;
    s.sample_interval = 60;
    for (int i = 0; i < samples; ++i) {
        cpapdash::parser::OximetrySample x{};
        x.spo2 = 95;
        x.heart_rate = 60;
        x.timestamp = std::chrono::system_clock::from_time_t(1795042800 + i * 60);
        s.samples.push_back(x);
    }
    return s;
}

}  // namespace

TEST_F(StreamTest, EveryFileReadySaysItsRootsSourceAndTheIndexKeepsIt) {
    writeFile(root() / kEve, edf(2));
    const fs::path bridge = dir_ / "sleepbridge" / "bridge-1";
    writeFile(bridge / "Identification.json",
              R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":"22000000009"}}}})");
    writeFile(bridge / "DATALOG/20261116/20261116_230000_EVE.edf", edf(2));
    startStreamer();
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(edf(2).size())));
    ASSERT_TRUE(waitRow(*db_, bridge, "DATALOG/20261116/20261116_230000_EVE.edf", static_cast<long long>(edf(2).size())));
    for (const auto& r : server_->readies()) {
        const auto name = r.frame["filename"].asString();
        if (name == "20261116_220000_EVE.edf") EXPECT_EQ(r.frame["source"].asString(), "ble-as11");
        if (name == "20261116_230000_EVE.edf") EXPECT_EQ(r.frame["source"].asString(), "card")
            << "a Sleep Bridge rebuilds the machine's own card; card is sent too, never left out";
    }
    EXPECT_EQ(db_->getCpapDashSent(root().string(), kEve)->source, "ble-as11");
    EXPECT_EQ(db_->getCpapDashSent(bridge.string(), "DATALOG/20261116/20261116_230000_EVE.edf")->source, "card");
}

// ingest SDD-067 D6: a DreamStation 2 night read over Bluetooth reaches
// CpapDash as its plaintext records, under DS2/<serial>/, source ble-ds2.
TEST_F(StreamTest, ADreamStation2BluetoothNightGoesAsItsRecordsUnderDs2) {
    const fs::path ds2 = dir_ / "ds2" / "D9TEST0000019";
    writeFile(ds2 / "PROP.TXT", "SN=D9TEST0000019\r\nMN=520X110C\r\nSV=V1.0.2.3590\r\n");
    writeFile(ds2 / "P0/0000012C.B01", std::string("\x03\x10\x00summary", 10));
    writeFile(ds2 / "P0/0000012C.B02", std::string("\x03\x10\x00events!", 10));
    writeFile(ds2 / "P0/0000012C.B01.tmp", "half");
    startStreamer();
    ASSERT_TRUE(waitAcked2(ds2, "P0/0000012C.B01"));
    ASSERT_TRUE(waitAcked2(ds2, "P0/0000012C.B02"));
    ASSERT_TRUE(waitAcked2(ds2, "PROP.TXT"));
    int records = 0;
    for (const auto& r : server_->readies()) {
        const auto name = r.frame["filename"].asString();
        if (name.rfind("0000012C", 0) != 0 && name != "PROP.TXT") continue;
        EXPECT_NE(name, "0000012C.B01.tmp");
        EXPECT_EQ(r.frame["source"].asString(), "ble-ds2") << name;
        EXPECT_EQ(r.frame["machine_serial"].asString(), "D9TEST0000019") << name;
        const auto rel_dir = r.frame["rel_dir"].asString();
        EXPECT_EQ(rel_dir.rfind("DS2\\D9TEST0000019", 0), 0u) << name << " went under " << rel_dir;
        EXPECT_EQ(rel_dir.find("P-SERIES"), std::string::npos) << name;
        if (name != "PROP.TXT") {
            EXPECT_EQ(rel_dir, "DS2\\D9TEST0000019\\P0");
            EXPECT_EQ(r.frame["offset"].asUInt64(), 0u) << "a record goes whole";
            ++records;
        }
    }
    EXPECT_EQ(records, 2);
}

TEST_F(StreamTest, FilesAckedBefore700SayTheirSourceOnceBeforeAnyNewBytesOfTheRoot) {
    // An hms-cpap before 7.0.0 sent these and they were acked, with no source.
    const auto brp_then = edf(10), brp_now = edf(20);   // tonight's BRP has grown since
    writeFile(root() / kBrp, brp_now);
    preRow(*db_, root(), kBrp, brp_then, kSerial);
    writeFile(root() / kEve, edf(2));
    preRow(*db_, root(), kEve, edf(2), kSerial);
    preRow(*db_, root(), "DATALOG/20261116/20261116_220000_PLD.edf", "", kSerial);   // acked at 0
    const fs::path bridge = dir_ / "sleepbridge" / "bridge-1";   // a card root
    writeFile(bridge / "Identification.json",
              R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":"22000000009"}}}})");
    writeFile(bridge / "DATALOG/20261116/20261116_230000_EVE.edf", edf(2));
    preRow(*db_, bridge, "DATALOG/20261116/20261116_230000_EVE.edf", edf(2), "22000000009");

    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(brp_now.size())));
    const auto ev = server_->events();
    // One note each for the two files acked above 0 under the Bluetooth root.
    EXPECT_EQ(std::count(ev.begin(), ev.end(), "note:20261116_220000_BRP.edf:kept"), 1);
    EXPECT_EQ(std::count(ev.begin(), ev.end(), "note:20261116_220000_EVE.edf:kept"), 1);
    EXPECT_EQ(indexOf(ev, "note:20261116_220000_PLD.edf"), ev.size()) << "acked at 0: a note would discard it";
    EXPECT_EQ(indexOf(ev, "note:20261116_230000_EVE.edf"), ev.size()) << "a card root needs none";
    // Both notes before the night's new bytes (the ingest's ordering need).
    EXPECT_LT(lastIndexOf(ev, "note:"), indexOf(ev, "ready:20261116_220000_BRP.edf"));
    for (const auto& r : server_->readies()) {
        if (r.frame["chunks"].asUInt() != 0) continue;
        EXPECT_GT(r.frame["offset"].asUInt64(), 0u) << "never at offset 0";
        EXPECT_EQ(r.frame["offset"].asUInt64(), r.frame["total_size"].asUInt64());
        EXPECT_EQ(r.frame["source"].asString(), "ble-as11");
    }
    // The grown BRP went from its acked offset, after its note.
    const auto r = server_->readies();
    const auto brp = std::find_if(r.begin(), r.end(), [](const auto& x) {
        return x.frame["filename"].asString() == "20261116_220000_BRP.edf" && x.frame["chunks"].asUInt() > 0;
    });
    ASSERT_NE(brp, r.end());
    EXPECT_EQ(brp->frame["offset"].asUInt64(), brp_then.size());
    // Each note's ack set the source.
    EXPECT_EQ(db_->getCpapDashSent(root().string(), kEve)->source, "ble-as11");
    EXPECT_EQ(db_->getCpapDashSent(root().string(), kEve)->acked_to, static_cast<long long>(edf(2).size()));
    EXPECT_EQ(db_->getCpapDashSent(root().string(), "DATALOG/20261116/20261116_220000_PLD.edf")->source, "");

    // A second connection sends none.
    const size_t before = server_->events().size();
    const int hellos = server_->hellos();
    streamer_->apply({true, std::string(kToken) + "2"});
    ASSERT_TRUE(server_->waitFor([&] { return server_->hellosLocked() > hellos; }));
    ASSERT_TRUE(waitState("connected"));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const auto after = since(server_->events(), before);
    EXPECT_EQ(indexOf(after, "note:"), after.size());
}

TEST_F(StreamTest, OnAWalkTheOximetryOutboxGoesAfterEveryCardFile) {
    OutboxRoot outbox(dir_);
    cpapdash::parser::OximetrySession ring;
    ring.filename = "20261116230512";
    std::string o2s("\x01\x03\x00\x00\x00\x00\x00\x00\x04\x00", 10);
    for (int i = 0; i < 3; ++i) o2s += std::string{'\x60', '\x3e', '\0'};
    o2s += std::string(48, '\0');
    oximetry_outbox::stored(ring, {"o2ring", "O2Ring-S"}, o2s);
    oximetry_outbox::stored(garminRow("garmin-1", 5), {"garmin", "Garmin Fenix 7X"}, "");
    writeFile(root() / kBrp, edf(30));
    writeFile(root() / kEve, edf(2));

    startStreamer();
    const fs::path box = oximetry_outbox::rootFor(dir_.string());
    ASSERT_TRUE(waitRow(*db_, box, "garmin-1.json", static_cast<long long>(fs::file_size(box / "garmin-1.json"))));
    ASSERT_TRUE(waitRow(*db_, box, "20261116230512", static_cast<long long>(o2s.size())));
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(edf(2).size())));
    const auto ev = server_->events();
    EXPECT_LT(lastIndexOf(ev, "ready:"), indexOf(ev, "oxi:")) << "a night's card files are ahead of its oximetry";
    const auto landed = server_->oxiLanded();
    EXPECT_EQ(landed.at("20261116230512"), o2s) << "the ring's file, byte for byte";
    for (const auto& r : server_->readies()) {
        if (r.frame["kind"].asString() != "oximetry") continue;
        EXPECT_FALSE(r.frame.isMember("filename"));
        EXPECT_EQ(r.frame["offset"].asUInt64(), 0u) << "a recording goes whole";
        EXPECT_TRUE(r.frame["eof"].asBool());
        if (r.frame["oxi"]["name"].asString() == "garmin-1") {
            EXPECT_EQ(r.frame["oxi"]["format"].asString(), "hms-json");
            EXPECT_EQ(r.frame["oxi"]["source"].asString(), "garmin");
            EXPECT_EQ(r.frame["oxi"]["device_name"].asString(), "Garmin Fenix 7X");
        }
    }
    EXPECT_GE(streamer_->status().oximetry_acked, 2);
    EXPECT_EQ(streamer_->status().toJson()["oximetry_state"].asString(), "sending");
}

TEST_F(StreamTest, AnIngestThatTakesNoOximetryHoldsItForTheConnectionAndCardFilesStillGo) {
    OutboxRoot outbox(dir_);
    server_->refuse_oximetry = true;
    oximetry_outbox::stored(garminRow("garmin-1", 5), {"garmin", ""}, "");
    oximetry_outbox::stored(garminRow("garmin-2", 5), {"garmin", ""}, "");
    writeFile(root() / kEve, edf(2));
    startStreamer();
    ASSERT_TRUE(waitAcked(kEve, static_cast<long long>(edf(2).size())));
    const fs::path box = oximetry_outbox::rootFor(dir_.string());
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (streamer_->status().oximetry_state != "held" && std::chrono::steady_clock::now() < by)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(streamer_->status().oximetry_state, "held");
    EXPECT_EQ(streamer_->status().toJson()["oximetry_state"].asString(), "held");
    // One refusal, then nothing more on this connection, even on a new store.
    oximetry_outbox::stored(garminRow("garmin-3", 5), {"garmin", ""}, "");
    writeFile(root() / "DATALOG/20261116/20261116_230000_EVE.edf", edf(3));
    card_feed::fileWritten(root().string(), "DATALOG/20261116/20261116_230000_EVE.edf", kSerial,
                           card_feed::kSourceBleAs11);
    ASSERT_TRUE(waitAcked("DATALOG/20261116/20261116_230000_EVE.edf", static_cast<long long>(edf(3).size())))
        << "card files carry on";
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto ev = server_->events();
    EXPECT_EQ(std::count_if(ev.begin(), ev.end(), [](const std::string& e) { return e.rfind("oxi:", 0) == 0; }), 1);
    EXPECT_FALSE(db_->getCpapDashSent(box.string(), "garmin-1.json")) << "the index does not move";

    // The next connection, to an ingest that takes it, sends it all.
    server_->refuse_oximetry = false;
    streamer_->apply({true, std::string(kToken) + "2"});
    ASSERT_TRUE(waitRow(*db_, box, "garmin-1.json",
                        static_cast<long long>(fs::file_size(box / "garmin-1.json"))));
    ASSERT_TRUE(waitRow(*db_, box, "garmin-3.json",
                        static_cast<long long>(fs::file_size(box / "garmin-3.json"))));
    EXPECT_EQ(streamer_->status().oximetry_state, "sending");
    EXPECT_EQ(db_->getCpapDashSent(box.string(), "garmin-1.json")->source, "oximetry");
}

TEST_F(StreamTest, TheLiveSpoolGoesAsRangesOfWholeLines) {
    OutboxRoot outbox(dir_);
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    const auto t0 = std::chrono::system_clock::now();
    const auto file = oximetry_outbox::liveSample(t0, t0, 96, 60, 0);
    const fs::path box = oximetry_outbox::rootFor(dir_.string());
    ASSERT_TRUE(waitRow(*db_, box, file, static_cast<long long>(fs::file_size(box / file))));
    oximetry_outbox::liveSample(t0 + std::chrono::seconds(4), t0, 95, 61, 1);
    ASSERT_TRUE(waitRow(*db_, box, file, static_cast<long long>(fs::file_size(box / file))));
    std::vector<Json::Value> live;
    for (const auto& r : server_->readies())
        if (r.frame["kind"].asString() == "oximetry") live.push_back(r.frame);
    ASSERT_EQ(live.size(), 2u);
    EXPECT_EQ(live[0]["offset"].asUInt64(), 0u);
    EXPECT_GT(live[1]["offset"].asUInt64(), 0u) << "from the acked offset";
    EXPECT_EQ(live[1]["oxi"]["format"].asString(), "live-jsonl");
    EXPECT_EQ(live[1]["oxi"]["name"].asString(), file.substr(0, file.size() - 6));
    EXPECT_EQ(server_->oxiLanded().at(file.substr(0, file.size() - 6)), readFile(box / file));
}

// ── 7.1.2: only the configured source's card, never a whole file in memory ──

namespace {
std::set<std::string> readyNames(cdfake::FakeCpapDashServer& s) {
    std::set<std::string> out;
    for (const auto& r : s.readies()) out.insert(r.frame.get("filename", "").asString());
    return out;
}
// The archive root of Albin's add-on on 2026-11-24, as a test: a ResMed card,
// a 190 MB Archive.zip beside it (sparse: it takes no disk), and a Luna's
// files from the machine read before.
void addStrays(const fs::path& root) {
    writeFile(root / "Archive.zip", "PK");
    fs::resize_file(root / "Archive.zip", 190ull * 1024 * 1024);
    for (const char* f : {"22B39570.000", "22B39570.001", "22B39570.EVT", "22B39570.USR", "22B39570.IDX"})
        writeFile(root / f, std::string(2048, 'L'));
    writeFile(root / "notes.txt", "mine");
}
}  // namespace

TEST_F(StreamTest, AnArchiveRootSendsItsCardNeverAZipOrAnotherMachinesFiles) {
    const auto archive = archiveWithIdentity(dir_);
    writeFile(archive / "STR.edf", edf(5));
    writeFile(archive / kEve, edf(3));
    addStrays(archive);
    cdstream::resetLargestFileRead();
    startStreamer();
    ASSERT_TRUE(waitAcked2(archive, kEve));
    ASSERT_TRUE(waitAcked2(archive, "STR.edf"));
    ASSERT_TRUE(waitAcked2(archive, "Identification.json"));
    // A burst names the root again: still nothing past the card.
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    card_feed::fileWritten(archive.string(), "Archive.zip", "", card_feed::kSourceCard);
    card_feed::fileWritten(archive.string(), "22B39570.000", "", card_feed::kSourceCard);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(readyNames(*server_),
              (std::set<std::string>{"Identification.json", "STR.edf", "20261116_220000_EVE.edf"}));
    for (const char* f : {"Archive.zip", "22B39570.000", "22B39570.EVT", "notes.txt"})
        EXPECT_FALSE(db_->getCpapDashSent(archive.string(), f)) << f;
    EXPECT_LE(cdstream::largestFileRead(), cdstream::kReadPieceBytes);
}

TEST_F(StreamTest, ALocalSourceNeverReadsTheArchiveBesideIt) {
    // Albin's add-on: the card read in place from a bridge's folder, the old
    // archive (another machine's card, a zip, a Luna's files) still set.
    const fs::path card = dir_ / "card";
    writeFile(card / "Identification.json",
              R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":"23243570851"}}}})");
    writeFile(card / kEve, edf(3));
    const auto archive = archiveWithIdentity(dir_);
    writeFile(archive / "STR.edf", edf(5));
    writeFile(archive / "DATALOG/20260101/20260101_220000_EVE.edf", edf(2));
    addStrays(archive);
    transport_ = "local";
    local_dir_ = card.string();
    startStreamer();
    ASSERT_TRUE(waitAcked2(card, kEve));
    // What 7.1.1's collector said of the archive in local mode (its STR copy).
    card_feed::fileWritten(archive.string(), "STR.edf", "", card_feed::kSourceCard);
    card_feed::rootWritten(archive.string(), "", card_feed::kSourceCard);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    for (const auto& r : server_->readies())
        EXPECT_EQ(r.frame.get("machine_serial", "").asString(), "23243570851")
            << r.frame.get("filename", "").asString() << " went as another machine's";
    EXPECT_TRUE(db_->listCpapDashSent(archive.string()).empty()) << "nothing of the archive is read";
}

TEST_F(StreamTest, ALunaBridgeSendsItsLunasFilesOnly) {
    const fs::path bridge = dir_ / "sleepbridge" / "bridge-1";
    for (const char* f : {"22B39570.000", "22B39570.EVT", "22B39570.USR"}) writeFile(bridge / f, std::string(3000, 'L'));
    writeFile(bridge / "11111111.000", "another Luna");
    writeFile(bridge / "Archive.zip", "PK");
    startStreamer();
    ASSERT_TRUE(waitState("connected"));
    card_feed::fileWritten(bridge.string(), "22B39570.000", "22B39570", card_feed::kSourceCard);
    card_feed::rootWritten(bridge.string(), "22B39570", card_feed::kSourceCard);
    ASSERT_TRUE(waitAcked2(bridge, "22B39570.USR"));
    ASSERT_TRUE(waitAcked2(bridge, "22B39570.EVT"));
    ASSERT_TRUE(waitAcked2(bridge, "22B39570.000"));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(readyNames(*server_), (std::set<std::string>{"22B39570.000", "22B39570.EVT", "22B39570.USR"}));
}

TEST_F(StreamTest, ABigFileGoesInPiecesNeverWholeInMemoryAndGrowsAsARange) {
    // 24 MB of signal: whole on the first send, then only what it grew by.
    std::string bytes = edf(240000, 100);
    writeFile(root() / kBrp, bytes);
    cdstream::resetLargestFileRead();
    startStreamer();
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(bytes.size()), 60000));
    EXPECT_EQ(landedFor("20261116", "20261116_220000_BRP.edf"), bytes);
    EXPECT_LE(cdstream::largestFileRead(), cdstream::kReadPieceBytes);

    // More records: the header's count changes, the records before do not.
    const std::string grown = edf(240100, 100);
    writeFile(root() / kBrp, grown);
    card_feed::fileWritten(root().string(), kBrp, kSerial, card_feed::kSourceBleAs11);
    ASSERT_TRUE(waitAcked(kBrp, static_cast<long long>(grown.size()), 60000));
    const auto readies = server_->readies();
    ASSERT_GE(readies.size(), 2u);
    EXPECT_EQ(readies.back().frame["offset"].asUInt64(), bytes.size()) << "a range from the acked end";
    // The index keeps the md5 of the bytes after the header, as it always did.
    EXPECT_EQ(db_->getCpapDashSent(root().string(), kBrp)->acked_md5,
              cdstream::ackedMd5("20261116_220000_BRP.edf", grown, grown.size()));
    EXPECT_LE(cdstream::largestFileRead(), cdstream::kReadPieceBytes);
}

TEST(CpapDashStreamRules, EachRootIsFoundWithItsSourceAndTheOutboxLast) {
    const fs::path dir = fs::temp_directory_path() /
                         ("cdstream_src_roots_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "as11" / "23000000001");
    fs::create_directories(dir / "sleepbridge" / "bridge-1");
    fs::create_directories(dir / "cpap_data");
    fs::create_directories(oximetry_outbox::rootFor(dir.string()));
    const auto roots = CpapDashStreamer::discoverRoots(dir.string(), {(dir / "cpap_data").string()});
    ASSERT_EQ(roots.size(), 4u);
    EXPECT_EQ(roots[0].source, "card");
    EXPECT_EQ(roots[1].source, "ble-as11");
    EXPECT_EQ(roots[2].source, "card");
    EXPECT_EQ(roots[3].path, oximetry_outbox::rootFor(dir.string()));
    EXPECT_EQ(roots[3].source, "oximetry");
    fs::remove_all(dir);
}

// ── SDD-084: the install's health, in the hello and in state frames ─────────

namespace {

// A health model on a clock the test moves, fed to the streamer the way
// main.cpp feeds it: the provider asked as each frame goes, the listener
// telling the streamer of a change.
struct StreamHealth {
    std::atomic<long long> now{1795000000};   // 2026-11-18 (made up)
    health::Health h{[this] { return now.load(); }};

    StreamHealth() {
        h.start({"7.4.0-test", "linux-arm64", "native"});
        h.databaseEngine("sqlite");
        h.databaseAnswered();
        h.storageSpace(50LL << 30, 100LL << 30);
        h.memoryUse(100LL << 20, -1);
        h.mqttUse(true);
        h.mqttConnected(true);
        h.sourceIs({"ble", "ezshare", "resmed", health::Via{"as11_ble", kSerial}, true});
        h.bluetoothPaired(true);
    }
    void tell(const std::shared_ptr<CpapDashStreamer>& s) {
        h.listen([w = std::weak_ptr<CpapDashStreamer>(s)] {
            if (auto x = w.lock()) x->healthChanged();
        });
    }
};

// The provider owns the model, so it lives as long as the streamer asks it.
std::function<Json::Value()> providerOf(std::shared_ptr<StreamHealth> sh) {
    return [sh] { return health::cloudJson(sh->h.snapshot()); };
}

// A state's top level carries source, machine_clock and health, nothing else:
// ingest reads a Mule & Miner's keys (mode, as11, ezshare, uptime_s) from a state.
void expectStateKeys(const Json::Value& state) {
    ASSERT_TRUE(state.isObject());
    for (const auto& k : state.getMemberNames())
        EXPECT_TRUE(k == "source" || k == "machine_clock" || k == "health") << "state key " << k;
    EXPECT_TRUE(state["source"].isString());
    EXPECT_TRUE(state["health"].isObject());
}

}  // namespace

TEST_F(StreamTest, TheHelloCarriesTheHealthInItsState) {
    auto sh = std::make_shared<StreamHealth>();
    health_ = providerOf(sh);
    startStreamer();
    sh->tell(streamer_);
    ASSERT_TRUE(waitState("connected"));
    const Json::Value hello = server_->lastHello();
    expectStateKeys(hello["state"]);
    EXPECT_EQ(hello["state"]["health"], health::cloudJson(sh->h.snapshot()));
    EXPECT_EQ(hello["state"]["health"]["v"].asInt(), 1);
    EXPECT_EQ(hello["state"]["health"]["components"]["database"]["engine"].asString(), "sqlite");
    EXPECT_FALSE(hello["state"]["health"]["components"].isMember("cloud"));
    // Nothing changed since: no state frame follows the hello.
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_TRUE(server_->states().empty());
    streamer_->stop();   // before the model it reads goes
}

TEST_F(StreamTest, OneHealthChangeSendsOneStateFrameWithTheWholeState) {
    auto sh = std::make_shared<StreamHealth>();
    health_ = providerOf(sh);
    startStreamer();
    sh->tell(streamer_);
    ASSERT_TRUE(waitState("connected"));
    sh->now += 30;
    sh->h.mqttConnected(false);
    ASSERT_TRUE(server_->waitFor([&] { return server_->statesLocked() >= 1; }, 5000));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const auto states = server_->states();
    ASSERT_EQ(states.size(), 1u) << "one change, one frame";
    expectStateKeys(states[0]["state"]);
    EXPECT_EQ(states[0]["state"]["source"].asString(), server_->lastHello()["state"]["source"].asString());
    const Json::Value& h = states[0]["state"]["health"];
    EXPECT_EQ(h, health::cloudJson(sh->h.snapshot())) << "the whole health, as it is";
    EXPECT_EQ(h["components"]["mqtt"]["status"].asString(), "degraded");
    EXPECT_EQ(h["components"]["mqtt"]["reason"].asString(), "not_connected");
    EXPECT_EQ(h["changed_at"].asString(), health::isoUtc(sh->now.load()));
    EXPECT_EQ(server_->hellos(), 1);
    streamer_->stop();
}

TEST_F(StreamTest, TwoHealthChangesWhileOneWaitsSendOneFrameWithTheNewest) {
    // The worker is busy with a file whose ack takes its time: the frame for
    // the first change waits behind it, and the second change adds nothing.
    auto sh = std::make_shared<StreamHealth>();
    health_ = providerOf(sh);
    writeFile(root() / kEve, edf(40));
    server_->ack_delay_ms = 1500;
    startStreamer();
    sh->tell(streamer_);
    ASSERT_TRUE(waitState("connected"));
    ASSERT_TRUE(server_->waitFor([&] { return server_->chunkBytesLocked() > 0; }, 10000)) << "the file is on its way";
    sh->now += 10;
    sh->h.mqttConnected(false);
    sh->now += 10;
    sh->h.databaseFailed();
    ASSERT_TRUE(waitReadies(1));
    ASSERT_TRUE(server_->waitFor([&] { return server_->statesLocked() >= 1; }, 5000));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const auto states = server_->states();
    ASSERT_EQ(states.size(), 1u) << "at most one waits";
    const Json::Value& h = states[0]["state"]["health"];
    EXPECT_EQ(h["components"]["mqtt"]["status"].asString(), "degraded");
    EXPECT_EQ(h["components"]["database"]["status"].asString(), "fail") << "the newest snapshot";
    EXPECT_EQ(h["status"].asString(), "fail");
    EXPECT_EQ(h["changed_at"].asString(), health::isoUtc(sh->now.load()));
    streamer_->stop();
}

TEST_F(StreamTest, AnHourOfFakeTimeWithNoHealthChangeSendsNoStateFrame) {
    auto sh = std::make_shared<StreamHealth>();
    health_ = providerOf(sh);
    startStreamer();
    sh->tell(streamer_);
    ASSERT_TRUE(waitState("connected"));
    // An hour, a minute at a time, with every reading that is not a change:
    // a query answered, the space and the memory read again, the outputs read.
    for (int minute = 1; minute <= 60; ++minute) {
        sh->now += 60;
        sh->h.databaseAnswered();
        sh->h.storageSpace((50LL << 30) - minute * (1LL << 20), 100LL << 30);
        sh->h.memoryUse((100LL + minute) << 20, -1);
        (void)health::detailsJson(sh->h.snapshot());
        (void)health::cloudJson(sh->h.snapshot());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_TRUE(server_->states().empty()) << "no clock sends a state";
    EXPECT_EQ(server_->hellos(), 1);
    streamer_->stop();
}

TEST_F(StreamTest, AHealthChangeWhileOffWaitsForTheNextHello) {
    auto sh = std::make_shared<StreamHealth>();
    health_ = providerOf(sh);
    startStreamer();
    sh->tell(streamer_);
    ASSERT_TRUE(waitState("connected"));
    streamer_->apply({false, kToken});
    ASSERT_TRUE(waitState("off"));
    sh->now += 60;
    sh->h.mqttConnected(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_TRUE(server_->states().empty()) << "nothing while disconnected";
    streamer_->apply({true, kToken});
    ASSERT_TRUE(server_->waitFor([&] { return server_->hellosLocked() >= 2; }, 10000));
    ASSERT_TRUE(waitState("connected"));
    EXPECT_EQ(server_->lastHello()["state"]["health"]["components"]["mqtt"]["status"].asString(), "degraded")
        << "the next hello carries it";
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_TRUE(server_->states().empty()) << "and no frame is owed for it";
    streamer_->stop();
}

// ── the support log, with the owner's leave ────────────────────────────────

TEST_F(StreamTest, ALogRequestIsRefusedUntilTheOwnerTurnsTheSettingOn) {
    const fs::path log = dir_ / "support.log";
    { std::ofstream f(log, std::ios::binary); f << "first line\nsecond line token=made-up-123\n"; }
    startStreamer();
    streamer_->setSupportLogSource([log] { return log.string(); },
                                   [] { return std::vector<std::string>{}; });
    ASSERT_TRUE(waitState("connected"));
    EXPECT_FALSE(server_->lastHello()["state"].isMember("support_logs")) << "off says nothing";

    // Off: a refusal, and not one line.
    server_->sendText(R"({"t":"logs","req_id":41,"lines":50,"follow":true})");
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 1; }, 5000));
    auto got = server_->logs();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0]["t"].asString(), "logs_end");
    EXPECT_EQ(got[0]["req_id"].asUInt(), 41u);
    EXPECT_EQ(got[0]["reason"].asString(), "refused");

    // The owner turns it on: no reconnect, and the request is answered, masked.
    const int hellos = server_->hellos();
    streamer_->apply({true, kToken, true});
    server_->sendText(R"({"t":"logs","req_id":42,"lines":50,"follow":true})");
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 2; }, 5000));
    got = server_->logs();
    EXPECT_EQ(got[1]["t"].asString(), "logs");
    EXPECT_EQ(got[1]["req_id"].asUInt(), 42u);
    ASSERT_EQ(got[1]["lines"].size(), 2u);
    EXPECT_EQ(got[1]["lines"][0].asString(), "first line");
    EXPECT_EQ(got[1]["lines"][1].asString(), "second line token=***");
    EXPECT_EQ(server_->hellos(), hellos) << "the setting does not drop the connection";

    // Followed: a line written now arrives by itself.
    { std::ofstream f(log, std::ios::binary | std::ios::app); f << "written while watched\n"; }
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 3; }, 8000));
    got = server_->logs();
    EXPECT_EQ(got[2]["lines"][0].asString(), "written while watched");

    // The owner turns it off: the stream ends, and what is written after stays.
    streamer_->apply({true, kToken, false});
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 4; }, 8000));
    got = server_->logs();
    EXPECT_EQ(got[3]["t"].asString(), "logs_end");
    EXPECT_EQ(got[3]["reason"].asString(), "off");
    { std::ofstream f(log, std::ios::binary | std::ios::app); f << "written after the owner said no\n"; }
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    EXPECT_EQ(server_->logs().size(), 4u) << "nothing more leaves";
    streamer_->stop();
}

TEST_F(StreamTest, ADiagnosticsFileGoesOnlyWithTheOwnersSettingOn) {
    startStreamer();
    std::atomic<int> made{0};
    // 100 000 bytes: three parts of at most 48 KB.
    std::string file(100000, '\0');
    for (size_t i = 0; i < file.size(); ++i) file[i] = static_cast<char>(i * 31 + 7);
    streamer_->setSupportLogSource([] { return std::string(); },
                                   [] { return std::vector<std::string>{"made-up-secret"}; });
    streamer_->setDiagnosticsSource(
        [&](const std::string& sender, const std::vector<std::string>& secrets) {
            ++made;
            hms_cpap::support_logs::DiagAnswer a;
            if (sender == "TAP-S3-NOPE") { a.reason = "no_bridge"; return a; }
            EXPECT_EQ(secrets.size(), 1u) << "the install's secrets reach the file's maker";
            a.ok = true;
            a.name = "diag.zip";
            a.bytes = file;
            return a;
        });
    ASSERT_TRUE(waitState("connected"));

    // Off: a refusal, and the file is not even made.
    server_->sendText(R"({"t":"diagnostics","req_id":7})");
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 1; }, 5000));
    auto got = server_->logs();
    EXPECT_EQ(got[0]["t"].asString(), "diagnostics_end");
    EXPECT_EQ(got[0]["reason"].asString(), "refused");
    EXPECT_EQ(made.load(), 0);

    // On: the file, whole, in order.
    streamer_->apply({true, kToken, true});
    server_->sendText(R"({"t":"diagnostics","req_id":8})");
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 4; }, 8000));
    got = server_->logs();
    std::string b64;
    for (size_t i = 1; i < 4; ++i) {
        EXPECT_EQ(got[i]["t"].asString(), "diagnostics_part");
        EXPECT_EQ(got[i]["req_id"].asUInt(), 8u);
        EXPECT_EQ(got[i]["seq"].asUInt(), i - 1);
        EXPECT_EQ(got[i]["last"].asBool(), i == 3);
        EXPECT_EQ(got[i]["size"].asUInt64(), file.size());
        EXPECT_EQ(got[i]["name"].asString(), "diag.zip");
        b64 += got[i]["data"].asString();
    }
    // 48 KB is a multiple of 3, so the parts' base64 joins into the file's.
    EXPECT_EQ(b64, hms_cpap::support_logs::base64(file));

    // A bridge this install does not have.
    server_->sendText(R"({"t":"diagnostics","req_id":9,"sender":"TAP-S3-NOPE"})");
    ASSERT_TRUE(server_->waitFor([&] { return server_->logsLocked() >= 5; }, 5000));
    got = server_->logs();
    EXPECT_EQ(got[4]["t"].asString(), "diagnostics_end");
    EXPECT_EQ(got[4]["reason"].asString(), "no_bridge");
    streamer_->stop();
}

TEST_F(StreamTest, TheHelloSaysWhenTheOwnerAllowsLogReading) {
    startStreamer(false);
    streamer_->apply({true, kToken, true});
    ASSERT_TRUE(waitState("connected"));
    EXPECT_TRUE(server_->lastHello()["state"]["support_logs"].asBool());
    streamer_->stop();
}

// ── hms-cpap SDD-105: Disconnect from CpapDash quiets the uploader and keeps it quiet ──

TEST_F(StreamTest, TheSwitchOffWithTheTokenKeptHoldsNoConnectionOnceTheSocketCloses) {
    startStreamer(true);
    ASSERT_TRUE(waitState("connected"));
    const int before = server_->upgrades();
    // Disconnect's first step: the switch off, the token still in place.
    streamer_->apply({false, kToken});
    ASSERT_TRUE(waitState("off"));
    // Well past backoff_max (200 ms in this fixture): nothing dials again.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(server_->upgrades(), before);
    streamer_->stop();
}

TEST_F(StreamTest, TheSwitchOffAndTheTokenClearedTogetherCloseTheSocketAndNeverDialAgain) {
    startStreamer(true);
    ASSERT_TRUE(waitState("connected"));
    const int before = server_->upgrades();
    // Disconnect's end state: the switch off and the token cleared, in one apply.
    streamer_->apply({false, ""});
    ASSERT_TRUE(waitState("off"));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(server_->upgrades(), before);
    streamer_->stop();
}

TEST_F(StreamTest, AClearedTokenWithTheSwitchOnNeverDialsAgain) {
    startStreamer(true);
    ASSERT_TRUE(waitState("connected"));
    const int before = server_->upgrades();
    // Disconnect's clear: the token gone, the switch still on.
    streamer_->apply({true, ""});
    ASSERT_TRUE(waitState("no_token"));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(server_->upgrades(), before);
    streamer_->stop();
}

TEST_F(StreamTest, RelinkWithANewTokenIsOneUpgradeWithTheSameInstallId) {
    startStreamer(true);
    ASSERT_TRUE(waitState("connected"));
    streamer_->apply({false, ""});
    ASSERT_TRUE(waitState("off"));
    const int before = server_->upgrades();
    const std::string fresh = "cpd_hms_freshtokenfreshtokenfreshtokenfreshtokenfreshtok";
    streamer_->apply({true, fresh});
    ASSERT_TRUE(waitState("connected"));
    EXPECT_EQ(server_->upgrades(), before + 1);
    const auto h = server_->lastHeaders();
    EXPECT_EQ(h.at("authorization"), "Bearer " + fresh);
    EXPECT_EQ(h.at("x-hms-install"), "11111111-2222-4333-8444-555555555555");
    streamer_->stop();
}

#endif  // BUILD_WITH_WEB
