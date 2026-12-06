#include <gtest/gtest.h>

#include "services/O2RingFileWatch.h"

TEST(O2RingFileWatch, NothingIsAskedWhileTheRingHasNotBeenWorn) {
    O2RingFileWatch w;
    for (int i = 0; i < 5; ++i) EXPECT_FALSE(w.shouldCollect(false, true));
    EXPECT_FALSE(w.owed());
}

TEST(O2RingFileWatch, NothingIsAskedWhileTheRingIsOnTheFinger) {
    O2RingFileWatch w;
    for (int i = 0; i < 5; ++i) EXPECT_FALSE(w.shouldCollect(true, true));
}

TEST(O2RingFileWatch, TheEndOfASessionOwesTheFileAndTheSamePollAsksForIt) {
    O2RingFileWatch w;
    EXPECT_FALSE(w.shouldCollect(true, true));
    EXPECT_TRUE(w.shouldCollect(false, true));    // the end of the session
    EXPECT_TRUE(w.owed());
    EXPECT_TRUE(w.firstTry());
}

TEST(O2RingFileWatch, AFileThatIsNotThereYetIsAskedForOnTheNextPolls) {
    O2RingFileWatch w;
    w.shouldCollect(true, true);
    EXPECT_TRUE(w.shouldCollect(false, true));
    w.collected(false);                           // nothing listed yet
    EXPECT_TRUE(w.shouldCollect(false, true));    // the next poll asks again
    EXPECT_FALSE(w.firstTry());
    w.collected(false);
    EXPECT_TRUE(w.shouldCollect(false, true));
    EXPECT_EQ(w.tries(), 3);
}

TEST(O2RingFileWatch, ItGivesUpAfterThreeAsksUntilTheNextSessionEnds) {
    O2RingFileWatch w;
    w.shouldCollect(true, true);
    for (int i = 0; i < O2RingFileWatch::kMaxTries; ++i) {
        ASSERT_TRUE(w.shouldCollect(false, true));
        w.collected(false);
    }
    for (int i = 0; i < 20; ++i) EXPECT_FALSE(w.shouldCollect(false, true));
    EXPECT_FALSE(w.owed());
    // Worn and taken off again: owed afresh, with a fresh three asks.
    EXPECT_FALSE(w.shouldCollect(true, true));
    EXPECT_TRUE(w.shouldCollect(false, true));
    EXPECT_TRUE(w.firstTry());
}

TEST(O2RingFileWatch, ANewFileSavedClearsTheDebt) {
    O2RingFileWatch w;
    w.shouldCollect(true, true);
    ASSERT_TRUE(w.shouldCollect(false, true));
    w.collected(true);
    EXPECT_FALSE(w.owed());
    for (int i = 0; i < 20; ++i) EXPECT_FALSE(w.shouldCollect(false, true));
}

TEST(O2RingFileWatch, AnUnreachableRingIsNotAskedAndTheEndIsNotLost) {
    O2RingFileWatch w;
    w.shouldCollect(true, true);
    // Out of range right after the session: no answer, nothing lost.
    for (int i = 0; i < 40; ++i) EXPECT_FALSE(w.shouldCollect(false, false));
    EXPECT_TRUE(w.shouldCollect(false, true));
    EXPECT_TRUE(w.firstTry());
}

TEST(O2RingFileWatch, AnUnreachablePollDoesNotSpendAnAsk) {
    O2RingFileWatch w;
    w.shouldCollect(true, true);
    ASSERT_TRUE(w.shouldCollect(false, true));
    w.collected(false);
    for (int i = 0; i < 10; ++i) EXPECT_FALSE(w.shouldCollect(false, false));
    EXPECT_TRUE(w.shouldCollect(false, true));
    EXPECT_EQ(w.tries(), 2);
}

TEST(O2RingFileWatch, WearingItAgainWhileTheFileIsOwedStartsAnotherSession) {
    O2RingFileWatch w;
    w.shouldCollect(true, true);
    ASSERT_TRUE(w.shouldCollect(false, true));
    w.collected(false);
    EXPECT_FALSE(w.shouldCollect(true, true));    // back on the finger: no asking
    EXPECT_TRUE(w.shouldCollect(false, true));    // ended again: a fresh debt
    EXPECT_TRUE(w.firstTry());
}

// ── Back after a long time out of reach ────────────────────────────────

