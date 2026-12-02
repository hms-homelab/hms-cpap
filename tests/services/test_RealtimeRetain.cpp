// test_RealtimeRetain.cpp: what stays on the broker after a burst.
//
// The live figures (cpap/<id>/realtime/current_*) go out NOT retained: a
// retained figure is replayed to Home Assistant at its next start as if it
// were current, and into anything that triggers on it. Versions before 7.4.0
// retained them. The session's state (status, ON/OFF, when it started, how
// long, its range) stays retained, so Home Assistant has it at its own start.
// Every realtime topic a burst publishes is pinned here, one way or the
// other, so a change to either list is deliberate.
//
#include <gtest/gtest.h>

#include "services/DataPublisherService.h"
#include "PosixCompat.h"   // setenv / unsetenv on MSVC

#include <chrono>
#include <map>
#include <set>
#include <string>

using namespace hms_cpap;

namespace {

struct Sent {
    std::string payload;
    int qos = 0;
    bool retain = false;
};

/// A session with every realtime value present, so every topic is published.
CPAPSession everyValue() {
    using namespace std::chrono;
    CPAPSession s;
    s.device_id = "rt_retain";
    s.session_start = system_clock::now() - hours(2);
    s.duration_seconds = 7200;

    BreathingSummary b;
    b.timestamp = system_clock::now() - minutes(1);
    b.pressure_measured = true;
    b.avg_pressure = 10.5;
    b.flow_measured = true;
    b.avg_flow_rate = 22.0;
    b.leak_rate = 3.0;
    b.respiratory_rate = 15.0;
    b.tidal_volume = 450.0;
    b.minute_ventilation = 6.8;
    b.flow_limitation = 0.1;
    b.mask_pressure = 10.2;
    b.snore_index = 0.2;
    b.target_ventilation = 6.0;
    s.breathing_summary.push_back(b);

    cpapdash::parser::VitalSample v(system_clock::now() - minutes(1));
    v.spo2 = 95.0;
    v.heart_rate = 62;
    s.vitals.push_back(v);

    SessionMetrics m;
    m.min_pressure = 8.0;
    m.max_pressure = 13.0;
    m.max_flow_rate = 40.0;
    s.metrics = m;
    return s;
}

const std::string kPrefix = "cpap/rt_retain/realtime/";

}  // namespace

class RealtimeRetainTest : public ::testing::Test {
protected:
    void SetUp() override {
        setenv("CPAP_DEVICE_ID", "rt_retain", 1);
        pub_ = std::make_unique<DataPublisherService>(nullptr, nullptr);
        unsetenv("CPAP_DEVICE_ID");
        pub_->setPublishForTest([this](const std::string& t, const std::string& p, int q, bool r) {
            sent_[t] = Sent{p, q, r};
            ++count_[t];
            return true;
        });
    }
    std::unique_ptr<DataPublisherService> pub_;
    std::map<std::string, Sent> sent_;
    std::map<std::string, int> count_;
};

TEST_F(RealtimeRetainTest, EveryLiveFigureGoesOutNotRetained) {
    pub_->publishRealtimeStateForTest(everyValue());
    for (const auto& leaf : DataPublisherService::realtimeFigureLeaves()) {
        const auto it = sent_.find(kPrefix + leaf);
        ASSERT_NE(it, sent_.end()) << leaf << " was not published";
        EXPECT_FALSE(it->second.retain) << leaf << " is retained";
        EXPECT_FALSE(it->second.payload.empty()) << leaf;
    }
}

TEST_F(RealtimeRetainTest, EveryRealtimeTopicIsEitherAFigureOrTheSessionsState) {
    pub_->publishRealtimeStateForTest(everyValue());
    const std::set<std::string> figures(DataPublisherService::realtimeFigureLeaves().begin(),
                                        DataPublisherService::realtimeFigureLeaves().end());
    // The session's state: retained, on purpose.
    const std::set<std::string> state = {"session_status", "session_active", "session_duration",
                                         "last_session_time", "min_pressure", "max_pressure",
                                         "max_flow_rate"};
    std::set<std::string> seen;
    for (const auto& [topic, m] : sent_) {
        ASSERT_EQ(topic.rfind(kPrefix, 0), 0u) << "outside realtime: " << topic;
        const std::string leaf = topic.substr(kPrefix.size());
        seen.insert(leaf);
        if (figures.count(leaf)) {
            EXPECT_FALSE(m.retain) << leaf << " is a live figure and must not be retained";
        } else {
            EXPECT_TRUE(state.count(leaf)) << leaf << " is published but is in neither list";
            EXPECT_TRUE(m.retain) << leaf << " is the session's state and is retained";
        }
    }
    for (const auto& leaf : state) EXPECT_TRUE(seen.count(leaf)) << leaf << " was not published";
}

TEST_F(RealtimeRetainTest, WhatAnOlderVersionRetainedIsClearedOnceARun) {
    pub_->clearRetainedRealtimeFiguresForTest();
    for (const auto& leaf : DataPublisherService::realtimeFigureLeaves()) {
        const auto it = sent_.find(kPrefix + leaf);
        ASSERT_NE(it, sent_.end()) << leaf << " was not cleared";
        EXPECT_TRUE(it->second.retain) << leaf << ": only a retained empty payload deletes it";
        EXPECT_TRUE(it->second.payload.empty()) << leaf;
    }
    pub_->clearRetainedRealtimeFiguresForTest();   // a second discovery in the same run
    for (const auto& leaf : DataPublisherService::realtimeFigureLeaves())
        EXPECT_EQ(count_[kPrefix + leaf], 1) << leaf << " cleared twice in one run";
}

TEST_F(RealtimeRetainTest, ABrokerThatWasAwayIsClearedOnTheNextDiscovery) {
    bool up = false;
    pub_->setPublishForTest([&](const std::string& t, const std::string& p, int q, bool r) {
        if (!up) return false;
        sent_[t] = Sent{p, q, r};
        ++count_[t];
        return true;
    });
    pub_->clearRetainedRealtimeFiguresForTest();
    EXPECT_TRUE(sent_.empty());
    up = true;
    pub_->clearRetainedRealtimeFiguresForTest();
    EXPECT_EQ(sent_.size(), DataPublisherService::realtimeFigureLeaves().size());
}
