// #176: nights derived from the sessions' own timestamps, beside today's
// noon-to-noon nights. The cases are a 12-hour rotating roster (four day
// shifts, four night shifts, eight days off) with made-up dates and figures.
#include <gtest/gtest.h>

#include "services/DerivedNights.h"

using namespace hms_cpap::derived_nights;

namespace {

constexpr int64_t kGap = 4 * 3600;   // OSCAR's "combine close sessions" default

int64_t g_id = 0;

// A session from [start] to [end] with [events] apneas and hypopneas; its
// duration is its span, as a card's mask-on block is.
Session S(const std::string& start, const std::string& end, int64_t events = 0) {
    Session s;
    s.id = ++g_id;
    s.start = start;
    s.end = end;
    s.duration_s = *wallSeconds(end) - *wallSeconds(start);
    s.ah_events = events;
    return s;
}

}  // namespace

TEST(DerivedNights, WallClockParsing) {
    EXPECT_EQ(wallSeconds("1970-01-01 00:00:00"), 0);
    EXPECT_EQ(wallSeconds("1970-01-02 01:00:05"), 86400 + 3605);
    EXPECT_EQ(wallSeconds("2031-03-09T06:00:00"), wallSeconds("2031-03-09 06:00:00"));
    EXPECT_EQ(wallSeconds("2031-03-09 06:00:00.250"), wallSeconds("2031-03-09 06:00:00"));
    EXPECT_EQ(wallSeconds("2031-03-09 06:00:00+00"), wallSeconds("2031-03-09 06:00:00"));
    EXPECT_FALSE(wallSeconds("").has_value());
    EXPECT_FALSE(wallSeconds("yesterday").has_value());
    EXPECT_FALSE(wallSeconds("2031-13-01 00:00:00").has_value());
    EXPECT_EQ(wallString(*wallSeconds("2032-02-29 23:59:59")), "2032-02-29 23:59:59");
}

TEST(DerivedNights, NoonLabelIsTodaysRule) {
    EXPECT_EQ(noonLabel("2031-03-09 11:59:59"), "2031-03-08");
    EXPECT_EQ(noonLabel("2031-03-09 12:00:00"), "2031-03-09");
    EXPECT_EQ(noonLabel("2031-03-01 02:00:00"), "2031-02-28");
    EXPECT_EQ(noonLabel("nonsense"), "");
}

// An ordinary night: both rules agree, to the figures.
TEST(DerivedNights, AnOrdinaryNightIsTheSameEitherWay) {
    const std::vector<Session> ss = {S("2031-03-01 22:30:00", "2031-03-02 06:30:00", 6)};
    const auto noon = byNoon(ss), gap = byGap(ss, kGap);
    ASSERT_EQ(noon.size(), 1u);
    ASSERT_EQ(gap.size(), 1u);
    EXPECT_EQ(noon[0].label, "2031-03-01");
    EXPECT_EQ(gap[0].label, "2031-03-01");
    EXPECT_EQ(gap[0].session_ids, noon[0].session_ids);
    EXPECT_DOUBLE_EQ(gap[0].hours(), 8.0);
    EXPECT_EQ(gap[0].ahi(), 0.75);             // 6 events over 8 h
    EXPECT_EQ(gap[0].ahi(), noon[0].ahi());
    EXPECT_FALSE(gap[0].crosses_noon);
    EXPECT_FALSE(gap[0].shared_label);
}

// Four day shifts: in bed about 20:30, up about 03:30. Four nights either way.
TEST(DerivedNights, DayShiftSleeps) {
    std::vector<Session> ss;
    for (int d = 1; d <= 4; ++d) {
        char a[32], b[32];
        std::snprintf(a, sizeof a, "2031-03-0%d 20:30:00", d);
        std::snprintf(b, sizeof b, "2031-03-0%d 03:30:00", d + 1);
        ss.push_back(S(a, b, 3));
    }
    const auto noon = byNoon(ss), gap = byGap(ss, kGap);
    ASSERT_EQ(noon.size(), 4u);
    ASSERT_EQ(gap.size(), 4u);
    for (size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(gap[i].label, noon[i].label);
        EXPECT_EQ(gap[i].session_ids, noon[i].session_ids);
    }
}

// A night-shift sleep from 06:00 to 14:00 with the mask off for a while before
// noon: today it is cut at noon into two short nights, derived it is one.
TEST(DerivedNights, ANightShiftSleepThroughNoonStaysWhole) {
    const std::vector<Session> ss = {S("2031-03-06 06:00:00", "2031-03-06 11:30:00", 4),
                                     S("2031-03-06 12:10:00", "2031-03-06 14:00:00", 2)};
    const auto noon = byNoon(ss), gap = byGap(ss, kGap);
    ASSERT_EQ(noon.size(), 2u);
    EXPECT_EQ(noon[0].label, "2031-03-05");
    EXPECT_EQ(noon[1].label, "2031-03-06");
    ASSERT_EQ(gap.size(), 1u);
    EXPECT_EQ(gap[0].label, "2031-03-05");     // the shift it follows, as today's rule dates its start
    EXPECT_EQ(gap[0].session_ids.size(), 2u);
    EXPECT_TRUE(gap[0].crosses_noon);          // the machine's own day covers a different span
    EXPECT_EQ(gap[0].start, "2031-03-06 06:00:00");
    EXPECT_EQ(gap[0].end, "2031-03-06 14:00:00");
    EXPECT_NEAR(gap[0].hours(), 7.0 + 1.0 / 3.0, 1e-9);
    EXPECT_EQ(gap[0].ahi(), 0.82);             // 6 events over 7 h 20 min
}

