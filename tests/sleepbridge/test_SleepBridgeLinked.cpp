// The receiver, the bank and the worker over the LINKED Sleep Bridge
// component (BUILD_WITH_SLEEPBRIDGE=ON), not the fake: a small card written
// by hand and streamed as a bridge streams it, frame by frame through the
// conversation, rebuilt by the component, read back as a card folder.
//
// The card: FAT32, 8 sectors a cluster, 100 reserved, two FATs of 450, so the
// FATs at 100 and 550 and data at 1000, the root in cluster 2. The root holds
// DATALOG (cluster 3), which marks it a ResMed card's root, and README.TXT
// (cluster 5, 1000 bytes). No recorded data from any machine.

#include "SleepBridgeTestUtil.h"

#include "clients/LocalDataSource.h"
#include "sleepbridge/Conversation.h"
#include "sleepbridge/SleepBridgeService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>

#ifdef HMS_WITH_SLEEPBRIDGE

using namespace sbtest;

namespace {

const std::string  kSender  = "TAP-S3-00000123";
constexpr uint32_t kRootLba = 1000;
constexpr uint32_t kFileLba = 1000 + (5 - 2) * 8;   // cluster 5
constexpr uint32_t kFileLen = 1000;

void le16(std::string& s, size_t at, uint32_t v) {
    s[at]     = static_cast<char>(v & 0xFF);
    s[at + 1] = static_cast<char>((v >> 8) & 0xFF);
}
void le32(std::string& s, size_t at, uint32_t v) {
    for (int i = 0; i < 4; i++) s[at + i] = static_cast<char>((v >> (8 * i)) & 0xFF);
}

std::string bootSector() {
    std::string s(kSectorSize, '\0');
    le16(s, 11, 512);
    s[13] = 8;
    le16(s, 14, 100);
    s[16] = 2;
    le32(s, 32, 1000 + 8 * 4000);
    le32(s, 36, 450);
    le32(s, 44, 2);
    std::memcpy(&s[82], "FAT32   ", 8);
    s[510] = static_cast<char>(0x55);
    s[511] = static_cast<char>(0xAA);
    return s;
}

std::string fatPage() {
    std::string s(kSectorSize, '\0');
    le32(s, 0 * 4, 0x0FFFFFF8);
    le32(s, 1 * 4, 0x0FFFFFFF);
    le32(s, 2 * 4, 0x0FFFFFFF);   // the root, one cluster
    le32(s, 3 * 4, 0x0FFFFFFF);   // DATALOG, one cluster
    le32(s, 5 * 4, 0x0FFFFFFF);   // the file, one cluster
    return s;
}

void dirEntry(std::string& s, size_t at, const char* name11, uint8_t attr, uint32_t cluster, uint32_t size) {
    std::memcpy(&s[at], name11, 11);
    s[at + 11] = static_cast<char>(attr);
    le16(s, at + 20, cluster >> 16);
    le16(s, at + 26, cluster & 0xFFFF);
    le32(s, at + 28, size);
}

std::string rootSector() {
    std::string s(kSectorSize, '\0');
    dirEntry(s, 0, "README  TXT", 0x20, 5, kFileLen);
    dirEntry(s, 32, "DATALOG    ", 0x10, 3, 0);
    return s;
}

/// One record batch of explicit sectors, sequences first, first+1, ...
std::string records(const char* magic, uint64_t first,
                    const std::vector<std::pair<uint32_t, std::string>>& recs) {
    std::string s = header(magic, static_cast<uint16_t>(recs.size()), first);
    for (const auto& [lba, bytes] : recs) {
        put32(s, lba);
        s += bytes;
    }
    return s;
}

uint64_t seqOf(uint32_t session, uint32_t n) { return (static_cast<uint64_t>(session) << 32) | n; }

RebuilderFactory linkedFactory() {
    return [](const RebuildStart& start) { return makeRebuilder(start, nullptr); };
}

Json::Value parse(const std::string& text) {
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::istringstream ss(text);
    Json::parseFromStream(rb, ss, &v, nullptr);
    return v;
}

/// The mount's boot sector read, then the writes of one save: both FATs, the
/// root, and the file's two sectors.
void streamCard(SleepBridgeService& svc, Conversation& c, uint32_t session, char fill) {
    const std::string body(kSectorSize, fill);
    uint32_t fseq = 0;
    svc.apply(kSender, c.onBinary(frame(fseq++, records("CYR1", seqOf(session, 1), {{0, bootSector()}}))));
    const auto e = c.onBinary(frame(fseq++, records("CYS1", seqOf(session, 2),
                                                    {{100, fatPage()},
                                                     {550, fatPage()},
                                                     {kRootLba, rootSector()},
                                                     {kFileLba, body},
                                                     {kFileLba + 1, body}})));
    svc.apply(kSender, e);
    const auto ack = parse(e.texts.at(0));
    EXPECT_EQ(ack["status"].asInt(), 200);
    EXPECT_EQ(ack["ack"].asUInt64(), seqOf(session, 6));
}

}  // namespace

