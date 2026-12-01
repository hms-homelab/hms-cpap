// SDD-085: a prisma read over Bluetooth, through a fake transport and a
// synthetic machine (tests/clients/PrismaTestMachine.h): pairing with the
// code and the reader's own key, the reconnect without a code, the pairing
// gone, the live line and a therapy run becoming a summary-only night, the
// after-night read stored raw, and forgetting.

#include "PrismaTestMachine.h"
#include "clients/PrismaBleReader.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

using namespace hms_cpap;
namespace fs = std::filesystem;
using prismatest::Transport;

namespace {

constexpr long long kT0 = 1893499200;   // 2030-01-01 12:00 UTC, made up

class PrismaReader : public ::testing::Test {
protected:
    fs::path dir_;
    std::shared_ptr<Transport> t_ = std::make_shared<Transport>();
    std::shared_ptr<std::atomic<long long>> clock_ = std::make_shared<std::atomic<long long>>(kT0);

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("prisma_reader_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    std::unique_ptr<PrismaBleReader> reader() {
        PrismaTimeouts to;
        to.scan_ms = 50;
        to.pair_ms = 1000;
        to.machine_ms = 1000;
        to.code_ms = 3000;
        to.answer_ms = 1000;
        to.bundle_ms = 2000;
        to.reconnect_ms = 50;
        to.not_found_ms = 50;
        auto r = std::make_unique<PrismaBleReader>(dir_.string(), "", t_, to);
        auto c = clock_;
        r->setClock([c] { return c->load(); });
        return r;
    }

    static bool waitFor(const std::function<bool()>& ok, int ms = 4000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            if (ok()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return ok();
    }

    static bool settled(PrismaBleReader::PairState s) {
        using S = PrismaBleReader::PairState;
        return s != S::Idle && s != S::Scanning && s != S::Bonding && s != S::Connecting && s != S::NeedCode &&
               s != S::Registering;
    }

    void pairOk(PrismaBleReader& r) {
        ASSERT_TRUE(r.pairStart());
        ASSERT_TRUE(waitFor([&] { return r.pairStatus().state == PrismaBleReader::PairState::NeedCode; }));
        ASSERT_TRUE(r.pairCode(t_->machine->code));
        ASSERT_TRUE(waitFor([&] { return settled(r.pairStatus().state); }));
        ASSERT_EQ(r.pairStatus().state, PrismaBleReader::PairState::Paired) << r.pairStatus().error;
        ASSERT_TRUE(waitFor([&] { return !r.pairing(); }));
    }

    static bool connected(const PrismaBleReader& r) {
        return r.linkStatus().state == PrismaBleReader::LinkState::Connected;
    }

    int count(const std::string& name) const { return t_->machine->count(name); }
};

}  // namespace

TEST_F(PrismaReader, PairsWithTheCodeAndKeepsItsOwnKey) {
    auto r = reader();
    EXPECT_FALSE(r->paired());
    pairOk(*r);
    EXPECT_TRUE(r->paired());
    // Amendment A: the OS bond is made inside the link that carries the code,
    // never as a step of its own.
    EXPECT_EQ(t_->bonds_in_link, 1);
    EXPECT_EQ(t_->pair_calls, 0);
    const auto p = r->pairedMachine();
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p->address, t_->device.address);
    EXPECT_EQ(p->serial, "00000001");
    // The key the machine registered is the one kept.
    const auto key = prisma::PrismaKey::fromPem(p->key_pem);
    ASSERT_TRUE(key.has_value());
    EXPECT_EQ(t_->machine->registered_key, key->publicDer());
    EXPECT_EQ(r->store().load().machines["00000001"].firmware, "9.99.0001");
#ifndef _WIN32
    const auto perms = fs::status(r->store().jsonPath()).permissions();
    EXPECT_EQ(perms & (fs::perms::group_all | fs::perms::others_all), fs::perms::none);
#endif
    EXPECT_EQ(count("app_passkey_set"), 1);
}

