// SDD-061: a card learned on a computer. The CBL1 payload checked by content
// before it is kept; given to the bridges that can be that card; fed to the
// rebuild first, as a mount read in session 0; and the verdict on each bridge.
// The rebuild here is a recorder, not the component: what goes in, in which
// order, is the subject.

#include "LearnedCardTestUtil.h"
#include "SleepBridgeTestUtil.h"

#include "sleepbridge/LearnedCard.h"
#include "sleepbridge/LearnedFiles.h"
#include "sleepbridge/RebuildWorker.h"
#include "sleepbridge/SleepBridgeService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <map>

using namespace sbtest;

namespace {

const std::string kSender = "TAP-S3-00000123";
const std::string kOther  = "TAP-S3-00000124";
constexpr uint64_t kSession1 = uint64_t{1} << 32;

struct Fed {
    uint64_t seq;
    uint32_t lba;
    bool     read;
    std::string data;   // the 512 bytes
};

// A card read handed to the rebuild: where in the stream, and what it held.
struct ReadSeen {
    uint64_t seq;
    size_t   records_before;   // how many records the rebuild had by then
    RebuildCardRead read;
};

// A forget handed to the rebuild (platform SDD-074 D6).
struct ForgetSeen {
    size_t      records_before;
    uint32_t    spc, data_begin;
    std::string volume;
};

struct Recorded {
    std::vector<Fed> fed;
    std::vector<ReadSeen> reads;
    std::vector<ForgetSeen> forgets;
    bool refuse_reads{false};   // as the rebuild does for another card's read
    int built{0};
};

// Records every record and card read in order; trusts nothing, writes nothing.
class Recorder : public IRebuilder {
public:
    explicit Recorder(std::shared_ptr<Recorded> r) : r_(std::move(r)) { ++r_->built; }
    void record(uint64_t seq, uint32_t lba, const uint8_t* data, bool read) override {
        r_->fed.push_back({seq, lba, read, std::string(reinterpret_cast<const char*>(data), kSectorSize)});
    }
    void card(const CardStatement&) override {}
    bool cardRead(uint64_t seq, const RebuildCardRead& read) override {
        r_->reads.push_back({seq, r_->fed.size(), read});
        return !r_->refuse_reads;
    }
    RebuildLook look() override { return {}; }
    bool forgetCard(uint32_t spc, uint32_t data_begin, const std::string& volume) override {
        r_->forgets.push_back({r_->fed.size(), spc, data_begin, volume});
        return true;
    }

private:
    std::shared_ptr<Recorded> r_;
};

RebuilderFactory recorder(std::shared_ptr<Recorded> r) {
    return [r](const RebuildStart&) { return std::make_unique<Recorder>(r); };
}

void bank(BatchStore& s, const std::string& sender, const std::string& body) {
    ASSERT_EQ(s.handle(sender, "airsense-bench", u8(body), body.size()).status, 200);
}

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

RebuildGeometry readGeometry(uint32_t spc, uint32_t data, uint32_t session) {
    RebuildGeometry g;
    g.sectors_per_cluster = spc;
    g.data_begin_lba      = data;
    g.root_cluster        = 2;
    g.origin              = "read";
    g.confirmed_by        = "read";
    g.session             = session;
    return g;
}

std::string refusal(const std::string& bytes) {
    std::string why;
    EXPECT_FALSE(decodeLearnedCard(bytes, &why).has_value());
    return why;
}

}  // namespace

// ── The payload ─────────────────────────────────────────────────────────────

TEST(LearnedCard, ADesktopPayloadDecodesWithItsLayout) {
    const auto c = lctest::card();
    std::string why;
    const auto d = decodeLearnedCard(c.cbl1(), &why);
    ASSERT_TRUE(d) << why;
    EXPECT_EQ(d->fat, "fat32");
    EXPECT_EQ(d->partition_lba, 8u);
    EXPECT_EQ(d->sectors_per_cluster, 8u);
    EXPECT_EQ(d->fat_begin_lba, 40u);
    EXPECT_EQ(d->data_begin_lba, 240u);
    EXPECT_EQ(d->root_cluster, 2u);
    EXPECT_EQ(d->volume_serial, "A1B2C3D4");
    EXPECT_EQ(d->brand, "resmed");
    // From the boot sector, which the statement does not carry.
    EXPECT_EQ(d->fats, 2u);
    EXPECT_EQ(d->fat_sectors, 100u);
    EXPECT_EQ(d->cluster_count, (2000000u - 232u) / 8u);
    ASSERT_EQ(d->sectors.size(), 5u);
    EXPECT_EQ(d->sectors.front().first, 0u);
    EXPECT_EQ(d->folders, std::vector<std::string>{"DATALOG"});
}

