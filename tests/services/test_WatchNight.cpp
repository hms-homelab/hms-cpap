// SDD-098 5.2: a sleep day's watch readings built into the night's recording.
#include "services/WatchNight.h"

#include <gtest/gtest.h>

using namespace hms_cpap;
using namespace hms_cpap::watch_night;
using apple_health::Reading;
using apple_health::StageSegment;

namespace {

// 2026-12-09 03:00:00 UTC: 10 PM on 12-08 on a machine at UTC-5.
constexpr long long kBed = 1796785200LL;
constexpr long long kHour = 3600;

const WallOffset kEastern = [](long long) { return -5 * kHour; };

std::vector<StageSegment> stages() {
    return {
        {kBed, kBed + 8 * kHour, apple_health::kStageInBed, "Phone"},
        {kBed + 600, kBed + 2 * kHour, apple_health::kStageCore, "Watch"},
        {kBed + 2 * kHour, kBed + 7 * kHour, apple_health::kStageRem, "Watch"},
    };
}

Reading spo2(long long at, double v, const char* source = "Watch") {
    return {apple_health::kKindSpo2, at, v, source};
}
Reading hr(long long at, double v, const char* source = "Watch") {
    return {apple_health::kKindHeartRate, at, v, source};
}

}  // namespace

TEST(WatchNightSleepDay, IsTheDateTwelveHoursBeforeOnTheMachinesClock) {
    EXPECT_EQ(sleepDayOf(kBed, kEastern), "2026-12-08");                 // 10 PM
    EXPECT_EQ(sleepDayOf(kBed + 3 * kHour + 1800, kEastern), "2026-12-08");   // 1:30 AM
    EXPECT_EQ(sleepDayOf(kBed + 15 * kHour, kEastern), "2026-12-09");    // 1 PM the next day
    EXPECT_EQ(sleepDayOf(kBed, nullptr), "2026-12-08");                  // 3 AM UTC, no offset known
}

TEST(WatchNightName, IsTheSameForTheSameNightAndWatch) {
    const std::string a = watchNightFilename("2026-12-08", "Made-up Watch");
    EXPECT_EQ(a, watchNightFilename("2026-12-08", "Made-up Watch"));
    EXPECT_NE(a, watchNightFilename("2026-12-08", "Another Watch"));
    EXPECT_NE(a, watchNightFilename("2026-12-09", "Made-up Watch"));
    EXPECT_EQ(a.rfind("apple_watch_2026-12-08_", 0), 0u);
    EXPECT_EQ(a.size(), std::string("apple_watch_2026-12-08_").size() + 8);
    EXPECT_LE(a.size(), 64u);
}

TEST(WatchNightWindow, RunsFromTheFirstSegmentToTheLastOfAnySource) {
    const auto w = nightWindow(stages());
    ASSERT_TRUE(w);
    EXPECT_EQ(w->first, kBed);
    EXPECT_EQ(w->second, kBed + 8 * kHour);
    EXPECT_FALSE(nightWindow({}));
}

TEST(WatchNightBuild, ADayWithNoSegmentHasNoRecordingYet) {
    EXPECT_TRUE(buildNights("2026-12-08", {}, {spo2(kBed + kHour, 96)}).empty());
}

TEST(WatchNightBuild, ReadingsOutsideTheWindowAreLeftOut) {
    const auto nights = buildNights("2026-12-08", stages(), {
        spo2(kBed - 600, 99),               // the evening
        spo2(kBed + kHour, 96),
        spo2(kBed + 5 * kHour, 92),
        spo2(kBed + 8 * kHour + 60, 98),    // after getting up
        hr(kBed - 60, 80),
    });
    ASSERT_EQ(nights.size(), 1u);
    const Night& n = nights[0];
    EXPECT_EQ(n.sleep_day, "2026-12-08");
    EXPECT_EQ(n.source, "Watch");
    EXPECT_EQ(n.filename, watchNightFilename("2026-12-08", "Watch"));
    EXPECT_EQ(n.window_start, kBed);
    EXPECT_EQ(n.window_end, kBed + 8 * kHour);
    ASSERT_EQ(n.samples.size(), 2u);
    EXPECT_EQ(n.spo2_count, 2);
    EXPECT_DOUBLE_EQ(n.avg_spo2, 94);
    EXPECT_EQ(n.min_spo2, 92);
    EXPECT_EQ(n.pulse_count, 0);
}

