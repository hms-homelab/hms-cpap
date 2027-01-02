// cpapdash-coyote SDD-019 in hms-cpap: an SDSC card (2 GB and under, as in a
// DreamStation 1) takes its CMD17/CMD24 address in bytes. The rebuild divides
// a byte mount's address by 512 before the record goes in, refuses one that is
// not a multiple of 512, and reads the bank again when a mount turns out byte
// after its records went in as blocks. Made-up FAT32 data built in code.

#include "SleepBridgeTestUtil.h"

#include "sleepbridge/Addressing.h"
#include "sleepbridge/RebuildWorker.h"
#include "sleepbridge/SleepBridgeService.h"

#include <gtest/gtest.h>

using namespace sbtest;
namespace ad = hms_cpap::sleepbridge::addressing;

namespace {

const std::string kSender = "TAP-S3-00000777";

void bank(BatchStore& s, const std::string& body) {
    ASSERT_EQ(s.handle(kSender, "dreamstation-bench", u8(body), body.size()).status, 200);
}

void le16(std::string& s, size_t at, uint32_t v) {
    s[at]     = static_cast<char>(v & 0xFF);
    s[at + 1] = static_cast<char>((v >> 8) & 0xFF);
}
void le32(std::string& s, size_t at, uint32_t v) {
    le16(s, at, v & 0xFFFF);
    le16(s, at + 2, v >> 16);
}

/// A FAT32 boot sector of `total` 512-byte sectors.
std::string fat32Boot(uint32_t total) {
    std::string s(512, '\0');
    le16(s, 11, 512);
    std::memcpy(&s[82], "FAT32   ", 8);
    le32(s, 32, total);
    s[510] = static_cast<char>(0x55);
    s[511] = static_cast<char>(0xAA);
    return s;
}

/// An MBR whose first entry is a FAT32 partition at `start` of `length`.
std::string mbr(uint32_t start, uint32_t length) {
    std::string s(512, '\0');
    s[446 + 4] = static_cast<char>(0x0C);
    le32(s, 446 + 8, start);
    le32(s, 446 + 12, length);
    s[510] = static_cast<char>(0x55);
    s[511] = static_cast<char>(0xAA);
    return s;
}

/// A batch whose records carry the given addresses and sectors.
std::string batchOf(uint64_t first, const std::vector<std::pair<uint32_t, std::string>>& recs,
                    bool reads = false) {
    std::string s = header(reads ? "CYR1" : "CYS1", static_cast<uint16_t>(recs.size()), first);
    for (const auto& [addr, data] : recs) {
        put32(s, addr);
        s += data;
    }
    return s;
}

std::string statement(const std::string& extra) {
    return cardStatement(R"({"cid":"0123456789abcdef0123456789abcdef","sectors_per_cluster":8,)"
                         R"("data_begin_lba":100)" + extra + "}");
}

}  // namespace

// ── The rules ──────────────────────────────────────────────────────────────

TEST(SleepBridgeAddressing, TheStatementSaysByteOrBlockOrNothing) {
    EXPECT_EQ(ad::ofStatement(false, ""), ad::Mode::Byte);
    EXPECT_EQ(ad::ofStatement(true, ""), ad::Mode::Block);
    EXPECT_EQ(ad::ofStatement(std::nullopt, ""), ad::Mode::Unknown);
    // CSD_STRUCTURE: the top two bits of the first byte.
    EXPECT_EQ(ad::ofStatement(std::nullopt, "002e00325b5a83a9ffffff800a800000"), ad::Mode::Byte);
    EXPECT_EQ(ad::ofStatement(std::nullopt, "400e00325b5900003b377f800a400000"), ad::Mode::Block);
    EXPECT_EQ(ad::ofStatement(true, "400e00325b5900003b377f800a400000"), ad::Mode::Block);
    // A statement that says both ways says nothing.
    EXPECT_EQ(ad::ofStatement(false, "400e00325b5900003b377f800a400000"), ad::Mode::Unknown);
}

TEST(SleepBridgeAddressing, TheVolumeEndComesFromAFat32BootSectorOrAnMbr) {
    EXPECT_EQ(ad::volumeEndOf(u8(fat32Boot(3906250))), 3906250u);
    EXPECT_EQ(ad::volumeEndOf(u8(mbr(8192, 3897344))), 8192u + 3897344u);
    std::string blank(512, '\0');
    EXPECT_EQ(ad::volumeEndOf(u8(blank)), 0u);
}