TEST(LearnedCard, AFat16CardDecodes) {
    const auto c = lctest::card(/*fat16=*/true);
    std::string why;
    const auto d = decodeLearnedCard(c.cbl1(), &why);
    ASSERT_TRUE(d) << why;
    EXPECT_FALSE(d->fat32());
    EXPECT_EQ(d->data_begin_lba, 144u);
}

TEST(LearnedCard, TheFrameIsChecked) {
    const std::string good = lctest::card().cbl1();
    EXPECT_NE(refusal("CBL2" + good.substr(4)).find("not a card layout"), std::string::npos);
    EXPECT_NE(refusal(good.substr(0, good.size() - 1)).find("cut short"), std::string::npos);
    EXPECT_NE(refusal(good + "x").find("cut short"), std::string::npos);
    EXPECT_NE(refusal("CBL1").find("not a card layout"), std::string::npos);
    std::string huge = good;
    huge.resize(kLearnedCardMax + 1, '\0');
    EXPECT_NE(refusal(huge).find("32 MB"), std::string::npos);

    auto c = lctest::card();
    std::swap(c.sectors[1], c.sectors[2]);
    EXPECT_NE(refusal(c.cbl1()).find("out of order"), std::string::npos);
}

TEST(LearnedCard, TheStatementMustNameTheLayout) {
    for (const char* key : {"fat", "boot_sha256", "partition_lba", "sectors_per_cluster",
                            "data_begin_lba", "root_cluster", "fat_begin_lba", "root_dir_lbas"}) {
        auto c = lctest::card();
        c.statement.removeMember(key);
        EXPECT_NE(refusal(c.cbl1()).find("leaves out part"), std::string::npos) << key;
    }
    auto c = lctest::card();
    c.statement["fat"] = "fat12";
    EXPECT_NE(refusal(c.cbl1()).find("fat12"), std::string::npos);
}

TEST(LearnedCard, TheBootSectorIsCheckedByContent) {
    {
        auto c = lctest::card();
        c.drop(8);
        EXPECT_NE(refusal(c.cbl1()).find("no boot sector"), std::string::npos);
    }
    {
        auto c = lctest::card();
        c.at(8)[510] = 0;
        c.rehash();
        EXPECT_NE(refusal(c.cbl1()).find("does not describe"), std::string::npos);
    }
    {
        auto c = lctest::card();
        c.at(8)[100] = 1;   // the hash no longer names it
        EXPECT_NE(refusal(c.cbl1()).find("not the one"), std::string::npos);
    }
    for (const char* key : {"sectors_per_cluster", "data_begin_lba", "fat_begin_lba", "root_cluster"}) {
        auto c = lctest::card();
        c.statement[key] = c.statement[key].asUInt() + 1;
        EXPECT_NE(refusal(c.cbl1()).find("does not agree"), std::string::npos) << key;
    }
}

TEST(LearnedCard, TheRootFolderAndTheFatAreCheckedByContent) {
    {
        auto c = lctest::card();
        c.drop(240);
        EXPECT_NE(refusal(c.cbl1()).find("root folder"), std::string::npos);
    }
    {
        auto c = lctest::card();
        c.at(240) = std::string(kSectorSize, '\x01');
        EXPECT_NE(refusal(c.cbl1()).find("does not read as a folder"), std::string::npos);
    }
    {
        auto c = lctest::card();
        c.drop(40);
        EXPECT_NE(refusal(c.cbl1()).find("file table"), std::string::npos);
    }
    {
        auto c = lctest::card();
        lctest::le32(c.at(40), 4, 0x00000005);
        EXPECT_NE(refusal(c.cbl1()).find("does not start as a FAT"), std::string::npos);
    }
    {
        // The clean and error flags a machine clears are not a fault.
        auto c = lctest::card();
        lctest::le32(c.at(40), 4, 0x03FFFFFF);
        std::string why;
        EXPECT_TRUE(decodeLearnedCard(c.cbl1(), &why)) << why;
    }
}

TEST(LearnedCard, LayoutsAgreeOnClustersDataAndFat) {
    const auto d = *decodeLearnedCard(lctest::card().cbl1(), nullptr);
    auto g = readGeometry(8, 240, 1);
    EXPECT_TRUE(sameLayout(d, g));
    g.fat_begin_lba = 40;
    EXPECT_TRUE(sameLayout(d, g));
    g.fat_begin_lba = 41;
    EXPECT_FALSE(sameLayout(d, g));
    EXPECT_FALSE(sameLayout(d, readGeometry(64, 240, 1)));
    EXPECT_FALSE(sameLayout(d, readGeometry(8, 24576, 1)));
    EXPECT_FALSE(sameLayout(d, RebuildGeometry{}));
    EXPECT_TRUE(sameLayout(learnedSummary(d), readGeometry(8, 240, 1)));

    EXPECT_TRUE(knowsOwnLayout(readGeometry(8, 240, 1)));
    EXPECT_FALSE(knowsOwnLayout(readGeometry(8, 240, 0)));   // the learn's own session
    auto solved   = readGeometry(8, 240, 1);
    solved.origin = "solved";
    EXPECT_FALSE(knowsOwnLayout(solved));
}

