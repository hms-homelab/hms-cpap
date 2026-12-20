//
// test_CpapDashDisconnect.cpp: hms-cpap SDD-105, "Disconnect from CpapDash".
//
// The cloud, the config and the running services are all fakes here, so the
// whole order of operations runs with no network and no config file. Every
// call the service makes is noted in the order it happens; the tests assert
// that order, because it is the guarantee: nothing dials between the cloud's
// answer and the clear, and a failed cloud call changes nothing.
//
#include <gtest/gtest.h>

#include "remote/Channel.h"
#include "remote/RemoteService.h"
#include "services/CpapDashDisconnect.h"

#include <chrono>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace hms_cpap;

namespace {

using S       = CpapDashDisconnect::Settings;
using Request = CpapDashDisconnect::Request;
using Reply   = CpapDashDisconnect::Reply;

constexpr const char* kToken   = "cpd_hms_testtokentesttokentesttokentesttokentesttokentes";
constexpr const char* kInstall = "11111111-2222-4333-8444-555555555555";
constexpr const char* kVersion = "9.9.9-test";

// The config as the person left it: every switch on, a token, and the
// settings that the disconnect must NOT touch.
S onConfig() {
    S s;
    s.enabled      = true;
    s.api_url      = "https://mirror.example.invalid";
    s.token        = kToken;
    s.auto_sync    = true;
    s.stream       = true;
    s.support_logs = true;
    s.remote       = true;
    return s;
}

bool same(const S& a, const S& b) {
    return a.enabled == b.enabled && a.api_url == b.api_url && a.token == b.token &&
           a.auto_sync == b.auto_sync && a.stream == b.stream && a.support_logs == b.support_logs &&
           a.remote == b.remote;
}

Reply reply(int status, const std::string& body = "") {
    Reply r;
    r.status = status;
    r.body   = body;
    return r;
}

Reply noAnswer(const std::string& why) {
    Reply r;
    r.status = 0;
    r.reason = why;
    return r;
}

// The config, the disk, the running services and the cloud, faked. [calls]
// holds every step in order.
struct World {
    S config = onConfig();   // in memory
    S disk   = onConfig();   // what config.json holds
    S running;               // what the services were last told

    std::vector<std::string> calls;
    std::vector<Request>     requests;
    std::vector<Reply>       script;   // answers to the cloud, first first
    int                      persist_failures = 0;
    std::function<Reply(const Request&)> cloud_override;

    std::mutex mu;

    void note(const std::string& s) {
        std::lock_guard<std::mutex> lk(mu);
        calls.push_back(s);
    }
};

CpapDashDisconnect::Hooks hooksFor(World& w) {
    CpapDashDisconnect::Hooks h;
    h.load = [&w] {
        std::lock_guard<std::mutex> lk(w.mu);
        return w.config;
    };
    h.store = [&w](const S& s) {
        w.note("store");
        std::lock_guard<std::mutex> lk(w.mu);
        w.config = s;
    };
    h.persist = [&w] {
        w.note("persist");
        std::lock_guard<std::mutex> lk(w.mu);
        if (w.persist_failures > 0) {
            --w.persist_failures;
            return false;
        }
        w.disk = w.config;
        return true;
    };
    h.apply = [&w](const S& s) {
        w.note(std::string("apply stream=") + (s.stream ? "1" : "0") + " remote=" + (s.remote ? "1" : "0") +
               " token=" + (s.token.empty() ? "none" : "kept"));
        std::lock_guard<std::mutex> lk(w.mu);
        w.running = s;
    };
    h.announce = [&w] { w.note("announce"); };
    h.pause_stream = [&w](bool p) { w.note(p ? "pause" : "resume"); };
    return h;
}

CpapDashDisconnect::Transport cloudFor(World& w) {
    return [&w](const Request& q) {
        w.note("cloud");
        {
            std::lock_guard<std::mutex> lk(w.mu);
            w.requests.push_back(q);
        }
        if (w.cloud_override) return w.cloud_override(q);
        std::lock_guard<std::mutex> lk(w.mu);
        if (w.script.empty()) return noAnswer("nothing scripted");
        Reply r = w.script.front();
        w.script.erase(w.script.begin());
        return r;
    };
}

std::unique_ptr<CpapDashDisconnect> service(World& w, CpapDashEndpoint ep = {},
                                            std::chrono::milliseconds timeout = std::chrono::milliseconds(15000)) {
    return std::make_unique<CpapDashDisconnect>(ep, kInstall, kVersion, hooksFor(w), cloudFor(w), timeout);
}

// Everything the process writes to stdout while it is alive (the log lines).
struct CoutCapture {
    std::ostringstream buf;
    std::streambuf*    old;
    CoutCapture() : old(std::cout.rdbuf(buf.rdbuf())) {}
    ~CoutCapture() { std::cout.rdbuf(old); }
};

}  // namespace