TEST_F(PrismaReader, ABondMadeOnALinkOfItsOwnIsNotUsed) {
    // What failed on Windows: a bond made first and the link closed; the
    // machine had dropped it. The pairing never goes that way.
    auto r = reader();
    pairOk(*r);
    EXPECT_EQ(t_->pair_calls, 0);
    EXPECT_GT(t_->last_options.bond_in_link_ms, 0);   // the pairing link asked for it
    // The reconnect, on the bond, asks for no bond in its link.
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    EXPECT_EQ(t_->last_options.bond_in_link_ms, 0);
    EXPECT_EQ(t_->bonds_in_link, 1);
    r->stop();
}

TEST_F(PrismaReader, AnOldBondTheMachineDroppedIsReplacedInTheLink) {
    // Windows Settings (or an earlier pair()) left a bond the machine dropped.
    t_->os_bond = true;
    t_->machine->link_bond = false;
    auto r = reader();
    pairOk(*r);
    EXPECT_EQ(t_->unpair_calls, 1);
    EXPECT_EQ(t_->bonds_in_link, 1);
}

TEST_F(PrismaReader, AWrongCodeIsRefused) {
    auto r = reader();
    ASSERT_TRUE(r->pairStart());
    ASSERT_TRUE(waitFor([&] { return r->pairStatus().state == PrismaBleReader::PairState::NeedCode; }));
    EXPECT_FALSE(r->pairCode("12"));
    ASSERT_TRUE(r->pairCode("0000"));
    ASSERT_TRUE(waitFor([&] { return settled(r->pairStatus().state); }));
    EXPECT_EQ(r->pairStatus().state, PrismaBleReader::PairState::CodeRefused);
    EXPECT_FALSE(r->paired());
}

TEST_F(PrismaReader, NoCodeTypedInTimeTimesOut) {
    PrismaTimeouts to;
    to.scan_ms = 50;
    to.machine_ms = 500;
    to.code_ms = 300;
    to.answer_ms = 500;
    PrismaBleReader r(dir_.string(), "", t_, to);
    ASSERT_TRUE(r.pairStart());
    ASSERT_TRUE(waitFor([&] { return settled(r.pairStatus().state); }));
    EXPECT_EQ(r.pairStatus().state, PrismaBleReader::PairState::TimedOut);
}

TEST_F(PrismaReader, CancelStopsThePairing) {
    auto r = reader();
    ASSERT_TRUE(r->pairStart());
    ASSERT_TRUE(waitFor([&] { return r->pairStatus().state == PrismaBleReader::PairState::NeedCode; }));
    r->pairCancel();
    ASSERT_TRUE(waitFor([&] { return settled(r->pairStatus().state); }));
    EXPECT_EQ(r->pairStatus().state, PrismaBleReader::PairState::Cancelled);
    EXPECT_FALSE(r->paired());
}

TEST_F(PrismaReader, NothingAdvertisingIsNotFound) {
    t_->advertising = false;
    auto r = reader();
    ASSERT_TRUE(r->pairStart());
    ASSERT_TRUE(waitFor([&] { return settled(r->pairStatus().state); }));
    EXPECT_EQ(r->pairStatus().state, PrismaBleReader::PairState::NotFound);
}

TEST_F(PrismaReader, ReconnectSendsTheSameKeyWithoutACode) {
    auto r = reader();
    pairOk(*r);
    const auto key_before = t_->machine->registered_key;
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    EXPECT_EQ(count("app_passkey_set"), 1);       // only at pairing
    EXPECT_EQ(count("app_public_key_set"), 2);    // pairing, then this link
    EXPECT_EQ(t_->machine->registered_key, key_before);
    EXPECT_EQ(t_->machine->bad_signatures, 0);
    EXPECT_EQ(t_->machine->unsigned_requests, 0);
    // The link carries both pairs.
    EXPECT_TRUE(t_->last_spec.hasSide());
    r->stop();
}

TEST_F(PrismaReader, PairingRegistersTheModelAndArticleNumberItsTypesName) {
    auto r = reader();
    pairOk(*r);
    const auto m = r->store().load().machines["00000001"];
    EXPECT_EQ(m.device_type, "146");
    EXPECT_EQ(m.extended_type, "3");
    EXPECT_EQ(m.model_name, "prisma SMART max");
    EXPECT_EQ(m.product_code, "WM090TD");
}

