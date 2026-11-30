// SDD-085: one connection's state machine, driven by bytes: credit flow both
// ways, an ack for every machine message, the pairing steps (code needed,
// code not needed, a code or a key refused) and the reads once ready.

#include "PrismaTestMachine.h"
#include "clients/PrismaProtocol.h"

#include <gtest/gtest.h>

using namespace hms_cpap::prisma;
using prismatest::machineFrame;
using prismatest::str;

namespace {

/// A session wired to a synthetic machine, with no transport.
struct Bench {
    PrismaKey key = *PrismaKey::generate();
    Session s{key, 20};
    prismatest::Machine m;
    FrameReader to_machine;
    std::vector<Bytes> credit_writes;
    int data_writes = 0;

    Bench() {
        m.deliver = [this](const Bytes& b) { s.onData(b); };
        m.credit = [this](const Bytes& b) { s.onCredits(b); };
    }

    /// Writes what the session lets go, until it has nothing more that may go.
    void flush() {
        for (int round = 0; round < 50; ++round) {
            auto o = s.take();
            credit_writes.insert(credit_writes.end(), o.credits.begin(), o.credits.end());
            if (o.data.empty()) return;
            for (const auto& d : o.data) {
                ++data_writes;
                for (const auto& f : to_machine.feed(d)) m.onFrame(f);
            }
        }
    }
    void up() {
        s.begin();
        m.linkUp();
        flush();
    }
    std::vector<std::string> sent() const { return m.sent(); }
};

int count(const std::vector<std::string>& v, const std::string& x) {
    return static_cast<int>(std::count(v.begin(), v.end(), x));
}

}  // namespace

TEST(PrismaSession, GrantsFortyAtTheStart) {
    Bench b;
    b.s.begin();
    const auto o = b.s.take();
    ASSERT_EQ(o.credits.size(), 1u);
    EXPECT_EQ(o.credits[0], Bytes{40});
    EXPECT_EQ(b.s.rxLeft(), 40);
}

TEST(PrismaSession, GrantsFortyMoreOnceTwentyOrFewerAreLeft) {
    Bench b;
    b.s.begin();
    b.s.take();
    // 19 packets leave 21: no grant yet.
    for (int i = 0; i < 19; ++i) b.s.onData(Bytes{});
    EXPECT_TRUE(b.s.take().credits.empty());
    EXPECT_EQ(b.s.rxLeft(), 21);
    // The 20th leaves 20: 40 more.
    b.s.onData(Bytes{});
    const auto o = b.s.take();
    ASSERT_EQ(o.credits.size(), 1u);
    EXPECT_EQ(o.credits[0], Bytes{40});
    EXPECT_EQ(b.s.rxLeft(), 60);
}

TEST(PrismaSession, NeverSendsWithoutCredits) {
    Bench b;
    b.s.begin();
    b.s.take();
    // The machine asks for the code; the ack waits: no credit yet.
    b.s.onData(machineFrame(1, "app_passkey_get", str("true")));
    EXPECT_GT(b.s.pendingPackets(), 0u);
    EXPECT_TRUE(b.s.take().data.empty());
    // Two credits: exactly two packets go, the rest wait.
    b.s.onCredits(Bytes{2});
    const size_t before = b.s.pendingPackets();
    const auto o = b.s.take();
    EXPECT_EQ(o.data.size(), std::min<size_t>(2, before));
    EXPECT_EQ(b.s.txCredits(), 0);
    EXPECT_EQ(b.s.pendingPackets(), before - o.data.size());
    EXPECT_TRUE(b.s.take().data.empty());
    // More credits let the rest go.
    b.s.onCredits(Bytes{100});
    EXPECT_EQ(b.s.take().data.size(), before - o.data.size());
}

TEST(PrismaSession, PacketsAreCutToThePieceSize) {
    Bench b;
    b.s.begin();
    b.s.onCredits(Bytes{200});
    b.s.onData(machineFrame(1, "app_passkey_get", str("false")));   // the key goes now
    const auto o = b.s.take();
    ASSERT_FALSE(o.data.empty());
    for (const auto& d : o.data) EXPECT_LE(d.size(), 20u);
}

