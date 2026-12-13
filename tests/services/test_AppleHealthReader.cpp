// SDD-098 section 8: the Health Auto Export reader, on made-up bodies built
// here (no captured payload).
#include "services/AppleHealthReader.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace hms_cpap::apple_health;
using nlohmann::json;

namespace {

json metric(const char* name, json data) {
    return {{"name", name}, {"units", "x"}, {"data", std::move(data)}};
}

std::string body(json metrics) {
    return json{{"data", {{"metrics", std::move(metrics)}}}}.dump();
}

// A braced list handed to the helpers above is always a list. Taken as a
// json, a list of ONE element is a one-element array on GCC and Clang but the
// element itself on MSVC, so a single metric or segment reached the reader as
// an object and Windows failed what the others passed. These take the braces
// first, on every compiler.
json metric(const char* name, std::initializer_list<json> data) {
    return metric(name, json(json::array_t(data)));
}
std::string body(std::initializer_list<json> metrics) {
    return body(json(json::array_t(metrics)));
}

json segment(const char* value, const char* start, const char* end) {
    return {{"value", value}, {"start", start}, {"end", end}, {"qty", 0.5}, {"source", "Made-up Watch"}};
}

}  // namespace

TEST(AppleHealthTime, ATimeWithItsOffsetIsAnInstant) {
    // 14:30 at UTC-8 is 22:30 UTC.
    EXPECT_EQ(parseHealthTime("2024-02-06 14:30:00 -0800"), 1707258600LL);
    EXPECT_EQ(parseHealthTime("2024-02-06 22:30:00 +0000"), 1707258600LL);
    EXPECT_EQ(parseHealthTime("2024-02-07 08:00:00 +0930"), 1707258600LL);
    EXPECT_EQ(parseHealthTime("2024-02-06T22:30:00Z"), 1707258600LL);
    EXPECT_EQ(parseHealthTime("2024-02-06 23:30:00 +01:00"), 1707258600LL);
}

TEST(AppleHealthTime, ATimeWithNoOffsetIsNotGuessedAt) {
    EXPECT_FALSE(parseHealthTime("2024-02-06 14:30:00"));
    EXPECT_TRUE(isHealthTimeWithoutOffset("2024-02-06 14:30:00"));
    EXPECT_FALSE(isHealthTimeWithoutOffset("2024-02-06 14:30:00 -0800"));
    EXPECT_FALSE(parseHealthTime(""));
    EXPECT_FALSE(parseHealthTime("yesterday"));
    EXPECT_FALSE(parseHealthTime("2024-13-06 14:30:00 -0800"));
    EXPECT_FALSE(parseHealthTime("2024-02-06 14:30:00 -08"));
    EXPECT_FALSE(isHealthTimeWithoutOffset("yesterday"));
}

TEST(AppleHealthReader, EachStageMapsAndPlainAsleepIsKeptAsAsleep) {
    const auto b = readHealthAutoExport(body({metric("sleep_analysis", {
        segment("In Bed", "2026-12-08 22:00:00 -0500", "2026-12-09 06:00:00 -0500"),
        segment("Core",   "2026-12-08 22:10:00 -0500", "2026-12-08 23:00:00 -0500"),
        segment("Deep",   "2026-12-08 23:00:00 -0500", "2026-12-08 23:40:00 -0500"),
        segment("REM",    "2026-12-08 23:40:00 -0500", "2026-12-09 00:10:00 -0500"),
        segment("Awake",  "2026-12-09 00:10:00 -0500", "2026-12-09 00:15:00 -0500"),
        segment("Asleep", "2026-12-09 00:15:00 -0500", "2026-12-09 01:00:00 -0500"),
        segment("Unspecified", "2026-12-09 01:00:00 -0500", "2026-12-09 01:30:00 -0500"),
        segment("Dozing", "2026-12-09 01:30:00 -0500", "2026-12-09 02:00:00 -0500"),
    })}));
    ASSERT_TRUE(b);
    ASSERT_EQ(b->stages.size(), 7u);
    EXPECT_EQ(b->stages[0].stage, kStageInBed);
    EXPECT_EQ(b->stages[1].stage, kStageCore);
    EXPECT_EQ(b->stages[2].stage, kStageDeep);
    EXPECT_EQ(b->stages[3].stage, kStageRem);
    EXPECT_EQ(b->stages[4].stage, kStageAwake);
    // Plain asleep, both spellings (one value in Apple Health), kept as asleep
    // with no stage (Albin, 2026-12-10).
    EXPECT_EQ(b->stages[5].stage, kStageAsleep);
    EXPECT_EQ(b->stages[6].stage, kStageAsleep);
    EXPECT_EQ(b->stages[1].source, "Made-up Watch");
    EXPECT_EQ(b->stages[1].end_utc - b->stages[1].start_utc, 50 * 60);
    EXPECT_EQ(b->sleep.kept, 7);
    EXPECT_EQ(b->no_stage, 2);
    EXPECT_EQ(b->sleep.skipped, 1);   // "Dozing": not a stage this knows
}