// ── The rebuild: fed first, as a mount read in session 0 ────────────────────

// SDD-061: a card read applies at its place in the stream, not ahead of it.
// Fed at sequence 0, the first card change after it threw it away (a bridge
// moved from a ResMed card to a prisma's, 2026-12-02).
TEST(LearnedCard, TheCardReadIsHandedOverBeforeTheFirstRecordPastItsPlace) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = lctest::card();
    bank(store, kSender, run(kSession1 + 1, 2, 300));   // banked before the read
    ASSERT_TRUE(giveBridgeLearned(store.batchesDir(kSender), c.cbl1(),
                                  learnedSummary(*decodeLearnedCard(c.cbl1(), nullptr)), nullptr));
    EXPECT_EQ(readBridgeLearned(store.batchesDir(kSender))[kLearnedAfterSeq].asInt64(),
              static_cast<int64_t>(kSession1 + 2))
        << "its place: the highest sequence banked when it arrived";

    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    EXPECT_EQ(w.learned().state, "pending");
    // Every record up to its place is in: the read is the newest thing there
    // is, so it applies now, just past its place.
    const auto r = w.step();
    EXPECT_EQ(w.learned().state, "fed");
    ASSERT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->reads[0].seq, kSession1 + 3);
    EXPECT_EQ(rec->reads[0].records_before, 2u) << "after the records it is newer than";
    EXPECT_EQ(rec->reads[0].read.sectors.size(), c.sectors.size());
    EXPECT_EQ(r.learned_fed, 5);
    EXPECT_EQ(r.records_fed, 2);   // the read is not counted as capture
    for (const auto& f : rec->fed) EXPECT_GE(f.seq, kSession1) << "nothing goes to session 0";

    // Only once per rebuilder: later records go after it.
    bank(store, kSender, run(kSession1 + 3, 1, 302));
    EXPECT_EQ(w.step().learned_fed, 0);
    EXPECT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->fed.size(), 3u);
}

TEST(LearnedCard, ARestartHandsItOverAgainAtTheSamePlace) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = lctest::card();
    bank(store, kSender, run(kSession1 + 1, 2, 300));
    giveBridgeLearned(store.batchesDir(kSender), c.cbl1(), Json::objectValue, nullptr);
    bank(store, kSender, run(kSession1 + 3, 2, 302));
    {
        auto rec = std::make_shared<Recorded>();
        RebuildWorker w(store, kSender, recorder(rec));
        w.step();
        ASSERT_EQ(rec->reads.size(), 1u);
    }
    auto rec = std::make_shared<Recorded>();
    RebuildWorker again(store, kSender, recorder(rec));
    again.step();
    ASSERT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->reads[0].seq, kSession1 + 3);
    EXPECT_EQ(rec->reads[0].records_before, 2u);
    EXPECT_EQ(rec->fed.size(), 4u);
}

// A read kept by 7.6 or older has no place; it applies first, as those builds
// fed it, so updating does not drop it (ticket 210).
TEST(LearnedCard, AReadKeptBeforeItsPlaceWasRecordedAppliesFirst) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = lctest::card();
    bank(store, kSender, run(kSession1 + 1, 2, 300));
    giveBridgeLearned(store.batchesDir(kSender), c.cbl1(), Json::objectValue, nullptr);
    // As a build before the place was recorded kept it.
    Json::Value meta = readBridgeLearned(store.batchesDir(kSender));
    meta.removeMember(kLearnedAfterSeq);
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    writeFile(fs::path(store.batchesDir(kSender)) / "learned.json", Json::writeString(wb, meta));
    bank(store, kSender, run(kSession1 + 3, 1, 302));

    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    w.step();
    EXPECT_EQ(w.learned().state, "fed");
    ASSERT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->reads[0].records_before, 0u);   // ahead of every captured write
    EXPECT_EQ(rec->fed.size(), 3u);
    EXPECT_EQ(w.learned().summary[kLearnedAfterSeq].asInt64(), 0);
}