TEST(SleepBridgeLinked, TheComponentIsInThisBuild) {
    EXPECT_TRUE(rebuilderInBuild());
    EXPECT_FALSE(rebuilderVersion().empty());
    EXPECT_NE(makeRebuilder({}, nullptr), nullptr);
}

TEST(SleepBridgeLinked, AStreamedCardIsRebuiltIntoACardFolder) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    ASSERT_TRUE(svc.available());

    auto c = svc.open({kSender, "airsense-bench", "A1B2C3D4E5F6"});
    const auto hello = c->onText(R"({"t":"hello","state":{"fw_version":"1.0.0"}})");
    svc.apply(kSender, hello);
    ASSERT_EQ(parse(hello.texts.at(0))["t"].asString(), "ack");
    streamCard(svc, *c, 1, 'A');
    svc.closed(*c);
    svc.rebuildNow(kSender);

    const fs::path root = t.path / kSender;
    const std::string got = slurp(root / "README.TXT");
    ASSERT_EQ(got.size(), kFileLen);
    EXPECT_EQ(got, std::string(kFileLen, 'A'));
    // The geometry the component read from the boot sector, kept durably.
    const auto kept = parseGeometryJson(slurp(root / "batches" / kGeometryFile));
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(kept->sectors_per_cluster, 8u);
    EXPECT_EQ(kept->data_begin_lba, 1000u);
    EXPECT_EQ(kept->fat_begin_lba, 100u);
    EXPECT_EQ(kept->fat_sectors, 450u);
    EXPECT_EQ(kept->fats, 2u);
    EXPECT_EQ(kept->origin, "read");
    EXPECT_EQ(kept->confirmed_by, "read");
    EXPECT_EQ(kept->session, 1u);
    EXPECT_FALSE(fs::exists(root / "batches/rebuild.state"));

    const auto b = svc.status()["bridges"][0];
    EXPECT_EQ(b["sender"].asString(), kSender);
    EXPECT_EQ(b["card_root"].asString(), root.string());

    // The folder reads as a card: the banked batches are not a night folder.
    hms_cpap::LocalDataSource src(root.string());
    const auto days = src.listDateFolders();
    EXPECT_EQ(std::find(days.begin(), days.end(), "batches"), days.end());
}

TEST(SleepBridgeLinked, ARestartReplaysTheBankAndARewriteLands) {
    TempDir t;
    const fs::path file = t.path / kSender / "README.TXT";
    {
        SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
        auto c = svc.open({kSender, "", ""});
        svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
        streamCard(svc, *c, 1, 'A');
        svc.closed(*c);
        svc.rebuildNow(kSender);
        ASSERT_EQ(slurp(file), std::string(kFileLen, 'A'));
    }
    // A new process over the same folder: built from the saved state, fed the
    // whole bank again, and the next boot's save of the same card is taken.
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    auto c = svc.open({kSender, "", ""});
    svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
    streamCard(svc, *c, 2, 'B');
    svc.closed(*c);
    svc.rebuildNow(kSender);
    EXPECT_EQ(slurp(file), std::string(kFileLen, 'B'));
}