// ── the request ─────────────────────────────────────────────────────────────

TEST(CpapDashDisconnect, TheRequestIsThePostTheCloudExpects) {
    World w;
    w.script = {reply(200, R"({"unlinked":true})")};
    service(w)->disconnect(false);

    ASSERT_EQ(w.requests.size(), 1u);
    const Request& q = w.requests[0];
    EXPECT_EQ(q.url, "https://api.cpapdash.com:443/ingest/v1/hms/unlink");
    EXPECT_EQ(q.body, "{}");
    EXPECT_EQ(q.timeout, std::chrono::milliseconds(15000));

    std::map<std::string, std::string> h;
    for (const auto& [k, v] : q.headers) h[k] = v;
    EXPECT_EQ(h.at("Authorization"), std::string("Bearer ") + kToken);
    EXPECT_EQ(h.at("X-Hms-Install"), kInstall);
    EXPECT_EQ(h.at("User-Agent"), std::string("hms-cpap/") + kVersion);
    EXPECT_EQ(h.at("Content-Type"), "application/json");
}

TEST(CpapDashDisconnect, TheUrlIsTheSocketsEndpointNotTheMirrorsApiUrl) {
    // SDD-105 Q6: the link being undone is the socket's, so the socket's host
    // and port are used. The mirror's api_url is a different setting.
    World w;
    w.script = {reply(200, R"({"unlinked":true})")};
    CpapDashEndpoint ep;
    ep.tls  = false;
    ep.host = "127.0.0.1";
    ep.port = 8123;
    service(w, ep)->disconnect(false);

    ASSERT_EQ(w.requests.size(), 1u);
    EXPECT_EQ(w.requests[0].url, "http://127.0.0.1:8123/ingest/v1/hms/unlink");
}

TEST(CpapDashDisconnect, TheTokenAppearsInNoLogLine) {
    CoutCapture cap;
    {
        World w;
        w.script = {reply(200, R"({"unlinked":true})")};
        service(w)->disconnect(false);
    }
    {
        World w;
        w.script = {noAnswer("Could not resolve host")};
        service(w)->disconnect(false);
    }
    {
        World w;
        w.script = {reply(503)};
        service(w)->disconnect(false);
    }
    {
        World w;
        w.persist_failures = 2;
        w.script           = {reply(200, R"({"unlinked":true})")};
        service(w)->disconnect(false);
    }
    const std::string log = cap.buf.str();
    EXPECT_NE(log.find("CpapDash: disconnected (cloud 200, unlinked)"), std::string::npos);
    EXPECT_NE(log.find("CpapDash: disconnect not done (Could not resolve host); nothing changed"),
              std::string::npos);
    EXPECT_NE(log.find("CpapDash: disconnect not done (HTTP 503); nothing changed"), std::string::npos);
    EXPECT_EQ(log.find(kToken), std::string::npos);
    EXPECT_EQ(log.find("cpd_hms_"), std::string::npos);
}

// ── the cloud's answers, and what each one clears ────────────────────────────

TEST(CpapDashDisconnect, A200UnlinkedClearsEverythingThatDials) {
    World w;
    w.script = {reply(200, R"({"unlinked":true})")};
    const auto a = service(w)->disconnect(false);

    EXPECT_EQ(a.status, 200);
    EXPECT_EQ(a.body["state"].asString(), "disconnected");
    EXPECT_EQ(a.body["cloud"].asString(), "unlinked");

    S want = onConfig();
    want.token.clear();
    want.stream  = false;
    want.enabled = false;
    want.remote  = false;
    // Saved, and what the services run with now is the same.
    EXPECT_TRUE(same(w.disk, want));
    EXPECT_TRUE(same(w.running, want));
    // The settings nothing here owns are left as the person set them.
    EXPECT_EQ(w.disk.api_url, "https://mirror.example.invalid");
    EXPECT_TRUE(w.disk.auto_sync);
    EXPECT_TRUE(w.disk.support_logs);
}