TEST_F(PrismaReader, AMachinePairedBeforeItsModelWasReadIsNamedOnItsNextLink) {
    auto r = reader();
    pairOk(*r);
    // As a store written before this release left it: no model.
    auto st = r->store().load();
    st.machines["00000001"].model_name.clear();
    st.machines["00000001"].product_code.clear();
    st.machines["00000001"].extended_type.clear();
    ASSERT_TRUE(r->store().save(st));
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    ASSERT_TRUE(waitFor([&] { return !r->store().load().machines["00000001"].model_name.empty(); }));
    const auto m = r->store().load().machines["00000001"];
    EXPECT_EQ(m.model_name, "prisma SMART max");
    EXPECT_EQ(m.product_code, "WM090TD");
    EXPECT_EQ(m.extended_type, "3");
    EXPECT_EQ(m.firmware, "9.99.0001") << "the rest of the machine's record kept";
    r->stop();
}

TEST(PrismaStoreIdentity, AnAnswerFillsWhatItNamesAndKeepsTheRest) {
    PrismaStore::State st;
    PrismaStore::noteIdentity(st, prisma::parseIdentity("DT,146;EDT,3"));
    EXPECT_TRUE(st.machines.empty()) << "nothing without a serial";
    PrismaStore::noteIdentity(st, prisma::parseIdentity("DT,146;EDT,3;DSN,00000003"));
    EXPECT_EQ(st.machines["00000003"].model_name, "prisma SMART max");
    // An answer whose types name no model leaves the one it has.
    PrismaStore::noteIdentity(st, prisma::parseIdentity("DSN,00000003"));
    EXPECT_EQ(st.machines["00000003"].model_name, "prisma SMART max");
    EXPECT_EQ(st.machines["00000003"].device_type, "146");
    EXPECT_EQ(st.machines["00000003"].product_code, "WM090TD");
}

TEST(PrismaStoreIdentity, TheModelSurvivesTheFile) {
    const fs::path dir = fs::temp_directory_path() /
                         ("prisma_store_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    PrismaStore store(dir.string());
    PrismaStore::State st;
    PrismaStore::noteIdentity(st, prisma::parseIdentity("DT,146;EDT,3;DSN,00000004"));
    ASSERT_TRUE(store.save(st));
    const auto back = store.load().machines["00000004"];
    EXPECT_EQ(back.extended_type, "3");
    EXPECT_EQ(back.model_name, "prisma SMART max");
    EXPECT_EQ(back.product_code, "WM090TD");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_F(PrismaReader, AKeyRefusedMeansPairAgain) {
    auto r = reader();
    pairOk(*r);
    t_->machine->registered_key = prisma::PrismaKey::generate()->publicDer();
    r->start();
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().state == PrismaBleReader::LinkState::PairAgain; }));
    // It does not keep knocking.
    const int connects = t_->connects;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(t_->connects, connects);
    r->stop();
}

TEST_F(PrismaReader, ACodeAskedAgainMeansPairAgain) {
    auto r = reader();
    pairOk(*r);
    t_->machine->bond_known = false;   // the machine forgot this reader
    r->start();
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().state == PrismaBleReader::LinkState::PairAgain; }));
    EXPECT_EQ(count("app_passkey_set"), 1);   // never typed for the user
    r->stop();
}