TEST(SleepBridgeAddressing, AByteAddressIsDividedOrRefusedNeverRounded) {
    uint32_t lba = 0;
    EXPECT_TRUE(ad::toBlock(ad::Mode::Byte, 512 * 300, lba));
    EXPECT_EQ(lba, 300u);
    EXPECT_FALSE(ad::toBlock(ad::Mode::Byte, 512 * 300 + 7, lba));
    EXPECT_TRUE(ad::toBlock(ad::Mode::Block, 777, lba));
    EXPECT_EQ(lba, 777u);
    EXPECT_TRUE(ad::toBlock(ad::Mode::Unknown, 777, lba));
    EXPECT_EQ(lba, 777u);
    EXPECT_TRUE(ad::pastEnd(1000, 512 * 600));
    EXPECT_FALSE(ad::pastEnd(1000, 999));
    EXPECT_FALSE(ad::pastEnd(0, 512 * 600)) << "the end not known yet";
}

TEST(SleepBridgeAddressing, TheStatementCarriesTheOcrAndCcs) {
    std::string why;
    const std::string base = R"({"cid":"0123456789abcdef0123456789abcdef","sectors_per_cluster":8,"data_begin_lba":100)";
    // Powered up (bit 31), CCS (bit 30) clear: byte.
    auto c = parseCardStatement(base + R"(,"ocr":"80ff8000"})", &why);
    ASSERT_TRUE(c) << why;
    EXPECT_EQ(c->ocr, "80ff8000");
    ASSERT_TRUE(c->ccs);
    EXPECT_FALSE(*c->ccs);
    // Powered up, CCS set: block.
    c = parseCardStatement(base + R"(,"ocr":"C0FF8000"})", &why);
    ASSERT_TRUE(c);
    ASSERT_TRUE(c->ccs);
    EXPECT_TRUE(*c->ccs);
    // Not powered up: CCS is not read.
    c = parseCardStatement(base + R"(,"ocr":"00ff8000"})", &why);
    ASSERT_TRUE(c);
    EXPECT_FALSE(c->ccs.has_value());
    // A stated ccs wins; none of it (tapper 1.1.0) says nothing.
    c = parseCardStatement(base + R"(,"ccs":false})", &why);
    ASSERT_TRUE(c && c->ccs);
    EXPECT_FALSE(*c->ccs);
    c = parseCardStatement(base + "}", &why);
    ASSERT_TRUE(c);
    EXPECT_FALSE(c->ccs.has_value());
    EXPECT_TRUE(c->ocr.empty());
    // Malformed fields are refused.
    EXPECT_FALSE(parseCardStatement(base + R"(,"ocr":"80ff80"})", &why));
    EXPECT_FALSE(parseCardStatement(base + R"(,"ocr":"zzff8000"})", &why));
    EXPECT_FALSE(parseCardStatement(base + R"(,"ccs":"no"})", &why));
}

// ── The rebuild ────────────────────────────────────────────────────────────

TEST(SleepBridgeAddressing, AByteStatementDividesEveryAddressAndRefusesAnOddOne) {
    TempDir t;
    BatchStore store(t.path.string());
    auto log = std::make_shared<FakeLog>();
    RebuildWorker w(store, kSender, fakeFactory(log));
    bank(store, statement(R"(,"ccs":false)"));
    bank(store, batchOf(0, {{512 * 100, sector(100, 0)}, {512 * 101 + 3, sector(101, 1)},
                            {512 * 102, sector(102, 2)}}));
    const auto r = w.step();
    EXPECT_EQ(r.addressing, "byte");
    EXPECT_EQ(r.refused_records, 1u);
    EXPECT_EQ(log->seqs, (std::vector<uint64_t>{0, 2}));
    EXPECT_EQ(log->lbas, (std::vector<uint32_t>{100, 102}));
    EXPECT_FALSE(r.readdress);
}

TEST(SleepBridgeAddressing, RecordsReadBackKeepTheirOwnMountsAddressing) {
    TempDir t;
    BatchStore store(t.path.string());
    auto log = std::make_shared<FakeLog>();
    RebuildWorker w(store, kSender, fakeFactory(log));
    bank(store, statement(R"(,"ccs":false)"));
    bank(store, batchOf(0, {{512 * 100, sector(100, 0)}, {512 * 101 + 3, sector(101, 1)},
                            {512 * 102, sector(102, 2)}}));
    w.step();
    bank(store, statement(R"(,"ccs":true)"));   // the card was changed for a larger one
    bank(store, batchOf(3, {{512, sector(512, 3)}}));
    w.step();
    ASSERT_EQ(log->lbas, (std::vector<uint32_t>{100, 102, 512}));

    std::vector<uint64_t> seqs;
    std::vector<uint32_t> lbas;
    log->starts.at(0).replay(0, 10, [&](uint64_t seq, uint32_t lba, const uint8_t*, bool) {
        seqs.push_back(seq);
        lbas.push_back(lba);
    });
    EXPECT_EQ(seqs, log->seqs);
    EXPECT_EQ(lbas, log->lbas);
}