TEST(CpapDashDisconnect, A200WithUnlinkedFalseSaysNotLinkedAndIsStillDone) {
    World w;
    w.script = {reply(200, R"({"unlinked":false})")};
    const auto a = service(w)->disconnect(false);
    EXPECT_EQ(a.status, 200);
    EXPECT_EQ(a.body["cloud"].asString(), "not_linked");
    EXPECT_TRUE(w.disk.token.empty());
}

TEST(CpapDashDisconnect, A200WithoutTheFlagIsStillDone) {
    // A 200 is the cloud's "done". Only an explicit false says the install was
    // not linked; anything else on a 200 is read as unlinked.
    World w;
    w.script = {reply(200, "not json")};
    const auto a = service(w)->disconnect(false);
    EXPECT_EQ(a.status, 200);
    EXPECT_EQ(a.body["cloud"].asString(), "unlinked");
    EXPECT_TRUE(w.disk.token.empty());
}

TEST(CpapDashDisconnect, A401SaysTokenUnknownAndIsDone) {
    World w;
    w.script = {reply(401, R"({"error":"unauthorized"})")};
    const auto a = service(w)->disconnect(false);
    EXPECT_EQ(a.status, 200);
    EXPECT_EQ(a.body["cloud"].asString(), "token_unknown");
    EXPECT_TRUE(w.disk.token.empty());
    EXPECT_FALSE(w.disk.stream);
    EXPECT_FALSE(w.disk.remote);
    EXPECT_FALSE(w.disk.enabled);
}

TEST(CpapDashDisconnect, A404SaysNotFoundAndIsDone) {
    World w;
    w.script = {reply(404, R"({"error":"not_found"})")};
    const auto a = service(w)->disconnect(false);
    EXPECT_EQ(a.status, 200);
    EXPECT_EQ(a.body["cloud"].asString(), "not_found");
    EXPECT_TRUE(w.disk.token.empty());
    EXPECT_FALSE(w.disk.stream);
}

TEST(CpapDashDisconnect, NoAnswerKeepsEverythingAndSaysUnreachable) {
    World w;
    w.script = {noAnswer("Could not resolve host: api.cpapdash.com")};
    const auto a = service(w)->disconnect(false);

    EXPECT_EQ(a.status, 502);
    EXPECT_EQ(a.body["error"].asString(), "unreachable");
    EXPECT_EQ(a.body["reason"].asString(), "Could not resolve host: api.cpapdash.com");
    // Nothing is half-done: config unchanged, nothing saved, the services are
    // put back as the config says.
    EXPECT_TRUE(same(w.config, onConfig()));
    EXPECT_TRUE(same(w.disk, onConfig()));
    EXPECT_TRUE(same(w.running, onConfig()));
}

TEST(CpapDashDisconnect, ATimeoutIsNoAnswerToo) {
    World w;
    w.script = {noAnswer("Timeout was reached")};
    const auto a = service(w)->disconnect(false);
    EXPECT_EQ(a.status, 502);
    EXPECT_EQ(a.body["error"].asString(), "unreachable");
    EXPECT_TRUE(same(w.disk, onConfig()));
    EXPECT_TRUE(same(w.running, onConfig()));
}

TEST(CpapDashDisconnect, CloudRefusalsKeepEverythingAndSayTheStatus) {
    for (int status : {400, 403, 429, 500, 502, 503, 504}) {
        World w;
        w.script = {reply(status)};
        const auto a = service(w)->disconnect(false);

        EXPECT_EQ(a.status, 502) << "HTTP " << status;
        EXPECT_EQ(a.body["error"].asString(), "cloud_refused") << "HTTP " << status;
        EXPECT_EQ(a.body["http_status"].asInt(), status);
        EXPECT_TRUE(same(w.config, onConfig())) << "HTTP " << status;
        EXPECT_TRUE(same(w.disk, onConfig())) << "HTTP " << status;
        EXPECT_TRUE(same(w.running, onConfig())) << "HTTP " << status;
    }
}

