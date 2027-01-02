// A file that stopped growing: is the night over, or did the link fail? The
// shared answer (links/LinkWatch.h), then each path that feeds it, with its
// link dropped in the middle of a night.

#include "../sleepbridge/SleepBridgeTestUtil.h"

#include "links/LinkWatch.h"
#include "mqtt/LiveState.h"
#include "mule/LivePublisher.h"
#include "mule/MuleService.h"
#include "services/BurstCollectorService.h"
#include "sleepbridge/LiveNight.h"
#include "sleepbridge/SleepBridgeService.h"
#include "utils/StrMaskOff.h"

#include <gtest/gtest.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using namespace hms_cpap;
using links::Fault;
using links::Holds;
using links::LinkWatch;
using links::Quiet;
using links::State;

namespace {

const auto t0   = links::Clock::from_time_t(1793900000);
const auto need = 100s;

struct Dir {
    std::filesystem::path p;
    Dir() {
        static int n = 0;
        p = std::filesystem::temp_directory_path() /
            ("hms_links_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
             std::to_string(n++));
        std::filesystem::create_directories(p);
    }
    ~Dir() {
        std::error_code ec;
        std::filesystem::remove_all(p, ec);
    }
};

/// The process's links, as a start finds them, before and after.
struct LinkPaths : ::testing::Test {
    void SetUp() override { links::watch().reset(); }
    void TearDown() override { links::watch().reset(); }
};

}  // namespace

// ── the answer ───────────────────────────────────────────────────────────────

TEST(LinkWatch, QuietIsTheEndOnlyWhenTheLinkShowsItHeldNothingAfterIt) {
    LinkWatch w;
    const auto judge = [&](auto now) { return w.judge("s", "1", Holds::Stream, t0, now, need); };
    w.up("s", "1", t0 - 1h);
    w.current("s", "1", t0);
    EXPECT_EQ(judge(t0 + 99s), Quiet::Growing);
    EXPECT_EQ(judge(t0 + 130s), Quiet::Unproven) << "nothing heard since: a stall looks like this";
    w.current("s", "1", t0 + 90s);
    EXPECT_EQ(judge(t0 + 130s), Quiet::Unproven) << "heard, but before the quiet time was over";
    w.behind("s", "1", t0 + 120s);
    EXPECT_EQ(judge(t0 + 130s), Quiet::Unproven) << "it still holds something";
    w.current("s", "1", t0 + 130s);
    EXPECT_EQ(judge(t0 + 130s), Quiet::Ended);
}

TEST(LinkWatch, AFaultIsNeverTheEndAndAStreamsQuietStartsAgainWhenItIsBack) {
    LinkWatch w;
    const auto judge = [&](Holds h, auto now) { return w.judge("s", "1", h, t0, now, need); };
    w.up("s", "1", t0 - 1h);
    w.fault("s", "1", Fault::LinkLost, t0 + 20s);
    EXPECT_EQ(judge(Holds::Stream, t0 + 10min), Quiet::Fault);
    w.up("s", "1", t0 + 10min);
    w.current("s", "1", t0 + 10min + 1s);
    EXPECT_EQ(judge(Holds::Stream, t0 + 10min + 1s), Quiet::Unproven) << "it was away for what it missed";
    EXPECT_EQ(judge(Holds::File, t0 + 10min + 1s), Quiet::Ended) << "a file shows what was written meanwhile";
    w.current("s", "1", t0 + 10min + 100s);
    EXPECT_EQ(judge(Holds::Stream, t0 + 10min + 100s), Quiet::Ended);
}

