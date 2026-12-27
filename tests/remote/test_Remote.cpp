// hms-cpap SDD-100: a paired phone reaches hms-cpap through the relay.
//
// The Noise vector (R6), the frames (R8), pairing (R4, R5), one channel end to
// end with the forwarder (R8, R9), and the control socket's table (R1, R2, R3)
// against an in-memory relay.
#include <gtest/gtest.h>

#include "remote/Channel.h"
#include "remote/Frames.h"
#include "remote/Noise.h"
#include "remote/Pairing.h"
#include "remote/RemoteRelay.h"
#include "remote/RemoteService.h"
#include "RemoteFakes.h"
#include "TestSocketCompat.h"

#include <curl/curl.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

namespace fs = std::filesystem;
using namespace hms_cpap::remote;
using namespace std::chrono_literals;

namespace {

fs::path tempDir(const std::string& name) {
    static std::mt19937_64 rng{std::random_device{}()};
    fs::path p = fs::temp_directory_path() / ("hms_remote_" + name + "_" + std::to_string(rng()));
    fs::create_directories(p);
    return p;
}

bool eventually(const std::function<bool()>& pred, int ms = 5000) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

}  // namespace

// ---- R6: the cacophony vector for Noise_IK_25519_ChaChaPoly_SHA256 ----------

TEST(RemoteNoise, CacophonyVectorBothRoles) {
    const Bytes prologue = fromHex("4a6f686e2047616c74");
    const KeyPair i_s = keyPairFrom(fromHex("e61ef9919cde45dd5f82166404bd08e38bceb5dfdfded0a34c8df7ed542214d1"));
    const KeyPair i_e = keyPairFrom(fromHex("893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a"));
    const KeyPair r_s = keyPairFrom(fromHex("4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893"));
    const KeyPair r_e = keyPairFrom(fromHex("bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b"));
    ASSERT_EQ(toHex(r_s.pub), "31e0303fd6418d2f8c0e78b91f22e8caed0fbe48656dcf4767e4834f701b8f62");

    struct Msg { const char* payload; const char* ct; };
    const Msg msgs[] = {
        {"4c756477696720766f6e204d69736573",
         "ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c7944718da798efbcd91528520204f904b9bd6c7413dccdc214d951e15253e39987f18146e8cd0873654207148333479d4d16c289f0294b29960a72f48e0b7bba2e89083169825e59642148d492020664ccf7"},
        {"4d757272617920526f746862617264",
         "95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f1448088435361e70b2ed446e6c9ec387d1d6b3b840f194e373979d241b203c4acafccf5"},
        {"462e20412e20486179656b", "050e9f3c8fac16b68dbce8f8c4bfbf6617c897f9ada4aa29aa19c8"},
        {"4361726c204d656e676572", "344233a6cabb7141d80f3da2fedc311d9646bbb0f505afe403a667"},
        {"4a65616e2d426170746973746520536179", "62cdeeb172ad7ade7aa7d9e069da5790f12331bfa00177787a1d0810c67dc3b2b4"},
        {"457567656e2042f6686d20766f6e2042617765726b",
         "029bead1b40992327044d409d9a1f3ad8f36c3c452775d557e18bbeb2e8dfcead32d514024"},
    };

    HandshakeIK ini(true, prologue, i_s, i_e, r_s.pub);
    HandshakeIK res(false, prologue, r_s, r_e);

    // Message 1: initiator writes, responder reads and learns the static key.
    const Bytes m1 = ini.writeMessage1(fromHex(msgs[0].payload));
    EXPECT_EQ(toHex(m1), msgs[0].ct);
    EXPECT_EQ(toHex(res.readMessage1(m1)), msgs[0].payload);
    EXPECT_EQ(res.remoteStatic(), i_s.pub);
    // Message 2.
    const Bytes m2 = res.writeMessage2(fromHex(msgs[1].payload));
    EXPECT_EQ(toHex(m2), msgs[1].ct);
    EXPECT_EQ(toHex(ini.readMessage2(m2)), msgs[1].payload);
    EXPECT_EQ(ini.handshakeHash(), res.handshakeHash());
    // Transport: initiator, responder, initiator, responder.
    for (int i = 2; i < 6; ++i) {
        const bool from_ini = i % 2 == 0;
        HandshakeIK& tx = from_ini ? ini : res;
        HandshakeIK& rx = from_ini ? res : ini;
        const Bytes ct = tx.send(fromHex(msgs[i].payload));
        EXPECT_EQ(toHex(ct), msgs[i].ct) << "message " << i;
        EXPECT_EQ(toHex(rx.receive(ct)), msgs[i].payload) << "message " << i;
    }
}

TEST(RemoteNoise, AnotherInstallsKeyCannotOpenMessageOne) {
    const KeyPair install = generateKeyPair(), other = generateKeyPair(), phone = generateKeyPair();
    HandshakeIK ini(true, bytesOf(kPrologue), phone, generateKeyPair(), other.pub);
    HandshakeIK res(false, bytesOf(kPrologue), install, generateKeyPair());
    EXPECT_THROW(res.readMessage1(ini.writeMessage1({})), NoiseError);
}

TEST(RemoteNoise, ADifferentPrologueFailsTheHandshake) {
    const KeyPair install = generateKeyPair(), phone = generateKeyPair();
    HandshakeIK ini(true, bytesOf("hms-relay/2"), phone, generateKeyPair(), install.pub);
    HandshakeIK res(false, bytesOf(kPrologue), install, generateKeyPair());
    EXPECT_THROW(res.readMessage1(ini.writeMessage1({})), NoiseError);
}