// SDD-061 D7: a layout the bridge read from its own card wins, decided by the
// rebuild at the read's place, not by the layout the bridge holds now (which
// may be a later card's).
TEST(LearnedCard, ARebuildThatReadAnotherLayoutSetsTheReadAside) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = lctest::card();
    bank(store, kSender, run(kSession1 + 1, 1, 300));
    giveBridgeLearned(store.batchesDir(kSender), c.cbl1(), Json::objectValue, nullptr);
    bank(store, kSender, run(kSession1 + 2, 1, 301));

    auto rec = std::make_shared<Recorded>();
    rec->refuse_reads = true;
    RebuildWorker w(store, kSender, recorder(rec));
    w.step();
    EXPECT_EQ(w.learned().state, "another_layout");
    ASSERT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->fed.size(), 2u);   // the bank, untouched
}

TEST(LearnedCard, ALaterCardsLayoutDoesNotRefuseTheReadAtItsPlace) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = lctest::card();
    bank(store, kSender, run(kSession1 + 1, 1, 300));
    giveBridgeLearned(store.batchesDir(kSender), c.cbl1(), Json::objectValue, nullptr);
    bank(store, kSender, run(kSession1 + 2, 1, 301));
    // The bridge has since moved to another card: its geometry says so.
    writeFile(fs::path(store.batchesDir(kSender)) / kGeometryFile, geometryJson(readGeometry(64, 24576, 3)));

    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    w.step();
    EXPECT_EQ(w.learned().state, "fed");
    ASSERT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->reads[0].seq, kSession1 + 2);
}

TEST(LearnedCard, AFat16CardIsKeptButNotFed) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = lctest::card(/*fat16=*/true);
    bank(store, kSender, run(kSession1 + 1, 1, 300));
    giveBridgeLearned(store.batchesDir(kSender), c.cbl1(), Json::objectValue, nullptr);
    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    EXPECT_EQ(w.learned().state, "fat16");
    EXPECT_TRUE(rec->fed.empty());
    EXPECT_EQ(learnedVerdict(w.learned(), true, {}, false, "").verdict, "not_used");
}

TEST(LearnedCard, ABridgeWithoutALearnedCardIsUntouched) {
    TempDir t;
    BatchStore store(t.path.string());
    bank(store, kSender, run(kSession1 + 1, 1, 300));
    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    w.step();
    EXPECT_EQ(w.learned().state, "");
    ASSERT_EQ(rec->fed.size(), 1u);
}

// ── The verdict ─────────────────────────────────────────────────────────────

TEST(LearnedCard, TheVerdictFollowsWhatTheRebuildTrusts) {
    const auto d = *decodeLearnedCard(lctest::card().cbl1(), nullptr);
    LearnedUse fed;
    fed.state   = "fed";
    fed.summary = learnedSummary(d);

    EXPECT_EQ(learnedVerdict(fed, false, {}, false, "").verdict, "waiting");
    // Trusted from the learn itself, session 0: nothing written since.
    EXPECT_EQ(learnedVerdict(fed, true, readGeometry(8, 240, 0), false, "").verdict, "waiting");
    // A session read the same boot sector.
    auto v = learnedVerdict(fed, true, readGeometry(8, 240, 4), false, "");
    EXPECT_EQ(v.verdict, "latched");
    EXPECT_EQ(v.reason, "boot sector matches");
    // A session's writes passed the test.
    auto tested         = readGeometry(8, 240, 4);
    tested.confirmed_by = "test";
    v = learnedVerdict(fed, true, tested, false, "");
    EXPECT_EQ(v.verdict, "latched");
    EXPECT_NE(v.reason.find("writes landed"), std::string::npos);
    // Another card in the bridge.
    EXPECT_EQ(learnedVerdict(fed, true, readGeometry(64, 24576, 4), false, "").verdict, "mismatch");
    // The writes contradict the learn.
    EXPECT_EQ(learnedVerdict(fed, true, readGeometry(8, 240, 0), true, "geometry_failed").verdict,
              "mismatch");
    // The bridge's own read layout refused the learn.
    LearnedUse refused;
    refused.state = "another_layout";
    EXPECT_EQ(learnedVerdict(refused, true, {}, false, "").verdict, "mismatch");
}

// ── The service: kept, given, rebuilt, shown ────────────────────────────────

TEST(LearnedCard, TheServiceRefusesWhatFailsTheCheck) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, fakeFactory(std::make_shared<FakeLog>()));
    const auto a = svc.learnCard("not a card", "x.cpapcard");
    EXPECT_EQ(a.status, 400);
    EXPECT_FALSE(a.body["error"].asString().empty());
    EXPECT_FALSE(fs::exists(t.path / kLearnedDir / kLearnedCardFile));
    EXPECT_TRUE(svc.status()["learned_card"].isNull());
}

