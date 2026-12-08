#include <gtest/gtest.h>

#include "services/SupportLogs.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace sl = hms_cpap::support_logs;
using sl::base64;
using sl::DiagAnswer;
using sl::diagnosticsFrames;
using sl::kDiagMaxBytes;
using sl::maskText;

// The support log read over the CpapDash socket. Every file here is written
// by the test in a temporary directory; nothing reads a real log, and every
// "secret" is made up.

namespace {

Json::Value parse(const std::string& text) {
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::istringstream in(text);
    Json::parseFromStream(rb, in, &v, nullptr);
    return v;
}

Json::Value request(Json::UInt64 req_id, int lines, bool follow) {
    Json::Value v;
    v["t"]      = "logs";
    v["req_id"] = req_id;
    v["lines"]  = lines;
    v["follow"] = follow;
    return v;
}

std::vector<std::string> linesOf(const std::vector<std::string>& frames) {
    std::vector<std::string> out;
    for (const auto& f : frames) {
        const auto v = parse(f);
        if (v["t"].asString() != "logs") continue;
        for (const auto& l : v["lines"]) out.push_back(l.asString());
    }
    return out;
}

std::string reasonOf(const std::vector<std::string>& frames) {
    for (const auto& f : frames) {
        const auto v = parse(f);
        if (v["t"].asString() == "logs_end") return v["reason"].asString();
    }
    return "";
}

class SupportLogsTest : public ::testing::Test {
protected:
    fs::path dir_, file_;
    sl::Stream::Clock::time_point t0_ = sl::Stream::Clock::now();
    const std::vector<std::string> none_;

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("supportlogs_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
        file_ = dir_ / "hms-cpap.log";
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    void append(const std::string& text) {
        std::ofstream f(file_, std::ios::binary | std::ios::app);
        f << text;
    }
    std::string path() const { return file_.string(); }
};

// ── the owner's leave ──────────────────────────────────────────────────────

TEST_F(SupportLogsTest, WithTheSettingOffARequestIsRefusedAndNoLineLeaves) {
    append("one\ntwo\n");
    sl::Stream s;
    const auto out = s.onRequest(request(7, 100, true), /*allowed=*/false, path(), none_, t0_);
    ASSERT_EQ(out.size(), 1u);
    const auto v = parse(out[0]);
    EXPECT_EQ(v["t"].asString(), "logs_end");
    EXPECT_EQ(v["req_id"].asUInt64(), 7u);
    EXPECT_EQ(v["reason"].asString(), "refused");
    EXPECT_FALSE(s.following());
    EXPECT_TRUE(linesOf(out).empty());
    // And nothing follows later.
    append("three\n");
    EXPECT_TRUE(s.tick(false, path(), none_, t0_ + std::chrono::seconds(5)).empty());
}

TEST_F(SupportLogsTest, TurningTheSettingOffEndsAStreamThatIsRunning) {
    append("one\n");
    sl::Stream s;
    s.onRequest(request(3, 10, true), true, path(), none_, t0_);
    ASSERT_TRUE(s.following());
    append("written after the owner said no\n");
    const auto out = s.tick(/*allowed=*/false, path(), none_, t0_ + std::chrono::seconds(2));
    EXPECT_EQ(reasonOf(out), "off");
    EXPECT_TRUE(linesOf(out).empty()) << "the line written after is not sent";
    EXPECT_FALSE(s.following());
}

// ── the tail, and following it ─────────────────────────────────────────────

TEST_F(SupportLogsTest, ARequestAnswersTheTailAndWithoutFollowEnds) {
    append("a\nb\nc\nd\n");
    sl::Stream s;
    const auto out = s.onRequest(request(1, 2, false), true, path(), none_, t0_);
    EXPECT_EQ(linesOf(out), (std::vector<std::string>{"c", "d"}));
    EXPECT_EQ(reasonOf(out), "stopped");
    EXPECT_FALSE(s.following());
    const auto first = parse(out[0]);
    EXPECT_EQ(first["end"].asUInt64(), 8u);
    EXPECT_FALSE(first["file_id"].asString().empty());
}

TEST_F(SupportLogsTest, FollowSendsOnlyWhatWasWrittenSince) {
    append("a\nb\n");
    sl::Stream s;
    const auto first = s.onRequest(request(9, 50, true), true, path(), none_, t0_);
    EXPECT_EQ(linesOf(first), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(reasonOf(first), "");
    ASSERT_TRUE(s.following());

    // Nothing new: nothing is sent, not an empty frame.
    EXPECT_TRUE(s.tick(true, path(), none_, t0_ + std::chrono::seconds(2)).empty());

    append("c\nhalf a li");
    auto out = s.tick(true, path(), none_, t0_ + std::chrono::seconds(4));
    EXPECT_EQ(linesOf(out), (std::vector<std::string>{"c"})) << "a line still being written waits";
    EXPECT_EQ(parse(out.at(0))["req_id"].asUInt64(), 9u);

    append("ne\n");
    out = s.tick(true, path(), none_, t0_ + std::chrono::seconds(6));
    EXPECT_EQ(linesOf(out), (std::vector<std::string>{"half a line"}));
}

TEST_F(SupportLogsTest, FollowIsNotAskedMoreOftenThanItsInterval) {
    append("a\n");
    sl::Stream s;
    s.onRequest(request(1, 10, true), true, path(), none_, t0_);
    append("b\n");
    EXPECT_TRUE(s.tick(true, path(), none_, t0_ + std::chrono::milliseconds(200)).empty());
    EXPECT_EQ(linesOf(s.tick(true, path(), none_, t0_ + std::chrono::milliseconds(1100))),
              (std::vector<std::string>{"b"}));
}

TEST_F(SupportLogsTest, FollowGoesOnAcrossARotation) {
    append("old 1\nold 2\n");
    sl::Stream s;
    s.onRequest(request(1, 10, true), true, path(), none_, t0_);
    // The log rotates: the old file moves away and a new one starts.
    fs::rename(file_, dir_ / "hms-cpap.log.1");
    append("new 1\n");
    const auto out = s.tick(true, path(), none_, t0_ + std::chrono::seconds(2));
    EXPECT_EQ(linesOf(out), (std::vector<std::string>{"new 1"}));
    EXPECT_TRUE(parse(out.at(0))["rotated"].asBool());
    append("new 2\n");
    EXPECT_EQ(linesOf(s.tick(true, path(), none_, t0_ + std::chrono::seconds(4))),
              (std::vector<std::string>{"new 2"}));
}

TEST_F(SupportLogsTest, ALongTailGoesInSeveralFrames) {
    std::string text;
    for (int i = 0; i < 450; ++i) text += "line " + std::to_string(i) + "\n";
    append(text);
    sl::Stream s;
    const auto out = s.onRequest(request(1, 450, false), true, path(), none_, t0_);
    int frames = 0;
    for (const auto& f : out)
        if (parse(f)["t"].asString() == "logs") {
            ++frames;
            EXPECT_LE(parse(f)["lines"].size(), sl::kFrameLines);
        }
    EXPECT_EQ(frames, 3);
    EXPECT_EQ(linesOf(out).size(), 450u);
    EXPECT_EQ(linesOf(out).front(), "line 0");
    EXPECT_EQ(linesOf(out).back(), "line 449");
}

TEST_F(SupportLogsTest, MoreThanTheCapIsNeverAnswered) {
    std::string text;
    for (int i = 0; i < 2100; ++i) text += "x\n";
    append(text);
    sl::Stream s;
    EXPECT_EQ(linesOf(s.onRequest(request(1, 999999, false), true, path(), none_, t0_)).size(),
              sl::kMaxLines);
}

// ── how a stream ends ──────────────────────────────────────────────────────

TEST_F(SupportLogsTest, AStopEndsItsStreamAndAnotherStreamsStopDoesNot) {
    append("a\n");
    sl::Stream s;
    s.onRequest(request(5, 10, true), true, path(), none_, t0_);
    Json::Value other;
    other["t"] = "logs_stop";
    other["req_id"] = 6;
    EXPECT_TRUE(s.onStop(other).empty());
    EXPECT_TRUE(s.following());
    Json::Value mine;
    mine["t"] = "logs_stop";
    mine["req_id"] = 5;
    EXPECT_EQ(reasonOf(s.onStop(mine)), "stopped");
    EXPECT_FALSE(s.following());
    EXPECT_TRUE(s.onStop(mine).empty()) << "a second stop says nothing";
}

TEST_F(SupportLogsTest, AFollowedStreamEndsByItselfAndARequestRenewsIt) {
    append("a\n");
    sl::Stream s;
    s.onRequest(request(1, 10, true), true, path(), none_, t0_);
    // Renewed at ten minutes: it lives fifteen more from there.
    s.onRequest(request(1, 0, true), true, path(), none_, t0_ + std::chrono::minutes(10));
    EXPECT_TRUE(s.following());
    EXPECT_TRUE(s.tick(true, path(), none_, t0_ + std::chrono::minutes(20)).empty());
    EXPECT_TRUE(s.following());
    const auto out = s.tick(true, path(), none_, t0_ + std::chrono::minutes(25) + std::chrono::seconds(1));
    EXPECT_EQ(reasonOf(out), "expired");
    EXPECT_FALSE(s.following());
}

TEST_F(SupportLogsTest, ANewRequestTakesThePlaceOfTheOneRunning) {
    append("a\n");
    sl::Stream s;
    s.onRequest(request(1, 10, true), true, path(), none_, t0_);
    const auto out = s.onRequest(request(2, 10, true), true, path(), none_, t0_ + std::chrono::seconds(1));
    const auto first = parse(out.at(0));
    EXPECT_EQ(first["t"].asString(), "logs_end");
    EXPECT_EQ(first["req_id"].asUInt64(), 1u);
    EXPECT_EQ(first["reason"].asString(), "replaced");
    append("b\n");
    const auto next = s.tick(true, path(), none_, t0_ + std::chrono::seconds(3));
    EXPECT_EQ(parse(next.at(0))["req_id"].asUInt64(), 2u);
}

TEST_F(SupportLogsTest, WithNoLogKeptTheAnswerSaysSo) {
    sl::Stream s;
    EXPECT_EQ(reasonOf(s.onRequest(request(1, 10, true), true, "", none_, t0_)), "no_log");
    EXPECT_EQ(reasonOf(s.onRequest(request(2, 10, true), true, (dir_ / "absent.log").string(), none_, t0_)),
              "no_log");
    EXPECT_FALSE(s.following());
}

TEST_F(SupportLogsTest, AConnectionThatEndsTakesItsStreamWithIt) {
    append("a\n");
    sl::Stream s;
    s.onRequest(request(1, 10, true), true, path(), none_, t0_);
    s.reset();
    append("b\n");
    EXPECT_TRUE(s.tick(true, path(), none_, t0_ + std::chrono::seconds(5)).empty());
}

// ── what a line may carry ──────────────────────────────────────────────────

TEST(SupportLogsMask, AConfiguredSecretNeverLeavesInALine) {
    const std::vector<std::string> secrets{"made-up-token-0123456789", "hunter2hunter2"};
    EXPECT_EQ(sl::maskSecrets("link: connecting with made-up-token-0123456789 now", secrets),
              "link: connecting with *** now");
    EXPECT_EQ(sl::maskSecrets("mqtt user=cpap pass hunter2hunter2 and again hunter2hunter2", secrets),
              "mqtt user=cpap pass *** and again ***");
    // A short one would mask ordinary words, so it is not searched for.
    EXPECT_EQ(sl::maskSecrets("the on switch is on", {"on"}), "the on switch is on");
}

TEST(SupportLogsMask, WhatLooksLikeACredentialIsMaskedByItsShape) {
    const std::vector<std::string> none;
    EXPECT_EQ(sl::maskSecrets("Authorization: Bearer abc.def.ghi", none), "Authorization: ***");
    EXPECT_EQ(sl::maskSecrets("header bearer abc.def.ghi sent", none), "header bearer *** sent");
    EXPECT_EQ(sl::maskSecrets("GET /x?token=abc123&day=20260101", none), "GET /x?token=***&day=20260101");
    EXPECT_EQ(sl::maskSecrets(R"({"password":"s3cret","user":"me"})", none),
              R"({"password":"***","user":"me"})");
    EXPECT_EQ(sl::maskSecrets("db password = s3cret host=db", none), "db password = *** host=db");
    EXPECT_EQ(sl::maskSecrets("connecting postgres://maestro:s3cret@db:5432/cpap", none),
              "connecting postgres://maestro:***@db:5432/cpap");
    EXPECT_EQ(sl::maskSecrets("api_key=K1 access_token: T1 client_secret=S1", none),
              "api_key=*** access_token: *** client_secret=***");
}

TEST(SupportLogsMask, AWholeLogIsMaskedLineByLine) {
    const std::string text = "Authorization: Bearer made-up-abc\r\nan ordinary line\nkey made-up-secret-1 here";
    EXPECT_EQ(maskText(text, {"made-up-secret-1"}),
              "Authorization: ***\r\nan ordinary line\nkey *** here")
        << "a rule that runs to its line's end stops there, and line ends are kept";
    EXPECT_EQ(maskText("", {}), "");
    EXPECT_EQ(maskText("one\n", {}), "one\n");
}

TEST(SupportDiagnostics, Base64IsTheStandardOne) {
    EXPECT_EQ(base64(""), "");
    EXPECT_EQ(base64("f"), "Zg==");
    EXPECT_EQ(base64("fo"), "Zm8=");
    EXPECT_EQ(base64("foo"), "Zm9v");
    EXPECT_EQ(base64("foobar"), "Zm9vYmFy");
    EXPECT_EQ(base64(std::string("\xff\xfe\x00", 3)), "//4A");
}

TEST(SupportDiagnostics, AFileTooLargeOrMissingIsSaidNotSent) {
    Json::CharReaderBuilder rb;
    const auto parse = [&](const std::string& s) {
        Json::Value v; std::string e; std::istringstream in(s);
        EXPECT_TRUE(Json::parseFromStream(rb, in, &v, &e));
        return v;
    };
    DiagAnswer big;
    big.ok = true;
    big.bytes.assign(kDiagMaxBytes + 1, 'x');
    auto f = diagnosticsFrames(3, true, big);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(parse(f[0])["reason"].asString(), "too_large");

    DiagAnswer none;
    f = diagnosticsFrames(4, true, none);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(parse(f[0])["t"].asString(), "diagnostics_end");
    EXPECT_EQ(parse(f[0])["reason"].asString(), "failed");

    DiagAnswer ok;
    ok.ok = true;
    ok.name = "d.zip";
    ok.bytes = "abc";
    f = diagnosticsFrames(5, false, ok);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(parse(f[0])["reason"].asString(), "refused") << "off: not even a small file";
    f = diagnosticsFrames(5, true, ok);
    ASSERT_EQ(f.size(), 1u);
    EXPECT_TRUE(parse(f[0])["last"].asBool());
    EXPECT_EQ(parse(f[0])["data"].asString(), "YWJj");
}

TEST(SupportLogsMask, AnOrdinaryLineIsLeftAsItIs) {
    const std::vector<std::string> none;
    for (const char* line : {
             "[sleepbridge] TAP-S3-00009999 connected from 192.0.2.41 machine=resmed",
             "CPAP: Session 20260101_230000 stopped (all checkpoint files unchanged)",
             "Sleep Bridge: listening on ws://0.0.0.0:8894/sleepbridge/v1/device",
             "rebuilt: 2 written, 2 complete, 1 held",
             "fetching https://fw.cpapdash.com/public/tapper/latest.json",
         })
        EXPECT_EQ(sl::maskSecrets(line, none), line);
}

TEST_F(SupportLogsTest, EveryLineSentIsMaskedAndALongOneIsCut) {
    append("token=abc123 at start\n" + std::string(5000, 'z') + "\n");
    sl::Stream s;
    const auto lines = linesOf(s.onRequest(request(1, 10, false), true, path(), none_, t0_));
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "token=*** at start");
    EXPECT_EQ(lines[1].size(), sl::kLineMax);
}

} // namespace