TEST(AppleHealthReader, AGermanPhonesStageNamesMapLikeTheEnglishOnes) {
    // A German iPhone's export names the stages Kern, Tief, Wach, Im Bett and
    // Schlafend; REM is REM. These six are the names in a German user's file.
    const auto b = readHealthAutoExport(body({metric("sleep_analysis", {
        segment("Im Bett",   "2026-12-08 22:00:00 +0100", "2026-12-08 22:10:00 +0100"),
        segment("Kern",      "2026-12-08 22:10:00 +0100", "2026-12-08 23:00:00 +0100"),
        segment("Tief",      "2026-12-08 23:00:00 +0100", "2026-12-08 23:40:00 +0100"),
        segment("REM",       "2026-12-08 23:40:00 +0100", "2026-12-09 00:10:00 +0100"),
        segment("Wach",      "2026-12-09 00:10:00 +0100", "2026-12-09 00:15:00 +0100"),
        segment("Schlafend", "2026-12-09 00:15:00 +0100", "2026-12-09 01:00:00 +0100"),
    })}));
    ASSERT_TRUE(b);
    ASSERT_EQ(b->stages.size(), 6u);
    EXPECT_EQ(b->stages[0].stage, kStageInBed);
    EXPECT_EQ(b->stages[1].stage, kStageCore);
    EXPECT_EQ(b->stages[2].stage, kStageDeep);
    EXPECT_EQ(b->stages[3].stage, kStageRem);
    EXPECT_EQ(b->stages[4].stage, kStageAwake);
    EXPECT_EQ(b->stages[5].stage, kStageAsleep);
    EXPECT_EQ(b->sleep.kept, 6);
    EXPECT_EQ(b->sleep.skipped, 0);
    EXPECT_EQ(b->no_stage, 1);
}

TEST(AppleHealthReader, ASegmentTakesStartDateWhenItHasNoStart) {
    json seg = {{"value", "Core"}, {"startDate", "2026-12-08 22:10:00 -0500"},
                {"endDate", "2026-12-08 23:00:00 -0500"}, {"source", "W"}};
    const auto b = readHealthAutoExport(body({metric("sleep_analysis", {seg})}));
    ASSERT_TRUE(b);
    ASSERT_EQ(b->stages.size(), 1u);
}

TEST(AppleHealthReader, ASegmentThatDoesNotEndAfterItStartsIsSkipped) {
    const auto b = readHealthAutoExport(body({metric("sleep_analysis", {
        segment("Core", "2026-12-08 23:00:00 -0500", "2026-12-08 23:00:00 -0500"),
        segment("Core", "2026-12-08 23:00:00 -0500", "2026-12-08 22:00:00 -0500"),
        json{{"value", "Core"}, {"start", "2026-12-08 23:00:00 -0500"}},
        json("not an object"),
    })}));
    ASSERT_TRUE(b);
    EXPECT_TRUE(b->stages.empty());
    EXPECT_EQ(b->sleep.skipped, 4);
}

TEST(AppleHealthReader, ASummarizedNightStoresNothingAndIsCounted) {
    json night = {{"date", "2026-12-09 00:00:00 -0500"}, {"totalSleep", 7.1}, {"asleep", 0},
                  {"core", 4.0}, {"deep", 1.1}, {"rem", 2.0}, {"awake", 0.3}, {"inBed", 7.6},
                  {"sleepStart", "2026-12-08 22:10:00 -0500"}, {"sleepEnd", "2026-12-09 05:50:00 -0500"},
                  {"source", "W"}};
    const auto b = readHealthAutoExport(body({metric("sleep_analysis", {night})}));
    ASSERT_TRUE(b);
    EXPECT_TRUE(b->stages.empty());
    EXPECT_EQ(b->summarized_sleep, 1);
    EXPECT_EQ(b->sleep.kept, 0);
    EXPECT_EQ(b->sleep.skipped, 0);
}

