// The diagnostics file: what a bridge said is kept as a series, a day at a
// time, and handed over as one zip with the batches as addresses. The
// batches themselves go in only when asked for.

#include "SleepBridgeTestUtil.h"

#include "sleepbridge/Conversation.h"
#include "sleepbridge/Diagnostics.h"
#include "sleepbridge/SleepBridgeService.h"

#include "miniz.h"

#include <gtest/gtest.h>

#include <map>
#include <sstream>

using namespace sbtest;

namespace {

const std::string kSender = "TAP-S3-00000123";
const std::time_t kDay1   = 1796515200;   // 2026-12-06 00:00:00 UTC

Json::Value parse(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::istringstream ss(s);
    Json::parseFromStream(rb, ss, &v, nullptr);
    return v;
}

std::vector<Json::Value> lines(const std::string& text) {
    std::vector<Json::Value> out;
    std::istringstream ss(text);
    for (std::string l; std::getline(ss, l);)
        if (!l.empty()) out.push_back(parse(l));
    return out;
}

/// Every entry of a zip, by name.
std::map<std::string, std::string> unzip(const std::string& path) {
    std::map<std::string, std::string> out;
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, path.c_str(), 0)) return out;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
        size_t n = 0;
        void*  p = mz_zip_reader_extract_to_heap(&zip, i, &n, 0);
        out[st.m_filename] = p ? std::string(static_cast<const char*>(p), n) : std::string();
        mz_free(p);
    }
    mz_zip_reader_end(&zip);
    return out;
}

Json::Value state(int overflows) {
    Json::Value s(Json::objectValue);
    s["fw_version"]         = "1.0.4";
    s["overflows_in_write"] = overflows;
    return s;
}

}  // namespace

TEST(SleepBridgeDiagnostics, ADayIsItsDateInUtc) {
    EXPECT_EQ(diagDay(kDay1), "20261206");
    EXPECT_EQ(diagDay(kDay1 - 1), "20261205");
    EXPECT_EQ(diagDay(kDay1 + 86399), "20261206");
}

TEST(SleepBridgeDiagnostics, EachThingHeardIsALineInItsDaysFile) {
    TempDir t;
    StateLog log;
    const std::string dir = (t.path / "batches").string();
    EXPECT_TRUE(log.note(dir, "hello", state(0), kDay1 + 10));
    EXPECT_TRUE(log.note(dir, "state", state(3), kDay1 + 40));
    EXPECT_TRUE(log.note(dir, "state", state(7), kDay1 + 86400 + 5));

    const auto d1 = lines(slurp(fs::path(dir) / "diag" / "states-20261206.jsonl"));
    ASSERT_EQ(d1.size(), 2u);
    EXPECT_EQ(d1[0]["t"].asString(), "hello");
    EXPECT_EQ(d1[0]["at"].asInt64(), kDay1 + 10);
    EXPECT_EQ(d1[1]["t"].asString(), "state");
    EXPECT_EQ(d1[1]["body"]["overflows_in_write"].asInt(), 3);
    const auto d2 = lines(slurp(fs::path(dir) / "diag" / "states-20261207.jsonl"));
    ASSERT_EQ(d2.size(), 1u);
    EXPECT_EQ(d2[0]["body"]["overflows_in_write"].asInt(), 7);
}

TEST(SleepBridgeDiagnostics, DaysPastTheKeepGoWhenANewDayStarts) {
    TempDir t;
    StateLog log(3);
    const std::string dir = (t.path / "batches").string();
    for (int d = 0; d < 5; d++) log.note(dir, "state", state(d), kDay1 + d * 86400);
    const auto kept = filesIn(fs::path(dir) / "diag", ".jsonl");
    EXPECT_EQ(kept.size(), 3u);
    EXPECT_FALSE(fs::exists(fs::path(dir) / "diag" / "states-20261206.jsonl"));
    EXPECT_FALSE(fs::exists(fs::path(dir) / "diag" / "states-20261207.jsonl"));
    EXPECT_TRUE(fs::exists(fs::path(dir) / "diag" / "states-20261210.jsonl"));

    // A recorder started later (a restart) prunes the same way.
    StateLog again(3);
    again.note(dir, "state", state(9), kDay1 + 5 * 86400);
    EXPECT_EQ(filesIn(fs::path(dir) / "diag", ".jsonl").size(), 3u);
    EXPECT_FALSE(fs::exists(fs::path(dir) / "diag" / "states-20261208.jsonl"));
}