// The writes of one save without the boot sector: both FATs, the root, the
// file's two sectors.
std::string saveOnly(uint32_t session, char fill) {
    const std::string body(kSectorSize, fill);
    return records("CYS1", seqOf(session, 2),
                   {{100, fatPage()}, {550, fatPage()}, {kRootLba, rootSector()}, {kFileLba, body},
                    {kFileLba + 1, body}});
}

TEST(SleepBridgeLinked, TheGeometryFileAloneLetsTheSessionsWritesLand) {
    TempDir t;
    const fs::path file = t.path / kSender / "README.TXT";
    const fs::path bdir = t.path / kSender / "batches";
    {
        SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
        auto c = svc.open({kSender, "", ""});
        svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
        streamCard(svc, *c, 1, 'A');
        svc.closed(*c);
        svc.rebuildNow(kSender);
        ASSERT_EQ(slurp(file), std::string(kFileLen, 'A'));
        ASSERT_TRUE(fs::exists(bdir / kGeometryFile));
    }
    // The bank gone, the geometry file kept, the rebuilt file gone too: the
    // same session's writes, with no boot sector in them, land at once.
    for (const auto& e : fs::directory_iterator(bdir))
        if (e.path().filename() != kGeometryFile) fs::remove_all(e.path());
    fs::remove(file);
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    auto c = svc.open({kSender, "", ""});
    svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
    svc.apply(kSender, c->onBinary(frame(0, saveOnly(1, 'B'))));
    svc.closed(*c);
    svc.rebuildNow(kSender);
    EXPECT_EQ(slurp(file), std::string(kFileLen, 'B'));
    const auto r = svc.status()["bridges"][0]["rebuild"];
    EXPECT_FALSE(r["holding"].asBool());
    EXPECT_EQ(r["geometry"]["layout"].asString(), "8:1000");
    EXPECT_EQ(r["geometry"]["origin"].asString(), "read");
}

TEST(SleepBridgeLinked, ACardStatementsLayoutIsTestedWhenTheStreamBeganAfterTheMount) {
    TempDir t;
    const fs::path file = t.path / kSender / "README.TXT";
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    auto c = svc.open({kSender, "", ""});
    svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
    // The bridge read the boot sector before this stream began: its
    // statement carries the layout, and no boot sector ever goes by.
    const std::string stated =
        R"({"cid":"0123456789abcdef0123456789abcdef","sectors_per_cluster":8,"data_begin_lba":1000,"mount":1,"seq":)" +
        std::to_string(seqOf(1, 2)) + "}";
    svc.apply(kSender, c->onBinary(frame(0, cardStatement(stated))));
    svc.apply(kSender, c->onBinary(frame(1, saveOnly(1, 'C'))));
    svc.closed(*c);
    svc.rebuildNow(kSender);
    EXPECT_EQ(slurp(file), std::string(kFileLen, 'C'));
    const auto r = svc.status()["bridges"][0]["rebuild"];
    EXPECT_FALSE(r["holding"].asBool());
    EXPECT_EQ(r["geometry"]["layout"].asString(), "8:1000");
    EXPECT_EQ(r["geometry"]["origin"].asString(), "stated");
    EXPECT_EQ(r["geometry"]["confirmed_by"].asString(), "test");
    const auto kept = parseGeometryJson(slurp(t.path / kSender / "batches" / kGeometryFile));
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(kept->origin, "stated");
    EXPECT_EQ(kept->cid, "0123456789abcdef0123456789abcdef");
}