TEST(RemoteNoise, ATamperedTransportMessageIsRefused) {
    const KeyPair install = generateKeyPair(), phone = generateKeyPair();
    HandshakeIK ini(true, bytesOf(kPrologue), phone, generateKeyPair(), install.pub);
    HandshakeIK res(false, bytesOf(kPrologue), install, generateKeyPair());
    res.readMessage1(ini.writeMessage1({}));
    ini.readMessage2(res.writeMessage2({}));
    Bytes ct = ini.send(bytesOf("GET /api/sessions"));
    ct[3] ^= 1;
    EXPECT_THROW(res.receive(ct), NoiseError);
}

TEST(RemoteNoise, HexRefusesWhatIsNotHex) {
    EXPECT_TRUE(fromHex("abc").empty());
    EXPECT_TRUE(fromHex("zz").empty());
    EXPECT_EQ(toHex(fromHex("00ff10")), "00ff10");
}

// ---- R8: frames ----------------------------------------------------------------

TEST(RemoteFrames, RoundTripsEveryKind) {
    for (Kind k : {Kind::Req, Kind::Body, Kind::End, Kind::Res, Kind::Cancel}) {
        const auto f = decodeFrame(encodeFrame(0x01020305u, k, "abc"));
        ASSERT_TRUE(f);
        EXPECT_EQ(f->stream, 0x01020305u);
        EXPECT_EQ(f->kind, k);
        EXPECT_EQ(f->bytes, "abc");
    }
}

TEST(RemoteFrames, RefusesShortFramesAndUnknownKinds) {
    EXPECT_FALSE(decodeFrame(""));
    EXPECT_FALSE(decodeFrame(std::string("\0\0\0\1", 4)));
    EXPECT_FALSE(decodeFrame(std::string("\0\0\0\1\0", 5)));
    EXPECT_FALSE(decodeFrame(std::string("\0\0\0\1\6", 5)));
}

TEST(RemoteFrames, AFullBodyFrameFitsOneNoiseMessage) {
    EXPECT_LE(kFrameHeader + kMaxBody + kTagLen, kMaxNoiseMessage);
}

// ---- R4, R5: keys, phones, pairing ------------------------------------------------

TEST(RemotePairing, TheInstallKeyIsMadeOnceAndKept) {
    const fs::path d = tempDir("key");
    const KeyPair a = loadOrCreateInstallKey(d.string());
    const KeyPair b = loadOrCreateInstallKey(d.string());
    EXPECT_EQ(a.pub, b.pub);
    EXPECT_EQ(a.pub.size(), kKeyLen);
#ifndef _WIN32
    const auto perms = fs::status(d / "remote_key").permissions();
    EXPECT_EQ(perms & (fs::perms::group_all | fs::perms::others_all), fs::perms::none);
#endif
    fs::remove_all(d);
}

TEST(RemotePairing, TheCodeIsTheSameOnBothSidesAndChangesWithEitherKey) {
    const Bytes install = generateKeyPair().pub, phone = generateKeyPair().pub, other = generateKeyPair().pub;
    const std::string code = pairingCode(install, phone);
    EXPECT_EQ(code.size(), 6u);
    EXPECT_EQ(code, pairingCode(install, phone));
    EXPECT_NE(code, pairingCode(install, other));
    EXPECT_NE(code, pairingCode(other, phone));
    // Pinned so the app's code can be checked against it.
    EXPECT_EQ(pairingCode(Bytes(32, 0x01), Bytes(32, 0x02)), [] {
        Bytes in = bytesOf("hms-pair/1");
        in.insert(in.end(), 32, 0x01);
        in.insert(in.end(), 32, 0x02);
        const Bytes h = sha256(in);
        const uint32_t v = uint32_t(h[0]) << 24 | uint32_t(h[1]) << 16 | uint32_t(h[2]) << 8 | h[3];
        char buf[8];
        std::snprintf(buf, sizeof buf, "%06u", unsigned(v % 1000000u));
        return std::string(buf);
    }());
}

TEST(RemotePairing, PhonesAreKeptInTheirFileAndRemovedById) {
    const fs::path d = tempDir("phones");
    const std::string path = (d / "remote_phones.json").string();
    const Bytes p1 = generateKeyPair().pub, p2 = generateKeyPair().pub;
    {
        PhoneStore s(path);
        s.add(p1, "Albin's iPhone", "2026-12-12T20:00:00Z");
        s.add(p2, "Pixel", "2026-12-12T20:01:00Z");
        s.touch(p1, "2026-12-12T21:00:00Z");
    }
    PhoneStore s(path);
    ASSERT_EQ(s.list().size(), 2u);
    EXPECT_TRUE(s.has(p1));
    EXPECT_EQ(s.list()[0].last_used, "2026-12-12T21:00:00Z");
    EXPECT_FALSE(s.list()[0].toJson().isMember("key"));   // the card never sees a key
    EXPECT_TRUE(s.remove(keyId(p1)));
    EXPECT_FALSE(s.remove(keyId(p1)));
    EXPECT_FALSE(PhoneStore(path).has(p1));
    EXPECT_TRUE(PhoneStore(path).has(p2));
    fs::remove_all(d);
}

TEST(RemotePairing, APairingWaitsAnswersOnceAndExpires) {
    Pairings ps;
    const Bytes install = generateKeyPair().pub;
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = ps.start(generateKeyPair().pub, "Phone", install, t0);
    EXPECT_EQ(ps.state(r.id, t0), Pairings::State::Waiting);
    ASSERT_TRUE(ps.answer(r.id, true, t0));
    EXPECT_EQ(ps.state(r.id, t0), Pairings::State::Paired);
    EXPECT_FALSE(ps.answer(r.id, true, t0));   // answered once

    const auto r2 = ps.start(generateKeyPair().pub, "Late", install, t0);
    EXPECT_EQ(ps.state(r2.id, t0 + Pairings::kLifetime), Pairings::State::Expired);
    EXPECT_FALSE(ps.answer(r2.id, true, t0 + Pairings::kLifetime));
    EXPECT_EQ(ps.state("nope", t0), Pairings::State::Unknown);
}