// The changeover from day to night shifts: up until 02:00, then a late-morning
// sleep. Both rules date it the day before; nothing to regroup.
TEST(DerivedNights, TheChangeoverSleep) {
    const std::vector<Session> ss = {S("2031-03-05 02:00:00", "2031-03-05 10:30:00")};
    const auto noon = byNoon(ss), gap = byGap(ss, kGap);
    ASSERT_EQ(gap.size(), 1u);
    EXPECT_EQ(gap[0].label, "2031-03-04");
    EXPECT_EQ(gap[0].label, noon[0].label);
}

// A nap before the first night shift, then the sleep after that shift: today
// both fall on one date and are summed as one night; derived they are two
// nights that share the date, and say so.
TEST(DerivedNights, ANapAndTheSleepAfterTheShiftShareADate) {
    const std::vector<Session> ss = {S("2031-03-05 14:00:00", "2031-03-05 16:00:00", 1),
                                     S("2031-03-06 06:00:00", "2031-03-06 13:30:00", 5)};
    const auto noon = byNoon(ss), gap = byGap(ss, kGap);
    ASSERT_EQ(noon.size(), 1u);
    EXPECT_EQ(noon[0].session_ids.size(), 2u);
    EXPECT_DOUBLE_EQ(noon[0].hours(), 9.5);
    ASSERT_EQ(gap.size(), 2u);
    EXPECT_EQ(gap[0].label, "2031-03-05");
    EXPECT_EQ(gap[1].label, "2031-03-05");
    EXPECT_TRUE(gap[0].shared_label);
    EXPECT_TRUE(gap[1].shared_label);
    EXPECT_DOUBLE_EQ(gap[0].hours(), 2.0);
    EXPECT_DOUBLE_EQ(gap[1].hours(), 7.5);
}

// A broken night (a cough): four sessions with breaks of 20 to 50 minutes stay
// one night either way, and its AHI is the night's events over its summed hours.
TEST(DerivedNights, ABrokenNightStaysOneNight) {
    const std::vector<Session> ss = {S("2031-03-10 22:00:00", "2031-03-11 00:30:00", 2),
                                     S("2031-03-11 01:00:00", "2031-03-11 02:40:00", 3),
                                     S("2031-03-11 03:30:00", "2031-03-11 05:00:00", 1),
                                     S("2031-03-11 05:20:00", "2031-03-11 07:00:00", 4)};
    const auto noon = byNoon(ss), gap = byGap(ss, kGap);
    ASSERT_EQ(gap.size(), 1u);
    ASSERT_EQ(noon.size(), 1u);
    EXPECT_EQ(gap[0].session_ids, noon[0].session_ids);
    EXPECT_EQ(gap[0].ahi(), noon[0].ahi());
    EXPECT_NEAR(gap[0].hours(), (150 + 100 + 90 + 100) / 60.0, 1e-9);
}

// The gap: a session starting exactly [gap] after the night's end joins it,
// one second later starts another. The night's end is its latest session end,
// not its last session's.
TEST(DerivedNights, TheGapEdge) {
    {
        const std::vector<Session> ss = {S("2031-03-12 22:00:00", "2031-03-13 02:00:00"),
                                         S("2031-03-13 06:00:00", "2031-03-13 07:00:00")};
        EXPECT_EQ(byGap(ss, kGap).size(), 1u);
    }
    {
        const std::vector<Session> ss = {S("2031-03-12 22:00:00", "2031-03-13 02:00:00"),
                                         S("2031-03-13 06:00:01", "2031-03-13 07:00:00")};
        EXPECT_EQ(byGap(ss, kGap).size(), 2u);
    }
    {
        // the long first session ends after the short second one: the third still joins
        const std::vector<Session> ss = {S("2031-03-12 22:00:00", "2031-03-13 06:00:00"),
                                         S("2031-03-12 23:00:00", "2031-03-12 23:30:00"),
                                         S("2031-03-13 09:00:00", "2031-03-13 10:00:00")};
        const auto gap = byGap(ss, kGap);
        ASSERT_EQ(gap.size(), 1u);
        EXPECT_EQ(gap[0].end, "2031-03-13 10:00:00");
    }
}

// A live session with no end yet is read as start + duration; one that doesn't
// parse is left out rather than dated 1970.
TEST(DerivedNights, OpenAndUnreadableSessions) {
    Session open;
    open.id = 900;
    open.start = "2031-03-14 23:00:00";
    open.duration_s = 3600;
    Session bad;
    bad.id = 901;
    bad.start = "not a time";
    bad.duration_s = 60;
    const auto gap = byGap({open, bad}, kGap);
    ASSERT_EQ(gap.size(), 1u);
    EXPECT_EQ(gap[0].session_ids, std::vector<int64_t>{900});
    EXPECT_EQ(gap[0].end, "2031-03-15 00:00:00");
    EXPECT_EQ(byNoon({bad}).size(), 0u);
}

TEST(DerivedNights, NoHoursNoAhi) {
    Session z;
    z.id = 950;
    z.start = z.end = "2031-03-20 01:00:00";
    const auto gap = byGap({z}, kGap);
    ASSERT_EQ(gap.size(), 1u);
    EXPECT_FALSE(gap[0].ahi().has_value());
}