// ── SDD-061: a card learned on a computer ───────────────────────────────────
//
// The same card, with a night folder the machine made before the bridge was
// there: DATALOG (cluster 3) holds 20261101 (cluster 4). The learn carries the
// boot sector, FAT #1, the root, DATALOG and 20261101. Tonight the machine
// writes NOTE.TXT (cluster 6) into 20261101: the FAT, that folder's sector and
// the file's two sectors, and nothing above it. Without the learn, nothing in
// the stream says where 20261101 is.

namespace {

constexpr uint32_t kDatalogLba = 1000 + (3 - 2) * 8;
constexpr uint32_t kNightLba   = 1000 + (4 - 2) * 8;
constexpr uint32_t kNoteLba    = 1000 + (6 - 2) * 8;

std::string learnedFat(bool with_note) {
    std::string s = fatPage();
    le32(s, 4 * 4, 0x0FFFFFFF);                  // 20261101, one cluster
    if (with_note) le32(s, 6 * 4, 0x0FFFFFFF);   // NOTE.TXT, one cluster
    return s;
}

std::string datalogSector() {
    std::string s(kSectorSize, '\0');
    dirEntry(s, 0, ".          ", 0x10, 3, 0);
    dirEntry(s, 32, "..         ", 0x10, 0, 0);
    dirEntry(s, 64, "20261101   ", 0x10, 4, 0);
    return s;
}

std::string nightSector(bool with_note) {
    std::string s(kSectorSize, '\0');
    dirEntry(s, 0, ".          ", 0x10, 4, 0);
    dirEntry(s, 32, "..         ", 0x10, 3, 0);
    if (with_note) dirEntry(s, 64, "NOTE    TXT", 0x20, 6, kFileLen);
    return s;
}

std::string learnedPayload() {
    Json::Value st(Json::objectValue);
    st["fat"]                 = "fat32";
    st["volume_serial"]       = "00000000";
    st["machine_serial"]      = "";
    st["brand"]               = "resmed";
    st["boot_sha256"]         = sha256HexOf(bootSector());
    st["partition_lba"]       = 0;
    st["sectors_per_cluster"] = 8;
    st["data_begin_lba"]      = 1000;
    st["root_cluster"]        = 2;
    Json::Value roots(Json::arrayValue);
    roots.append(kRootLba);
    st["root_dir_lbas"]   = roots;
    st["fat_begin_lba"]   = 100;
    st["desktop_version"] = "1.2.0";
    st["read_at"]         = "2026-11-01T22:10:00Z";
    st["nights"]          = 1;
    return encodeCbl1(st, {{0, bootSector()},
                           {100, learnedFat(false)},
                           {kRootLba, rootSector()},
                           {kDatalogLba, datalogSector()},
                           {kNightLba, nightSector(false)}});
}

/// Tonight's writes into the folder the learn knows, no boot sector.
void streamNote(SleepBridgeService& svc, uint32_t session, char fill) {
    auto c = svc.open({kSender, "", ""});
    svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
    const std::string body(kSectorSize, fill);
    svc.apply(kSender, c->onBinary(frame(0, records("CYS1", seqOf(session, 1),
                                                     {{100, learnedFat(true)},
                                                      {550, learnedFat(true)},
                                                      {kNightLba, nightSector(true)},
                                                      {kNoteLba, body},
                                                      {kNoteLba + 1, body}}))));
    svc.closed(*c);
}

Json::Value bridgeOf(SleepBridgeService& svc) {
    const Json::Value status = svc.status();
    return status["bridges"][0];
}

}  // namespace