TEST_F(PrismaReader, ATherapyRunFeedsTheLiveFiguresAndBecomesASummaryOnlyNight) {
    auto r = reader();
    pairOk(*r);
    std::vector<Json::Value> nights;
    std::mutex nm;
    r->setNightListener([&](const Json::Value& n) {
        std::lock_guard<std::mutex> lk(nm);
        nights.push_back(n);
    });
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    auto& m = *t_->machine;
    m.push("therapy_set", "therapy");
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().therapy == "therapy"; }));
    const char* lines[] = {"ML,1;SSRT,0;SSR,0;LFM,10;TBF,1;BF,12;P,600",
                           "ML,2;SSRT,0;SSR,0;LFM,20;TBF,1;BF,14;P,700",
                           "ML,1;SSRT,0;SSR,0;LFM,30;TBF,1;BF,16;P,800"};
    for (const char* l : lines) {
        clock_->fetch_add(600);
        m.push("onlinevalues_set", l);
    }
    ASSERT_TRUE(waitFor([&] {
        const auto s = r->live()->snapshot();
        return s.streaming && s.pressure_hpa && *s.pressure_hpa == 8.0;
    }));
    const auto live = r->live()->toJson(true);
    EXPECT_TRUE(live["streaming"].asBool());
    EXPECT_EQ(live["mask_level"].asInt(), 1);
    EXPECT_DOUBLE_EQ(live["breath_rate"].asDouble(), 16.0);
    clock_->fetch_add(600);
    m.push("therapy_set", "idle");
    ASSERT_TRUE(waitFor([&] {
        std::lock_guard<std::mutex> lk(nm);
        return !nights.empty();
    }));
    Json::Value n;
    {
        std::lock_guard<std::mutex> lk(nm);
        n = nights.back();
    }
    EXPECT_TRUE(n["summary_only"].asBool());
    EXPECT_FALSE(n["oscar_export"].asBool());
    EXPECT_EQ(n["source"].asString(), "ble-prisma");
    EXPECT_EQ(n["usage_seconds"].asInt64(), 2400);
    EXPECT_DOUBLE_EQ(n["pressure_hpa"]["median"].asDouble(), 7.0);
    EXPECT_DOUBLE_EQ(n["pressure_hpa"]["max"].asDouble(), 8.0);
    EXPECT_DOUBLE_EQ(n["leak"]["max"].asDouble(), 30.0);
    EXPECT_DOUBLE_EQ(n["breath_rate"]["median"].asDouble(), 14.0);
    EXPECT_FALSE(n.isMember("ahi"));
    // Kept on disk, beside the run's raw values.
    EXPECT_EQ(r->store().nights(5).size(), 1u);
    EXPECT_FALSE(r->live()->snapshot().streaming);
    r->stop();
}

TEST_F(PrismaReader, TheAfterNightReadStoresTheAnswersRaw) {
    auto r = reader();
    pairOk(*r);
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    ASSERT_TRUE(r->requestRead("test"));
    ASSERT_TRUE(waitFor([&] { return r->lastRead().has_value(); }));
    const auto lr = *r->lastRead();
    EXPECT_TRUE(lr.ok) << lr.error;
    EXPECT_EQ(lr.files, 5);   // + base_datetime (parser SDD-015 W6)
    const fs::path raw = dir_ / "prisma" / "00000001" / "raw";
    int files = 0;
    bool bundle = false;
    for (const auto& e : fs::directory_iterator(raw)) {
        ++files;
        if (e.path().filename().string().find("sd2cloud_set") != std::string::npos) {
            std::ifstream in(e.path());
            std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            bundle = s.rfind("{\"configuration\"", 0) == 0;
        }
    }
    EXPECT_EQ(files, 5);
    EXPECT_TRUE(bundle);
    const auto st = r->store().load();
    EXPECT_GT(st.machines.at("00000001").last_read_at, 0);
    EXPECT_EQ(st.machines.at("00000001").last_files, 5);
    // Only reads, acks and the pairing steps ever went out.
    for (const auto& name : t_->machine->sent()) EXPECT_TRUE(prisma::allowed(name)) << name;
    r->stop();
}

TEST_F(PrismaReader, AReadWaitsForTherapyToEnd) {
    auto r = reader();
    pairOk(*r);
    t_->machine->therapy = "therapy";
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r) && r->linkStatus().therapy == "therapy"; }));
    ASSERT_TRUE(r->requestRead("test"));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(count("sd2cloud_get"), 0);
    EXPECT_TRUE(r->readPending());
    clock_->fetch_add(60);
    t_->machine->therapy = "idle";
    t_->machine->push("therapy_set", "idle");
    ASSERT_TRUE(waitFor([&] { return r->lastRead().has_value(); }));
    EXPECT_EQ(count("sd2cloud_get"), 1);
    r->stop();
}

