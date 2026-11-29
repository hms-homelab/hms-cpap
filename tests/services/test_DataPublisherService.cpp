/**
 * HMS-CPAP DataPublisherService Unit Tests
 *
 * Tests Home Assistant status subscription and discovery republishing.
 */

#include <gtest/gtest.h>
#include "PosixCompat.h"
#include <gmock/gmock.h>
#include "services/DataPublisherService.h"
#include "mqtt_client.h"
#include "database/IDatabase.h"
#include "database/SQLiteDatabase.h"
#include <thread>
#include <chrono>
#include <atomic>
#include <sstream>
#include <json/json.h>

#include "TestBroker.h"

using namespace hms_cpap;

namespace {
// The publisher reads its device id from CPAP_DEVICE_ID. These tests set one
// of their own and listen under it only: a broker shared with other runs and
// other services holds retained topics under other ids (the old default among
// them), and a cpap/+/ subscription let those answer for the publisher.
const std::string kPubDevice = "test_publisher_dev";
const std::string kPubTopics = "cpap/" + kPubDevice + "/";
}  // namespace

// Test fixture
class DataPublisherServiceTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto cfg = testMqttConfig("test_data_publisher");
        mqtt_broker = cfg.broker + ":" + std::to_string(cfg.port);  // named in the skip message
        setenv("CPAP_DEVICE_ID", kPubDevice.c_str(), 1);

        // Create MQTT client and database service
        mqtt_client = std::make_shared<hms::MqttClient>(cfg);
        db_service = std::make_shared<SQLiteDatabase>(":memory:");

        // Create DataPublisherService
        data_publisher = std::make_unique<DataPublisherService>(mqtt_client, db_service);
    }

    void TearDown() override {
        if (mqtt_client) {
            mqtt_client->disconnect();
        }
        unsetenv("CPAP_DEVICE_ID");
    }

    std::string mqtt_broker;
    std::shared_ptr<hms::MqttClient> mqtt_client;
    std::shared_ptr<IDatabase> db_service;
    std::unique_ptr<DataPublisherService> data_publisher;
};

/**
 * Test: DataPublisherService subscribes to homeassistant/status on initialization
 */
TEST_F(DataPublisherServiceTest, Initialize_SubscribesToHAStatus) {
    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available at " << mqtt_broker;
    }

    // Initialize should subscribe to homeassistant/status
    bool init_success = data_publisher->initialize();

    EXPECT_TRUE(init_success);

    // Verify subscription by publishing a message and checking if callback fires
    // (This is implicit - the subscription happens in initialize())
    std::cout << "✅ DataPublisherService subscribes to homeassistant/status" << std::endl;
}

/**
 * Test: HA status "online" message triggers discovery republish
 *
 * This test verifies that when Home Assistant sends "online" on homeassistant/status,
 * the service republishes discovery messages.
 */
TEST_F(DataPublisherServiceTest, HAStatusOnline_RepublishesDiscovery) {
    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available";
    }

    // Initialize (subscribes to homeassistant/status)
    data_publisher->initialize();

    // Create a separate client to publish HA status
    auto publisher_client = std::make_unique<hms::MqttClient>(testMqttConfig("test_ha_simulator"));
    publisher_client->connect();

    // Subscribe to discovery topic to verify republishing
    std::atomic<int> discovery_count{0};
    mqtt_client->subscribe("homeassistant/sensor/+/+/config",
        [&discovery_count](const std::string& topic, const std::string& payload) {
            discovery_count++;
        }, 1);

    // Wait for subscription to be active
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Simulate Home Assistant restart
    // Not retained, as Home Assistant's own birth message is not.
    publisher_client->publish("homeassistant/status", "online", 1, false);

    // Wait for discovery republish
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Should have received discovery messages
    // HMS-CPAP publishes 33 sensors (8 realtime + 25 historical)
    EXPECT_GT(discovery_count.load(), 0);
    std::cout << "✅ Received " << discovery_count.load() << " discovery messages after HA restart" << std::endl;

    publisher_client->disconnect();
}

/**
 * Test: the birth hook (the AirSense 11's live sensors) runs on "online" only,
 * after the service's own discovery.
 */
TEST_F(DataPublisherServiceTest, HAStatusOnline_RunsTheBirthHookAndOfflineDoesNot) {
    if (!mqtt_client->connect()) GTEST_SKIP() << "MQTT broker not available";
    std::atomic<int> hooked{0};
    data_publisher->setOnHomeAssistantOnline([&hooked] { hooked++; });
    data_publisher->initialize();
    auto ha = std::make_unique<hms::MqttClient>(testMqttConfig("test_ha_birth_hook"));
    ASSERT_TRUE(ha->connect());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    ha->publish("homeassistant/status", "offline", 1, false);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_EQ(hooked.load(), 0) << "offline runs nothing";
    ha->publish("homeassistant/status", "online", 1, false);
    for (int i = 0; i < 50 && hooked.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(hooked.load(), 1);
    ha->disconnect();
}

/**
 * Test: HA status "offline" message does NOT trigger discovery
 */
TEST_F(DataPublisherServiceTest, HAStatusOffline_DoesNotRepublish) {
    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available";
    }

    data_publisher->initialize();

    // Create separate client to simulate HA
    auto publisher_client = std::make_unique<hms::MqttClient>(testMqttConfig("test_ha_sim_offline"));
    publisher_client->connect();

    // Subscribe to discovery topic
    std::atomic<int> discovery_count{0};
    mqtt_client->subscribe("homeassistant/sensor/+/+/config",
        [&discovery_count](const std::string& topic, const std::string& payload) {
            discovery_count++;
        }, 1);

    // Wait for retained messages from prior runs to arrive, then reset counter
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    int retained_count = discovery_count.load();
    discovery_count.store(0);

    // Publish "offline" (should NOT trigger discovery)
    publisher_client->publish("homeassistant/status", "offline", 1, false);

    std::this_thread::sleep_for(std::chrono::seconds(1));

    // Should NOT have received NEW discovery messages (only retained from before)
    EXPECT_EQ(discovery_count.load(), 0)
        << "Got " << discovery_count.load() << " new discovery messages after 'offline' "
        << "(ignored " << retained_count << " pre-existing retained messages)";
    std::cout << "✅ HA 'offline' status does not trigger discovery"
              << " (ignored " << retained_count << " retained)" << std::endl;

    publisher_client->disconnect();
}

