// SDD-098 section 8: one upload from its bytes to its answer: the token, the
// counts, repeats and late data. On a scratch SQLite file; the three engines
// are covered by the WatchStore backend tests.
#include "services/AppleHealthIntake.h"

#include "database/SQLiteDatabase.h"
#include "services/WatchStore.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

using namespace hms_cpap;
using namespace hms_cpap::apple_health;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

const watch_night::WallOffset kEastern = [](long long) { return -5 * 3600LL; };
const char* kToken = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

json metric(const char* name, json data) {
    return {{"name", name}, {"units", "x"}, {"data", std::move(data)}};
}
std::string body(json metrics) { return json{{"data", {{"metrics", std::move(metrics)}}}}.dump(); }
// A braced list is always a list (MSVC takes a one-element list as the
// element; test_AppleHealthReader.cpp says more).
json metric(const char* name, std::initializer_list<json> data) {
    return metric(name, json(json::array_t(data)));
}
std::string body(std::initializer_list<json> metrics) { return body(json(json::array_t(metrics))); }

json sleep() {
    const char* w = "Made-up Watch";
    return metric("sleep_analysis", {
        {{"value", "In Bed"}, {"start", "2099-03-10 22:00:00 -0500"}, {"end", "2099-03-11 06:00:00 -0500"}, {"source", w}},
        {{"value", "Core"}, {"start", "2099-03-10 22:10:00 -0500"}, {"end", "2099-03-11 01:00:00 -0500"}, {"source", w}},
        {{"value", "REM"}, {"start", "2099-03-11 01:00:00 -0500"}, {"end", "2099-03-11 05:00:00 -0500"}, {"source", w}},
    });
}
json readings() {
    const char* w = "Made-up Watch";
    return metric("blood_oxygen_saturation", {
        {{"date", "2099-03-10 23:00:00 -0500"}, {"qty", 96}, {"source", w}},
        {{"date", "2099-03-11 03:00:00 -0500"}, {"qty", 93}, {"source", w}},
    });
}
json pulse() {
    return metric("heart_rate", {
        {{"date", "2099-03-10 23:00:30 -0500"}, {"Min", 50}, {"Avg", 55}, {"Max", 60}, {"source", "Made-up Watch"}}});
}

class AppleHealthIntakeTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = (fs::temp_directory_path() / ("hms_health_intake_" + std::to_string(::getpid()) + ".db")).string();
        fs::remove(path_);
        db_ = std::make_unique<SQLiteDatabase>(path_);
        ASSERT_TRUE(db_->connect());
    }
    void TearDown() override {
        db_.reset();
        for (const auto* s : {"", "-wal", "-shm"}) {
            std::error_code ec;
            fs::remove(path_ + s, ec);
        }
    }
    Answer post(const std::string& b, const std::string& auth = std::string("Bearer ") + kToken,
                const std::string& token = kToken) {
        return takeUpload(*db_, token, auth, b, kEastern);
    }
    std::unique_ptr<SQLiteDatabase> db_;
    std::string path_;
};

}  // namespace

TEST(AppleHealthToken, IsSixtyFourHexAndNeverTheSameTwice) {
    const std::string a = makeToken(), b = makeToken();
    EXPECT_EQ(a.size(), 64u);
    EXPECT_NE(a, b);
    EXPECT_EQ(a.find_first_not_of("0123456789abcdef"), std::string::npos);
}

TEST(AppleHealthToken, OnlyTheWholeTokenMatches) {
    EXPECT_TRUE(bearerMatches(std::string("Bearer ") + kToken, kToken));
    EXPECT_TRUE(bearerMatches(kToken, kToken));                        // the token alone
    EXPECT_FALSE(bearerMatches("Bearer ", kToken));
    EXPECT_FALSE(bearerMatches("", kToken));
    EXPECT_FALSE(bearerMatches(std::string("Bearer ") + kToken + "0", kToken));
    EXPECT_FALSE(bearerMatches(std::string("Bearer ") + std::string(64, '0'), kToken));
    // A token pasted by hand, with a space or a line break around it.
    EXPECT_TRUE(bearerMatches(std::string("Bearer ") + kToken + "\n", kToken));
    EXPECT_TRUE(bearerMatches(std::string("Bearer  ") + kToken + " \r\n", kToken));
    // "Bearer" twice: the whole header pasted where only the token was wanted.
    EXPECT_TRUE(bearerMatches(std::string("Bearer Bearer ") + kToken, kToken));
    EXPECT_FALSE(bearerMatches(std::string("Bearer Bearer Bearer ") + kToken, kToken));
    EXPECT_FALSE(bearerMatches("Bearer Bearer ", kToken));
    EXPECT_FALSE(bearerMatches("Bearer ", ""));                        // none made
    EXPECT_FALSE(bearerMatches("Bearer x", ""));
}

TEST(AppleHealthConnect, TheLinkRunsTheShortcutByNameWithTheAddressAndTokenAsTwoLines) {
    const std::string link = connectLink("http://192.168.2.29:18931/api/health/apple", kToken);
    EXPECT_EQ(link,
              std::string("shortcuts://run-shortcut?name=Send%20my%20night%20to%20hms-cpap&input=text&text="
                          "http%3A%2F%2F192.168.2.29%3A18931%2Fapi%2Fhealth%2Fapple%0A") + kToken);
}