TEST(SleepBridgeAddressing, ABlockStatementNeverFlips) {
    TempDir t;
    BatchStore store(t.path.string());
    auto log = std::make_shared<FakeLog>();
    RebuildWorker w(store, kSender, fakeFactory(log));
    bank(store, statement(R"(,"ccs":true)"));
    bank(store, batchOf(0, {{0, fat32Boot(1000)}}, /*reads=*/true));
    bank(store, batchOf(1, {{512 * 600, sector(600, 1)}}));
    const auto r = w.step();
    EXPECT_EQ(r.addressing, "block");
    EXPECT_FALSE(r.readdress);
    EXPECT_EQ(log->lbas, (std::vector<uint32_t>{0, 512 * 600}));
}

TEST(SleepBridgeAddressing, AnAddressPastTheVolumesEndReadsTheBankAgainDivided) {
    TempDir t;
    BatchStore store(t.path.string());
    auto log = std::make_shared<FakeLog>();
    RebuildWorker w(store, kSender, fakeFactory(log));
    // A 1.1.0 statement: nothing about addressing. The boot sector at 0 says
    // 1000 sectors; a record at 512 is in range (block 512 or byte block 1),
    // then one at 512 * 600 is past the end: the card is byte.
    bank(store, statement(""));
    bank(store, batchOf(0, {{0, fat32Boot(1000)}, {512, sector(1, 1)}}, /*reads=*/true));
    bank(store, batchOf(2, {{512 * 600, sector(600, 2)}}));
    auto r = w.step();
    EXPECT_TRUE(r.readdress);
    EXPECT_EQ(log->lbas, (std::vector<uint32_t>{0, 512})) << "fed as blocks before it was known";
    EXPECT_TRUE(fs::exists(fs::path(store.batchesDir(kSender)) / kAddressingFile));

    // The fresh rebuild (what the service builds) divides from the mount's start.
    auto fresh = std::make_shared<FakeLog>();
    RebuildWorker again(store, kSender, fakeFactory(fresh));
    r = again.step(true);
    EXPECT_FALSE(r.readdress);
    EXPECT_EQ(r.addressing, "byte");
    EXPECT_EQ(fresh->lbas, (std::vector<uint32_t>{0, 1, 600}));
}

TEST(SleepBridgeAddressing, ALargeAddressAloneProvesNothing) {
    TempDir t;
    BatchStore store(t.path.string());
    auto log = std::make_shared<FakeLog>();
    RebuildWorker w(store, kSender, fakeFactory(log));
    bank(store, statement(""));
    // No sector at address 0 read: the volume's end is not known, so even an
    // address that would be past any small card's end changes nothing.
    bank(store, batchOf(0, {{512 * 8192, fat32Boot(1000)}}, /*reads=*/true));
    auto r = w.step();
    EXPECT_FALSE(r.readdress) << "no end known: an address alone proves nothing";
    EXPECT_EQ(r.addressing, "unknown");
}

TEST(SleepBridgeAddressing, TheServiceRebuildsFromTheBankWhenAMountTurnsByte) {
    TempDir t;
    auto log = std::make_shared<FakeLog>();
    SleepBridgeService::Options opt;
    opt.root    = t.path.string();
    opt.quiet_s = 0.01;
    SleepBridgeService svc(opt, fakeFactory(log));
    BatchStore& store = svc.store();
    bank(store, statement(""));
    bank(store, batchOf(0, {{0, fat32Boot(1000)}, {512, sector(1, 1)}}, /*reads=*/true));
    bank(store, batchOf(2, {{512 * 600, sector(600, 2)}}));
    const auto r = svc.rebuildNow(kSender);
    EXPECT_FALSE(r.readdress) << "the service read it again";
    EXPECT_EQ(r.addressing, "byte");
    // The first worker fed 0 and 512 as blocks; the fresh one fed all three divided.
    ASSERT_GE(log->lbas.size(), 5u);
    EXPECT_EQ(std::vector<uint32_t>(log->lbas.end() - 3, log->lbas.end()),
              (std::vector<uint32_t>{0, 1, 600}));
}