TEST(RemotePairing, NoMoreThanFourWait) {
    Pairings ps;
    const Bytes install = generateKeyPair().pub;
    const auto t0 = std::chrono::steady_clock::now();
    const auto first = ps.start(generateKeyPair().pub, "1", install, t0);
    for (int i = 0; i < 4; ++i) ps.start(generateKeyPair().pub, "n", install, t0);
    EXPECT_EQ(ps.waiting(t0).size(), 4u);
    EXPECT_EQ(ps.state(first.id, t0), Pairings::State::Expired);
}

TEST(RemoteService, PairingThroughATunnelIsRefusedAndAtHomeItPairs) {
    const fs::path d = tempDir("svc");
    RemoteService svc(d.string(), nullptr, "install-1", "test", nullptr);
    const Bytes phone = generateKeyPair().pub;
    Json::Value body(Json::objectValue);
    body["phone_key"] = toHex(phone);
    body["name"]      = "Pixel";

    EXPECT_EQ(svc.pair(body, true).status, 403);
    EXPECT_EQ(svc.pair(body, true).body["error"].asString(), "pair_at_home");

    const Answer a = svc.pair(body, false);
    ASSERT_EQ(a.status, 200);
    EXPECT_EQ(a.body["install_key"].asString(), toHex(svc.installKey().pub));
    EXPECT_EQ(a.body["install_id"].asString(), "install-1");
    EXPECT_EQ(a.body["code"].asString(), pairingCode(svc.installKey().pub, phone));
    const std::string id = a.body["request_id"].asString();

    EXPECT_EQ(svc.get().body["pairing"].size(), 1u);
    EXPECT_EQ(svc.get().body["pairing"][0]["code"].asString(), a.body["code"].asString());
    EXPECT_EQ(svc.pairState(id, false).body["state"].asString(), "waiting");
    EXPECT_EQ(svc.answer(id, true).status, 200);
    EXPECT_EQ(svc.pairState(id, false).body["state"].asString(), "paired");
    EXPECT_TRUE(svc.phones().has(phone));
    EXPECT_EQ(svc.get().body["phones"].size(), 1u);
    EXPECT_EQ(svc.answer(id, true).status, 404);

    EXPECT_EQ(svc.removePhone(keyId(phone)).status, 200);
    EXPECT_FALSE(svc.phones().has(phone));
    EXPECT_EQ(svc.removePhone(keyId(phone)).status, 404);
    fs::remove_all(d);
}

TEST(RemoteService, ABadPhoneKeyIs400) {
    const fs::path d = tempDir("svc400");
    RemoteService svc(d.string(), nullptr, "i", "test", nullptr);
    Json::Value body(Json::objectValue);
    EXPECT_EQ(svc.pair(body, false).status, 400);
    body["phone_key"] = "abcd";
    EXPECT_EQ(svc.pair(body, false).status, 400);
    fs::remove_all(d);
}

// ---- R6, R8: one channel, with a forwarder in memory ------------------------------

namespace {

struct ChannelRig {
    KeyPair install = generateKeyPair();
    KeyPair phone   = generateKeyPair();
    std::vector<Bytes> paired;
    std::atomic<int> used{0};
    Forwarder forward;
    remotefake::Pipe pipe;
    std::unique_ptr<remotefake::End> phone_end = pipe.b();
    std::shared_ptr<Channel> channel;
    std::thread runner;

    void start() {
        ChannelDeps d;
        d.install_key = install;
        d.is_paired   = [this](const Bytes& k) {
            for (const auto& p : paired)
                if (p == k) return true;
            return false;
        };
        d.used    = [this](const Bytes&) { ++used; };
        d.forward = forward;
        channel   = std::make_shared<Channel>(pipe.a(), d);
        runner    = std::thread([c = channel] { c->run(2000ms); });
    }
    ~ChannelRig() {
        if (channel) channel->close();
        if (runner.joinable()) runner.join();
    }
};

}  // namespace

TEST(RemoteChannel, APairedPhoneIsAnsweredAndAnUnpairedOneIsClosed) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    rig.forward = [](const Request& r, ResponseSink& s, const std::atomic<bool>&) {
        Json::Value h(Json::objectValue);
        h["Content-Type"] = "application/json";
        s.head(200, h);
        s.body("{\"path\":\"" + r.path + "\",\"method\":\"" + r.method + "\",\"len\":" +
               std::to_string(r.body.size()) + "}");
    };
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    phone.request(1, "GET", "/api/sessions?limit=30");
    const auto r = phone.wait(1);
    EXPECT_TRUE(r.ended);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.headers["Content-Type"].asString(), "application/json");
    EXPECT_EQ(remotefake::parse(r.body)["path"].asString(), "/api/sessions?limit=30");
    EXPECT_EQ(rig.used.load(), 1);
    EXPECT_TRUE(eventually([&] { return rig.channel->paired(); }));

    // A key never paired: message 1 is read, the tunnel closes, no reply.
    ChannelRig stranger;
    stranger.start();
    remotefake::TestPhone other(*stranger.phone_end, stranger.phone, stranger.install.pub);
    EXPECT_FALSE(other.open(2000));
    EXPECT_FALSE(stranger.channel->paired());
}