TEST(LearnedCard, TheServiceKeepsItAndGivesItToTheBridgesThatCanBeThatCard) {
    TempDir t;
    auto log = std::make_shared<FakeLog>();
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, fakeFactory(log));
    bank(svc.store(), kSender, run(kSession1 + 1, 1, 300));
    bank(svc.store(), kOther, run(kSession1 + 1, 1, 300));
    // kOther read its own card's boot sector: another layout.
    writeFile(fs::path(svc.store().batchesDir(kOther)) / kGeometryFile,
              geometryJson(readGeometry(64, 24576, 2)));
    svc.rebuildNow(kSender);
    const size_t built = log->starts.size();

    const auto c = lctest::card();
    const auto a = svc.learnCard(c.cbl1(), "23200000000-20261101.cpapcard");
    ASSERT_EQ(a.status, 201) << a.body.toStyledString();
    EXPECT_TRUE(a.body["stored"].asBool());
    EXPECT_EQ(a.body["volume_serial"].asString(), "A1B2C3D4");
    EXPECT_EQ(a.body["sectors"].asUInt(), 5u);
    ASSERT_EQ(a.body["bridges"].size(), 2u);
    for (const auto& b : a.body["bridges"]) {
        if (b["sender"].asString() == kSender) EXPECT_TRUE(b["applied"].asBool());
        else EXPECT_FALSE(b["applied"].asBool()) << b["reason"].asString();
    }
    EXPECT_TRUE(fs::exists(t.path / kLearnedDir / kLearnedCardFile));
    EXPECT_EQ(svc.status()["learned_card"]["file_name"].asString(), "23200000000-20261101.cpapcard");
    EXPECT_TRUE(fs::exists(fs::path(svc.store().batchesDir(kSender)) / kBridgeLearned));
    EXPECT_FALSE(fs::exists(fs::path(svc.store().batchesDir(kOther)) / kBridgeLearned));

    // kSender is rebuilt from scratch, the learn first.
    svc.rebuildNow(kSender);
    EXPECT_EQ(log->starts.size(), built + 1);
    Json::Value mine;
    const Json::Value status = svc.status();
    for (const auto& b : status["bridges"])
        if (b["sender"].asString() == kSender) mine = b;
    ASSERT_TRUE(mine["learned"].isObject());
    EXPECT_EQ(mine["learned"]["state"].asString(), "fed");
    EXPECT_EQ(mine["learned"]["sectors_fed"].asInt(), 5);
    EXPECT_EQ(mine["learned"]["volume_serial"].asString(), "A1B2C3D4");
    EXPECT_FALSE(mine["learned"]["verdict"].asString().empty());
}

TEST(LearnedCard, ABridgeFirstSeenAfterTheUploadTakesItUnlessAnotherHoldsIt) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, fakeFactory(std::make_shared<FakeLog>()));
    const auto c = lctest::card();
    ASSERT_EQ(svc.learnCard(c.cbl1(), "card.cpapcard").status, 201);   // no bridge yet

    // The card goes into the bridge; its first batch is the event.
    bank(svc.store(), kSender, run(kSession1 + 1, 1, 300));
    svc.rebuildNow(kSender);
    EXPECT_TRUE(fs::exists(fs::path(svc.store().batchesDir(kSender)) / kBridgeLearned));

    // A second bridge, on another machine, does not take the same card.
    bank(svc.store(), kOther, run(kSession1 + 1, 1, 300));
    svc.rebuildNow(kOther);
    EXPECT_FALSE(fs::exists(fs::path(svc.store().batchesDir(kOther)) / kBridgeLearned));
}

TEST(LearnedCard, ABridgeWithAGeometryAlreadyIsNotOfferedItAtItsFirstRebuild) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, fakeFactory(std::make_shared<FakeLog>()));
    ASSERT_EQ(svc.learnCard(lctest::card().cbl1(), "card.cpapcard").status, 201);
    bank(svc.store(), kSender, run(kSession1 + 1, 1, 300));
    writeFile(fs::path(svc.store().batchesDir(kSender)) / kGeometryFile, geometryJson(readGeometry(8, 240, 1)));
    svc.rebuildNow(kSender);
    EXPECT_FALSE(fs::exists(fs::path(svc.store().batchesDir(kSender)) / kBridgeLearned));
}

TEST(LearnedCard, ABuildWithoutTheRebuildStillKeepsIt) {
    TempDir t;
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, RebuilderFactory{});
    const auto a = svc.learnCard(lctest::card().cbl1(), "card.cpapcard");
    EXPECT_EQ(a.status, 201);
    EXPECT_FALSE(a.body["rebuild_in_build"].asBool());
    EXPECT_TRUE(fs::exists(t.path / kLearnedDir / kLearnedCardFile));
}

// ── SDD-061 D9: the learned files' contents, seeded after the learn ─────────
//
// The synthetic card (LearnedCardTestUtil.h: 8 sectors a cluster, FAT at 40,
// data at 240, root in cluster 2) gains a file the machine appends to every
// night, 5,000 bytes in clusters 5 and 6 (LBAs 264..271, 272..273), and
// DATALOG/STR.EDF, 100 bytes in cluster 7 (LBA 280).