// Amendment A: the machine drops Bluetooth in standby soon after a stop, so
// the stop itself asks for the bundle, at once, on the held link.
TEST_F(PrismaReader, TheStopPullsTheBundleAndTheCountersWithNoOneAsking) {
    auto r = reader();
    pairOk(*r);
    // A synthetic day for the night of the run below (wall time = the clock).
    const long long wall = kT0 + 14 * 3600;   // 2030-01-02 02:00
    t_->machine->statistics = R"({"version":"0.0.0","use":{"1":20,"4":22},"days":[{"day":{"5":)" +
                              std::to_string(wall) + R"(,"6":20,"47":20,"50":22,"17":1,"18":0,"10":[1200]}}]})";
    std::vector<Json::Value> nights;
    std::mutex nm;
    r->setNightListener([&](const Json::Value& n) {
        std::lock_guard<std::mutex> lk(nm);
        nights.push_back(n);
    });
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    auto& m = *t_->machine;
    m.push("therapy_set", "therapy");
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().therapy == "therapy"; }));
    EXPECT_EQ(count("sd2cloud_get"), 0);   // never while therapy runs
    clock_->store(wall);
    m.push("onlinevalues_set", "ML,1;SSRT,0;SSR,0;LFM,0;TBF,1;BF,12;P,400");
    clock_->store(wall + 1200);
    m.push("therapy_set", "idle");
    ASSERT_TRUE(waitFor([&] { return r->lastRead().has_value(); }));
    EXPECT_TRUE(r->lastRead()->ok) << r->lastRead()->error;
    EXPECT_FALSE(r->readPending());
    EXPECT_EQ(count("sd2cloud_get"), 1);
    EXPECT_EQ(count("statistic_durations_get"), 1);
    // The bundle first, then the counters.
    const auto sent = m.sent();
    const auto b = std::find(sent.begin(), sent.end(), "sd2cloud_get");
    const auto d = std::find(sent.begin(), sent.end(), "statistic_durations_get");
    EXPECT_LT(b - sent.begin(), d - sent.begin());
    for (const auto& name : sent) EXPECT_TRUE(prisma::allowed(name)) << name;
    // The night carries the machine's day, provisional, and no AHI.
    ASSERT_TRUE(waitFor([&] {
        std::lock_guard<std::mutex> lk(nm);
        return !nights.empty() && nights.back().isMember("machine_statistics");
    }));
    Json::Value n;
    {
        std::lock_guard<std::mutex> lk(nm);
        n = nights.back();
    }
    EXPECT_TRUE(n["machine_statistics"]["provisional"].asBool());
    EXPECT_EQ(n["machine_statistics"]["therapy_minutes"].asInt(), 20);
    EXPECT_EQ(n["machine_statistics"]["powered_minutes"].asInt(), 22);
    EXPECT_FALSE(n.isMember("ahi"));
    EXPECT_FALSE(r->store().statistics("00000001", "2030-01-01").isNull());
    r->stop();
}

TEST_F(PrismaReader, AStopReadLostWithItsLinkIsDoneOnTheNextLink) {
    auto r = reader();
    pairOk(*r);
    auto& m = *t_->machine;
    std::atomic<bool> dropped{false};
    auto t = t_;
    m.on_read = [&dropped, t](const std::string& name) {
        if (name != "sd2cloud_get" || dropped.exchange(true)) return false;
        t->drop();   // the machine went to standby before answering
        return true;
    };
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    m.push("therapy_set", "therapy");
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().therapy == "therapy"; }));
    const int before = t_->connects;
    m.push("therapy_set", "idle");
    ASSERT_TRUE(waitFor([&] { return dropped.load(); }));
    // The next link (the machine woken) reads it, with nobody asking again.
    ASSERT_TRUE(waitFor([&] { return t_->connects > before && r->lastRead().has_value() && r->lastRead()->ok; }));
    EXPECT_EQ(count("sd2cloud_get"), 2);
    EXPECT_FALSE(r->readPending());
    r->stop();
}

// Amendment A: the prisma goes to low power even during therapy. A held link
// holds, but the first links to a sleeping machine are weak or bare.
TEST_F(PrismaReader, AWeakLinkIsMadeAgainUntilAFullOne) {
    auto r = reader();
    pairOk(*r);
    const int before = t_->connects;
    t_->next_mtus = {23, 23, 128};
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    EXPECT_EQ(t_->connects - before, 3);
    r->stop();
}

TEST_F(PrismaReader, AWeakLinkIsTakenAfterAFewTries) {
    auto r = reader();
    pairOk(*r);
    const int before = t_->connects;
    t_->next_mtus = std::vector<uint16_t>(10, 23);
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    EXPECT_EQ(t_->connects - before, 6);   // five refused, the sixth taken
    r->stop();
}