TEST(AppleHealthReader, ReadingsKeepTheirLimits) {
    const auto b = readHealthAutoExport(body({
        metric("blood_oxygen_saturation", {
            {{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 96}, {"source", "W"}},
            {{"date", "2026-12-09 01:30:00 -0500"}, {"qty", 49}, {"source", "W"}},
            {{"date", "2026-12-09 02:00:00 -0500"}, {"qty", 101}, {"source", "W"}},
            {{"date", "2026-12-09 02:30:00 -0500"}, {"qty", 0.96}, {"source", "W"}},
            {{"date", "2026-12-09 03:00:00 -0500"}, {"qty", "96"}, {"source", "W"}},
            {{"date", "2026-12-09 03:30:00 -0500"}, {"source", "W"}},
        }),
        metric("heart_rate", {
            {{"date", "2026-12-09 01:00:00 -0500"}, {"Min", 50}, {"Avg", 55.4}, {"Max", 61}, {"source", "W"}},
            {{"date", "2026-12-09 01:05:00 -0500"}, {"Min", 20}, {"Avg", 29}, {"Max", 31}, {"source", "W"}},
            {{"date", "2026-12-09 01:10:00 -0500"}, {"Min", 200}, {"Avg", 221}, {"Max", 230}, {"source", "W"}},
            {{"date", "2026-12-09 01:15:00 -0500"}, {"Min", 50}, {"Max", 60}, {"source", "W"}},
        }),
        metric("respiratory_rate", {
            {{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 14.5}, {"source", "W"}},
            {{"date", "2026-12-09 01:05:00 -0500"}, {"qty", 0}, {"source", "W"}},
        }),
    }));
    ASSERT_TRUE(b);
    ASSERT_EQ(b->readings.size(), 3u);
    EXPECT_EQ(b->readings[0].kind, kKindSpo2);
    EXPECT_DOUBLE_EQ(b->readings[0].value, 96);
    EXPECT_EQ(b->readings[0].at_utc, parseHealthTime("2026-12-09 06:00:00 +0000"));
    EXPECT_EQ(b->readings[1].kind, kKindHeartRate);
    EXPECT_DOUBLE_EQ(b->readings[1].value, 55.4);
    EXPECT_EQ(b->readings[2].kind, kKindRespRate);
    EXPECT_EQ(b->spo2.kept, 1);
    EXPECT_EQ(b->spo2.skipped, 5);
    EXPECT_EQ(b->heart_rate.kept, 1);
    EXPECT_EQ(b->heart_rate.skipped, 3);
    EXPECT_EQ(b->resp_rate.kept, 1);
    EXPECT_EQ(b->resp_rate.skipped, 1);
}

TEST(AppleHealthReader, ATimeWithNoOffsetIsSkippedAndCounted) {
    const auto b = readHealthAutoExport(body({
        metric("blood_oxygen_saturation", {{{"date", "2026-12-09 01:00:00"}, {"qty", 96}, {"source", "W"}}}),
        metric("sleep_analysis", {segment("Core", "2026-12-08 23:00:00", "2026-12-08 23:30:00 -0500")}),
    }));
    ASSERT_TRUE(b);
    EXPECT_TRUE(b->readings.empty());
    EXPECT_TRUE(b->stages.empty());
    EXPECT_EQ(b->no_offset, 2);
    EXPECT_EQ(b->spo2.skipped, 1);
    EXPECT_EQ(b->sleep.skipped, 1);
}

TEST(AppleHealthReader, NothingOffTheAllowListIsRead) {
    json j = {{"data", {
        {"metrics", {
            metric("step_count", {{{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 12}, {"source", "W"}}}),
            metric("heart_rate_variability", {{{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 40}}}),
            metric("resting_heart_rate", {{{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 52}}}),
        }},
        {"workouts", {{{"name", "Run"}, {"start", "2026-12-08 18:00:00 -0500"}}}},
        {"ecg", {{{"classification", "Sinus Rhythm"}}}},
        {"medications", {{{"name", "made-up"}}}},
        {"symptoms", json::array()},
        {"cycleTracking", json::array()},
        {"stateOfMind", json::array()},
        {"heartRateNotifications", json::array()},
    }}};
    const auto b = readHealthAutoExport(j.dump());
    ASSERT_TRUE(b);
    EXPECT_TRUE(b->readings.empty());
    EXPECT_TRUE(b->stages.empty());
    EXPECT_EQ(b->other_metrics, 3);
    // The kinds that were sent and not read are named, each once, as plain names.
    EXPECT_EQ(b->other_metric_names,
              (std::vector<std::string>{"step_count", "heart_rate_variability", "resting_heart_rate"}));
}