TEST(AppleHealthConnect, ThePhonePageCarriesTheTokenOnlyWhenOneIsMade) {
    const std::string page = phonePage(kToken);
    EXPECT_NE(page.find(kToken), std::string::npos);
    EXPECT_NE(page.find("Add the Shortcut"), std::string::npos);
    EXPECT_NE(page.find("Connect it to this hms-cpap"), std::string::npos);
    EXPECT_NE(page.find(kShortcutName), std::string::npos);
    const std::string none = phonePage("");
    EXPECT_EQ(none.find("Connect it"), std::string::npos);
    EXPECT_NE(none.find("Set it up first"), std::string::npos);
    // Anything that is not a token never reaches the page's script.
    const std::string odd = phonePage("abc\";alert(1);//");
    EXPECT_EQ(odd.find("alert(1)"), std::string::npos);
}

TEST_F(AppleHealthIntakeTest, WithNoTokenMadeTheRouteIsNotThere) {
    const auto a = post(body({sleep()}), std::string("Bearer ") + kToken, "");
    EXPECT_EQ(a.status, 404);
    EXPECT_EQ(watch_store::counts(*db_).stages, 0);
}

TEST_F(AppleHealthIntakeTest, AWrongOrMissingTokenIsRefusedAndStoresNothing) {
    EXPECT_EQ(post(body({sleep()}), "").status, 401);
    EXPECT_EQ(post(body({sleep()}), "Bearer nope").status, 401);
    const auto a = post(body({sleep()}), std::string("Bearer ") + std::string(64, 'f'));
    EXPECT_EQ(a.status, 401);
    EXPECT_EQ(a.body.toStyledString().find(kToken), std::string::npos);
    EXPECT_EQ(watch_store::counts(*db_).stages, 0);
}

TEST_F(AppleHealthIntakeTest, ABodyThatIsNotTheFormatIsA400InWords) {
    const auto a = post("hello");
    EXPECT_EQ(a.status, 400);
    EXPECT_FALSE(a.body["error"].asString().empty());
}

TEST_F(AppleHealthIntakeTest, ANightIsStoredAndTheAnswerCountsIt) {
    const auto a = post(body({sleep(), readings(), pulse()}));
    ASSERT_EQ(a.status, 200);
    EXPECT_TRUE(a.body["ok"].asBool());
    EXPECT_EQ(a.body["sleep"]["new"].asInt(), 3);
    EXPECT_EQ(a.body["spo2"]["new"].asInt(), 2);
    EXPECT_EQ(a.body["heart_rate"]["new"].asInt(), 1);
    EXPECT_EQ(a.body["resp_rate"]["new"].asInt(), 0);
    ASSERT_EQ(a.body["sleep_days"].size(), 1u);
    EXPECT_EQ(a.body["sleep_days"][0].asString(), "2099-03-10");
    EXPECT_EQ(a.body["nights"].asInt(), 1);
    EXPECT_EQ(watch_store::counts(*db_).nights, 1);
    // Counts and dates only: no source name in the answer.
    EXPECT_EQ(a.body.toStyledString().find("Made-up"), std::string::npos);
}

TEST_F(AppleHealthIntakeTest, TheSameBodyAgainStoresNothingNew) {
    const std::string b = body({sleep(), readings(), pulse()});
    ASSERT_EQ(post(b).status, 200);
    const auto again = post(b);
    ASSERT_EQ(again.status, 200);
    EXPECT_EQ(again.body["sleep"]["new"].asInt(), 0);
    EXPECT_EQ(again.body["sleep"]["held"].asInt(), 3);
    EXPECT_EQ(again.body["spo2"]["held"].asInt(), 2);
    EXPECT_EQ(again.body["nights"].asInt(), 0);
    const auto c = watch_store::counts(*db_);
    EXPECT_EQ(c.stages, 3);
    EXPECT_EQ(c.readings, 3);
    EXPECT_EQ(c.nights, 1);
}

TEST_F(AppleHealthIntakeTest, ReadingsThatComeBeforeTheSleepRecordWaitForIt) {
    const auto first = post(body({readings(), pulse()}));
    ASSERT_EQ(first.status, 200);
    EXPECT_EQ(first.body["nights"].asInt(), 0);
    EXPECT_EQ(watch_store::counts(*db_).nights, 0);
    const auto later = post(body({sleep()}));
    ASSERT_EQ(later.status, 200);
    EXPECT_EQ(later.body["nights"].asInt(), 1);
    EXPECT_EQ(watch_store::counts(*db_).nights, 1);
}

TEST_F(AppleHealthIntakeTest, ASummarizedExportIsRefusedWholeAndSaysWhatToTurnOff) {
    // SDD-098: readings included, so a night is never kept twice.
    json night = {{"date", "2099-03-11 00:00:00 -0500"}, {"totalSleep", 7.1}, {"core", 4.0},
                  {"sleepStart", "2099-03-10 22:10:00 -0500"}, {"source", "Made-up Watch"}};
    const auto a = post(body({metric("sleep_analysis", {night}), readings(), pulse()}));
    EXPECT_EQ(a.status, 422);
    EXPECT_FALSE(a.body["ok"].asBool());
    EXPECT_EQ(a.body["summarized_sleep"].asInt(), 1);
    EXPECT_NE(a.body["error"].asString().find("Summarize Data"), std::string::npos);
    const auto c = watch_store::counts(*db_);
    EXPECT_EQ(c.stages, 0);
    EXPECT_EQ(c.readings, 0);
}

TEST_F(AppleHealthIntakeTest, AShortcutsUploadNamesItsClient) {
    json j = json::parse(body({sleep(), readings()}));
    j["client"] = "hms-cpap-shortcut/1";
    const auto a = post(j.dump());
    ASSERT_EQ(a.status, 200);
    EXPECT_EQ(a.body["client"].asString(), "hms-cpap-shortcut/1");
    EXPECT_EQ(a.body["nights"].asInt(), 1);
}