TEST(WatchNightBuild, APulseWithinTwoMinutesIsPairedElseBlank) {
    const auto nights = buildNights("2026-12-08", stages(), {
        spo2(kBed + kHour, 96),
        hr(kBed + kHour - 90, 55),      // 90 s before: the nearest
        hr(kBed + kHour + 110, 70),     // 110 s after: farther
        spo2(kBed + 2 * kHour, 95),
        hr(kBed + 2 * kHour + 121, 60), // just past two minutes
    });
    ASSERT_EQ(nights.size(), 1u);
    const Night& n = nights[0];
    // Two SpO2 samples, and the two heart rates no SpO2 took as their own.
    ASSERT_EQ(n.samples.size(), 4u);
    EXPECT_EQ(n.samples[0].utc_s, kBed + kHour);
    EXPECT_EQ(n.samples[0].spo2, 96);
    EXPECT_EQ(n.samples[0].pulse, 55);
    EXPECT_EQ(n.samples[1].utc_s, kBed + kHour + 110);
    EXPECT_EQ(n.samples[1].spo2, -1);
    EXPECT_EQ(n.samples[1].pulse, 70);
    EXPECT_EQ(n.samples[2].spo2, 95);
    EXPECT_EQ(n.samples[2].pulse, -1);
    EXPECT_EQ(n.samples[3].spo2, -1);
    EXPECT_EQ(n.samples[3].pulse, 60);
    // The pulse figures are of every heart rate in the window, each once.
    EXPECT_EQ(n.pulse_count, 3);
    EXPECT_EQ(n.min_pulse, 55);
    EXPECT_EQ(n.max_pulse, 70);
    EXPECT_NEAR(n.avg_pulse, (55 + 70 + 60) / 3.0, 1e-9);
}

TEST(WatchNightBuild, AHandfulOfReadingsIsANight) {
    // No minimum count: three readings are stored.
    const auto nights = buildNights("2026-12-08", stages(), {
        spo2(kBed + kHour, 96), spo2(kBed + 2 * kHour, 95), spo2(kBed + 3 * kHour, 97)});
    ASSERT_EQ(nights.size(), 1u);
    EXPECT_EQ(nights[0].spo2_count, 3);
}

TEST(WatchNightBuild, TwoWatchesAreTwoRecordings) {
    const auto nights = buildNights("2026-12-08", stages(), {
        spo2(kBed + kHour, 96, "Watch"), spo2(kBed + kHour, 93, "Second Watch"),
        hr(kBed + kHour, 58, "Second Watch")});
    ASSERT_EQ(nights.size(), 2u);
    EXPECT_NE(nights[0].filename, nights[1].filename);
    for (const auto& n : nights) {
        if (n.source == "Second Watch") {
            ASSERT_EQ(n.samples.size(), 1u);
            EXPECT_EQ(n.samples[0].spo2, 93);
            EXPECT_EQ(n.samples[0].pulse, 58);
        } else {
            EXPECT_EQ(n.source, "Watch");
            EXPECT_EQ(n.samples[0].pulse, -1);
        }
    }
}

TEST(WatchNightBuild, OnlyAWatchsReadingsMakeARecording) {
    EXPECT_TRUE(isWatchSource("Apple Watch"));
    EXPECT_TRUE(isWatchSource("Made-up Person's Apple Watch"));
    EXPECT_FALSE(isWatchSource("iPhone"));
    EXPECT_FALSE(isWatchSource("AutoSleep"));
    EXPECT_FALSE(isWatchSource(""));
    // The phone's stage segment still gives the window (stages() has one).
    const auto nights = buildNights("2026-12-08", stages(), {
        spo2(kBed + kHour, 96, "Phone"), hr(kBed + kHour, 60, "A sleep app"),
        spo2(kBed + 2 * kHour, 95, "Watch")});
    ASSERT_EQ(nights.size(), 1u);
    EXPECT_EQ(nights[0].source, "Watch");
    EXPECT_EQ(nights[0].samples.size(), 1u);
}