// ── who may press it, and when ───────────────────────────────────────────────

TEST(CpapDashDisconnect, NoTokenIsA409AndNoRequestIsMade) {
    World w;
    w.config.token.clear();
    const auto a = service(w)->disconnect(false);
    EXPECT_EQ(a.status, 409);
    EXPECT_EQ(a.body["error"].asString(), "no_token");
    EXPECT_TRUE(w.requests.empty());
    EXPECT_TRUE(w.calls.empty());
}

TEST(CpapDashDisconnect, ThroughATunnelIsA403AndNothingRuns) {
    // SDD-105 Q2: a paired phone's relay never disconnects the install.
    World w;
    w.script = {reply(200, R"({"unlinked":true})")};
    const auto a = service(w)->disconnect(true);
    EXPECT_EQ(a.status, 403);
    EXPECT_EQ(a.body["error"].asString(), "disconnect_at_home");
    EXPECT_TRUE(w.requests.empty());
    EXPECT_TRUE(w.calls.empty());
    EXPECT_TRUE(same(w.config, onConfig()));
}

TEST(CpapDashDisconnect, TheTunnelSecretDecidesWhetherARequestCameThroughATunnel) {
    // The route passes this bool: a request with the right secret came through
    // a tunnel, any other value (or none) counts as local.
    EXPECT_TRUE(remote::cameThroughTunnel(remote::requestSecret()));
    EXPECT_FALSE(remote::cameThroughTunnel("not-the-secret"));
    EXPECT_FALSE(remote::cameThroughTunnel(""));
}

TEST(CpapDashDisconnect, TwoAtOnceTheSecondIsBusyAndOneRequestIsMade) {
    World w;
    std::promise<void> entered;
    auto entered_f = entered.get_future();
    std::promise<void> release;
    auto release_f = release.get_future().share();
    w.cloud_override = [&](const Request&) {
        entered.set_value();
        release_f.wait();
        return reply(200, R"({"unlinked":true})");
    };
    auto d = service(w);

    CpapDashDisconnect::Answer first;
    std::thread t([&] { first = d->disconnect(false); });
    entered_f.wait();

    const auto second = d->disconnect(false);
    EXPECT_EQ(second.status, 409);
    EXPECT_EQ(second.body["error"].asString(), "busy");

    release.set_value();
    t.join();
    EXPECT_EQ(first.status, 200);
    EXPECT_EQ(w.requests.size(), 1u);
}

// ── the order of operations ─────────────────────────────────────────────────

TEST(CpapDashDisconnect, TheServicesAreQuietedBeforeTheCloudIsCalledAndClearedAfter) {
    World w;
    w.script = {reply(200, R"({"unlinked":true})")};
    service(w)->disconnect(false);

    const std::vector<std::string> want = {
        "pause",                                 // step 2: the stream dials nothing during the call
        "apply stream=1 remote=0 token=kept",    // ... the relay is quieted; the stream's switch is untouched
        "cloud",                                 // step 3
        "store",                                 // step 5: the config is cleared
        "apply stream=0 remote=0 token=none",    // ... and the services follow it
        "resume",                                // ... the switch is off, so this dials nothing
        "persist",                               // ... then saved
        "announce",                              // step 7: the open tabs reload
    };
    EXPECT_EQ(w.calls, want);
}

TEST(CpapDashDisconnect, ANotDoneAnswerPutsTheServicesBackAsTheConfigSays) {
    World w;
    w.script = {reply(500)};
    service(w)->disconnect(false);

    const std::vector<std::string> want = {
        "pause",
        "apply stream=1 remote=0 token=kept",
        "cloud",
        "apply stream=1 remote=1 token=kept",   // back to the config's own values
        "resume",
    };
    EXPECT_EQ(w.calls, want);
    EXPECT_TRUE(w.running.stream);
    EXPECT_TRUE(w.running.remote);
}