TEST(LinkWatch, EachChangeIsOneEventWithItsReasonAndHowLongItLasted) {
    LinkWatch w;
    std::vector<links::Event> seen;
    w.listen([&](const links::Event& e) { seen.push_back(e); });
    w.current("s", "1", t0);
    w.current("s", "1", t0 + 30s);   // said again: no change
    w.fault("s", "1", Fault::Stalled, t0 + 60s);
    w.closed("s", "1", t0 + 61s);    // closing what has failed is no cure
    w.up("s", "1", t0 + 90s);
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_EQ(seen[0].state, State::Current);
    EXPECT_EQ(seen[1].state, State::Fault);
    EXPECT_EQ(seen[1].before, State::Current);
    EXPECT_STREQ(links::word(seen[1].fault), "stalled");
    EXPECT_FALSE(seen[1].recovered_after);
    EXPECT_EQ(seen[2].state, State::Up);
    EXPECT_EQ(seen[2].recovered_after, 30s);
    EXPECT_EQ(w.judge("other", "1", Holds::File, t0, t0 + 1h, need), Quiet::Unproven) << "never heard of";
}

TEST(LinkWatch, TherapyIsHeldFromTheFirstFaultUntilHeardOrTheLimit) {
    links::TherapyHold h;
    h.begin("u", t0);
    h.begin("u", t0 + 10min);   // the retry that failed too
    EXPECT_TRUE(h.expired(t0 + links::kHoldLimit - 1s).empty());
    EXPECT_EQ(h.expired(t0 + links::kHoldLimit), std::vector<std::string>{"u"});
    EXPECT_FALSE(h.release("u"));
    h.begin("u", t0);
    EXPECT_TRUE(h.release("u"));
    h.begin("v", t0);
    EXPECT_EQ(h.all().size(), 1u);
}

// ── a Sleep Bridge ───────────────────────────────────────────────────────────

namespace {

struct Bridge {
    Dir dir;
    sleepbridge::SleepBridgeService svc;
    std::unique_ptr<sleepbridge::Conversation> conn;
    static sleepbridge::SleepBridgeService::Options options(const Dir& d) {
        sleepbridge::SleepBridgeService::Options o;
        o.root = (d.p / "sleepbridge").string();
        return o;
    }
    Bridge() : svc(options(dir), [](const sleepbridge::RebuildStart&) { return nullptr; }) {}
    void connect() {
        sleepbridge::Admission who;
        who.sender = "bridge-1";
        conn = svc.open(who, [](const std::string&) { return true; }, {});
    }
    void text(const std::string& t) { svc.apply("bridge-1", conn->onText(t)); }
    void heartbeat() {
        std::string f;
        sbtest::put32(f, 0);
        sbtest::put32(f, 0);
        sbtest::put16(f, 1);
        sbtest::put16(f, sleepbridge::kKindSectorBatch);
        svc.apply("bridge-1", conn->onBinary(f + sbtest::header("CYS1", 0, 1)));
    }
    State state() const { return links::watch().status(LiveState::kSleepBridge, "bridge-1").state; }
};

}  // namespace

TEST_F(LinkPaths, ABridgeThatCountsWhatItHoldsIsCurrentOnlyAtZero) {
    Bridge b;
    b.connect();
    b.text(R"({"t":"hello","state":{"fw_version":"9.9.9","send_queued":40,"floor":false}})");
    EXPECT_EQ(b.state(), State::Behind);
    b.heartbeat();
    EXPECT_EQ(b.state(), State::Behind) << "its first heartbeat goes out whatever is queued";
    b.text(R"({"t":"state","state":{"send_queued":0,"floor":false}})");
    EXPECT_EQ(b.state(), State::Behind) << "not sending yet";
    b.text(R"({"t":"state","state":{"send_queued":0,"floor":true}})");
    EXPECT_EQ(b.state(), State::Current);
    b.svc.closed(*b.conn);
    EXPECT_EQ(b.state(), State::Fault);
}

TEST_F(LinkPaths, ABridgeThatDoesNotIsCurrentAtItsHeartbeat) {
    Bridge b;
    b.connect();
    b.text(R"({"t":"hello","state":{"fw_version":"1.0.0"}})");
    EXPECT_EQ(b.state(), State::Up);
    b.text(R"({"t":"state","state":{"fw_version":"1.0.0"}})");
    EXPECT_EQ(b.state(), State::Up) << "a busy night says its state too";
    b.heartbeat();
    EXPECT_EQ(b.state(), State::Current);
}

