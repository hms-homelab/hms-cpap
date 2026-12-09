// SDD-096 D10: the whole copy of STR.edf a Sleep Bridge's rebuild lays its
// captured sectors over: which copy is taken, and that the worker hands it to
// the rebuild once the card has named its machine.

#include "SleepBridgeTestUtil.h"
#include "sleepbridge/RebuildWorker.h"
#include "sleepbridge/StrBase.h"

#include <gtest/gtest.h>

#include <fstream>

using namespace hms_cpap::sleepbridge;
using namespace sbtest;

namespace {

const std::string kSender = "TAP-S3-00000123";

/// An EDF header with a ResMed recording field, and some bytes after it.
std::string strOf(const std::string& serial, std::size_t size = 4096) {
    std::string edf(size, ' ');
    const std::string rec = "Startdate 29-NOV-2025 SRN=" + serial + " MID=36 VID=39";
    edf.replace(0, 1, "0");
    edf.replace(88, rec.size(), rec);
    return edf;
}

void put(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << bytes;
}

/// A rebuilder that only records what it was given as a base.
struct BaseLog {
    std::vector<std::pair<std::string, std::size_t>> given;
};
class BaseRebuilder : public IRebuilder {
public:
    explicit BaseRebuilder(std::shared_ptr<BaseLog> log) : log_(std::move(log)) {}
    void record(uint64_t, uint32_t, const uint8_t*, bool) override {}
    void card(const CardStatement&) override {}
    bool cardRead(uint64_t, const RebuildCardRead&) override { return true; }
    RebuildLook look() override {
        RebuildLook l;
        l.layout_known = true;
        l.geometry     = fakeGeometry("read");
        if (!log_->given.empty()) l.base_merge = "ok";
        return l;
    }
    bool baseFile(const std::string& path, const std::string& bytes) override {
        log_->given.emplace_back(path, bytes.size());
        return true;
    }
private:
    std::shared_ptr<BaseLog> log_;
};

}  // namespace

TEST(SleepBridgeStrBase, TheSerialIsReadFromTheHeaderAndFromTheCard) {
    EXPECT_EQ(strSerial(strOf("23243570851")), "23243570851");
    EXPECT_EQ(strSerial(std::string(4096, ' ')), "");
    EXPECT_EQ(strSerial("short"), "");

    TempDir t;
    EXPECT_EQ(cardSerial(t.path.string()), "") << "a card that has named no machine";
    put(t.path / "Identification.tgt", "#IMF 0001\n\n#SRN 23243570851\n\n#PNA AirSense_10_AutoSet\n");
    EXPECT_EQ(cardSerial(t.path.string()), "23243570851");

    TempDir eleven;
    put(eleven.path / "Identification.json",
        R"({"FlowGenerator":{"IdentificationProfiles":{"Product":{"SerialNumber":"23221234567"}}}})");
    EXPECT_EQ(cardSerial(eleven.path.string()), "23221234567");
}

TEST(SleepBridgeStrBase, TheFirstCopyOfThisMachineIsTaken) {
    TempDir t;
    const fs::path root = t.path / "card", bank = root / "batches", archive = t.path / "archive";
    const auto order = strBaseCandidates(root.string(), bank.string(), archive.string());
    ASSERT_EQ(order.size(), 3u);
    EXPECT_EQ(order[0], (root / "STR.edf").string()) << "the bridge's own, the newest";
    EXPECT_EQ(order[1], (bank / kStrBaseFile).string());
    EXPECT_EQ(order[2], (archive / "STR.edf").string());
    EXPECT_EQ(strBaseCandidates(root.string(), bank.string(), "").size(), 2u) << "no archive, no third";

    // Nothing exists yet.
    std::string why;
    EXPECT_FALSE(findStrBase(order, "23243570851", &why));
    EXPECT_TRUE(why.empty());

    // The archive holds another machine's STR; the copy beside the bank is ours.
    put(archive / "STR.edf", strOf("11111111111"));
    put(bank / kStrBaseFile, strOf("23243570851", 8192));
    const auto b = findStrBase(order, "23243570851", &why);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->path, (bank / kStrBaseFile).string());
    EXPECT_EQ(b->bytes.size(), 8192u);

    // The bridge's own, once it has one, comes first.
    put(root / "STR.edf", strOf("23243570851", 5000));
    EXPECT_EQ(findStrBase(order, "23243570851")->bytes.size(), 5000u);
}

TEST(SleepBridgeStrBase, ACopyOfAnotherMachineOrNoMachineIsNotTaken) {
    TempDir t;
    const fs::path a = t.path / "a.edf", junk = t.path / "junk.edf";
    put(a, strOf("11111111111"));
    put(junk, std::string(4096, 'x'));

    std::string why;
    EXPECT_FALSE(findStrBase({a.string(), junk.string()}, "23243570851", &why));
    EXPECT_NE(why.find("is machine 11111111111's, not 23243570851's"), std::string::npos) << why;
    EXPECT_NE(why.find("is not an STR"), std::string::npos) << why;

    // A card that has not named its machine gets none, whatever exists.
    why.clear();
    EXPECT_FALSE(findStrBase({a.string()}, "", &why));
    EXPECT_NE(why.find("has not named its machine"), std::string::npos) << why;
}

TEST(SleepBridgeStrBase, TheWorkerGivesTheBaseOnceTheCardNamesItsMachine) {
    TempDir t;
    BatchStore store(t.path.string());
    auto log = std::make_shared<BaseLog>();
    RebuildWorker w(store, kSender,
                    [log](const RebuildStart&) { return std::make_unique<BaseRebuilder>(log); });
    const fs::path root = store.cardRoot(kSender), bank = store.batchesDir(kSender);
    put(bank / kStrBaseFile, strOf("23243570851", 6000));

    // The card has not named its machine: nothing is given.
    w.step(/*force=*/true);
    EXPECT_TRUE(log->given.empty());

    // Its identification is on the card now: the copy is given, once.
    put(root / "Identification.tgt", "#SRN 23243570851\n");
    w.step(true);
    ASSERT_EQ(log->given.size(), 1u);
    EXPECT_EQ(log->given[0].first, "STR.edf");
    EXPECT_EQ(log->given[0].second, 6000u);
    w.step(true);
    EXPECT_EQ(log->given.size(), 1u) << "given again";
}