TEST(PrismaSession, EveryMachineMessageIsAcked) {
    Bench b;
    b.up();
    b.m.push("lockstate_set", "locked");
    b.m.push("diagnosis_state_set", "inactive,0");
    b.flush();
    // app_passkey_get, lockstate_set and diagnosis_state_set: three acks.
    EXPECT_EQ(count(b.sent(), "ack"), 3);
}

TEST(PrismaSession, CodeNeededThenKeyThenReady) {
    Bench b;
    b.up();
    EXPECT_TRUE(b.s.machineSpoke());
    EXPECT_TRUE(b.s.codeAsked());
    EXPECT_EQ(b.s.step(), Session::Step::NeedCode);
    // Nothing is read before the key is in.
    EXPECT_FALSE(b.s.request("therapy_get").has_value());
    EXPECT_FALSE(b.s.code("12a4"));
    EXPECT_FALSE(b.s.code("123"));
    ASSERT_TRUE(b.s.code("4321"));
    b.flush();
    EXPECT_EQ(b.s.step(), Session::Step::Ready);
    EXPECT_EQ(b.m.registered_key, b.key.publicDer());
    const auto names = b.sent();
    const auto code_at = std::find(names.begin(), names.end(), "app_passkey_set");
    const auto key_at = std::find(names.begin(), names.end(), "app_public_key_set");
    ASSERT_NE(code_at, names.end());
    ASSERT_NE(key_at, names.end());
    EXPECT_LT(code_at, key_at);
}

TEST(PrismaSession, CodeNotNeededSendsTheKeyStraightAway) {
    Bench b;
    b.m.bond_known = true;
    b.m.registered_key = b.key.publicDer();
    b.up();
    EXPECT_FALSE(b.s.codeAsked());
    EXPECT_EQ(b.s.step(), Session::Step::Ready);
    EXPECT_EQ(count(b.sent(), "app_passkey_set"), 0);
    EXPECT_EQ(count(b.sent(), "app_public_key_set"), 1);
}

TEST(PrismaSession, AnotherKeyIsRefused) {
    Bench b;
    b.m.bond_known = true;
    b.m.registered_key = PrismaKey::generate()->publicDer();
    b.up();
    EXPECT_EQ(b.s.step(), Session::Step::KeyRefused);
    EXPECT_FALSE(b.s.request("therapy_get").has_value());
}

TEST(PrismaSession, AWrongCodeIsRefused) {
    Bench b;
    b.up();
    ASSERT_TRUE(b.s.code("0000"));
    b.flush();
    EXPECT_EQ(b.s.step(), Session::Step::CodeRefused);
    EXPECT_EQ(count(b.sent(), "app_public_key_set"), 0);
}

TEST(PrismaSession, ReadsAreSignedAndAnswered) {
    Bench b;
    b.up();
    b.s.code("4321");
    b.flush();
    ASSERT_EQ(b.s.step(), Session::Step::Ready);
    b.s.takeMessages();
    const auto mid = b.s.request("device_ident_get");
    ASSERT_TRUE(mid.has_value());
    EXPECT_EQ(*mid % 2, 0u);   // this side's ids are even
    b.flush();
    EXPECT_EQ(b.m.bad_signatures, 0);
    EXPECT_EQ(b.m.unsigned_requests, 0);
    bool answered = false;
    for (const auto& m : b.s.takeMessages())
        if (m.mid == *mid && m.name == "device_ident_set") {
            answered = true;
            EXPECT_EQ(parseIdentity(m.text()).serial, "00000001");
        }
    EXPECT_TRUE(answered);
}

TEST(PrismaSession, AMultipartAnswerArrivesWhole) {
    Bench b;
    b.up();
    b.s.code("4321");
    b.flush();
    b.s.takeMessages();
    const auto mid = b.s.request("sd2cloud_get");
    ASSERT_TRUE(mid.has_value());
    b.flush();
    int seen = 0;
    for (const auto& m : b.s.takeMessages())
        if (m.name == "sd2cloud_set") {
            ++seen;
            EXPECT_EQ(m.mid, *mid);
            EXPECT_GE(m.parts, 2);
            EXPECT_TRUE(m.crc_ok);
            EXPECT_EQ(trimPadding(m.payload).rfind("{\"configuration\"", 0), 0u);
        }
    EXPECT_EQ(seen, 1);
    // One ack for the joined answer, not one per part.
    EXPECT_EQ(b.s.crcFailures(), 0);
}
