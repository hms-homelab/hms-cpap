#include <gtest/gtest.h>
#include "services/As11SdCard.h"

#include <limits>

using namespace hms_cpap;
using State = SdCardEventState;

namespace {
using Bytes = std::vector<uint8_t>;
constexpr int64_t kFrom = 1700000000000LL;  // synthetic; no device capture
constexpr int64_t kThrough = kFrom + 60 * 60 * 1000;

Bytes vi(uint64_t value) {
    Bytes out;
    while (value >= 128) { out.push_back(static_cast<uint8_t>((value & 127) | 128)); value >>= 7; }
    out.push_back(static_cast<uint8_t>(value));
    return out;
}
void append(Bytes& a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); }
Bytes scalar(unsigned field, uint64_t value) {
    auto out = vi(uint64_t(field) << 3); append(out, vi(value)); return out;
}
Bytes nested(unsigned field, const Bytes& value) {
    auto out = vi((uint64_t(field) << 3) | 2); append(out, vi(value.size())); append(out, value); return out;
}
Bytes event(unsigned type, int64_t time) {
    auto out = scalar(1, type); append(out, scalar(2, time)); append(out, scalar(3, time)); return out;
}
Bytes page(std::initializer_list<Bytes> records) {
    Bytes payload;
    for (const auto& r : records) append(payload, nested(1, r));
    return nested(10, payload);
}
SdCardActivityHistory history(std::initializer_list<Bytes> pages = {}) {
    return {pages, true, true};
}
SdCardEventEvidence inspect(const SdCardActivityHistory& a, const SdCardActivityHistory& b) {
    return inspectSdCardActivity(a, b, kFrom, kThrough);
}
}  // namespace