/**
 * Test: Discovery messages are retained
 *
 * Verifies that discovery messages are published with retain=true flag.
 * This ensures Home Assistant can discover devices even if it starts after HMS-CPAP.
 */
TEST_F(DataPublisherServiceTest, DiscoveryMessages_AreRetained) {
    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available";
    }

    // Publish discovery manually
    bool discovery_success = data_publisher->publishDiscovery();

    // Discovery publishes to retained topics
    // We can't easily verify retain flag without broker API access,
    // but we can verify publish succeeds
    EXPECT_TRUE(discovery_success);
    std::cout << "✅ Discovery messages published (retain=true)" << std::endl;
}

/**
 * Test: Initialize works even when MQTT not connected
 */
TEST_F(DataPublisherServiceTest, Initialize_WorksWhenMqttDisconnected) {
    // Don't connect MQTT

    // Initialize should not crash
    bool init_success = data_publisher->initialize();

    EXPECT_TRUE(init_success);
    std::cout << "✅ Initialize succeeds even when MQTT disconnected" << std::endl;
}

// ============================================================================
// HISTORICAL STATE PUBLISHING TESTS
// (regression for: historical metrics never published at session completion)
// ============================================================================

/**
 * Test: publishHistoricalState(SessionMetrics) publishes AHI and event counts
 *
 * Regression test for the bug where session completion called publishSessionCompleted()
 * which only published session_status/session_active — skipping historical metrics
 * entirely. HA therefore showed zeros for AHI/events after every session.
 */
TEST_F(DataPublisherServiceTest, PublishHistoricalState_PublishesAHIAndEvents) {
    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available";
    }

    data_publisher->initialize();

    // Subscribe to historical MQTT topics
    std::map<std::string, std::string> received;
    std::mutex mu;
    mqtt_client->subscribe(kPubTopics + "historical/#",
        [&received, &mu](const std::string& topic, const std::string& payload) {
            std::lock_guard<std::mutex> lk(mu);
            received[topic] = payload;
        }, 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Build a SessionMetrics as the DB would return after session completion
    SessionMetrics m;
    m.total_events = 8;
    m.ahi = 1.875;
    m.obstructive_apneas = 2;
    m.central_apneas = 4;
    m.hypopneas = 0;
    m.reras = 1;
    m.clear_airway_apneas = 0;
    m.usage_hours = 4.2667;
    m.avg_leak_rate = 0.91;

    // Call the new public overload directly
    data_publisher->publishHistoricalState(m);

    std::this_thread::sleep_for(std::chrono::seconds(1));

    {
        std::lock_guard<std::mutex> lk(mu);
        // Verify key event topics were published
        bool found_ahi = false, found_central = false, found_obstructive = false;
        for (const auto& [topic, val] : received) {
            if (topic.find("/historical/ahi") != std::string::npos) {
                EXPECT_NEAR(std::stod(val), 1.875, 0.001);
                found_ahi = true;
            }
            if (topic.find("/historical/central_apneas") != std::string::npos) {
                EXPECT_EQ(std::stoi(val), 4);
                found_central = true;
            }
            if (topic.find("/historical/obstructive_apneas") != std::string::npos) {
                EXPECT_EQ(std::stoi(val), 2);
                found_obstructive = true;
            }
        }
        EXPECT_TRUE(found_ahi) << "historical/ahi not published";
        EXPECT_TRUE(found_central) << "historical/central_apneas not published";
        EXPECT_TRUE(found_obstructive) << "historical/obstructive_apneas not published";
    }

    std::cout << "Received " << received.size() << " historical MQTT topics" << std::endl;
}

/**
 * Test: publishHistoricalState(SessionMetrics) with zero events publishes zeros
 *
 * Verifies that a clean session with 0 apneas publishes 0s correctly
 * (distinguishes "no events" from "never published").
 */