TEST_F(PrismaReader, ALinkWithoutItsCharacteristicsIsTriedAgainSoon) {
    PrismaTimeouts to;
    to.scan_ms = 50;
    to.machine_ms = 1000;
    to.code_ms = 3000;
    to.answer_ms = 1000;
    to.bundle_ms = 2000;
    to.reconnect_ms = 50;
    to.not_found_ms = 60000;   // a failed connect must not wait this long
    PrismaBleReader r(dir_.string(), "", t_, to);
    pairOk(r);
    t_->fail_connects = 2;
    r.start();
    ASSERT_TRUE(waitFor([&] { return connected(r); }));
    EXPECT_EQ(t_->fail_connects, 0);
    r.stop();
}

TEST_F(PrismaReader, AMachineThatDoesNotAdvertiseIsReachedAtItsBondedAddress) {
    auto r = reader();
    pairOk(*r);
    t_->advertising = false;   // low power
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    r->stop();
}

TEST_F(PrismaReader, AStopMissedWhileTheLinkWasDownIsReadAtTheNextIdleLink) {
    auto r = reader();
    pairOk(*r);
    auto& m = *t_->machine;
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    m.therapy = "therapy";
    m.push("therapy_set", "therapy");
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().therapy == "therapy"; }));
    // The link drops during therapy; the next one still finds therapy on.
    int before = t_->connects;
    t_->drop();
    ASSERT_TRUE(waitFor([&] { return t_->connects > before && connected(*r) && r->linkStatus().therapy == "therapy"; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(count("sd2cloud_get"), 0);   // never during therapy
    EXPECT_TRUE(r->readPending());
    // It drops again, the stop happens unheard, the next link finds it idle.
    m.therapy = "idle";
    before = t_->connects;
    t_->drop();
    ASSERT_TRUE(waitFor([&] { return t_->connects > before && r->lastRead().has_value(); }));
    EXPECT_TRUE(r->lastRead()->ok) << r->lastRead()->error;
    EXPECT_EQ(count("sd2cloud_get"), 1);
    EXPECT_EQ(m.bundle_refusals, 0);
    EXPECT_FALSE(r->readPending());
    r->stop();
}

TEST_F(PrismaReader, ABundleRefusedInTherapyIsReadAtTheStopNotBefore) {
    auto r = reader();
    pairOk(*r);
    auto& m = *t_->machine;
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r) && r->linkStatus().therapy == "idle"; }));
    // Therapy started without the reader hearing it: the bundle is refused.
    m.therapy = "therapy";
    ASSERT_TRUE(r->requestRead("test"));
    ASSERT_TRUE(waitFor([&] { return r->lastRead().has_value(); }));
    EXPECT_FALSE(r->lastRead()->ok);
    EXPECT_EQ(r->lastRead()->code, "in_therapy");
    EXPECT_EQ(m.bundle_refusals, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(count("sd2cloud_get"), 1);   // no asking again before the stop
    m.push("therapy_set", "therapy");
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().therapy == "therapy"; }));
    m.therapy = "idle";
    m.push("therapy_set", "idle");
    ASSERT_TRUE(waitFor([&] { return r->lastRead().has_value() && r->lastRead()->ok; }));
    EXPECT_EQ(count("sd2cloud_get"), 2);
    EXPECT_EQ(m.bundle_refusals, 1);
    r->stop();
}

TEST_F(PrismaReader, ALinkThatDropsIsMadeAgain) {
    auto r = reader();
    pairOk(*r);
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    const int before = t_->connects;
    t_->drop();
    ASSERT_TRUE(waitFor([&] { return t_->connects > before && connected(*r); }));
    r->stop();
}

TEST_F(PrismaReader, ForgetLetsGoOfTheBondAndTheKey) {
    auto r = reader();
    pairOk(*r);
    r->start();
    ASSERT_TRUE(waitFor([&] { return connected(*r); }));
    EXPECT_TRUE(r->forget());
    EXPECT_FALSE(r->paired());
    EXPECT_EQ(t_->unpair_calls, 1);
    EXPECT_FALSE(r->pairedMachine().has_value());
    ASSERT_TRUE(waitFor([&] { return r->linkStatus().state == PrismaBleReader::LinkState::Off; }));
    EXPECT_FALSE(r->requestRead("test"));
    r->stop();
}