namespace {

constexpr uint32_t kFileBytes = 5000;

lctest::Card cardWithFiles(bool fat_of_file = true) {
    auto c = lctest::card();
    std::string& root = c.at(240);
    lctest::dirEntry(root, 64, "22B39570000", 0x20, 5);
    lctest::le32(root, 64 + 28, kFileBytes);
    std::string& datalog = c.at(248);
    lctest::dirEntry(datalog, 96, "STR     EDF", 0x20, 7);
    lctest::le32(datalog, 96 + 28, 100);
    std::string& fat = c.at(40);
    if (fat_of_file) {
        lctest::le32(fat, 5 * 4, 6);
        lctest::le32(fat, 6 * 4, 0x0FFFFFFF);
    }
    lctest::le32(fat, 7 * 4, 0x0FFFFFFF);
    return c;
}

std::string fileBytes(size_t n, char seed) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; i++) s[i] = static_cast<char>(seed + i % 97);
    return s;
}

std::vector<LearnedFile> files() {
    return {{"22B39570.000", fileBytes(kFileBytes, 'a')}, {"DATALOG/STR.edf", fileBytes(100, 'K')},
            {"DATALOG/NOTHERE.TXT", "x"}};
}

/// The card as the rebuild sees it once every record is applied in sequence
/// order: the last record at each LBA.
// The card as the rebuild sees it: as the component does, a card read starts
// the image over at its sequence, its sectors the bottom layer, and only the
// records from there on lie over it.
std::map<uint32_t, std::string> applied(const Recorded& r) {
    std::vector<Fed> fed = r.fed;
    std::stable_sort(fed.begin(), fed.end(), [](const Fed& a, const Fed& b) { return a.seq < b.seq; });
    std::map<uint32_t, std::string> card;
    uint64_t from = 0;
    if (!r.reads.empty()) {
        const auto& last = r.reads.back();
        for (const auto& [lba, data] : last.read.sectors) card[lba] = data;
        from = last.seq;
    }
    for (const auto& f : fed)
        if (f.seq >= from) card[f.lba] = f.data;
    return card;
}

}  // namespace

TEST(LearnedFiles, TheBlobRoundTripsAndRefusesAPathOffTheCard) {
    const auto blob = encodeLearnedFiles(files());
    std::string why;
    const auto back = decodeLearnedFiles(blob, &why);
    ASSERT_TRUE(back) << why;
    ASSERT_EQ(back->size(), 3u);
    EXPECT_EQ((*back)[1].path, "DATALOG/STR.edf");
    EXPECT_EQ((*back)[0].bytes, fileBytes(kFileBytes, 'a'));
    EXPECT_FALSE(decodeLearnedFiles(encodeLearnedFiles({{"../evil", "x"}}), &why));
    EXPECT_FALSE(decodeLearnedFiles(encodeLearnedFiles({{"batches/learned.cbl1", "x"}}), &why));
    EXPECT_FALSE(decodeLearnedFiles(blob.substr(0, blob.size() - 3), &why));
    EXPECT_FALSE(decodeLearnedFiles("CBL1", &why));
}

TEST(LearnedFiles, EachFileGoesToTheSectorsItsEntryAndChainName) {
    const auto c = cardWithFiles();
    const auto d = decodeLearnedCard(c.cbl1(), nullptr);
    ASSERT_TRUE(d);
    const auto seed = seedLearnedFiles(*d, files());
    EXPECT_EQ(seed.files, 2);
    ASSERT_EQ(seed.skipped.size(), 1u);   // not in the learned folders
    EXPECT_NE(seed.skipped[0].find("NOTHERE"), std::string::npos);
    ASSERT_EQ(seed.sectors.size(), 11u);   // 10 for the 5,000 bytes, 1 for STR.EDF
    const std::vector<uint32_t> want = {264, 265, 266, 267, 268, 269, 270, 271, 272, 273, 280};
    for (size_t i = 0; i < want.size(); i++) EXPECT_EQ(seed.sectors[i].first, want[i]) << i;
    const auto content = fileBytes(kFileBytes, 'a');
    EXPECT_EQ(seed.sectors[0].second, content.substr(0, kSectorSize));
    // The last sector: the file's last 392 bytes, then zeros.
    EXPECT_EQ(seed.sectors[9].second.substr(0, 392), content.substr(9 * kSectorSize));
    EXPECT_EQ(seed.sectors[9].second.substr(392), std::string(kSectorSize - 392, '\0'));
}