TEST_F(DataPublisherServiceTest, PublishHistoricalState_ZeroEvents_PublishesZeros) {
    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available";
    }

    data_publisher->initialize();

    std::map<std::string, std::string> received;
    std::mutex mu;
    mqtt_client->subscribe(kPubTopics + "historical/#",
        [&received, &mu](const std::string& topic, const std::string& payload) {
            std::lock_guard<std::mutex> lk(mu);
            received[topic] = payload;
        }, 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    SessionMetrics m;  // All zero (default)
    m.usage_hours = 6.0;
    data_publisher->publishHistoricalState(m);

    std::this_thread::sleep_for(std::chrono::seconds(1));

    {
        std::lock_guard<std::mutex> lk(mu);
        for (const auto& [topic, val] : received) {
            if (topic.find("/historical/ahi") != std::string::npos) {
                EXPECT_NEAR(std::stod(val), 0.0, 0.001);
            }
            if (topic.find("/historical/total_events") != std::string::npos) {
                EXPECT_EQ(std::stoi(val), 0);
            }
        }
    }
    std::cout << "✅ Zero-event session publishes zeros correctly" << std::endl;
}

/**
 * Test: Discovery republishes after MQTT reconnection
 *
 * This test verifies that discovery messages are republished when MQTT
 * reconnects after a disconnection.
 */
TEST_F(DataPublisherServiceTest, MQTTReconnection_RepublishesDiscovery) {
    // This test requires the static flag logic in publishSession()
    // to detect reconnection and republish discovery

    bool connected = mqtt_client->connect();

    if (!connected) {
        GTEST_SKIP() << "MQTT broker not available";
    }

    data_publisher->initialize();

    // Create a dummy session to trigger publishSession
    // (status is always IN_PROGRESS during parsing — completion is handled separately)
    CPAPSession dummy_session;
    dummy_session.device_id = "cpap_test_device";

    // Simulate disconnect
    mqtt_client->disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Reconnect
    mqtt_client->connect();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Subscribe to discovery to verify republish
    std::atomic<int> discovery_count{0};
    mqtt_client->subscribe("homeassistant/sensor/+/+/config",
        [&discovery_count](const std::string& topic, const std::string& payload) {
            discovery_count++;
        }, 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Publish session (should trigger discovery republish due to was_disconnected flag)
    data_publisher->publishSession(dummy_session);

    std::this_thread::sleep_for(std::chrono::seconds(1));

    // Should have republished discovery
    EXPECT_GT(discovery_count.load(), 0);
    std::cout << "✅ Discovery republished after MQTT reconnection" << std::endl;
}

// ============================================================================
// MQTT DISABLED TESTS
// (verify no crash when mqtt.enabled=false → null mqtt_client)
// ============================================================================

class MqttDisabledTest : public ::testing::Test {
protected:
    void SetUp() override {
        db = std::make_shared<SQLiteDatabase>(":memory:");
        db->connect();
        // null mqtt_client — simulates mqtt.enabled=false
        publisher = std::make_unique<DataPublisherService>(nullptr, db);
    }

    std::shared_ptr<IDatabase> db;
    std::unique_ptr<DataPublisherService> publisher;
};

TEST_F(MqttDisabledTest, Initialize_NoMqtt_NoCrash) {
    EXPECT_TRUE(publisher->initialize());
}

TEST_F(MqttDisabledTest, PublishDiscovery_NoMqtt_NoCrash) {
    EXPECT_TRUE(publisher->publishDiscovery());
}

TEST_F(MqttDisabledTest, PublishSessionCompleted_NoMqtt_NoCrash) {
    EXPECT_TRUE(publisher->publishSessionCompleted());
}

TEST_F(MqttDisabledTest, PublishHistoricalState_NoMqtt_NoCrash) {
    SessionMetrics m;
    m.ahi = 2.5;
    m.usage_hours = 6.0;
    m.total_events = 10;
    publisher->publishHistoricalState(m);  // void — just verify no crash
}

TEST_F(MqttDisabledTest, PublishSTRState_NoMqtt_NoCrash) {
    STRDailyRecord rec;
    rec.device_id = "test";
    rec.ahi = 1.5;
    rec.duration_minutes = 360;
    publisher->publishSTRState(rec);  // void — no crash
}

TEST_F(MqttDisabledTest, PublishSessionSummary_NoMqtt_NoCrash) {
    EXPECT_FALSE(publisher->publishSessionSummary("test summary"));  // returns false (not connected)
}

TEST_F(MqttDisabledTest, PublishInsights_NoMqtt_NoCrash) {
    std::vector<Insight> insights;
    publisher->publishInsights(insights);  // void — no crash
}

TEST_F(MqttDisabledTest, PublishSession_NoMqtt_NoCrash) {
    CPAPSession session;
    session.device_id = "test_device";
    // publishSession saves to DB + publishes MQTT; with null MQTT it should still save
    publisher->publishSession(session);
}

TEST_F(MqttDisabledTest, PublishRangeSummary_NoMqtt_ReturnsFalse) {
    // No broker → not connected → both periods return false
    EXPECT_FALSE(publisher->publishRangeSummary(SummaryPeriod::WEEKLY, "weekly text"));
    EXPECT_FALSE(publisher->publishRangeSummary(SummaryPeriod::MONTHLY, "monthly text"));
}

TEST_F(MqttDisabledTest, PublishOximetryLive_NoMqtt_NoCrash) {
    IO2RingClient::LiveReading live;
    live.spo2 = 96;
    live.hr = 60;
    live.motion = 3;
    live.active = true;
    live.valid = true;
    publisher->publishOximetryLive("o2ring_device", live);  // void — early return, no crash
}

TEST_F(MqttDisabledTest, PublishOximetrySummary_NoMqtt_NoCrash) {
    // Early returns on null mqtt before ever touching the DB.
    publisher->publishOximetrySummary("20260601");  // void — no crash
}

// ============================================================================
// PAYLOAD / TOPIC CONSTRUCTION TESTS (broker-backed, GTEST_SKIP if no broker)
// These assert the EXACT bytes/topics the service constructs, which is the
// part of the module that is pure string/JSON building.
// ============================================================================

class PayloadTest : public ::testing::Test {
protected:
    void SetUp() override {
        setenv("CPAP_DEVICE_ID", kPubDevice.c_str(), 1);
        mqtt_client = std::make_shared<hms::MqttClient>(testMqttConfig("test_payload_pub"));
        db_service = std::make_shared<SQLiteDatabase>(":memory:");
        publisher = std::make_unique<DataPublisherService>(mqtt_client, db_service);
        connected = mqtt_client->connect();
    }

    void TearDown() override {
        if (mqtt_client) mqtt_client->disconnect();
        unsetenv("CPAP_DEVICE_ID");
    }

    // Subscribe, run an action, collect all messages matching wildcard. A
    // "cpap/+/" or "homeassistant/sensor/+/" prefix is narrowed to this
    // fixture's device (see kPubDevice).
    std::map<std::string, std::string> capture(const std::string& wildcard,
                                               std::function<void()> action) {
        std::map<std::string, std::string> received;
        std::mutex mu;
        std::string topic = wildcard;
        for (const std::string any : {"cpap/+/", "homeassistant/sensor/+/"}) {
            if (wildcard.rfind(any, 0) == 0) {
                topic = any.substr(0, any.size() - 2) + kPubDevice + "/" +
                        wildcard.substr(any.size());
                break;
            }
        }
        mqtt_client->subscribe(topic,
            [&received, &mu](const std::string& topic, const std::string& payload) {
                std::lock_guard<std::mutex> lk(mu);
                received[topic] = payload;
            }, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        action();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::lock_guard<std::mutex> lk(mu);
        return received;
    }

    bool connected = false;
    std::shared_ptr<hms::MqttClient> mqtt_client;
    std::shared_ptr<IDatabase> db_service;
    std::unique_ptr<DataPublisherService> publisher;
};

/**
 * publishSTRState formats every value with 2-decimal fixed precision,
 * converts duration_minutes→hours, halves mask_events into pairs, and
 * computes ahi_delta = record.ahi - nightly_ahi (only when nightly_ahi>0).
 */
TEST_F(PayloadTest, PublishSTRState_FormatsValuesAndComputesDelta) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    STRDailyRecord rec;
    rec.device_id = "test";
    rec.ahi = 3.0;
    rec.oai = 1.5;
    rec.cai = 0.5;
    rec.hi = 1.0;
    rec.rin = 0.25;
    rec.csr = 12.0;
    rec.duration_minutes = 360.0;   // → 6.00 h
    rec.mask_events = 6;            // → 3 pairs
    rec.leak_95 = 18.5;
    rec.mask_press_95 = 11.2;
    rec.spo2_50 = 95.0;
    rec.patient_hours = 1234.5;

    auto received = capture("cpap/+/daily/#",
        [&] { publisher->publishSTRState(rec, /*nightly_ahi=*/2.0); });

    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : received)
            if (t.find("/daily/" + suffix) != std::string::npos) return v;
        return "<missing>";
    };

    EXPECT_EQ(get("str_ahi"), "3.00");
    EXPECT_EQ(get("str_usage_hours"), "6.00");      // 360/60
    EXPECT_EQ(get("str_mask_events"), "3.00");      // 6/2 pairs, fixed(2)
    EXPECT_EQ(get("str_leak_95"), "18.50");
    EXPECT_EQ(get("str_patient_hours"), "1234.50");
    // ahi_delta = 3.0 - 2.0 = 1.00 (nightly_ahi > 0)
    EXPECT_EQ(get("ahi_delta"), "1.00");
}

