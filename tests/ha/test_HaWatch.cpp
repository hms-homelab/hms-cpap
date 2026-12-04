// SDD-090: HaWatch mirrors what MQTT discovery announces, by the same unique
// ids, and keeps an owned machine off the broker.
#include "ha/HaWatch.h"
#include "PosixCompat.h"
#include "database/SQLiteDatabase.h"
#include "mqtt_client.h"
#include "services/DataPublisherService.h"

#include <gtest/gtest.h>
#include <json/json.h>

#include <string>
#include <utility>
#include <vector>

using hms_cpap::HaWatch;

namespace {

const std::string kDev = "cpapdash_test0001";

std::string cfg(const std::string& obj, const std::string& extra = "") {
    return R"({"name":")" + obj + R"(","unique_id":")" + kDev + "_" + obj +
           R"(","state_topic":"cpap/)" + kDev + "/" + obj +
           R"(","device":{"identifiers":[")" + kDev +
           R"("],"name":"AirSense 10","manufacturer":"ResMed","model":"AirSense 10 AutoSet"})" +
           extra + "}";
}
std::string cfgTopic(const std::string& obj, const std::string& comp = "sensor") {
    return "homeassistant/" + comp + "/" + kDev + "/" + obj + "/config";
}
std::string stateTopic(const std::string& obj) { return "cpap/" + kDev + "/" + obj; }

Json::Value parse(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string e;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    r->parse(s.data(), s.data() + s.size(), &v, &e);
    return v;
}

class HaWatchTest : public ::testing::Test {
protected:
    HaWatch& w = HaWatch::instance();
    std::vector<std::string> frames;
    std::vector<std::pair<std::string, std::string>> raw;   // topic, payload sent through MQTT
    std::vector<std::vector<HaWatch::Owner>> persisted;

    void SetUp() override {
        w.reset();
        w.setFrameSink([this](const std::string& f) { frames.push_back(f); });
        // As in main.cpp: the raw publish goes through MQTT, so through the tap again.
        w.setRawPublish([this](const std::string& t, const std::string& p, bool r) {
            if (w.onPublish(t, p, 1, r)) raw.emplace_back(t, p);
        });
        w.setOnOwnersChanged([this](const std::vector<HaWatch::Owner>& o) { persisted.push_back(o); });
    }
    void TearDown() override { w.reset(); }
};

}  // namespace

TEST_F(HaWatchTest, AConfigThenAStateMakeAnEntityWithItsValue) {
    EXPECT_TRUE(w.onPublish(cfgTopic("ahi"), cfg("ahi", R"(,"unit_of_measurement":"events/h","state_class":"measurement")"), 1, true));
    EXPECT_TRUE(w.onPublish(stateTopic("ahi"), "1.4", 1, true));
    Json::Value e = w.entityJson(kDev + "_ahi");
    ASSERT_TRUE(e.isObject());
    EXPECT_EQ(e["state"].asString(), "1.4");
    EXPECT_EQ(e["unit"].asString(), "events/h");
    EXPECT_EQ(e["device"].asString(), kDev);
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(parse(frames[0])["t"].asString(), "snapshot");
    Json::Value st = parse(frames[1]);
    EXPECT_EQ(st["t"].asString(), "state");
    EXPECT_EQ(st["uid"].asString(), kDev + "_ahi");
    EXPECT_EQ(st["state"].asString(), "1.4");
}

TEST_F(HaWatchTest, AStateBeforeItsConfigIsPickedUp) {
    w.onPublish(stateTopic("usage"), "6.2", 1, true);
    w.onPublish(cfgTopic("usage"), cfg("usage"), 1, true);
    EXPECT_EQ(w.entityJson(kDev + "_usage")["state"].asString(), "6.2");
}

TEST_F(HaWatchTest, AnIdenticalReannounceSendsNothing) {
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    frames.clear();
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    w.onPublish(stateTopic("ahi"), "1.4", 1, true);
    w.onPublish(stateTopic("ahi"), "1.4", 1, true);
    EXPECT_EQ(frames.size(), 1u);   // only the first state
}

TEST_F(HaWatchTest, ARemovedConfigLeavesTheSnapshot) {
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    w.onPublish(cfgTopic("ahi"), "", 1, true);
    EXPECT_EQ(w.entityCount(), 0u);
    EXPECT_EQ(parse(w.snapshotFrame())["entities"].size(), 0u);
}

TEST_F(HaWatchTest, TheSnapshotCarriesDevicesEntitiesAndServer) {
    Json::Value server;
    server["id"] = kDev;
    server["name"] = "Test hms-cpap";
    server["version"] = "7.9.0";
    w.setServer(server);
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    w.onPublish(cfgTopic("mask", "binary_sensor"), cfg("mask", R"(,"payload_on":"ON","payload_off":"OFF","device_class":"running")"), 1, true);
    Json::Value s = parse(w.snapshotFrame());
    EXPECT_EQ(s["server"]["version"].asString(), "7.9.0");
    ASSERT_EQ(s["devices"].size(), 1u);
    EXPECT_EQ(s["devices"][0]["id"].asString(), kDev);
    EXPECT_EQ(s["devices"][0]["manufacturer"].asString(), "ResMed");
    ASSERT_EQ(s["entities"].size(), 2u);
    for (const auto& e : s["entities"])
        if (e["component"].asString() == "binary_sensor") EXPECT_EQ(e["on"].asString(), "ON");
}