TEST(SleepBridgeDiagnostics, ABatchIsOutlinedAsRunsOfAddresses) {
    // 100..103, then 500, then 501..502: three runs, no contents.
    const std::string b = batch(40, {100, 101, 102, 103, 500, 900, 901});
    std::string why;
    const Json::Value v = batchOutline(b, &why);
    ASSERT_TRUE(v.isObject()) << why;
    EXPECT_EQ(v["kind"].asString(), "writes");
    EXPECT_EQ(v["first"].asUInt64(), 40u);
    EXPECT_EQ(v["n"].asUInt64(), 7u);
    ASSERT_EQ(v["runs"].size(), 3u);
    EXPECT_EQ(v["runs"][0][0].asUInt(), 100u);
    EXPECT_EQ(v["runs"][0][1].asUInt(), 4u);
    EXPECT_EQ(v["runs"][1][0].asUInt(), 500u);
    EXPECT_EQ(v["runs"][1][1].asUInt(), 1u);
    EXPECT_EQ(v["runs"][2][0].asUInt(), 900u);
    EXPECT_EQ(v["runs"][2][1].asUInt(), 2u);

    EXPECT_EQ(batchOutline(batch(0, {7, 8}, true), &why)["kind"].asString(), "reads");
    EXPECT_FALSE(batchOutline(heartbeat(), &why).isObject());
    EXPECT_FALSE(batchOutline("not a batch", &why).isObject());
    EXPECT_FALSE(why.empty());
}

TEST(SleepBridgeDiagnostics, TheFileCarriesTheSeriesAndTheBatchesAsAddressesOnly) {
    TempDir t;
    BatchStore store(t.path.string());
    const std::string a = run(0, 4, 100), b = run(4, 3, 2000);
    ASSERT_EQ(store.handle(kSender, "m", u8(a), a.size()).status, 200);
    ASSERT_EQ(store.handle(kSender, "m", u8(b), b.size()).status, 200);
    const std::string card = cardStatement(kCard);
    ASSERT_EQ(store.handle(kSender, "m", u8(card), card.size()).status, 200);
    const std::string dir = store.batchesDir(kSender);
    const std::time_t now = std::time(nullptr);
    StateLog log;
    log.note(dir, "hello", state(0), now - 60);
    log.note(dir, "state", state(5), now - 30);

    const fs::path applog = t.path / "app.log";
    std::ofstream(applog, std::ios::binary) << "first line\nsecond line\n";

    DiagRequest rq;
    rq.sender      = kSender;
    rq.batches_dir = dir;
    rq.app_version = "9.9.9";
    rq.app_log     = applog.string();
    rq.now         = now;
    rq.bridge["sender"] = kSender;
    const DiagFile f = writeDiagnostics(rq);
    ASSERT_TRUE(f.ok) << f.error;
    EXPECT_EQ(f.batches, 2);
    EXPECT_EQ(f.name.rfind("sleepbridge-diagnostics-" + kSender + "-", 0), 0u);
    EXPECT_EQ(fs::path(f.path).extension(), ".zip");

    const auto z = unzip(f.path);
    ASSERT_TRUE(z.count("README.txt"));
    EXPECT_NE(z.at("README.txt").find("no therapy data"), std::string::npos);
    const Json::Value bridge = parse(z.at("bridge.json"));
    EXPECT_EQ(bridge["hms_cpap"].asString(), "9.9.9");
    EXPECT_EQ(bridge["bridge"]["sender"].asString(), kSender);
    EXPECT_FALSE(bridge["sectors"].asBool());

    const auto bl = lines(z.at("batches.jsonl"));
    ASSERT_EQ(bl.size(), 2u);
    EXPECT_EQ(bl[0]["file"].asString(), "0-3.cys");
    EXPECT_EQ(bl[0]["runs"][0][0].asUInt(), 100u);
    EXPECT_EQ(bl[0]["runs"][0][1].asUInt(), 4u);
    EXPECT_GT(bl[0]["at_ms"].asInt64(), (static_cast<int64_t>(now) - 120) * 1000);
    EXPECT_EQ(bl[1]["first"].asUInt64(), 4u);
    EXPECT_EQ(bl[1]["runs"][0][0].asUInt(), 2000u);

    size_t states = 0, cards = 0;
    for (const auto& [name, text] : z) {
        if (name.rfind("states/", 0) == 0) states += lines(text).size();
        if (name.rfind("cards/", 0) == 0) ++cards;
        EXPECT_NE(name.rfind("sectors/", 0), 0u) << name;       // never unasked
        EXPECT_EQ(text.find(sector(100, 0)), std::string::npos) << name;   // no contents
    }
    EXPECT_EQ(states, 2u);
    EXPECT_EQ(cards, 1u);
    EXPECT_TRUE(z.count("cursor.json"));
    EXPECT_EQ(z.at("hms-cpap.log"), "first line\nsecond line\n");
}