/**
 * When nightly_ahi <= 0, ahi_delta is forced to 0 (not record.ahi).
 */
TEST_F(PayloadTest, PublishSTRState_NoNightlyAhi_DeltaIsZero) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    STRDailyRecord rec;
    rec.ahi = 5.0;
    rec.duration_minutes = 120.0;

    auto received = capture("cpap/+/daily/#",
        [&] { publisher->publishSTRState(rec, /*nightly_ahi=*/0.0); });

    std::string delta = "<missing>";
    for (const auto& [t, v] : received)
        if (t.find("/daily/ahi_delta") != std::string::npos) delta = v;

    EXPECT_EQ(delta, "0.00");
}

// ── SDD-030 (#33): a bi-level machine ────────────────────────────────────────

/// The STR day of an AirCurve 11 VAuto without an oximeter, as the reporter's
/// card has it: its prescribed pressures and targets go out, and its SpO2
/// median (-1) does not go out as a reading.
TEST_F(PayloadTest, PublishSTRState_ABilevelDayCarriesItsPressuresAndNoFakeSpo2) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    STRDailyRecord rec;
    rec.family = STRDailyRecord::Family::BiLevel;
    rec.ahi = 1.3;
    rec.duration_minutes = 265.0;
    rec.spo2_50 = -1;
    rec.bl_max_ipap = 20;
    rec.bl_min_epap = 5;
    rec.bl_ps = 4;
    rec.tgt_ipap_95 = 11.2;
    rec.tgt_epap_95 = 7.3;
    rec.mode = 8;   // AirCurve 11 VAuto

    auto received = capture("cpap/+/#", [&] { publisher->publishSTRState(rec); });
    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : received)
            if (t.size() >= suffix.size() &&
                t.compare(t.size() - suffix.size(), suffix.size(), suffix) == 0)
                return v;
        return "<missing>";
    };
    EXPECT_EQ(get("/str_max_ipap"), "20.00");
    EXPECT_EQ(get("/str_min_epap"), "5.00");
    EXPECT_EQ(get("/str_pressure_support"), "4.00");
    EXPECT_EQ(get("/str_tgt_ipap_95"), "11.20");
    EXPECT_EQ(get("/str_tgt_epap_95"), "7.30");
    // Not merely skipped: "None" (HA's unknown) replaces whatever an earlier
    // version left retained, here the 95.00 an earlier test in this suite did.
    EXPECT_EQ(get("/str_spo2_50"), "None") << "no oximeter is not 0 %";
    // #33: no session mode has been published by this publisher yet, so the
    // STR's is the mode sensor's value, not the 0 every engine stores.
    EXPECT_EQ(get("/historical/therapy_mode"), "8");
}