TEST_F(LinkPaths, ABridgeLostRightAfterACheckpointEndsNothing) {
    Dir dir;
    std::vector<bool> said;
    sleepbridge::LiveSink sink;
    sink.mask = [&](bool on) { said.push_back(on); };
    sleepbridge::LiveNight live(dir.p.string(), sink);
    auto& w = links::watch();
    live.setLinkJudge([&](auto grew, auto now, auto quiet) {
        return w.judge(LiveState::kSleepBridge, "b", Holds::Stream, grew, now, quiet);
    });
    const std::string brp = "DATALOG/20261104/20261104_230030_BRP.edf";
    w.up(LiveState::kSleepBridge, "b", t0 - 1h);
    live.onWritten({brp}, t0);
    live.onWritten({"STR.edf"}, t0 + 2s);   // the 10-minute checkpoint
    w.fault(LiveState::kSleepBridge, "b", Fault::LinkLost, t0 + 40s);
    for (auto s = 100s; s < 300s; s += 10s) live.tick(t0 + s);
    live.onDelivered(t0 + 20s);             // the last batch before the drop
    live.tick(t0 + 400s);
    EXPECT_EQ(said, std::vector<bool>{true}) << "the file stopped because the link did";

    // Back, with what it held: the night goes on, and ends when it ends.
    w.up(LiveState::kSleepBridge, "b", t0 + 500s);
    w.current(LiveState::kSleepBridge, "b", t0 + 501s);
    live.tick(t0 + 501s);
    EXPECT_TRUE(live.maskOn());
    live.onWritten({brp}, t0 + 520s);
    live.onWritten({"STR.edf"}, t0 + 530s);
    w.current(LiveState::kSleepBridge, "b", t0 + 610s);
    live.tick(t0 + 625s);
    EXPECT_TRUE(live.maskOn()) << "quiet, and not yet shown to hold nothing";
    w.current(LiveState::kSleepBridge, "b", t0 + 640s);
    live.tick(t0 + 640s);
    EXPECT_EQ(said, (std::vector<bool>{true, false}));
}

TEST_F(LinkPaths, ABatchNotRebuiltYetMayHoldTheNextRecord) {
    Dir dir;
    sleepbridge::LiveNight live(dir.p.string(), {});
    live.setLinkJudge([](auto, auto, auto) { return Quiet::Ended; });
    live.onWritten({"DATALOG/20261104/20261104_230030_BRP.edf"}, t0);
    live.onWritten({"STR.edf"}, t0 + 2s);
    live.onDelivered(t0 + 99s);
    live.tick(t0 + 101s);
    EXPECT_TRUE(live.maskOn());
    live.tick(t0 + 159s);
    EXPECT_FALSE(live.maskOn());
}

TEST_F(LinkPaths, ABridgeThatNeverComesBackStillEndsTheNightAtTheLimit) {
    Dir dir;
    sleepbridge::LiveNight live(dir.p.string(), {});
    live.setLinkJudge([](auto, auto, auto) { return Quiet::Fault; });
    live.onWritten({"DATALOG/20261104/20261104_230030_BRP.edf"}, t0);
    live.tick(t0 + 899s);
    EXPECT_TRUE(live.maskOn());
    live.tick(t0 + 900s);
    EXPECT_FALSE(live.maskOn());
}

// ── a card ───────────────────────────────────────────────────────────────────