TEST(RemoteChannel, ABodyLargerThanOneFrameArrivesWholeBothWays) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    std::string big(400000, '\0');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 31 + 7);
    rig.forward = [&](const Request& r, ResponseSink& s, const std::atomic<bool>&) {
        s.head(r.body == big ? 200 : 500, Json::Value(Json::objectValue));
        s.body(big);
    };
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    phone.request(1, "POST", "/api/import", big);
    const auto r = phone.wait(1, 10000);
    EXPECT_EQ(r.status, 200);   // the request body arrived whole
    EXPECT_EQ(r.body, big);
    EXPECT_EQ(r.body_frames, 7);   // 400,000 bytes in frames of 65,000
}

TEST(RemoteChannel, AStreamThatNeverEndsRunsBesideOthersAndCancels) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    std::atomic<bool> live_cancelled{false};
    rig.forward = [&](const Request& r, ResponseSink& s, const std::atomic<bool>& cancelled) {
        if (r.path == "/api/live") {
            s.head(200, Json::Value(Json::objectValue));
            while (!cancelled.load()) {
                if (!s.body("data: tick\n\n")) break;
                std::this_thread::sleep_for(20ms);
            }
            live_cancelled.store(cancelled.load());
            return;
        }
        s.head(200, Json::Value(Json::objectValue));
        s.body("ok");
    };
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    phone.request(1, "GET", "/api/live");
    phone.wait(1, 2000, [](const auto& r) { return r.body.size() >= 24; });
    phone.request(3, "GET", "/api/dashboard");
    const auto d = phone.wait(3);
    EXPECT_TRUE(d.ended);
    EXPECT_EQ(d.body, "ok");
    phone.send(1, Kind::Cancel);
    EXPECT_TRUE(eventually([&] { return live_cancelled.load(); }));
}

TEST(RemoteChannel, RefusesANinthStreamAnEvenNumberAndAReusedOne) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    std::atomic<bool> release{false};
    rig.forward = [&](const Request&, ResponseSink& s, const std::atomic<bool>& cancelled) {
        while (!release.load() && !cancelled.load()) std::this_thread::sleep_for(5ms);
        s.head(200, Json::Value(Json::objectValue));
    };
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    for (uint32_t i = 0; i < 8; ++i) phone.request(2 * i + 1, "GET", "/api/x");
    phone.request(17, "GET", "/api/ninth");
    EXPECT_EQ(phone.wait(17).status, 429);
    phone.request(18, "GET", "/api/even");
    EXPECT_EQ(phone.wait(18).status, 400);
    phone.request(19, "GET", "not-a-path");
    EXPECT_EQ(phone.wait(19).status, 400);
    release.store(true);
    for (uint32_t i = 0; i < 8; ++i) EXPECT_EQ(phone.wait(2 * i + 1).status, 200) << "stream " << 2 * i + 1;
    // A number already used in this channel, even once it has ended.
    phone.request(21, "GET", "/api/next");
    EXPECT_EQ(phone.wait(21).status, 200);
    phone.request(21, "GET", "/api/again");
    phone.request(23, "GET", "/api/after");   // the channel still answers
    EXPECT_EQ(phone.wait(23).status, 200);
}

TEST(RemoteChannel, AReusedStreamNumberIsRefused) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    std::atomic<int> calls{0};
    rig.forward = [&](const Request&, ResponseSink& s, const std::atomic<bool>&) {
        ++calls;
        s.head(200, Json::Value(Json::objectValue));
    };
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    phone.request(3, "GET", "/api/a");
    EXPECT_EQ(phone.wait(3).status, 200);
    phone.request(1, "GET", "/api/lower");   // below the last number: refused
    EXPECT_EQ(phone.wait(1).status, 400);
    EXPECT_EQ(calls.load(), 1);
}

TEST(RemoteChannel, AForwarderThatCannotAnswerIs502) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    rig.forward = [](const Request&, ResponseSink&, const std::atomic<bool>&) {};
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    phone.request(1, "GET", "/api/x");
    EXPECT_EQ(phone.wait(1).status, 502);
}

TEST(RemoteChannel, CloseEndsTheChannelAndThePhoneSeesIt) {
    ChannelRig rig;
    rig.paired.push_back(rig.phone.pub);
    rig.start();
    remotefake::TestPhone phone(*rig.phone_end, rig.phone, rig.install.pub);
    ASSERT_TRUE(phone.open());
    rig.channel->close();
    EXPECT_TRUE(eventually([&] {
        phone.pump(20ms);
        return phone.closed();
    }));
}

// ---- R9: the forwarder against a real local HTTP server ---------------------------