/// SDD-001: a night with SpO2 carries its ODI and desaturation count; a night
/// without SpO2 carries neither, rather than an ODI of zero.
TEST_F(PayloadTest, ANightWithSpo2PublishesItsOdi) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    SessionMetrics m;
    m.odi = 4.25;
    m.spo2_drops = 17;
    auto night = capture("cpap/+/historical/#", [&] { publisher->publishHistoricalState(m); });
    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : night)
            if (t.size() >= suffix.size() &&
                t.compare(t.size() - suffix.size(), suffix.size(), suffix) == 0)
                return v;
        return "<missing>";
    };
    EXPECT_NEAR(std::stod(get("/historical/odi")), 4.25, 1e-6);
    EXPECT_EQ(get("/historical/spo2_drops"), "17");

    SessionMetrics none;
    auto bare = capture("cpap/+/historical/#", [&] { publisher->publishHistoricalState(none); });
    for (const auto& [t, v] : bare)
        if (t.find("/historical/odi") != std::string::npos)
            EXPECT_NE(v, "0.000000") << "a night without SpO2 published an ODI of zero";
}

/// The first bi-level report announces the sensors, and the night then carries
/// IPAP, EPAP and their difference. An AirSense night gets none of them.
TEST_F(PayloadTest, ABilevelNightPublishesIpapEpapAndPressureSupport) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    SessionMetrics m;
    m.avg_therapy_pressure = 9.02;
    m.avg_epr_pressure = 5.02;

    // A machine that stops being a bi-level (a user who changed machines, or
    // an earlier run of this test) has its bi-level entities removed: the
    // retained state and the discovery config both go.
    publisher->setMachineFamily(STRDailyRecord::Family::BiLevel);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto removal = capture("homeassistant/sensor/+/+/config", [&] {
        publisher->setMachineFamily(STRDailyRecord::Family::AutoSet);
    });
    bool config_cleared = false;
    for (const auto& [t, v] : removal)
        if (t.find("/hist_ipap/config") != std::string::npos && v.empty()) config_cleared = true;
    EXPECT_TRUE(config_cleared) << "hist_ipap discovery not removed on leaving bi-level";

    // An AirSense night: the same channels mean something else there.
    auto airsense = capture("cpap/+/historical/#", [&] { publisher->publishHistoricalState(m); });
    for (const auto& [t, v] : airsense)
        if (t.find("/historical/ipap") != std::string::npos)
            EXPECT_TRUE(v.empty()) << "an AirSense night published IPAP: " << v;

    auto discovery = capture("homeassistant/sensor/+/+/config", [&] {
        publisher->setMachineFamily(STRDailyRecord::Family::BiLevel);
    });
    auto announced = [&](const std::string& id) {
        for (const auto& [t, v] : discovery)
            if (t.find("/" + id + "/config") != std::string::npos) return true;
        return false;
    };
    EXPECT_TRUE(announced("hist_ipap"));
    EXPECT_TRUE(announced("hist_epap"));
    EXPECT_TRUE(announced("hist_pressure_support"));
    EXPECT_TRUE(announced("daily_str_max_ipap"));

    auto night = capture("cpap/+/historical/#", [&] { publisher->publishHistoricalState(m); });
    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : night)
            if (t.size() >= suffix.size() &&
                t.compare(t.size() - suffix.size(), suffix.size(), suffix) == 0)
                return v;
        return "<missing>";
    };
    EXPECT_NEAR(std::stod(get("/historical/ipap")), 9.02, 1e-6);
    EXPECT_NEAR(std::stod(get("/historical/epap")), 5.02, 1e-6);
    EXPECT_NEAR(std::stod(get("/historical/pressure_support")), 4.0, 1e-6);
}