TEST(LearnedFiles, AFileWhoseChainIsNotInTheLearnIsLeftOut) {
    const auto c = cardWithFiles(/*fat_of_file=*/false);   // cluster 5's FAT entry is free
    const auto seed = seedLearnedFiles(*decodeLearnedCard(c.cbl1(), nullptr), files());
    EXPECT_EQ(seed.files, 1);   // STR.EDF only
    EXPECT_EQ(seed.sectors.size(), 1u);
}

TEST(LearnedFiles, AFileWrittenBeforeCaptureIsWholeAndACapturedWriteWins) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c = cardWithFiles();
    // The card read first; tonight's capture after it: one sector of the file
    // rewritten (an append landing in its last cluster), nothing of the rest,
    // which was written before the bridge.
    ASSERT_TRUE(giveBridgeLearned(store.batchesDir(kSender), c.cbl1(),
                                  learnedSummary(*decodeLearnedCard(c.cbl1(), nullptr)), nullptr));
    writeFile(fs::path(store.batchesDir(kSender)) / kBridgeLearnedFiles, encodeLearnedFiles(files()));
    bank(store, kSender, batch(kSession1 + 1, {266}));

    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    const auto r = w.step();
    EXPECT_EQ(w.learned().state, "fed");
    EXPECT_EQ(w.learned().files, 2);
    EXPECT_EQ(w.learned().file_sectors, 11);
    EXPECT_EQ(r.learned_fed, static_cast<int>(c.sectors.size()) + 11);
    EXPECT_EQ(r.records_fed, 1);

    // The learned files' sectors go with the read, after the card's own, at
    // its place: just before the capture.
    ASSERT_EQ(rec->reads.size(), 1u);
    EXPECT_EQ(rec->reads[0].seq, kSession1 + 1);
    EXPECT_EQ(rec->reads[0].records_before, 0u);
    EXPECT_EQ(rec->reads[0].read.sectors.size(), c.sectors.size() + 11);
    // The file is whole on the card the rebuild sees, and the captured write
    // after the read outranks the read's sector at 266.
    const auto card = applied(*rec);
    const auto content = fileBytes(kFileBytes, 'a');
    for (uint32_t lba = 264; lba <= 273; lba++) ASSERT_TRUE(card.count(lba)) << lba;
    EXPECT_EQ(card.at(264), content.substr(0, kSectorSize));
    EXPECT_EQ(card.at(266), sector(266, kSession1 + 1));
    EXPECT_EQ(card.at(267), content.substr(3 * kSectorSize, kSectorSize));
}

TEST(LearnedFiles, TheServiceKeepsTheFilesWithTheLearnAndSaysWhatItPlaces) {
    TempDir t;
    auto rec = std::make_shared<Recorded>();
    SleepBridgeService svc({t.path.string(), kDefaultPort, 0.01}, recorder(rec));
    bank(svc.store(), kSender, run(kSession1 + 1, 1, 300));
    const auto c = cardWithFiles();
    const auto a = svc.learnCard(c.cbl1(), "22B39570-20261108.cpapcard", encodeLearnedFiles(files()));
    ASSERT_EQ(a.status, 201) << a.body.toStyledString();
    EXPECT_EQ(a.body["files"]["kept"].asInt(), 3);
    EXPECT_EQ(a.body["files"]["placed"].asInt(), 2);
    EXPECT_EQ(a.body["files"]["sectors"].asInt(), 11);
    EXPECT_TRUE(fs::exists(t.path / kLearnedDir / kLearnedFilesFile));
    EXPECT_TRUE(fs::exists(fs::path(svc.store().batchesDir(kSender)) / kBridgeLearnedFiles));
    // A learn without files drops the bridge's earlier ones.
    ASSERT_EQ(svc.learnCard(c.cbl1(), "card.cpapcard").status, 201);
    EXPECT_FALSE(fs::exists(fs::path(svc.store().batchesDir(kSender)) / kBridgeLearnedFiles));
    // A blob that is not one refuses the learn.
    EXPECT_EQ(svc.learnCard(c.cbl1(), "card.cpapcard", "CBF1junk").status, 400);
}

// ── platform SDD-074: a bridge remembers every card it has seen ───────────

namespace {

// The test card's read, named as another card would be: its own volume
// serial in the summary the bridge keeps it under.
Json::Value summaryWithVolume(const lctest::Card& c, const std::string& volume) {
    Json::Value s = learnedSummary(*decodeLearnedCard(c.cbl1(), nullptr));
    s["volume_serial"] = volume;
    return s;
}

}  // namespace