namespace {

// Answers each connection with [answer] after reading the request head and
// [Content-Length] bytes; records the last request.
class TinyHttp {
public:
    explicit TinyHttp(std::function<std::string(const std::string& head, const std::string& body)> answer)
        : answer_(std::move(answer)) {
        fd_ = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
        sockaddr_in a{};
        a.sin_family      = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port        = 0;
        ::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        ::listen(fd_, 8);
        socklen_t len = sizeof a;
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        th_   = std::thread([this] { loop(); });
    }
    ~TinyHttp() {
        stop_ = true;
        // A connection of our own wakes accept() on every platform (macOS
        // does not wake it for shutdown() on a listening socket).
        const int w = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in a{};
        a.sin_family      = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port        = htons(port_);
        ::connect(w, reinterpret_cast<sockaddr*>(&a), sizeof a);
        if (th_.joinable()) th_.join();
        closeSocket(w);
        closeSocket(fd_);
    }
    uint16_t port() const { return port_; }
    std::string lastHead() {
        std::lock_guard<std::mutex> lk(mu_);
        return last_head_;
    }

private:
    void loop() {
        while (!stop_) {
            const int c = static_cast<int>(::accept(fd_, nullptr, nullptr));
            if (c < 0) return;
            if (stop_) {
                closeSocket(c);
                return;
            }
            std::string in;
            char buf[4096];
            size_t head_end = std::string::npos;
            while (head_end == std::string::npos) {
                const auto n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                in.append(buf, static_cast<size_t>(n));
                head_end = in.find("\r\n\r\n");
            }
            std::string head = head_end == std::string::npos ? in : in.substr(0, head_end);
            size_t want = 0;
            std::string lower_head = head;
            for (auto& ch : lower_head) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            const auto cl = lower_head.find("content-length:");
            if (cl != std::string::npos) want = std::stoul(head.substr(cl + 15));
            std::string body = head_end == std::string::npos ? "" : in.substr(head_end + 4);
            while (body.size() < want) {
                const auto n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                body.append(buf, static_cast<size_t>(n));
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                last_head_ = head;
            }
            const std::string out = answer_(head, body);
            ::send(c, out.data(), static_cast<int>(out.size()), 0);
            closeSocket(c);
        }
    }
    std::function<std::string(const std::string&, const std::string&)> answer_;
    int fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread th_;
    std::mutex mu_;
    std::string last_head_;
};

}  // namespace

TEST(RemoteForwarder, MarksTheRequestPassesTheAnswerAndDropsHopHeaders) {
    TinyHttp server([](const std::string&, const std::string& body) {
        return "HTTP/1.1 201 Created\r\nContent-Type: text/plain\r\nContent-Encoding: gzip\r\n"
               "Content-Length: " + std::to_string(body.size() + 5) + "\r\nConnection: close\r\n\r\nseen:" + body;
    });
    auto fwd = makeLocalForwarder(server.port(), requestSecret());
    Request req;
    req.method   = "PUT";
    req.path     = "/api/config?x=1";
    req.body     = "hello";
    req.phone_id = "abcdef0123456789";
    req.headers  = {{"Accept-Encoding", "gzip"}, {"X-Hms-Remote", "forged"}, {"Host", "evil"}};
    int status = 0;
    Json::Value headers;
    std::string body;
    ResponseSink sink;
    sink.head = [&](int s, const Json::Value& h) { status = s; headers = h; return true; };
    sink.body = [&](const std::string& c) { body += c; return true; };
    std::atomic<bool> cancelled{false};
    fwd(req, sink, cancelled);

    EXPECT_EQ(status, 201);
    EXPECT_EQ(body, "seen:hello");
    EXPECT_EQ(headers["Content-Type"].asString(), "text/plain");
    EXPECT_EQ(headers["Content-Encoding"].asString(), "gzip");
    EXPECT_FALSE(headers.isMember("Content-Length"));
    EXPECT_FALSE(headers.isMember("Connection"));

    const std::string head = server.lastHead();
    EXPECT_NE(head.find("PUT /api/config?x=1 HTTP/1.1"), std::string::npos);
    EXPECT_NE(head.find("X-Hms-Remote: " + requestSecret()), std::string::npos);
    EXPECT_EQ(head.find("forged"), std::string::npos);
    EXPECT_EQ(head.find("evil"), std::string::npos);
    EXPECT_NE(head.find("X-Hms-Remote-Phone: abcdef0123456789"), std::string::npos);
    EXPECT_NE(head.find("Accept-Encoding: gzip"), std::string::npos);
}

TEST(RemoteForwarder, NoListenerMeansNoHead) {
    TinyHttp server([](const std::string&, const std::string&) { return std::string(); });
    const uint16_t port = server.port();
    auto fwd = makeLocalForwarder(static_cast<uint16_t>(port == 65535 ? 1 : port + 1), "s");
    bool head = false;
    ResponseSink sink;
    sink.head = [&](int, const Json::Value&) { head = true; return true; };
    sink.body = [](const std::string&) { return true; };
    std::atomic<bool> cancelled{false};
    Request req;
    req.method = "GET";
    req.path   = "/";
    fwd(req, sink, cancelled);
    EXPECT_FALSE(head);
}

TEST(RemoteForwarder, OnlyTheRightSecretCountsAsTheTunnel) {
    EXPECT_TRUE(cameThroughTunnel(requestSecret()));
    EXPECT_FALSE(cameThroughTunnel(""));
    EXPECT_FALSE(cameThroughTunnel("forged"));
    std::string almost = requestSecret();
    almost.back() = almost.back() == 'a' ? 'b' : 'a';
    EXPECT_FALSE(cameThroughTunnel(almost));
}

// ---- R1, R2, R3: the control socket against an in-memory relay --------------------

namespace {

RemoteRelay::Timing fastTiming() {
    RemoteRelay::Timing t;
    t.connect_timeout = 1000ms;
    t.tunnel_timeout  = 1000ms;
    t.handshake_wait  = 1000ms;
    t.backoff_min     = 20ms;
    t.backoff_max     = 100ms;
    t.replaced_wait   = 200ms;
    return t;
}

std::string stateOf(RemoteRelay& r) { return r.status()["state"].asString(); }

}  // namespace

TEST(RemoteRelay, OffHoldsNoSocketAndNoTokenSaysSo) {
    remotefake::FakeRelay relay;
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "off"; }));
    r.apply({true, ""});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "no_token"; }));
    EXPECT_EQ(relay.count("/v1/install"), 0u);
    r.stop();
}