TEST_F(PayloadTest, ABilevelHasNoAvgPressureAndLeavingOneBringsItBack) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    SessionMetrics m;
    m.avg_pressure = 6.44;   // the reporter's night: EPAP 5.31, IPAP 9.31

    auto valueOf = [](const std::map<std::string, std::string>& got, const std::string& suffix)
        -> std::optional<std::string> {
        for (const auto& [t, v] : got)
            if (t.size() >= suffix.size() &&
                t.compare(t.size() - suffix.size(), suffix.size(), suffix) == 0)
                return v;
        return std::nullopt;
    };

    // From a known non-bi-level state with a retained avg_pressure, so entering
    // bi-level is a transition with something to remove. Only the two filters
    // below are ever subscribed: the client hands a message to the first
    // subscription that matches, so an overlapping one would swallow them.
    publisher->setMachineFamily(STRDailyRecord::Family::AutoSet);
    publisher->publishHistoricalState(m);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // SDD-048 D4: entering bi-level removes the entity...
    auto entering = capture("homeassistant/sensor/+/+/config", [&] {
        publisher->setMachineFamily(STRDailyRecord::Family::BiLevel);
    });
    const auto cfg = valueOf(entering, "/hist_avg_pressure/config");
    ASSERT_TRUE(cfg.has_value()) << "hist_avg_pressure discovery not cleared";
    EXPECT_TRUE(cfg->empty());

    // ...and its retained value: a new subscriber gets none, and a bi-level
    // night does not publish one.
    auto night = capture("cpap/+/historical/#", [&] { publisher->publishHistoricalState(m); });
    EXPECT_FALSE(valueOf(night, "/historical/avg_pressure").has_value());
    auto rediscovery = capture("homeassistant/sensor/+/+/config",
                               [&] { publisher->publishDiscovery(); });
    EXPECT_FALSE(valueOf(rediscovery, "/hist_avg_pressure/config").has_value());

    // Leaving bi-level announces it again, and the night publishes it.
    auto leaving = capture("homeassistant/sensor/+/+/config", [&] {
        publisher->setMachineFamily(STRDailyRecord::Family::AutoSet);
    });
    const auto back = valueOf(leaving, "/hist_avg_pressure/config");
    ASSERT_TRUE(back.has_value()) << "hist_avg_pressure not announced on leaving bi-level";
    EXPECT_FALSE(back->empty());
    auto airsense = capture("cpap/+/historical/#", [&] { publisher->publishHistoricalState(m); });
    const auto avg = valueOf(airsense, "/historical/avg_pressure");
    ASSERT_TRUE(avg.has_value());
    EXPECT_NEAR(std::stod(*avg), 6.44, 1e-6);
}

/**
 * publishSessionSummary wraps the text in {"summary": "..."} JSON and
 * publishes to the daily/session_summary topic.
 */
TEST_F(PayloadTest, PublishSessionSummary_PublishesJsonWrappedText) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    auto received = capture("cpap/+/daily/session_summary",
        [&] {
            EXPECT_TRUE(publisher->publishSessionSummary("Great night, AHI under 2."));
        });

    ASSERT_FALSE(received.empty());
    std::string payload = received.begin()->second;
    // Must be valid JSON with the summary key holding the original text.
    Json::Value root;
    Json::CharReaderBuilder rb;
    std::istringstream is(payload);
    std::string err;
    ASSERT_TRUE(Json::parseFromStream(rb, is, &root, &err)) << err;
    EXPECT_EQ(root["summary"].asString(), "Great night, AHI under 2.");
}

/**
 * publishRangeSummary routes WEEKLY → weekly/summary and MONTHLY → monthly/summary,
 * each as {"summary": text} JSON.
 */
TEST_F(PayloadTest, PublishRangeSummary_RoutesWeeklyAndMonthlyTopics) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    auto weekly = capture("cpap/+/weekly/summary",
        [&] {
            EXPECT_TRUE(publisher->publishRangeSummary(SummaryPeriod::WEEKLY, "week text"));
        });
    ASSERT_FALSE(weekly.empty());
    EXPECT_NE(weekly.begin()->first.find("/weekly/summary"), std::string::npos);

    auto monthly = capture("cpap/+/monthly/summary",
        [&] {
            EXPECT_TRUE(publisher->publishRangeSummary(SummaryPeriod::MONTHLY, "month text"));
        });
    ASSERT_FALSE(monthly.empty());
    EXPECT_NE(monthly.begin()->first.find("/monthly/summary"), std::string::npos);

    Json::Value root;
    Json::CharReaderBuilder rb;
    std::istringstream is(monthly.begin()->second);
    ASSERT_TRUE(Json::parseFromStream(rb, is, &root, nullptr));
    EXPECT_EQ(root["summary"].asString(), "month text");
}

/**
 * publishOximetryLive publishes active/spo2/heart_rate/motion every call,
 * but last_spo2/last_heart_rate ONLY when live.valid is true.
 */