TEST(SleepBridgeDiagnostics, TheBatchesThemselvesGoInOnlyWhenAskedFor) {
    TempDir t;
    BatchStore store(t.path.string());
    const std::string a = run(0, 4, 100);
    ASSERT_EQ(store.handle(kSender, "m", u8(a), a.size()).status, 200);
    DiagRequest rq;
    rq.sender      = kSender;
    rq.batches_dir = store.batchesDir(kSender);
    rq.now         = std::time(nullptr);
    rq.sectors     = true;
    const DiagFile f = writeDiagnostics(rq);
    ASSERT_TRUE(f.ok) << f.error;
    const auto z = unzip(f.path);
    ASSERT_TRUE(z.count("sectors/0-3.cys"));
    EXPECT_EQ(z.at("sectors/0-3.cys"), a);
    EXPECT_NE(z.at("README.txt").find("THERAPY DATA"), std::string::npos);

    // One file is kept: the next one replaces it.
    rq.sectors = false;
    rq.now += 1;
    const DiagFile g = writeDiagnostics(rq);
    ASSERT_TRUE(g.ok);
    EXPECT_FALSE(fs::exists(f.path));
    EXPECT_TRUE(fs::exists(g.path));
}

TEST(SleepBridgeDiagnostics, OnlyTheBatchesOfTheDaysAskedForAreListed) {
    TempDir t;
    BatchStore store(t.path.string());
    const std::string a = run(0, 4, 100), b = run(4, 4, 300);
    ASSERT_EQ(store.handle(kSender, "m", u8(a), a.size()).status, 200);
    ASSERT_EQ(store.handle(kSender, "m", u8(b), b.size()).status, 200);
    const fs::path dir = store.batchesDir(kSender);
    fs::last_write_time(dir / "0-3.cys", fs::file_time_type::clock::now() - std::chrono::hours(72));
    DiagRequest rq;
    rq.sender      = kSender;
    rq.batches_dir = dir.string();
    rq.now         = std::time(nullptr);
    rq.days        = 2;
    const DiagFile f = writeDiagnostics(rq);
    ASSERT_TRUE(f.ok) << f.error;
    const auto bl = lines(unzip(f.path).at("batches.jsonl"));
    ASSERT_EQ(bl.size(), 1u);
    EXPECT_EQ(bl[0]["file"].asString(), "4-7.cys");
}

TEST(SleepBridgeDiagnostics, TheServiceRecordsABridgeFromItsHello) {
    TempDir t;
    SleepBridgeService::Options opt;
    opt.root        = t.path.string();
    opt.quiet_s     = 0.01;
    opt.app_version = "9.9.9";
    SleepBridgeService svc(opt, fakeFactory(std::make_shared<FakeLog>()));

    // A bridge never seen has no file.
    EXPECT_FALSE(svc.diagnostics(kSender).ok);
    EXPECT_FALSE(svc.diagnostics("../etc").ok);

    auto c = svc.open({kSender, "prisma", "A1B2C3D4E5F6"});
    svc.apply(kSender, c->onText(R"({"t":"hello","state":{"fw_version":"1.0.4","overflows_in_write":0}})"));
    svc.apply(kSender, c->onText(R"({"t":"state","state":{"fw_version":"1.0.4","overflows_in_write":12}})"));
    // A test hello is not the bridge's session: nothing of it is kept.
    auto p = svc.open({kSender, "prisma", "A1B2C3D4E5F6"});
    svc.apply(kSender, p->onText(R"({"t":"hello","state":{"probe":true}})"));
    svc.closed(*c);

    const DiagFile f = svc.diagnostics(kSender);
    ASSERT_TRUE(f.ok) << f.error;
    const auto z = unzip(f.path);
    std::vector<Json::Value> all;
    for (const auto& [name, text] : z)
        if (name.rfind("states/", 0) == 0)
            for (const auto& l : lines(text)) all.push_back(l);
    ASSERT_EQ(all.size(), 3u);
    EXPECT_EQ(all[0]["t"].asString(), "hello");
    EXPECT_EQ(all[1]["t"].asString(), "state");
    EXPECT_EQ(all[1]["body"]["overflows_in_write"].asInt(), 12);
    EXPECT_EQ(all[2]["t"].asString(), "closed");
    const Json::Value bridge = parse(z.at("bridge.json"));
    EXPECT_EQ(bridge["hms_cpap"].asString(), "9.9.9");
    EXPECT_EQ(bridge["bridge"]["state"]["overflows_in_write"].asInt(), 12);
}