TEST(RemoteRelay, ConnectsWithTheTokenAndInstallAndKeepsTheHello) {
    remotefake::FakeRelay relay;
    RemoteRelay r(relay.factory(), "inst-1", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "cpd_hms_x"});
    auto c = relay.waitOpened("/v1/install", 1);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->ep.host, "hms.cpapdash.com");
    EXPECT_EQ(c->ep.port, 443);
    EXPECT_TRUE(c->ep.tls);
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    EXPECT_EQ(c->install_end->token, "cpd_hms_x");
    EXPECT_EQ(c->install_end->install_id, "inst-1");
    c->relay_end->sendText(R"({"type":"hello","name":"hms-abc","address":"hms-abc.hms.cpapdash.com"})");
    c->relay_end->sendText(R"({"type":"whatever"})");   // ignored
    EXPECT_TRUE(eventually([&] { return r.status()["address"].asString() == "hms-abc.hms.cpapdash.com"; }));
    EXPECT_EQ(stateOf(r), "connected");
    r.stop();
}

TEST(RemoteRelay, SwitchedOffItSaysOffAndCloses) {
    remotefake::FakeRelay relay;
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    auto c = relay.waitOpened("/v1/install", 1);
    ASSERT_TRUE(c);
    ASSERT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    r.apply({false, "t"});
    auto f = c->relay_end->next(2000ms);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->kind, remotefake::Frame::Kind::Text);
    EXPECT_EQ(f->text, R"({"type":"off"})");
    auto g = c->relay_end->next(2000ms);
    ASSERT_TRUE(g);
    EXPECT_EQ(g->kind, remotefake::Frame::Kind::Closed);
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "off"; }));
    r.stop();
}

TEST(RemoteRelay, SwitchedOffWithNoTokenClosesAndNeverDialsAgain) {
    // hms-cpap SDD-105 (Disconnect from CpapDash): the switch off and the token
    // cleared together. The open socket closes and the relay does not dial again.
    remotefake::FakeRelay relay;
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    auto c = relay.waitOpened("/v1/install", 1);
    ASSERT_TRUE(c);
    ASSERT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    r.apply({false, ""});
    auto f = c->relay_end->next(2000ms);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->kind, remotefake::Frame::Kind::Text);
    EXPECT_EQ(f->text, R"({"type":"off"})");
    auto g = c->relay_end->next(2000ms);
    ASSERT_TRUE(g);
    EXPECT_EQ(g->kind, remotefake::Frame::Kind::Closed);
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "off"; }));
    // Well past backoff_max (100 ms in fastTiming): still one connection in all.
    std::this_thread::sleep_for(600ms);
    EXPECT_EQ(relay.count("/v1/install"), 1u);
    r.stop();
}

TEST(RemoteRelay, A401StopsUntilTheTokenChanges) {
    remotefake::FakeRelay relay;
    relay.next_control.ok          = false;
    relay.next_control.http_status = 401;
    relay.next_control.http_body   = R"({"error":"unauthorized","message":"token not valid"})";
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "bad"});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "token_refused"; }));
    EXPECT_EQ(r.status()["message"].asString(), "token not valid");
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(relay.count("/v1/install"), 1u);   // no retry on the same token
    relay.next_control = {};
    r.apply({true, "good"});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    r.stop();
}

TEST(RemoteRelay, A409SaysTheOtherAccountAndStops) {
    remotefake::FakeRelay relay;
    relay.next_control.ok          = false;
    relay.next_control.http_status = 409;
    relay.next_control.http_body   = R"({"error":"conflict","message":"linked to another CpapDash account"})";
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "other_account"; }));
    EXPECT_EQ(r.status()["message"].asString(), "linked to another CpapDash account");
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(relay.count("/v1/install"), 1u);
    r.stop();
}

TEST(RemoteRelay, A402SaysTheRelaysWordsAndWaitsLong) {
    remotefake::FakeRelay relay;
    relay.next_control.ok          = false;
    relay.next_control.http_status = 402;
    relay.next_control.http_body   = R"({"error":"no_plan","message":"Remote access needs the Remote plan or Pro."})";
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    auto t = fastTiming();
    t.no_plan_wait = 400ms;
    r.setTiming(t);
    r.start();
    r.apply({true, "t"});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "no_plan"; }));
    EXPECT_EQ(r.status()["message"].asString(), "Remote access needs the Remote plan or Pro.");
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(relay.count("/v1/install"), 1u) << "not the 1 s backoff";
    EXPECT_TRUE(eventually([&] { return relay.count("/v1/install") >= 2; }, 2000)) << "asked again later";
    r.stop();
}

// platform SDD-080 D10: while Remote is dark the relay says not_available;
// asked again slowly, so the day it opens a switched-on install connects.
TEST(RemoteRelay, NotAvailableYetIsItsOwnStateAndWaitsLong) {
    remotefake::FakeRelay relay;
    relay.next_control.ok          = false;
    relay.next_control.http_status = 402;
    relay.next_control.http_body   = R"({"error":"not_available","message":"This feature is not available yet"})";
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    auto t = fastTiming();
    t.no_plan_wait = 400ms;
    r.setTiming(t);
    r.start();
    r.apply({true, "t"});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "not_available"; }));
    EXPECT_EQ(r.status()["message"].asString(), "This feature is not available yet");
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(relay.count("/v1/install"), 1u) << "not the 1 s backoff";
    EXPECT_TRUE(eventually([&] { return relay.count("/v1/install") >= 2; }, 2000)) << "asked again later";
    r.stop();
}