TEST(WatchNightBuild, TheSameReadingTwiceIsOneSample) {
    const auto nights = buildNights("2026-12-08", stages(), {
        spo2(kBed + kHour, 96), spo2(kBed + kHour, 96), hr(kBed + kHour, 55), hr(kBed + kHour, 55)});
    ASSERT_EQ(nights.size(), 1u);
    ASSERT_EQ(nights[0].samples.size(), 1u);
    EXPECT_EQ(nights[0].spo2_count, 1);
    EXPECT_EQ(nights[0].pulse_count, 1);
}

TEST(WatchNightDrawn, TheSourceWithStagesIsDrawnAndItsFiguresAreWorkedOut) {
    // The phone says in bed from 10 PM; the watch has the stages from 10:10.
    const long long m = 60;
    const std::vector<StageSegment> night = {
        {kBed, kBed + 480 * m, apple_health::kStageInBed, "Phone"},
        {kBed + 10 * m, kBed + 130 * m, apple_health::kStageCore, "Watch"},    // 120
        {kBed + 130 * m, kBed + 190 * m, apple_health::kStageDeep, "Watch"},   // 60
        {kBed + 190 * m, kBed + 250 * m, apple_health::kStageRem, "Watch"},    // 60
        {kBed + 250 * m, kBed + 270 * m, apple_health::kStageAwake, "Watch"},  // 20
        {kBed + 270 * m, kBed + 410 * m, apple_health::kStageCore, "Watch"},   // 140
    };
    const auto d = drawNight(night);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->source, "Watch");
    ASSERT_EQ(d->other_sources.size(), 1u);
    EXPECT_EQ(d->other_sources[0], "Phone");
    EXPECT_TRUE(d->staged);
    EXPECT_EQ(d->segments.size(), 5u);
    EXPECT_EQ(d->start_utc, kBed + 10 * m);
    EXPECT_EQ(d->end_utc, kBed + 410 * m);
    EXPECT_EQ(d->core_min, 260);
    EXPECT_EQ(d->deep_min, 60);
    EXPECT_EQ(d->rem_min, 60);
    EXPECT_EQ(d->awake_min, 20);
    EXPECT_EQ(d->asleep_min, 380);
    EXPECT_EQ(d->span_min, 400);
    EXPECT_DOUBLE_EQ(d->awake_pct, 5.0);       // 20 of 400 recorded
    EXPECT_DOUBLE_EQ(d->core_pct, 65.0);
    EXPECT_DOUBLE_EQ(d->deep_pct, 15.0);
    EXPECT_DOUBLE_EQ(d->rem_pct, 15.0);
    EXPECT_DOUBLE_EQ(d->efficiency_pct, 95.0); // 380 of the 400 from first to last record
    EXPECT_DOUBLE_EQ(d->deep_rem_share_pct, 31.6);   // 120 of 380
}

TEST(WatchNightDrawn, ASourceWithStagesIsNotDrawnByItsInBedRows) {
    const std::vector<StageSegment> night = {
        {kBed, kBed + 8 * kHour, apple_health::kStageInBed, "Watch"},
        {kBed + 600, kBed + 2 * kHour, apple_health::kStageCore, "Watch"},
    };
    const auto d = drawNight(night);
    ASSERT_TRUE(d);
    EXPECT_TRUE(d->staged);
    ASSERT_EQ(d->segments.size(), 1u);
    EXPECT_EQ(d->segments[0].stage, apple_health::kStageCore);
    EXPECT_EQ(d->in_bed_min, 480);
    EXPECT_EQ(d->start_utc, kBed + 600);
}