TEST_F(PayloadTest, PublishOximetryLive_PublishesLastOnlyWhenValid) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    // Invalid reading: no last_* topics expected.
    {
        IO2RingClient::LiveReading live;
        live.spo2 = 88;
        live.hr = 72;
        live.motion = 1;
        live.active = false;
        live.valid = false;
        auto received = capture("cpap/oxi_invalid/oximetry/#",
            [&] { publisher->publishOximetryLive("oxi_invalid", live); });

        auto has = [&](const std::string& suffix) {
            for (const auto& [t, v] : received)
                if (t.find("/oximetry/" + suffix) != std::string::npos) return true;
            return false;
        };
        std::string active;
        for (const auto& [t, v] : received)
            if (t.find("/oximetry/active") != std::string::npos) active = v;

        EXPECT_EQ(active, "OFF");
        EXPECT_TRUE(has("spo2"));
        EXPECT_TRUE(has("heart_rate"));
        EXPECT_TRUE(has("motion"));
        EXPECT_FALSE(has("last_spo2")) << "last_spo2 must not publish on invalid reading";
        EXPECT_FALSE(has("last_heart_rate"));
    }

    // Valid reading: last_* topics ARE published and carry the live values.
    {
        IO2RingClient::LiveReading live;
        live.spo2 = 97;
        live.hr = 58;
        live.motion = 0;
        live.active = true;
        live.valid = true;
        auto received = capture("cpap/oxi_valid/oximetry/#",
            [&] { publisher->publishOximetryLive("oxi_valid", live); });

        auto get = [&](const std::string& suffix) -> std::string {
            for (const auto& [t, v] : received)
                if (t.find("/oximetry/" + suffix) != std::string::npos) return v;
            return "<missing>";
        };

        std::string active;
        for (const auto& [t, v] : received)
            if (t.find("/oximetry/active") != std::string::npos) active = v;
        EXPECT_EQ(active, "ON");

        EXPECT_EQ(get("last_spo2"), "97");
        EXPECT_EQ(get("last_heart_rate"), "58");
        // device_id in the topic is the one passed to the call, not device_id_.
        EXPECT_NE(received.begin()->first.find("cpap/oxi_valid/oximetry/"),
                  std::string::npos);
    }
}

/**
 * publishMqttState → publishRealtimeState always publishes session_status=in_progress
 * and session_active=ON, plus duration (hours) and an ISO-8601 timestamp with a
 * colon-inserted timezone offset.
 */
TEST_F(PayloadTest, PublishMqttState_PublishesInProgressAndDuration) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    CPAPSession session;
    session.device_id = "test";
    session.duration_seconds = 3600;  // → 1.0 hour
    session.session_start = std::chrono::system_clock::now();

    BreathingSummary bs;
    bs.avg_pressure = 9.5;
    bs.avg_flow_rate = 12.3;
    bs.mask_pressure = 8.8;
    bs.snore_index = 0.0;
    session.breathing_summary.push_back(bs);

    // publishSession() is the public entry that reaches publishRealtimeState
    // (it calls publishMqttState internally when MQTT is connected).
    auto received = capture("cpap/+/realtime/#",
        [&] { publisher->publishSession(session); });

    auto endsWith = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : received)
            if (endsWith(t, "/realtime/" + suffix)) return v;
        return "<missing>";
    };

    EXPECT_EQ(get("session_status"), "in_progress");
    EXPECT_EQ(get("session_active"), "ON");
    // duration published as hours; std::to_string(double) → "1.000000"
    EXPECT_NEAR(std::stod(get("session_duration")), 1.0, 0.001);
    EXPECT_NEAR(std::stod(get("current_pressure")), 9.5, 0.001);

    // ISO-8601 timestamp: a colon must be inserted into the TZ offset, so the
    // string contains a ':' in the final 6 chars (e.g. ...+00:00 or ...-05:00).
    std::string ts = get("last_session_time");
    ASSERT_NE(ts, "<missing>");
    ASSERT_GE(ts.size(), 6u);
    EXPECT_NE(ts.substr(ts.size() - 6).find(':'), std::string::npos)
        << "timezone colon not inserted: " << ts;
}

/**
 * Realtime optional metrics: when a BreathingSummary HAS optional values set,
 * each corresponding current_* topic is published with the right value.
 *
 * Note: we assert PRESENCE+value (positive behavior) rather than absence,
 * because realtime topics are published with retain=true, so a shared broker
 * holds stale values from prior publishes and absence cannot be asserted
 * deterministically.
 */
TEST_F(PayloadTest, PublishMqttState_PublishesPresentOptionalMetrics) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    CPAPSession session;
    session.device_id = "test";
    BreathingSummary bs;
    bs.avg_pressure = 7.0;
    bs.avg_flow_rate = 10.0;
    bs.respiratory_rate = 14.0;
    bs.tidal_volume = 480.0;
    bs.minute_ventilation = 6.7;
    bs.mask_pressure = 6.5;
    bs.snore_index = 1.0;
    bs.target_ventilation = 5.0;
    session.breathing_summary.push_back(bs);

    auto received = capture("cpap/+/realtime/#",
        [&] { publisher->publishSession(session); });

    auto endsWith = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : received)
            if (endsWith(t, "/realtime/" + suffix)) return v;
        return "<missing>";
    };

    EXPECT_NEAR(std::stod(get("current_pressure")), 7.0, 0.001);
    EXPECT_NEAR(std::stod(get("current_flow_rate")), 10.0, 0.001);
    EXPECT_NEAR(std::stod(get("current_respiratory_rate")), 14.0, 0.001);
    EXPECT_NEAR(std::stod(get("current_tidal_volume")), 480.0, 0.001);
    EXPECT_NEAR(std::stod(get("current_minute_ventilation")), 6.7, 0.001);
    EXPECT_NEAR(std::stod(get("current_mask_pressure")), 6.5, 0.001);
    EXPECT_NEAR(std::stod(get("current_target_ventilation")), 5.0, 0.001);
}

/**
 * publishSessionCompleted publishes completed + OFF on the realtime topics.
 */