// identity SDD-004 D10: the fourth install is told so, and asks again slowly
// (removing one in the app frees the slot), unlike another account's 409.
TEST(RemoteRelay, TheInstallLimitWaitsLongAndAsksAgain) {
    remotefake::FakeRelay relay;
    relay.next_control.ok          = false;
    relay.next_control.http_status = 409;
    relay.next_control.http_body =
        R"({"error":"install_limit","message":"This CpapDash account already has 3 hms-cpaps with Remote on."})";
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    auto t = fastTiming();
    t.no_plan_wait = 400ms;
    r.setTiming(t);
    r.start();
    r.apply({true, "t"});
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "install_limit"; }));
    EXPECT_TRUE(eventually([&] { return relay.count("/v1/install") >= 2; }, 2000)) << "asked again later";
    r.stop();
}

// platform SDD-080 D10: the page's GET asks the relay; the watch frames carry
// the last answer and never ask themselves.
TEST(RemoteService, ThePageAsksWhetherTheRelayAnswers) {
    const fs::path d = tempDir("probe");
    RemoteService svc(d.string(), nullptr, "install-1", "test", nullptr);
    int asked = 0;
    bool up   = false;
    svc.setRelayProbe([&] { ++asked; return up; });
    EXPECT_FALSE(svc.getForPage().body["relay_available"].asBool());
    EXPECT_EQ(asked, 1);
    EXPECT_FALSE(svc.get().body["relay_available"].asBool()) << "the last answer";
    EXPECT_EQ(asked, 1) << "get() never asks";
    up = true;
    EXPECT_TRUE(svc.getForPage().body["relay_available"].asBool());
    fs::remove_all(d);
}

TEST(RemoteRelay, A503TriesAgainWithBackoff) {
    remotefake::FakeRelay relay;
    relay.next_control.ok          = false;
    relay.next_control.http_status = 503;
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    EXPECT_TRUE(eventually([&] { return relay.count("/v1/install") >= 3; }));
    EXPECT_EQ(stateOf(r), "connecting");
    r.stop();
}

TEST(RemoteRelay, ARevokedTokenCloseStopsAndReplacedWaits) {
    remotefake::FakeRelay relay;
    RemoteRelay r(relay.factory(), "inst", "test", nullptr);
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    auto c = relay.waitOpened("/v1/install", 1);
    ASSERT_TRUE(c);
    ASSERT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    // 4005: another copy of this install took the socket; wait, then try again.
    c->relay_end->closeWith(4005, "replaced");
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "replaced"; }));
    auto c2 = relay.waitOpened("/v1/install", 2, 3000);
    ASSERT_TRUE(c2);
    ASSERT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));

    // 1008: the token was revoked; no new socket until the token changes.
    c2->relay_end->closeWith(1008, "token revoked");
    EXPECT_TRUE(eventually([&] { return stateOf(r) == "token_refused"; }));
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(relay.count("/v1/install"), 2u);
    r.apply({true, "new"});
    EXPECT_TRUE(eventually([&] { return relay.count("/v1/install") == 3; }));
    r.stop();
}

TEST(RemoteRelay, ADialOpensATunnelThatCarriesAPairedPhone) {
    remotefake::FakeRelay relay;
    const KeyPair install = generateKeyPair(), phone = generateKeyPair();
    RemoteRelay r(relay.factory(), "inst", "test", [&] {
        ChannelDeps d;
        d.install_key = install;
        d.is_paired   = [&](const Bytes& k) { return k == phone.pub; };
        d.forward     = [](const Request& q, ResponseSink& s, const std::atomic<bool>&) {
            s.head(200, Json::Value(Json::objectValue));
            s.body(q.path);
        };
        return d;
    });
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    auto c = relay.waitOpened("/v1/install", 1);
    ASSERT_TRUE(c);
    ASSERT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    const std::string tid = "0123456789abcdef0123456789abcdef";
    c->relay_end->sendText(R"({"type":"dial","tunnel":")" + tid + R"("})");
    auto t = relay.waitOpened("/v1/install/tunnel", 1);
    ASSERT_TRUE(t);
    ASSERT_EQ(t->ep.headers.size(), 1u);
    EXPECT_EQ(t->ep.headers[0].first, "X-Hms-Tunnel");
    EXPECT_EQ(t->ep.headers[0].second, tid);

    remotefake::TestPhone p(*t->relay_end, phone, install.pub);
    ASSERT_TRUE(p.open());
    // Read only now: the tunnel's thread sets the token in connect(), after
    // waitOpened() has returned. An open channel means connect() is done.
    EXPECT_EQ(t->install_end->token, "t");
    p.request(1, "GET", "/api/dashboard");
    EXPECT_EQ(p.wait(1).body, "/api/dashboard");
    EXPECT_TRUE(eventually([&] { return r.openChannels() == 1; }));

    // A dial with a malformed id opens nothing.
    c->relay_end->sendText(R"({"type":"dial","tunnel":"../etc"})");
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(relay.count("/v1/install/tunnel"), 1u);
    r.stop();
}