// The five templates hms-cpap's discovery configs use.
TEST_F(HaWatchTest, TemplatesAreResolvedToPlainValues) {
    EXPECT_EQ(HaWatch::renderValue("{{ value_json.total }}", R"({"total":7,"by_type":{}})"), "7");
    EXPECT_EQ(HaWatch::renderValue("{{ value_json | length }}", R"([{"a":1},{"b":2},{"c":3}])"), "3");
    EXPECT_EQ(HaWatch::renderValue("{{ value_json.summary[:50] }}...",
                                   R"({"summary":"A long summary of the night that runs well past fifty characters"})"),
              "A long summary of the night that runs well past fi...");
    EXPECT_EQ(HaWatch::renderValue("{{ value_json.summary[:50] }}...", R"({"summary":"Short"})"), "Short...");
    EXPECT_EQ(HaWatch::renderValue("", "1.4"), "1.4");
    EXPECT_EQ(HaWatch::renderValue("{{ something_else }}", "raw"), "raw");
    Json::Value a = HaWatch::renderAttributes("{{ {'insights': value_json} | tojson }}", R"([{"x":1}])");
    ASSERT_TRUE(a["insights"].isArray());
    EXPECT_EQ(a["insights"][0]["x"].asInt(), 1);
    EXPECT_EQ(HaWatch::renderAttributes("", R"({"k":"v"})")["k"].asString(), "v");
}

TEST_F(HaWatchTest, AStateTopicThatIsAlsoTheAttributesTopicFillsBoth) {
    w.onPublish(cfgTopic("live_events"),
                cfg("live_events", R"(,"value_template":"{{ value_json.total }}","json_attributes_topic":"cpap/)" + kDev + R"(/live_events")"),
                1, true);
    w.onPublish(stateTopic("live_events"), R"({"total":4,"obstructive":3,"central":1})", 0, false);
    Json::Value e = w.entityJson(kDev + "_live_events");
    EXPECT_EQ(e["state"].asString(), "4");
    EXPECT_EQ(e["attrs"]["obstructive"].asInt(), 3);
}

TEST_F(HaWatchTest, AvailabilityFollowsEveryTopicInTheList) {
    const std::string extra = R"(,"availability":[{"topic":"cpap/)" + kDev + R"(/as11/available"},{"topic":"cpap/)" + kDev +
                              R"(/status"}],"availability_mode":"all")";
    w.onPublish(cfgTopic("leak"), cfg("leak", extra), 1, true);
    EXPECT_FALSE(w.entityJson(kDev + "_leak")["available"].asBool());
    w.onPublish("cpap/" + kDev + "/status", "online", 1, true);
    EXPECT_FALSE(w.entityJson(kDev + "_leak")["available"].asBool());
    frames.clear();
    w.onPublish("cpap/" + kDev + "/as11/available", "online", 1, true);
    EXPECT_TRUE(w.entityJson(kDev + "_leak")["available"].asBool());
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(parse(frames[0])["t"].asString(), "available");
    w.onPublish("cpap/" + kDev + "/as11/available", "offline", 1, true);
    EXPECT_FALSE(w.entityJson(kDev + "_leak")["available"].asBool());
}

TEST_F(HaWatchTest, AnUnownedMachineGoesToTheBrokerUnchanged) {
    EXPECT_TRUE(w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true));
    EXPECT_TRUE(w.onPublish(stateTopic("ahi"), "1.4", 1, true));
    EXPECT_TRUE(w.onPublish("cpap/" + kDev + "/agent/response", "{}", 0, false));
}

TEST_F(HaWatchTest, AClaimRemovesTheMachineFromTheBrokerAndKeepsItOff) {
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    w.onPublish(stateTopic("ahi"), "1.4", 1, true);
    ASSERT_EQ(w.claim({kDev}, "ha-1", "Home"), HaWatch::ClaimResult::Ok);
    // The removal went to the broker.
    ASSERT_EQ(raw.size(), 1u);
    EXPECT_EQ(raw[0].first, cfgTopic("ahi"));
    EXPECT_EQ(raw[0].second, "");
    // ...and the entity is still in the integration's snapshot.
    EXPECT_EQ(w.entityCount(), 1u);
    // A re-announce and new values stay off the broker, but reach the watch.
    frames.clear();
    EXPECT_FALSE(w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true));
    EXPECT_FALSE(w.onPublish(stateTopic("ahi"), "0.9", 1, true));
    EXPECT_EQ(w.entityJson(kDev + "_ahi")["state"].asString(), "0.9");
    ASSERT_EQ(frames.size(), 1u);
    // A topic that is no entity's still goes to the broker (commands, agent).
    EXPECT_TRUE(w.onPublish("cpap/" + kDev + "/agent/response", "{}", 0, false));
    ASSERT_EQ(persisted.size(), 1u);
    EXPECT_EQ(persisted[0][0].ha_id, "ha-1");
}