// Edge case 1 (Albin, 2026-12-19): flipping the stream's switch clears its
// index, so a "not done" that switched it off and on sent the whole card
// again. The stream is paused instead; its switch never changes on a failure.
TEST(CpapDashDisconnect, ANotDoneAnswerNeverFlipsTheStreamSwitchSoTheCardIsNotSentAgain) {
    for (const auto& r : {noAnswer("timeout"), reply(500), reply(429), reply(403)}) {
        World w;
        w.script = {r};
        service(w)->disconnect(false);
        for (const auto& c : w.calls)
            EXPECT_EQ(c.rfind("apply stream=0", 0), std::string::npos)
                << "status " << r.status << ": the stream switch went off (" << c << ")";
        ASSERT_FALSE(w.calls.empty());
        EXPECT_EQ(w.calls.back(), "resume") << "status " << r.status << ": the pause must be lifted";
    }
}

// ── a save that fails ────────────────────────────────────────────────────────

TEST(CpapDashDisconnect, SaveFailingOnceIsRetriedInTheSamePress) {
    World w;
    w.persist_failures = 1;
    w.script           = {reply(200, R"({"unlinked":true})")};
    const auto a = service(w)->disconnect(false);

    EXPECT_EQ(a.status, 200);
    EXPECT_TRUE(w.disk.token.empty());
    int persists = 0;
    for (const auto& c : w.calls)
        if (c == "persist") ++persists;
    EXPECT_EQ(persists, 2);
}

TEST(CpapDashDisconnect, SaveFailingTwiceStaysClearedAndTheNextPressSavesWithoutCallingCloud) {
    World w;
    w.persist_failures = 2;
    w.script           = {reply(200, R"({"unlinked":true})")};
    auto d = service(w);

    const auto first = d->disconnect(false);
    EXPECT_EQ(first.status, 500);
    EXPECT_EQ(first.body["error"].asString(), "save_failed");
    EXPECT_EQ(first.body["cloud"].asString(), "unlinked");
    // The file still holds the token; the services and the config in memory do not.
    EXPECT_TRUE(same(w.disk, onConfig()));
    EXPECT_TRUE(w.running.token.empty());
    EXPECT_FALSE(w.running.stream);
    EXPECT_FALSE(w.running.remote);
    EXPECT_EQ(w.requests.size(), 1u);

    const auto second = d->disconnect(false);
    EXPECT_EQ(second.status, 200);
    EXPECT_EQ(second.body["state"].asString(), "disconnected");
    EXPECT_EQ(second.body["cloud"].asString(), "unlinked");
    EXPECT_EQ(w.requests.size(), 1u) << "the next press must not call the cloud again";
    EXPECT_TRUE(w.disk.token.empty());
    EXPECT_FALSE(w.disk.stream);
}

// Edge case 2 (Albin, 2026-12-19): after an unsaved disconnect, a new token
// links the install again. The next press must not just save that config and
// say "disconnected"; it disconnects the new token in full.
TEST(CpapDashDisconnect, ANewTokenAfterAnUnsavedDisconnectIsDisconnectedInFull) {
    World w;
    w.persist_failures = 2;
    w.script           = {reply(200, R"({"unlinked":true})"), reply(200, R"({"unlinked":true})")};
    auto d = service(w);

    ASSERT_EQ(d->disconnect(false).status, 500);
    ASSERT_EQ(w.requests.size(), 1u);

    // The person pastes a new token and turns the stream back on.
    const std::string fresh = "cpd_hms_freshtokenfreshtokenfreshtokenfreshtokenfreshtok";
    {
        std::lock_guard<std::mutex> lk(w.mu);
        w.config.token   = fresh;
        w.config.enabled = true;
        w.config.stream  = true;
    }

    const auto second = d->disconnect(false);
    EXPECT_EQ(second.status, 200);
    EXPECT_EQ(second.body["state"].asString(), "disconnected");
    ASSERT_EQ(w.requests.size(), 2u) << "the new token must be unlinked at the cloud";
    bool carried = false;
    for (const auto& h : w.requests[1].headers)
        if (h.second.find(fresh) != std::string::npos) carried = true;
    EXPECT_TRUE(carried) << "the second call must carry the new token";
    EXPECT_TRUE(w.disk.token.empty());
    EXPECT_FALSE(w.disk.stream);

    // And the pending save is gone: a third press has no token and says so.
    EXPECT_EQ(d->disconnect(false).status, 409);
}