TEST(RemoteRelay, RemoveClosesOnlyThatPhoneAndOffClosesEveryone) {
    remotefake::FakeRelay relay;
    const KeyPair install = generateKeyPair(), a = generateKeyPair(), b = generateKeyPair();
    RemoteRelay r(relay.factory(), "inst", "test", [&] {
        ChannelDeps d;
        d.install_key = install;
        d.is_paired   = [&](const Bytes& k) { return k == a.pub || k == b.pub; };
        d.forward     = [](const Request&, ResponseSink& s, const std::atomic<bool>&) {
            s.head(200, Json::Value(Json::objectValue));
            s.body("ok");
        };
        return d;
    });
    r.setTiming(fastTiming());
    r.start();
    r.apply({true, "t"});
    auto c = relay.waitOpened("/v1/install", 1);
    ASSERT_TRUE(c);
    ASSERT_TRUE(eventually([&] { return stateOf(r) == "connected"; }));
    c->relay_end->sendText(R"({"type":"dial","tunnel":"00000000000000000000000000000001"})");
    auto ta = relay.waitOpened("/v1/install/tunnel", 1);
    ASSERT_TRUE(ta);
    remotefake::TestPhone pa(*ta->relay_end, a, install.pub);
    ASSERT_TRUE(pa.open());
    c->relay_end->sendText(R"({"type":"dial","tunnel":"00000000000000000000000000000002"})");
    auto tb = relay.waitOpened("/v1/install/tunnel", 2);
    ASSERT_TRUE(tb);
    remotefake::TestPhone pb(*tb->relay_end, b, install.pub);
    ASSERT_TRUE(pb.open());
    ASSERT_TRUE(eventually([&] { return r.openChannels() == 2; }));

    r.closePhone(keyId(a.pub));
    EXPECT_TRUE(eventually([&] {
        pa.pump(20ms);
        return pa.closed();
    }));
    pb.request(1, "GET", "/api/x");
    EXPECT_EQ(pb.wait(1).body, "ok");   // the other phone keeps reading
    EXPECT_FALSE(pb.closed());

    r.apply({false, "t"});
    EXPECT_TRUE(eventually([&] {
        pb.pump(20ms);
        return pb.closed();
    }));
    r.stop();
}

// ---- Live: a running hms-cpap, the real relay, CloudFront -------------------------
//
// Skipped unless REMOTE_LIVE_HMS (the running hms-cpap, "http://127.0.0.1:18893"),
// REMOTE_LIVE_HOST (its address, "<name>.hms.cpapdash.com") and REMOTE_LIVE_LOGIN
// (an app login of the install's account) are set. The phone pairs at "home"
// over REMOTE_LIVE_HMS, then reads through the relay, is refused pairing through
// the tunnel, and is removed.

namespace {

struct Http {
    long        status = 0;
    std::string body;
};

size_t keepAll(char* p, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(p, s * n);
    return s * n;
}

Http httpCall(const std::string& method, const std::string& url, const std::string& body = {}) {
    Http out;
    CURL* c = curl_easy_init();
    struct curl_slist* h = curl_slist_append(nullptr, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    if (!body.empty()) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, keepAll);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out.body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out.status);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    return out;
}

}  // namespace

TEST(RemoteLive, APairedPhoneReadsThroughTheRealRelay) {
    const char* hms   = std::getenv("REMOTE_LIVE_HMS");
    const char* host  = std::getenv("REMOTE_LIVE_HOST");
    const char* login = std::getenv("REMOTE_LIVE_LOGIN");
    if (!hms || !host || !login) GTEST_SKIP() << "REMOTE_LIVE_HMS, REMOTE_LIVE_HOST and REMOTE_LIVE_LOGIN not set";

    // Pairing, at home.
    const KeyPair phone = generateKeyPair();
    Json::Value ask(Json::objectValue);
    ask["phone_key"] = toHex(phone.pub);
    ask["name"]      = "Live test phone";
    const Http started = httpCall("POST", std::string(hms) + "/api/remote/pair", remotefake::json(ask));
    ASSERT_EQ(started.status, 200) << started.body;
    const Json::Value p = remotefake::parse(started.body);
    const Bytes install_key = fromHex(p["install_key"].asString());
    ASSERT_EQ(install_key.size(), kKeyLen);
    EXPECT_EQ(p["code"].asString(), pairingCode(install_key, phone.pub));
    const std::string req_id = p["request_id"].asString();
    ASSERT_EQ(httpCall("POST", std::string(hms) + "/api/remote/pair/" + req_id + "/confirm").status, 200);

    // Through CloudFront and the relay, with the app's login.
    hms_cpap::CpapDashEndpoint ep;
    ep.host = host;
    ep.path = "/v1/tunnel";
    auto link = hms_cpap::makeCpapDashLink(ep);
    ASSERT_TRUE(link);
    const auto c = link->connect(login, "", "hms-cpap-live-test", 15000ms);
    ASSERT_TRUE(c.ok) << c.error << " " << c.http_status << " " << c.http_body;
    remotefake::TestPhone tp(*link, phone, install_key);
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(tp.open(15000));
    std::cout << "[live] handshake through the relay in "
              << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()
              << " ms" << std::endl;

    tp.request(1, "GET", "/api/remote");
    const auto r1 = tp.wait(1, 15000);
    EXPECT_EQ(r1.status, 200);
    EXPECT_EQ(remotefake::parse(r1.body)["state"].asString(), "connected");

    Json::Value again(Json::objectValue);
    again["phone_key"] = toHex(generateKeyPair().pub);
    tp.request(3, "POST", "/api/remote/pair", remotefake::json(again));
    const auto r3 = tp.wait(3, 15000);
    EXPECT_EQ(r3.status, 403);   // R5: pairing only at home
    EXPECT_EQ(remotefake::parse(r3.body)["error"].asString(), "pair_at_home");

    Json::Value gz(Json::objectValue);
    gz["Accept-Encoding"] = "gzip";
    tp.request(5, "GET", "/api/config", {}, gz);
    const auto r5 = tp.wait(5, 15000);
    EXPECT_EQ(r5.status, 200);
    std::cout << "[live] /api/config: " << r5.body.size() << " B, Content-Encoding "
              << r5.headers.get("Content-Encoding", "none").asString() << std::endl;

    // Remove: the channel ends.
    ASSERT_EQ(httpCall("DELETE", std::string(hms) + "/api/remote/phones/" + keyId(phone.pub)).status, 200);
    EXPECT_TRUE(eventually([&] {
        tp.pump(50ms);
        return tp.closed();
    }, 10000));
    link->close();
}