TEST(WatchNightDrawn, PlainAsleepCountsAsSleepAndNotAgainstTheShare) {
    const long long m = 60;
    const std::vector<StageSegment> night = {
        {kBed, kBed + 100 * m, apple_health::kStageAsleep, "Watch"},          // 100, no stage
        {kBed + 100 * m, kBed + 110 * m, apple_health::kStageAwake, "Watch"},  // 10
        {kBed + 110 * m, kBed + 170 * m, apple_health::kStageCore, "Watch"},   // 60
        {kBed + 170 * m, kBed + 200 * m, apple_health::kStageDeep, "Watch"},   // 30
        {kBed + 200 * m, kBed + 210 * m, apple_health::kStageRem, "Watch"},    // 10
    };
    const auto d = drawNight(night);
    ASSERT_TRUE(d);
    EXPECT_TRUE(d->staged);
    EXPECT_EQ(d->unstaged_min, 100);
    EXPECT_EQ(d->asleep_min, 200);                 // 100 + 60 + 30 + 10
    EXPECT_DOUBLE_EQ(d->efficiency_pct, 95.2);     // 200 of 210
    EXPECT_DOUBLE_EQ(d->unstaged_pct, 47.6);       // 100 of 210 recorded
    EXPECT_TRUE(d->has_share);
    EXPECT_DOUBLE_EQ(d->deep_rem_share_pct, 40.0); // 40 of the 100 whose stage is said
}

TEST(WatchNightDrawn, ANightOfPlainAsleepOnlyHasAsleepTimeAndNoShare) {
    const std::vector<StageSegment> night = {
        {kBed, kBed + 6 * kHour, apple_health::kStageAsleep, "Watch"},
        {kBed + 6 * kHour, kBed + 6 * kHour + 600, apple_health::kStageAwake, "Watch"},
    };
    const auto d = drawNight(night);
    ASSERT_TRUE(d);
    EXPECT_TRUE(d->staged);
    EXPECT_EQ(d->asleep_min, 360);
    EXPECT_GT(d->efficiency_pct, 97.0);
    EXPECT_FALSE(d->has_share);
}

TEST(WatchNightDrawn, AwakeStretchesAloneAreDrawnAndHaveNoFigures) {
    // A night with nothing but awake stretches: drawn, and no asleep time of
    // 0 or efficiency of 0 %.
    const std::vector<StageSegment> night = {
        {kBed + 600, kBed + 1200, apple_health::kStageAwake, "Watch"},
        {kBed + 4 * kHour, kBed + 4 * kHour + 900, apple_health::kStageAwake, "Watch"},
    };
    const auto d = drawNight(night);
    ASSERT_TRUE(d);
    EXPECT_FALSE(d->staged);
    EXPECT_EQ(d->source, "Watch");
    EXPECT_EQ(d->segments.size(), 2u);
    EXPECT_EQ(d->awake_min, 25);
    EXPECT_EQ(d->asleep_min, 0);
    EXPECT_DOUBLE_EQ(d->efficiency_pct, 0);
}

TEST(WatchNightDrawn, ASourceWithSleepStagesIsPreferredOverOneWithAwakeOnly) {
    const std::vector<StageSegment> night = {
        {kBed, kBed + 600, apple_health::kStageAwake, "A sleep app"},
        {kBed + 900, kBed + 2 * kHour, apple_health::kStageCore, "Watch"},
    };
    const auto d = drawNight(night);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->source, "Watch");
    EXPECT_TRUE(d->staged);
}

TEST(WatchNightDrawn, InBedAloneHasNoPercentEfficiencyOrShare) {
    const auto d = drawNight({{kBed, kBed + 8 * kHour, apple_health::kStageInBed, "Phone"}});
    ASSERT_TRUE(d);
    EXPECT_FALSE(d->staged);
    EXPECT_EQ(d->source, "Phone");
    EXPECT_EQ(d->in_bed_min, 480);
    EXPECT_EQ(d->segments.size(), 1u);
    EXPECT_EQ(d->asleep_min, 0);
    EXPECT_DOUBLE_EQ(d->efficiency_pct, 0);
    EXPECT_DOUBLE_EQ(d->deep_rem_share_pct, 0);
    EXPECT_FALSE(drawNight({}));
}

TEST(WatchNightBuild, BreathingRateAloneMakesNoRecording) {
    const auto nights = buildNights("2026-12-08", stages(), {
        {apple_health::kKindRespRate, kBed + kHour, 14.5, "Watch"}});
    EXPECT_TRUE(nights.empty());
}