TEST_F(HaWatchTest, ASecondHomeAssistantIsRefused) {
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    ASSERT_EQ(w.claim({kDev}, "ha-1", "Home"), HaWatch::ClaimResult::Ok);
    std::string other;
    EXPECT_EQ(w.claim({kDev}, "ha-2", "Cabin", &other), HaWatch::ClaimResult::OwnedByOther);
    EXPECT_EQ(other, "Home");
    // The same Home Assistant claiming again is fine (a reconnect).
    EXPECT_EQ(w.claim({kDev}, "ha-1", "Home"), HaWatch::ClaimResult::Ok);
}

TEST_F(HaWatchTest, AReleaseGivesTheMachineBackToMqttAsItIsNow) {
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    w.onPublish(stateTopic("ahi"), "1.4", 1, true);
    w.claim({kDev}, "ha-1", "Home");
    w.onPublish(stateTopic("ahi"), "0.9", 1, true);   // while owned: off the broker
    raw.clear();
    w.release("ha-1");
    EXPECT_FALSE(w.owned(kDev));
    // Config first, then the latest retained value, both through to the broker.
    ASSERT_EQ(raw.size(), 2u);
    EXPECT_EQ(raw[0].first, cfgTopic("ahi"));
    EXPECT_EQ(parse(raw[0].second)["unique_id"].asString(), kDev + "_ahi");
    EXPECT_EQ(raw[1].first, stateTopic("ahi"));
    EXPECT_EQ(raw[1].second, "0.9");
    EXPECT_TRUE(w.onPublish(stateTopic("ahi"), "1.1", 1, true));
    ASSERT_EQ(persisted.size(), 2u);
    EXPECT_TRUE(persisted[1].empty());
}

TEST_F(HaWatchTest, OwnersLoadedAtStartKeepTheMachineOffTheBroker) {
    HaWatch::Owner o;
    o.device_id = kDev;
    o.ha_id = "ha-1";
    o.name = "Home";
    o.since = 1796000000;
    w.loadOwners({o});
    EXPECT_FALSE(w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true));
    EXPECT_FALSE(w.onPublish(stateTopic("ahi"), "1.4", 1, true));
    // A removal still reaches the broker.
    EXPECT_TRUE(w.onPublish(cfgTopic("ahi"), "", 1, true));
}

TEST_F(HaWatchTest, PresenceIsRecordedButNeverReleasesAMachine) {
    w.onPublish(cfgTopic("ahi"), cfg("ahi"), 1, true);
    // The integration says hello before it claims (seen live, 2026-12-03).
    w.hello("ha-1", "0.1.0", 1000);
    w.claim({kDev}, "ha-1", "Home");
    w.ping("ha-1", 1030, 12);
    Json::Value p = w.presenceJson(1045);
    ASSERT_EQ(p.size(), 1u);
    EXPECT_TRUE(p[0]["connected"].asBool());
    EXPECT_EQ(p[0]["version"].asString(), "0.1.0");
    EXPECT_EQ(p[0]["age_s"].asInt64(), 15);
    EXPECT_EQ(p[0]["rtt_ms"].asInt64(), 12);
    w.disconnected("ha-1");
    p = w.presenceJson(999999);
    EXPECT_FALSE(p[0]["connected"].asBool());
    EXPECT_TRUE(w.owned(kDev));   // gone quiet, still owned
}

// The point of option A: with MQTT off (an offline client, no broker), the
// real data publisher still announces every entity, and the integration gets
// them through the tap. Nothing reaches a broker.
TEST_F(HaWatchTest, WithMqttOffTheDataPublisherStillReachesTheIntegration) {
    const std::string dev = "cpapdash_tap0test";
    setenv("CPAP_DEVICE_ID", dev.c_str(), 1);
    hms::MqttClient::setPublishTap([](const std::string& t, const std::string& p, int q, bool r) {
        return HaWatch::instance().onPublish(t, p, q, r);
    });
    hms::MqttConfig offline;
    offline.broker = "";
    auto client = std::make_shared<hms::MqttClient>(offline);
    ASSERT_TRUE(client->offline());
    ASSERT_TRUE(client->canPublish());
    auto db = std::make_shared<hms_cpap::SQLiteDatabase>(":memory:");
    hms_cpap::DataPublisherService publisher(client, db);
    publisher.initialize();
    hms::MqttClient::setPublishTap(nullptr);
    unsetenv("CPAP_DEVICE_ID");

    // The baseline announce is dozens of entities; this proves the path, not
    // the exact count.
    EXPECT_GT(w.entityCount(), 30u);
    Json::Value s = parse(w.snapshotFrame());
    ASSERT_GE(s["devices"].size(), 1u);
    EXPECT_EQ(s["devices"][0]["id"].asString(), dev);
    bool has_ahi = false;
    for (const auto& e : s["entities"]) has_ahi |= (e["uid"].asString() == dev + "_hist_ahi");
    EXPECT_TRUE(has_ahi);
}