TEST(SleepBridgeLinked, TheLearnedCardPlacesAFileInAFolderTheStreamNeverShowed) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    const auto a = svc.learnCard(learnedPayload(), "card.cpapcard");
    ASSERT_EQ(a.status, 201) << a.body.toStyledString();

    streamNote(svc, 1, 'N');
    const auto r = svc.rebuildNow(kSender);
    EXPECT_EQ(r.learned_fed, 5);
    EXPECT_EQ(slurp(t.path / kSender / "DATALOG/20261101/NOTE.TXT"), std::string(kFileLen, 'N'));

    const auto b = bridgeOf(svc);
    EXPECT_FALSE(b["rebuild"]["holding"].asBool());
    EXPECT_EQ(b["rebuild"]["geometry"]["layout"].asString(), "8:1000");
    EXPECT_EQ(b["learned"]["state"].asString(), "fed");
    EXPECT_EQ(b["learned"]["verdict"].asString(), "latched") << b["learned"]["reason"].asString();

    // A restart: the learn goes first again and the same file comes out.
    fs::remove(t.path / kSender / "DATALOG/20261101/NOTE.TXT");
    SleepBridgeService again({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    again.rebuildNow(kSender);
    EXPECT_EQ(slurp(t.path / kSender / "DATALOG/20261101/NOTE.TXT"), std::string(kFileLen, 'N'));
}

TEST(SleepBridgeLinked, WithoutTheLearnTheSameStreamDoesNotPlaceTheFile) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    streamNote(svc, 1, 'N');
    svc.rebuildNow(kSender);
    EXPECT_FALSE(fs::exists(t.path / kSender / "DATALOG/20261101/NOTE.TXT"));
}

TEST(SleepBridgeLinked, ABootSectorOfAnotherCardWinsOverTheLearn) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, linkedFactory());
    ASSERT_EQ(svc.learnCard(learnedPayload(), "card.cpapcard").status, 201);

    // The machine mounts a card of 16 sectors a cluster: another card.
    std::string other = bootSector();
    other[13]         = 16;
    auto c = svc.open({kSender, "", ""});
    svc.apply(kSender, c->onText(R"({"t":"hello","state":{}})"));
    svc.apply(kSender, c->onBinary(frame(0, records("CYR1", seqOf(1, 1), {{0, other}}))));
    svc.closed(*c);
    svc.rebuildNow(kSender);

    const auto b = bridgeOf(svc);
    EXPECT_EQ(b["rebuild"]["geometry"]["layout"].asString(), "16:1000");
    EXPECT_EQ(b["learned"]["verdict"].asString(), "mismatch") << b["learned"]["reason"].asString();
}

// A bridge folder from a real install, replayed through the linked component
// as a restart replays it: the whole bank, the kept card reads at their
// places. For looking into a report; skipped unless
// HMS_SLEEPBRIDGE_REPLAY_ROOT names a data root holding <bridge>/batches/ and
// HMS_SLEEPBRIDGE_REPLAY_BRIDGE the bridge. The files are written into that
// root, so point it at a copy. HMS_SLEEPBRIDGE_REPLAY_KEEP=1 keeps every record
// in memory instead of reading it back from batches/: the files must be the same.
TEST(SleepBridgeLinked, ReplaysABridgeFolder) {
    const char* root   = std::getenv("HMS_SLEEPBRIDGE_REPLAY_ROOT");
    const char* bridge = std::getenv("HMS_SLEEPBRIDGE_REPLAY_BRIDGE");
    if (!root || !bridge) GTEST_SKIP() << "no bridge folder to replay";
    BatchStore    store(root);
    RebuildWorker w(store, bridge, [](RebuildStart start) {
        if (std::getenv("HMS_SLEEPBRIDGE_REPLAY_KEEP")) start.replay = nullptr;
        return makeRebuilder(start, [](const std::string& line) { std::cout << "  component: " << line << "\n"; });
    });
    ASSERT_TRUE(w.ready());
    const auto r = w.step(true);
    std::cout << "replay: machine=" << r.machine << " batches=" << r.batches_fed << " records=" << r.records_fed
              << " learned=" << r.learned_fed << " written=" << r.written << " complete=" << r.complete_files
              << " held=" << r.held_files << " holding=" << (r.holding ? r.holding_reason : "no") << "\n";
    for (const auto& p : r.written_paths) std::cout << "  written: " << p << "\n";
    EXPECT_TRUE(r.looked);
}

#endif  // HMS_WITH_SLEEPBRIDGE