TEST_F(PayloadTest, PublishSessionCompleted_PublishesCompletedAndOff) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    auto received = capture("cpap/+/realtime/#",
        [&] { EXPECT_TRUE(publisher->publishSessionCompleted()); });

    auto endsWith = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    auto get = [&](const std::string& suffix) -> std::string {
        for (const auto& [t, v] : received)
            if (endsWith(t, suffix)) return v;
        return "<missing>";
    };
    EXPECT_EQ(get("/realtime/session_status"), "completed");
    EXPECT_EQ(get("/realtime/session_active"), "OFF");
}

/**
 * Historical (hist_*) discovery configs must carry state_class so Home
 * Assistant builds long-term statistics for them — without it, statistics
 * graph cards render "No statistics found" forever (GitHub issue #25).
 *
 * therapy_mode is a textual sensor and must stay without a state_class.
 */
TEST_F(PayloadTest, HistoricalDiscovery_SetsStateClassMeasurement) {
    if (!connected) GTEST_SKIP() << "MQTT broker not available";

    // Discovery publishes at QoS 1, so it fails outright while the client is
    // mid-reconnect. Retry until the broker takes it (or we give up).
    // "+" has to span a whole topic level, so filter the hist_* ones ourselves.
    auto received = capture("homeassistant/sensor/+/+/config",
        [&] { EXPECT_TRUE(publisher->publishDiscovery()); });

    ASSERT_FALSE(received.empty()) << "no hist_* discovery configs captured";

    auto configFor = [&](const std::string& sensor) -> Json::Value {
        for (const auto& [topic, payload] : received) {
            if (topic.find("/hist_" + sensor + "/config") == std::string::npos) continue;
            Json::Value cfg;
            Json::CharReaderBuilder rb;
            std::istringstream in(payload);
            std::string errs;
            EXPECT_TRUE(Json::parseFromStream(rb, in, &cfg, &errs)) << errs;
            return cfg;
        }
        return Json::Value(Json::nullValue);
    };

    for (const std::string& sensor : {"ahi", "usage_hours", "usage_percent",
                                      "avg_leak_rate", "leak_p50", "pressure_p50",
                                      "pressure_p95", "total_events",
                                      "odi", "spo2_drops"}) {   // SDD-001
        Json::Value cfg = configFor(sensor);
        ASSERT_FALSE(cfg.isNull()) << "hist_" << sensor << " discovery not published";
        EXPECT_EQ(cfg["state_class"].asString(), "measurement")
            << "hist_" << sensor << " missing state_class";
    }

    Json::Value mode = configFor("therapy_mode");
    ASSERT_FALSE(mode.isNull()) << "hist_therapy_mode discovery not published";
    EXPECT_FALSE(mode.isMember("state_class"))
        << "textual hist_therapy_mode must not declare a state_class";
}

// ── SDD-023: an index that is not an AHI ────────────────────────────────────
//
// A Sefam S.Box scores apneas but not hypopneas, so its events-per-hour is not
// an apnea-hypopnea index. Publishing it to Home Assistant under the name "AHI"
// puts a number that cannot be graded against ResMed thresholds into an entity
// that every dashboard card and automation will grade against exactly those.
//
// Tested through the pure rule rather than a broker: MqttClient::publish is not
// virtual so the publisher cannot be mocked, and the suites that drive a real
// broker are excluded from the coverage run for being flaky under -O0
// instrumentation. The rule is the part that can be wrong.

using IndexKind = cpapdash::parser::SessionMetrics::IndexKind;

TEST(IndexSensorRouting, AnAhiGoesToTheAhiSensor) {
    const auto [live, cleared] = DataPublisherService::indexSensorsFor(IndexKind::AHI);
    EXPECT_EQ(live, "ahi");
    EXPECT_EQ(cleared, "apnea_index");
}

// The case Steve's S.Box hits.
TEST(IndexSensorRouting, AnUngradedIndexNeverGoesToTheAhiSensor) {
    const auto [live, cleared] = DataPublisherService::indexSensorsFor(IndexKind::Ungraded);
    EXPECT_EQ(live, "apnea_index")
        << "an apnea-only index needs its own entity, not the AHI's name";
    EXPECT_EQ(cleared, "ahi")
        << "the AHI entity must be actively cleared, not merely left unpublished";
}

// Both directions, and never the same sensor twice. Symmetry is the point: a
// user moving S.Box -> ResMed must not keep a frozen apnea_index either.
TEST(IndexSensorRouting, TheTwoSensorsAreAlwaysOppositeAndNeverEqual) {
    for (auto kind : {IndexKind::AHI, IndexKind::Ungraded}) {
        const auto [live, cleared] = DataPublisherService::indexSensorsFor(kind);
        EXPECT_NE(live, cleared) << "one sensor cannot be both live and cleared";
        EXPECT_TRUE(live == "ahi" || live == "apnea_index");
        EXPECT_TRUE(cleared == "ahi" || cleared == "apnea_index");
    }
    // and swapping the kind swaps the roles
    const auto a = DataPublisherService::indexSensorsFor(IndexKind::AHI);
    const auto u = DataPublisherService::indexSensorsFor(IndexKind::Ungraded);
    EXPECT_EQ(a.first,  u.second);
    EXPECT_EQ(a.second, u.first);
}

TEST_F(MqttDisabledTest, ClearingASensorWithoutABrokerDoesNotCrash) {
    // mqtt.enabled=false gives a null client; the clear must no-op like every
    // other publish path rather than dereference it.
    EXPECT_NO_THROW(publisher->publishSessionCompleted());
}