TEST(AppleHealthReader, ASkippedMetricsNameIsKeptPlainAndOnce) {
    const auto b = readHealthAutoExport(body({
        metric("oxygen_saturation", {{{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 96}}}),
        metric("oxygen_saturation", {{{"date", "2026-12-09 02:00:00 -0500"}, {"qty", 95}}}),
        metric("Odd Name <b>", json::array()),
        metric("", json::array()),
    }));
    ASSERT_TRUE(b);
    EXPECT_EQ(b->other_metrics, 4);
    EXPECT_EQ(b->other_metric_names, (std::vector<std::string>{"oxygen_saturation", "ddameb"}));
}

TEST(AppleHealthReader, AShortcutSaysWhoItIs) {
    json j = {{"client", "hms-cpap-shortcut/1"},
              {"data", {{"metrics", {metric("blood_oxygen_saturation", {
                  {{"date", "2026-12-09 01:00:00 -0500"}, {"qty", 96}, {"source", "W"}}})}}}}};
    auto b = readHealthAutoExport(j.dump());
    ASSERT_TRUE(b);
    EXPECT_EQ(b->client, "hms-cpap-shortcut/1");
    EXPECT_EQ(b->spo2.kept, 1);
    // A later version is read the same way.
    j["client"] = "hms-cpap-shortcut/7";
    b = readHealthAutoExport(j.dump());
    ASSERT_TRUE(b);
    EXPECT_EQ(b->client, "hms-cpap-shortcut/7");
    EXPECT_EQ(b->spo2.kept, 1);
    // The app sends none; a client that is not a plain name reads as none.
    j["client"] = "<script>";
    EXPECT_EQ(readHealthAutoExport(j.dump())->client, "");
    j.erase("client");
    EXPECT_EQ(readHealthAutoExport(j.dump())->client, "");
}

TEST(AppleHealthReader, AShortcutsValuesAreReadAsTheTextShortcutsShows) {
    json j = {{"client", "hms-cpap-shortcut/1"},
              {"data", {{"metrics", {
                  metric("blood_oxygen_saturation", {
                      {{"date", "2026-11-28T23:10:00-05:00"}, {"qty", "96"}, {"source", "Apple Watch"}},
                      {{"date", "2026-11-28T23:40:00-05:00"}, {"qty", "95 %"}, {"source", "Apple Watch"}},
                      {{"date", "2026-11-29T00:10:00-05:00"}, {"qty", "0.94"}, {"source", "Apple Watch"}},
                      {{"date", "2026-11-29T00:40:00-05:00"}, {"qty", "high"}, {"source", "Apple Watch"}},
                  }),
                  metric("heart_rate", {
                      {{"date", "2026-11-28T23:10:00-05:00"}, {"Avg", "58 count/min"}, {"source", "Apple Watch"}}}),
                  metric("respiratory_rate", {
                      {{"date", "2026-11-28T23:10:00-05:00"}, {"qty", "14,5"}, {"source", "Apple Watch"}}}),
              }}}}};
    const auto b = readHealthAutoExport(j.dump());
    ASSERT_TRUE(b);
    ASSERT_EQ(b->readings.size(), 5u);
    EXPECT_DOUBLE_EQ(b->readings[0].value, 96);
    EXPECT_DOUBLE_EQ(b->readings[1].value, 95);
    EXPECT_DOUBLE_EQ(b->readings[2].value, 94);      // Health's fraction, as a percent
    EXPECT_DOUBLE_EQ(b->readings[3].value, 58);
    EXPECT_DOUBLE_EQ(b->readings[4].value, 14.5);
    EXPECT_EQ(b->spo2.skipped, 1);                   // "high" is not a number
    EXPECT_EQ(b->readings[0].at_utc, parseHealthTime("2026-11-29 04:10:00 +0000"));

    // The app's own body never has its text read as a number, nor a fraction scaled.
    j.erase("client");
    const auto app = readHealthAutoExport(j.dump());
    ASSERT_TRUE(app);
    EXPECT_TRUE(app->readings.empty());
}