namespace {
using Clock = O2RingFileWatch::Clock;
const Clock::time_point kT0{};
Clock::time_point at(std::chrono::minutes m) { return kT0 + m; }
}  // namespace

TEST(O2RingFileWatch, ARingFoundAgainOnlyOffTheFingerAfterANightOutOfReachIsAsked) {
    // The link drops early in the night and the ring is not found again until
    // it is off the finger in the morning. No end of a session is ever seen.
    O2RingFileWatch w;
    EXPECT_FALSE(w.shouldCollect(false, true, at(std::chrono::minutes(0))));
    for (int m = 1; m <= 8 * 60; ++m) EXPECT_FALSE(w.shouldCollect(false, false, at(std::chrono::minutes(m))));
    EXPECT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(8 * 60 + 1))));
    EXPECT_TRUE(w.owed());
    EXPECT_TRUE(w.afterAbsence());
}

TEST(O2RingFileWatch, AShortDropIsNotAnAbsence) {
    O2RingFileWatch w;
    EXPECT_FALSE(w.shouldCollect(false, true, at(std::chrono::minutes(0))));
    EXPECT_FALSE(w.shouldCollect(false, false, at(std::chrono::minutes(1))));
    EXPECT_FALSE(w.shouldCollect(false, false, at(std::chrono::minutes(20))));
    EXPECT_FALSE(w.shouldCollect(false, true, at(std::chrono::minutes(30))));   // 29 min away
    EXPECT_FALSE(w.owed());
}

TEST(O2RingFileWatch, TheAbsenceIsCountedFromTheFirstPollWithoutAnAnswer) {
    O2RingFileWatch w;
    EXPECT_FALSE(w.shouldCollect(false, false, at(std::chrono::minutes(0))));
    EXPECT_FALSE(w.shouldCollect(false, false, at(std::chrono::minutes(29))));
    EXPECT_TRUE(w.shouldCollect(false, true, at(O2RingFileWatch::kLongAbsence)));
}

TEST(O2RingFileWatch, OneAbsenceBuysOneRoundOfAsks) {
    O2RingFileWatch w;
    w.shouldCollect(false, false, at(std::chrono::minutes(0)));
    for (int i = 0; i < O2RingFileWatch::kMaxTries; ++i) {
        ASSERT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(60 + i))));
        w.collected(false);   // nothing new: it was only away
    }
    for (int i = 0; i < 20; ++i) EXPECT_FALSE(w.shouldCollect(false, true, at(std::chrono::minutes(70 + i))));
    EXPECT_FALSE(w.owed());
}

TEST(O2RingFileWatch, ANightFoundAfterAnAbsenceClearsTheDebt) {
    O2RingFileWatch w;
    w.shouldCollect(false, false, at(std::chrono::minutes(0)));
    ASSERT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(45))));
    w.collected(true);
    EXPECT_FALSE(w.owed());
    EXPECT_FALSE(w.shouldCollect(false, true, at(std::chrono::minutes(46))));
}

TEST(O2RingFileWatch, ASessionSeenToEndIsNotAnAbsenceEvenAfterALongDrop) {
    O2RingFileWatch w;
    w.shouldCollect(true, true, at(std::chrono::minutes(0)));                 // worn
    for (int m = 1; m <= 120; ++m) w.shouldCollect(false, false, at(std::chrono::minutes(m)));
    EXPECT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(121))));
    EXPECT_FALSE(w.afterAbsence());
    EXPECT_TRUE(w.firstTry());
}

TEST(O2RingFileWatch, WearingItEndsAnAbsence) {
    O2RingFileWatch w;
    w.shouldCollect(false, false, at(std::chrono::minutes(0)));
    EXPECT_FALSE(w.shouldCollect(true, true, at(std::chrono::minutes(60))));  // found again, on the finger
    EXPECT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(61))));  // the session's end
    EXPECT_FALSE(w.afterAbsence());
}

TEST(O2RingFileWatch, AnAbsenceWhileAFileIsOwedLeavesItsTriesAlone) {
    O2RingFileWatch w;
    w.shouldCollect(true, true, at(std::chrono::minutes(0)));
    ASSERT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(1))));
    w.collected(false);
    for (int m = 2; m <= 90; ++m) w.shouldCollect(false, false, at(std::chrono::minutes(m)));
    EXPECT_TRUE(w.shouldCollect(false, true, at(std::chrono::minutes(91))));
    EXPECT_EQ(w.tries(), 2);
    EXPECT_FALSE(w.afterAbsence());
}