TEST(As11SdCard, EmptyHistoryIsUnknownRatherThanMissing) {
    EXPECT_EQ(inspect(history(), history()).state, State::Unknown);
}
TEST(As11SdCard, InsertionIsEvidenceNotProofOfWritableMedia) {
    const auto r = inspect(history({page({event(62, kFrom + 1000)})}), history());
    EXPECT_EQ(r.state, State::Inserted); EXPECT_EQ(r.event, "SDCardInserted");
    EXPECT_EQ(r.event_ms, kFrom + 1000);
}
TEST(As11SdCard, RemovalIsReportedWhenNoLaterInsertionExists) {
    const auto r = inspect(history(), history({page({event(63, kFrom + 1000)})}));
    EXPECT_EQ(r.state, State::Removed); EXPECT_EQ(r.event, "SDCardRemoved");
}
TEST(As11SdCard, CardOutThenAcceptedCardInEndsInserted) {
    EXPECT_EQ(inspect(history({page({event(62, kFrom + 2000)})}),
                      history({page({event(63, kFrom + 1000)})})).state, State::Inserted);
}
TEST(As11SdCard, InsertionThenRemovalEndsRemoved) {
    EXPECT_EQ(inspect(history({page({event(62, kFrom + 1000)})}),
                      history({page({event(63, kFrom + 2000)})})).state, State::Removed);
}
TEST(As11SdCard, ANewerInsertionOnTheNextPageWins) {
    EXPECT_EQ(inspect(history({page({event(62, kFrom + 1000)}), page({event(62, kFrom + 3000)})}),
                      history({page({event(63, kFrom + 2000)})})).state, State::Inserted);
}
TEST(As11SdCard, WireOrderAndRepeatedPagesDoNotChangeChronology) {
    const auto p = page({event(62, kFrom + 3000), event(62, kFrom + 1000)});
    EXPECT_EQ(inspect(history({p, p}), history({page({event(63, kFrom + 2000)})})).state, State::Inserted);
}
TEST(As11SdCard, ConflictingSameTimeEventsAreUnknown) {
    EXPECT_EQ(inspect(history({page({event(62, kFrom + 1000)})}),
                      history({page({event(63, kFrom + 1000)})})).state, State::Unknown);
}
TEST(As11SdCard, NewerReadWriteFullReadonlyOrFormatEventsAreUnknown) {
    for (unsigned code : {64, 65, 66, 67, 74}) {
        const auto r = inspect(history({page({event(62, kFrom + 1000)})}),
                               history({page({event(code, kFrom + 2000)})}));
        EXPECT_EQ(r.state, State::Unknown) << code;
        EXPECT_FALSE(r.event.empty());
    }
}
TEST(As11SdCard, LaterSuccessfulInsertionSupersedesAnOlderCardError) {
    EXPECT_EQ(inspect(history({page({event(62, kFrom + 3000)})}),
                      history({page({event(67, kFrom + 2000)})})).state, State::Inserted);
}
TEST(As11SdCard, IncompleteOrUnverifiedHistoryNeverMeansRemoved) {
    const auto removed = history({page({event(63, kFrom + 1000)})});
    auto a = history(); a.complete = false;
    EXPECT_EQ(inspect(a, removed).state, State::Unknown);
    a = history(); a.integrity_verified = false;
    EXPECT_EQ(inspect(a, removed).state, State::Unknown);
    auto b = removed; b.complete = false;
    EXPECT_EQ(inspect(history(), b).state, State::Unknown);
    b = removed; b.integrity_verified = false;
    EXPECT_EQ(inspect(history(), b).state, State::Unknown);
}
TEST(As11SdCard, DefaultConstructedHistoryIsNotTrusted) {
    EXPECT_EQ(inspect({}, history({page({event(63, kFrom + 1000)})})).state, State::Unknown);
}
TEST(As11SdCard, WrongSpoolEnvelopeIsRejected) {
    EXPECT_EQ(inspect(history({nested(7, event(62, kFrom + 1000))}), history()).state, State::Unknown);
}
TEST(As11SdCard, TruncatedAndOverflowingProtobufIsUnknown) {
    for (const Bytes& b : {Bytes{0x80}, Bytes{0x52, 0xff, 0x01}, Bytes(11, 0xff), Bytes{0}})
        EXPECT_EQ(inspect(history({b}), history()).state, State::Unknown);
}
TEST(As11SdCard, MissingOrDuplicateRecordFieldsAreRejected) {
    auto missing = scalar(1, 62); append(missing, scalar(2, kFrom + 1000));
    auto duplicate = event(62, kFrom + 1000); append(duplicate, scalar(2, kFrom + 2000));
    EXPECT_EQ(inspect(history({page({missing})}), history()).state, State::Unknown);
    EXPECT_EQ(inspect(history({page({duplicate})}), history()).state, State::Unknown);
}
TEST(As11SdCard, UnsignedTimestampOverflowIsRejected) {
    auto r = scalar(1, 62); append(r, scalar(2, std::numeric_limits<uint64_t>::max()));
    append(r, scalar(3, kFrom + 1000));
    EXPECT_EQ(inspect(history({page({r})}), history()).state, State::Unknown);
}
TEST(As11SdCard, EventOutsideRequestedWindowIsNotUsableEvidence) {
    EXPECT_EQ(inspect(history({page({event(62, kFrom - 1)})}), history()).state, State::Unknown);
    EXPECT_EQ(inspect(history({page({event(62, kThrough + 300001)})}), history()).state, State::Unknown);
}
TEST(As11SdCard, SlightMachineClockLeadDoesNotReverseSpoolOrder) {
    EXPECT_EQ(inspect(history({page({event(62, kThrough + 90000)})}),
                      history({page({event(63, kThrough + 80000)})})).state, State::Inserted);
}
TEST(As11SdCard, PowerAndHistoryLossBoundariesInvalidateOlderEvidence) {
    for (unsigned code : {16, 17, 134})
        EXPECT_EQ(inspect(history({page({event(62, kFrom + 1000), event(code, kFrom + 2000)})}),
                          history()).state, State::Unknown);
    for (unsigned code : {34, 61, 107, 109, 110, 133})
        EXPECT_EQ(inspect(history({page({event(62, kFrom + 1000)})}),
                          history({page({event(code, kFrom + 2000)})})).state, State::Unknown);
}
TEST(As11SdCard, InsertionAfterBootEstablishesNewEvidence) {
    EXPECT_EQ(inspect(history({page({event(17, kFrom + 1000), event(62, kFrom + 2000)})}),
                      history()).state, State::Inserted);
}
TEST(As11SdCard, UnrelatedActivityIsNotAnSdEvent) {
    EXPECT_EQ(inspect(history({page({event(76, kFrom + 2000)})}), history()).state, State::Unknown);
}
TEST(As11SdCard, BytePageAndWindowLimitsAreEnforced) {
    auto many = history(); many.pages.resize(9);
    EXPECT_EQ(inspect(many, history()).state, State::Unknown);
    EXPECT_EQ(inspect(history({Bytes(256 * 1024 + 1)}), history()).state, State::Unknown);
    EXPECT_EQ(inspectSdCardActivity(history(), history(), kFrom, kFrom - 1).state, State::Unknown);
    EXPECT_EQ(inspectSdCardActivity(history(), history(), 0, 14LL * 86400000 + 1).state, State::Unknown);
}
TEST(As11SdCard, ExcessiveNestingAndUnsupportedWireTypesAreRejected) {
    auto deep = event(62, kFrom + 1000);
    for (int i = 0; i < 5; ++i) deep = nested(1, deep);
    EXPECT_EQ(inspect(history({nested(10, deep)}), history()).state, State::Unknown);
    EXPECT_EQ(inspect(history({nested(10, Bytes{0x0f})}), history()).state, State::Unknown);
}
TEST(As11SdCard, RecordLimitIsAppliedEvenToUnrelatedEvents) {
    Bytes records = nested(1, event(62, 1));
    for (int i = 0; i < 20000; ++i) append(records, nested(1, event(1, 0)));
    EXPECT_EQ(inspectSdCardActivity(history({nested(10, records)}), history(), 0, 100).state, State::Unknown);
}