TEST(CardRegistry, AReadOfAnotherCardKeepsTheFirstCardsReadForThatCard) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c   = lctest::card();
    const auto dir = store.batchesDir(kSender);
    bank(store, kSender, run(kSession1 + 1, 2, 300));
    ASSERT_TRUE(giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "65971B0A"), nullptr));
    bank(store, kSender, run(kSession1 + 3, 2, 302));
    ASSERT_TRUE(giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "8D881D37"), nullptr));

    const auto kept = keptReads(dir);
    ASSERT_EQ(kept.size(), 2u) << "one read per card";
    EXPECT_EQ(kept[0].key.substr(kept[0].key.size() - 8), "65971B0A") << "in stream order";
    EXPECT_FALSE(kept[0].newest);
    EXPECT_EQ(kept[1].key.substr(kept[1].key.size() - 8), "8D881D37");
    EXPECT_TRUE(kept[1].newest);
    EXPECT_TRUE(fs::exists(fs::path(dir) / kBridgeLearnedArchive / (kept[0].key + ".cbl1")));

    // A newer read of the same card replaces it; the other card's stays.
    bank(store, kSender, run(kSession1 + 5, 1, 304));
    ASSERT_TRUE(giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "8D881D37"), nullptr));
    const auto again = keptReads(dir);
    ASSERT_EQ(again.size(), 2u);
    EXPECT_EQ(again[1].meta[kLearnedAfterSeq].asInt64(), static_cast<int64_t>(kSession1 + 5));
}

TEST(CardRegistry, TheWorkerHandsEveryKeptReadOverAtItsOwnPlace) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c   = lctest::card();
    const auto dir = store.batchesDir(kSender);
    bank(store, kSender, run(kSession1 + 1, 2, 300));
    giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "65971B0A"), nullptr);   // after +2
    bank(store, kSender, run(kSession1 + 3, 2, 302));
    giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "8D881D37"), nullptr);   // after +4
    bank(store, kSender, run(kSession1 + 5, 2, 304));

    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    w.step();
    ASSERT_EQ(rec->reads.size(), 2u);
    EXPECT_EQ(rec->reads[0].seq, kSession1 + 3);
    EXPECT_EQ(rec->reads[0].records_before, 2u);
    EXPECT_EQ(rec->reads[1].seq, kSession1 + 5);
    EXPECT_EQ(rec->reads[1].records_before, 4u);
    EXPECT_EQ(w.learned().state, "fed") << "the status follows the newest read";
}

TEST(CardRegistry, AForgottenCardIsForgottenAtItsPlaceAndItsReadGoes) {
    TempDir t;
    BatchStore store(t.path.string());
    const auto c   = lctest::card();
    const auto dir = store.batchesDir(kSender);
    bank(store, kSender, run(kSession1 + 1, 2, 300));
    giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "65971B0A"), nullptr);
    bank(store, kSender, run(kSession1 + 3, 2, 302));
    giveBridgeLearned(dir, c.cbl1(), summaryWithVolume(c, "8D881D37"), nullptr);
    const std::string key = keptReads(dir)[0].key;

    // The Forget button: kept at the bridge's mark, the card's read dropped.
    Json::Value list(Json::arrayValue);
    Json::Value e(Json::objectValue);
    e["key"]       = key;
    e["after_seq"] = static_cast<Json::Int64>(kSession1 + 4);
    list.append(e);
    writeFile(fs::path(dir) / kForgottenFile, Json::writeString(Json::StreamWriterBuilder(), list));
    EXPECT_TRUE(forgetKeptRead(dir, key));
    EXPECT_FALSE(forgetKeptRead(dir, key)) << "already gone";
    ASSERT_EQ(keptReads(dir).size(), 1u);
    bank(store, kSender, run(kSession1 + 5, 2, 304));

    auto rec = std::make_shared<Recorded>();
    RebuildWorker w(store, kSender, recorder(rec));
    w.step();
    ASSERT_EQ(rec->forgets.size(), 1u);
    EXPECT_EQ(rec->forgets[0].records_before, 4u) << "at its place, not after the whole replay";
    EXPECT_EQ(rec->forgets[0].volume, "65971B0A");
    EXPECT_EQ(rec->reads.size(), 1u) << "only the other card's read is left";
}

TEST(CardRegistry, ACardKeyIsReadBackOnlyWhenWhole) {
    uint32_t spc = 0, data = 0;
    std::string vol;
    ASSERT_TRUE(parseCardKey("8-23184-8D881D37", spc, data, vol));
    EXPECT_EQ(spc, 8u);
    EXPECT_EQ(data, 23184u);
    EXPECT_EQ(vol, "8D881D37");
    EXPECT_FALSE(parseCardKey("8-23184", spc, data, vol));
    EXPECT_FALSE(parseCardKey("8-23184-XYZ", spc, data, vol));
    EXPECT_FALSE(parseCardKey("../8-1-8D881D37", spc, data, vol));
    EXPECT_FALSE(parseCardKey("0-1-8D881D37", spc, data, vol));
}