TEST_F(LinkPaths, ACardThatDoesNotAnswerIsAFaultAndItsNextListingIsProof) {
    const long long grew = 1793900000;
    auto& w = links::watch();
    const char* card = BurstCollectorService::kCardLink;
    w.current(card, card, t0);
    w.fault(card, card, Fault::NoAnswer, t0 + 65s);
    EXPECT_EQ(BurstCollectorService::cardQuiet(grew, grew + 600), Quiet::Fault);

    // The listing that answers is the card, with all that was written meanwhile.
    BurstCollectorService svc(300);
    EzShareFileEntry f;
    f.name = "20261104_230030_BRP.edf";
    svc.observeCardListing({{"20261104", {f}}}, "", false, grew + 610);
    EXPECT_EQ(w.status(card, card).state, State::Current);
    EXPECT_EQ(BurstCollectorService::cardQuiet(grew, grew + 610), Quiet::Ended);
    EXPECT_EQ(BurstCollectorService::cardQuiet(grew + 605, grew + 610), Quiet::Growing);
    svc.observeCardListing({}, "", false, grew + 700);
    EXPECT_EQ(BurstCollectorService::cardQuiet(grew + 605, grew + 720), Quiet::Unproven)
        << "nothing was listed: no proof";
}

// ── a Mule & Miner ───────────────────────────────────────────────────────────

namespace {

struct Mule {
    Dir dir;
    mule::MuleService svc;
    std::shared_ptr<mule::LivePublisher> live;
    std::vector<std::string> therapy;   // live/therapy, as said
    uint64_t conn{0};
    static mule::MuleService::Options options(const Dir& d) {
        mule::MuleService::Options o;
        o.root     = (d.p / "mule").string();
        o.data_dir = d.p.string();
        return o;
    }
    Mule() : svc(options(dir), nullptr) {
        live = std::make_shared<mule::LivePublisher>(
            [this](const std::string& topic, const std::string& payload, int, bool) {
                if (topic == "cpap/t/live/therapy") therapy.push_back(payload);
                return true;
            },
            "t", "T");
        svc.setLive([] {}, live);
    }
    static std::string state(bool streaming, const std::string& error) {
        return std::string(R"("state":{"as11":{"streaming":)") + (streaming ? "true" : "false") +
               R"(,"stream_buffered":0,"last_error":")" + error + "\"}}";
    }
    void connect(bool streaming) {
        conn = svc.open("UNIT-1", [](const std::string&) { return true; }, "");
        svc.onText(conn, R"({"t":"hello","fw":"9.9.9","mode":"as11_ble",)" + state(streaming, "") + "}");
    }
    void say(bool streaming, const std::string& error = "") {
        svc.onText(conn, R"({"t":"state",)" + state(streaming, error) + "}");
    }
    State link() const { return links::watch().status(LiveState::kMuleBle, "UNIT-1").state; }
};

using Said = std::vector<std::string>;

}  // namespace

TEST_F(LinkPaths, AMulesLostBluetoothIsNotTherapyEnding) {
    for (const char* error : {"machine disconnected mid-stream", "stream stalled"}) {
        SCOPED_TRACE(error);
        Mule m;
        m.connect(false);
        m.therapy.clear();
        m.say(true);
        m.say(false, error);
        m.say(false, error);
        EXPECT_EQ(m.therapy, Said{"ON"});
        EXPECT_EQ(m.link(), State::Fault);
        m.say(true);   // it found the machine again: the same night
        EXPECT_EQ(m.therapy, Said{"ON"});
        EXPECT_EQ(m.link(), State::Current);
        m.say(false);  // the machine ended it
        EXPECT_EQ(m.therapy, (Said{"ON", "OFF"}));
    }
}

TEST_F(LinkPaths, AMuleThatDropsHoldsTherapyUntilItIsBackOrTheLimit) {
    Mule m;
    m.connect(false);
    m.therapy.clear();
    m.say(true);
    m.svc.closed(m.conn);
    EXPECT_EQ(m.link(), State::Fault);
    m.svc.tick(links::Clock::now() + 14min);
    EXPECT_EQ(m.therapy, Said{"ON"});
    m.connect(true);
    EXPECT_EQ(m.therapy, Said{"ON"}) << "back in the same night";

    m.svc.closed(m.conn);
    m.svc.tick(links::Clock::now() + 16min);
    EXPECT_EQ(m.therapy, (Said{"ON", "OFF"}));
    m.connect(true);
    EXPECT_EQ(m.therapy, (Said{"ON", "OFF", "ON"})) << "back later, still streaming";
    m.svc.closed(m.conn);
}