TEST(AppleHealthReader, AShortcutSendsEachKindAsColumns) {
    json j = {{"client", "hms-cpap-shortcut/2"},
              {"data", {{"metrics", {
                  {{"name", "sleep_analysis"}, {"source", "Apple Watch"},
                   {"values", "Core\nAsleep\nREM\n"},
                   {"starts", "2026-11-28T23:00:00-05:00\n2026-11-28T23:30:00-05:00\n2026-11-29T00:00:00-05:00"},
                   {"ends", "2026-11-28T23:30:00-05:00\r\n2026-11-29T00:00:00-05:00\r\n2026-11-29T00:20:00-05:00"}},
                  {{"name", "heart_rate"}, {"source", "Apple Watch"},
                   {"values", "58\n61 count/min"},
                   {"dates", "2026-11-28T23:10:00-05:00\n2026-11-28T23:15:00-05:00"}},
                  {{"name", "blood_oxygen_saturation"}, {"source", "Apple Watch"},
                   {"values", "0.96"}, {"dates", "2026-11-28T23:10:00-05:00"}},
              }}}}};
    const auto b = readHealthAutoExport(j.dump());
    ASSERT_TRUE(b);
    ASSERT_EQ(b->stages.size(), 3u);
    EXPECT_EQ(b->stages[0].stage, kStageCore);
    EXPECT_EQ(b->stages[1].stage, kStageAsleep);
    EXPECT_EQ(b->stages[2].stage, kStageRem);
    EXPECT_EQ(b->stages[2].end_utc - b->stages[2].start_utc, 20 * 60);
    EXPECT_EQ(b->stages[0].source, "Apple Watch");
    EXPECT_EQ(b->no_stage, 1);
    ASSERT_EQ(b->readings.size(), 3u);
    EXPECT_DOUBLE_EQ(b->readings[0].value, 58);
    EXPECT_DOUBLE_EQ(b->readings[1].value, 61);
    EXPECT_DOUBLE_EQ(b->readings[2].value, 96);
    EXPECT_EQ(b->readings[2].kind, kKindSpo2);
}

TEST(AppleHealthReader, AShortcutsBodyWithRealLineBreaksInsideItsTextIsRead) {
    // What a Shortcut really sends: text put together by hand, the lists
    // dropped in with their line breaks as they are.
    const std::string body =
        "{\"client\":\"hms-cpap-shortcut/2\",\"data\":{\"metrics\":[\n"
        "{\"name\":\"heart_rate\",\"source\":\"Apple Watch\",\"values\":\"58\n61\n60\","
        "\"dates\":\"2026-11-28T23:10:00-05:00\n2026-11-28T23:15:00-05:00\n2026-11-28T23:20:00-05:00\"}\n]}}";
    const auto b = readHealthAutoExport(body);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->client, "hms-cpap-shortcut/2");
    ASSERT_EQ(b->readings.size(), 3u);
    EXPECT_DOUBLE_EQ(b->readings[2].value, 60);
    // A body that is broken some other way is still refused.
    EXPECT_FALSE(readHealthAutoExport("{\"data\": {\"metrics\": [\n}"));
}

TEST(AppleHealthReader, ColumnsOfDifferentLengthsAreNotPairedByGuess) {
    json j = {{"client", "hms-cpap-shortcut/2"},
              {"data", {{"metrics", {
                  {{"name", "heart_rate"}, {"source", "Apple Watch"},
                   {"values", "58\n61\n63"},
                   {"dates", "2026-11-28T23:10:00-05:00\n2026-11-28T23:15:00-05:00"}},
              }}}}};
    const auto b = readHealthAutoExport(j.dump());
    ASSERT_TRUE(b);
    EXPECT_TRUE(b->readings.empty());
    EXPECT_EQ(b->heart_rate.skipped, 3);
    // And the app's own body is never read as columns.
    j.erase("client");
    const auto app = readHealthAutoExport(j.dump());
    ASSERT_TRUE(app);
    EXPECT_TRUE(app->readings.empty());
    EXPECT_EQ(app->heart_rate.skipped, 0);
}

TEST(AppleHealthReader, ABodyThatIsNotThisFormatIsRefusedInWords) {
    std::string why;
    EXPECT_FALSE(readHealthAutoExport("not json", &why));
    EXPECT_FALSE(why.empty());
    why.clear();
    EXPECT_FALSE(readHealthAutoExport("[1,2,3]", &why));
    EXPECT_FALSE(why.empty());
    why.clear();
    EXPECT_FALSE(readHealthAutoExport(R"({"metrics": []})", &why));
    EXPECT_FALSE(why.empty());
    why.clear();
    EXPECT_FALSE(readHealthAutoExport(R"({"data": {"metrics": {"a": 1}}})", &why));
    EXPECT_FALSE(why.empty());
    // An export of other kinds only is this format, with nothing of ours.
    const auto b = readHealthAutoExport(R"({"data": {"workouts": []}})");
    ASSERT_TRUE(b);
    EXPECT_TRUE(b->readings.empty());
}
