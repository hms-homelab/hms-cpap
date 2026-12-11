#include "services/DataPublisherService.h"
#include "health/Health.h"
#include "mqtt/DisplayPrecision.h"
#include "mqtt/OximetryFigures.h"
#include "utils/OximetryDevice.h"
#include "utils/MachineClocks.h"
#include "utils/TimeCompat.h"
#include "utils/ConfigManager.h"
#include "utils/AppConfig.h"
#include "cpapdash/parser/SleepIndex.h"
#include <json/json.h>
#include <iostream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <cmath>

namespace hms_cpap {

DataPublisherService::DataPublisherService(std::shared_ptr<hms::MqttClient> mqtt_client,
                                           std::shared_ptr<IDatabase> db_service)
    : mqtt_client_(mqtt_client),
      db_service_(db_service) {

    device_id_ = ConfigManager::get("CPAP_DEVICE_ID", AppConfig::kDefaultDeviceId);
    device_name_ = ConfigManager::get("CPAP_DEVICE_NAME", AppConfig::kDefaultDeviceName);
}

DataPublisherService::~DataPublisherService() {
}

bool DataPublisherService::initialize() {
    if (!mqtt_client_) {
        std::cout << "DataPublisherService initialized (MQTT disabled)" << std::endl;
        return true;
    }
    // Subscribe to Home Assistant status to republish discovery on HA restart
    if (mqtt_client_ && mqtt_client_->isConnected()) {
        mqtt_client_->subscribe("homeassistant/status",
            [this](const std::string& topic, const std::string& payload) {
                if (payload == "online") {
                    std::cout << "🏠 Home Assistant restarted, republishing discovery..." << std::endl;
                    publishDiscovery();
                    if (on_ha_online_) on_ha_online_();
                }
            }, 1);
        std::cout << "✅ Subscribed to homeassistant/status" << std::endl;
    }

    // Publish discovery on startup
    publishDiscovery();

    std::cout << "DataPublisherService initialized" << std::endl;
    return true;
}

Json::Value DataPublisherService::deviceInfo() const {
    Json::Value device;
    device["identifiers"].append(device_id_);
    device["name"] = deviceName();
    // SDD-050: only what the card said, and an empty string for what it did
    // not. Home Assistant's device registry KEEPS a value when the key is
    // absent, so leaving a field out would leave an upgraded install showing
    // the "AirSense 10" an older release announced. An empty string replaces
    // it. Never null: the discovery schema rejects null and with it the whole
    // config.
    device["manufacturer"] = identity_.manufacturer;
    device["model"] = identity_.model;
    device["serial_number"] = identity_.serial;
    device["sw_version"] = identity_.firmware;
    return device;
}

std::string DataPublisherService::deviceName() const {
    return machineName(device_name_, identity_);
}

std::string DataPublisherService::createDeviceJson() const {
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    return Json::writeString(builder, deviceInfo());
}

void DataPublisherService::setIdentity(const MachineIdentity& identity) {
    if (identity.empty() || identity == identity_) return;
    identity_ = identity;
    // SDD-084: the source's machine, as its card or its session names it.
    health::model().sourceMachine({identity_.manufacturer, identity_.model, identity_.serial});
    std::cout << "MQTT: machine is " << (identity_.manufacturer.empty() ? "?" : identity_.manufacturer)
              << " " << (identity_.model.empty() ? "?" : identity_.model)
              << ", re-announcing the device" << std::endl;
    if (mqtt_client_ && mqtt_client_->canPublish()) publishDiscovery();
}

bool DataPublisherService::publishDiscovery() {
    if (!mqtt_client_) return true;
    std::cout << "📡 MQTT: Publishing discovery messages..." << std::endl;

    bool rt_success = publishRealtimeDiscovery();
    clearRetainedRealtimeFigures();
    bool hist_success = publishHistoricalDiscovery();
    bool str_success = publishSTRDiscovery();
    bool insights_success = publishInsightsDiscovery();
    bool oxi_success = publishOximetryDiscovery();
    // SDD-030: re-announced with the rest (broker reconnect, HA restart) once
    // the machine is known to be a bi-level.
    if (machine_family_ == MachineFamily::BiLevel) publishBilevelDiscovery();

    if (rt_success && hist_success && str_success && insights_success && oxi_success) {
        std::cout << "MQTT: Discovery published (11 realtime + 31 historical + 14 daily + 1 insights + 8 oximetry = 65 sensors)" << std::endl;
        return true;
    }

    return false;
}

bool DataPublisherService::publishRealtimeDiscovery() {
    std::cout << "  📊 Real-time sensors (11)..." << std::endl;

    std::string device_json = createDeviceJson();

    struct SensorDef {
        std::string name;
        std::string unit;
        std::string device_class;
        std::string icon;
    };

    // 11 REAL-TIME METRICS (updated while mask ON)
    std::vector<SensorDef> realtime_sensors = {
        // Session info
        {"session_status", "", "", "mdi:sleep"},
        {"session_duration", "h", "duration", "mdi:clock-outline"},
        {"last_session_time", "", "timestamp", "mdi:clock"},

        // Current pressure
        {"current_pressure", "cmH2O", "", "mdi:gauge"},
        {"min_pressure", "cmH2O", "", "mdi:gauge-low"},
        {"max_pressure", "cmH2O", "", "mdi:gauge-full"},

        // Current flow
        {"current_flow_rate", "L/min", "", "mdi:air-filter"},
        {"max_flow_rate", "L/min", "", "mdi:wind-turbine"},

        // PLD-derived (machine's own calculations)
        {"current_mask_pressure", "cmH2O", "", "mdi:gauge"},
        {"current_snore", "", "", "mdi:volume-high"},
        {"current_target_ventilation", "L/min", "", "mdi:lungs"}
    };

    for (const auto& sensor : realtime_sensors) {
        std::string object_id = device_id_ + "_rt_" + sensor.name;
        std::string state_topic = "cpap/" + device_id_ + "/realtime/" + sensor.name;

        Json::Value config;
        config["name"] = "RT " + sensor.name;  // Prefix with "RT" for Home Assistant
        config["unique_id"] = object_id;
        config["state_topic"] = state_topic;

        Json::CharReaderBuilder reader_builder;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(reader_builder, device_stream, &config["device"], nullptr);

        if (!sensor.unit.empty()) {
            config["unit_of_measurement"] = sensor.unit;
        }
        addDisplayHints(config, sensor.name, sensor.unit, sensor.device_class);
        if (!sensor.device_class.empty()) {
            config["device_class"] = sensor.device_class;
        }
        if (!sensor.icon.empty()) {
            config["icon"] = sensor.icon;
        }

        std::string discovery_topic = "homeassistant/sensor/" + device_id_ + "/rt_" + sensor.name + "/config";

        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string config_json = Json::writeString(builder, config);

        if (!mqtt_client_->publish(discovery_topic, config_json, 1, true)) {
            std::cerr << "❌ MQTT: Failed to publish realtime discovery for " << sensor.name << std::endl;
            return false;
        }
    }

    // Binary sensor: session_active
    {
        std::string object_id = device_id_ + "_rt_session_active";
        std::string state_topic = "cpap/" + device_id_ + "/realtime/session_active";

        Json::Value config;
        config["name"] = "RT session_active";
        config["unique_id"] = object_id;
        config["state_topic"] = state_topic;
        config["device_class"] = "running";
        config["icon"] = "mdi:sleep";

        Json::CharReaderBuilder reader_builder;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(reader_builder, device_stream, &config["device"], nullptr);

        std::string discovery_topic = "homeassistant/binary_sensor/" + device_id_ + "/rt_session_active/config";

        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string config_json = Json::writeString(builder, config);

        mqtt_client_->publish(discovery_topic, config_json, 1, true);
    }

    std::cout << "    ✓ 11 realtime sensors + 1 binary" << std::endl;
    return true;
}

bool DataPublisherService::publishHistoricalDiscovery() {
    std::cout << "  📈 Historical sensors (31)..." << std::endl;

    std::string device_json = createDeviceJson();

    struct SensorDef {
        std::string name;
        std::string unit;
        std::string device_class;
        std::string icon;
        // Per-night snapshot values, so "measurement" (not total/total_increasing).
        // Empty for textual sensors, which HA rejects with a state_class.
        std::string state_class = "measurement";
    };

    // 31 HISTORICAL METRICS (calculated after session completes)
    std::vector<SensorDef> historical_sensors = {
        // Usage (2)
        {"usage_hours", "h", "duration", "mdi:clock-check"},
        {"usage_percent", "%", "", "mdi:percent"},

        // Events (10)
        {"ahi", "events/h", "", "mdi:alert-circle-outline"},
        // SDD-023. A machine that scores apneas but not hypopneas cannot form
        // an AHI, so its number gets its own entity rather than borrowing the
        // AHI's name. Exactly one of these two is ever live; the other is
        // cleared. Named for the property of the DATA -- apneas only -- not for
        // a vendor, so the next machine with the same shape already fits.
        // Not "ai": that means the LLM summaries in this product, and
        // sensor.cpap_ai in an autocomplete list is a trap.
        {"apnea_index", "events/h", "", "mdi:alert-circle-check-outline"},
        {"total_events", "", "", "mdi:counter"},
        {"obstructive_apneas", "", "", "mdi:alert"},
        {"central_apneas", "", "", "mdi:alert-octagon"},
        {"hypopneas", "", "", "mdi:alert-circle"},
        {"reras", "", "", "mdi:alert-outline"},
        {"clear_airway_apneas", "", "", "mdi:alert-decagram"},
        {"avg_event_duration", "s", "duration", "mdi:timer-outline"},
        {"max_event_duration", "s", "duration", "mdi:timer"},
        {"time_in_apnea_percent", "%", "", "mdi:percent-outline"},

        // Pressure stats (3)
        {"avg_pressure", "cmH2O", "", "mdi:gauge"},
        {"pressure_p95", "cmH2O", "", "mdi:chart-bell-curve"},
        {"pressure_p50", "cmH2O", "", "mdi:chart-bell-curve-cumulative"},

        // Flow stats (2)
        {"avg_flow_rate", "L/min", "", "mdi:air-filter"},
        {"flow_p95", "L/min", "", "mdi:chart-line"},

        // Respiratory metrics (8)
        {"avg_respiratory_rate", "breaths/min", "", "mdi:lungs"},
        {"avg_tidal_volume", "mL", "", "mdi:water"},
        {"avg_minute_ventilation", "L/min", "", "mdi:air-filter"},
        {"avg_inspiratory_time", "s", "duration", "mdi:timer-sand"},
        {"avg_expiratory_time", "s", "duration", "mdi:timer-sand-empty"},
        {"avg_ie_ratio", "", "", "mdi:division"},
        {"avg_flow_limitation", "", "", "mdi:alert-circle-outline"},
        {"avg_leak_rate", "L/min", "", "mdi:leak"},

        // PLD metrics (5)
        {"avg_mask_pressure", "cmH2O", "", "mdi:gauge"},
        {"avg_epr_pressure", "cmH2O", "", "mdi:gauge-low"},
        {"avg_snore", "", "", "mdi:volume-high"},
        {"leak_p50", "L/min", "", "mdi:leak"},
        // ASV-specific
        {"avg_target_ventilation", "L/min", "", "mdi:lungs"},
        {"therapy_mode", "", "", "mdi:cog", ""},

        // SDD-001: SpO2 desaturations, on a night with SpO2 (2). Numeric
        // sensors only; an alert on them is an automation's to make.
        {"odi", "events/h", "", "mdi:arrow-down-bold-circle-outline"},
        {"spo2_drops", "", "", "mdi:counter"}
    };

    for (const auto& sensor : historical_sensors) {
        // SDD-048 D4: setMachineFamily removed it; a reconnect must not bring it back.
        if (sensor.name == "avg_pressure" && !publishesAvgPressure(machine_family_)) continue;
        std::string object_id = device_id_ + "_hist_" + sensor.name;
        std::string state_topic = "cpap/" + device_id_ + "/historical/" + sensor.name;

        Json::Value config;
        config["name"] = "HIST " + sensor.name;  // Prefix with "HIST"
        config["unique_id"] = object_id;
        config["state_topic"] = state_topic;

        Json::CharReaderBuilder reader_builder;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(reader_builder, device_stream, &config["device"], nullptr);

        if (!sensor.unit.empty()) {
            config["unit_of_measurement"] = sensor.unit;
        }
        addDisplayHints(config, sensor.name, sensor.unit, sensor.device_class);
        if (!sensor.device_class.empty()) {
            config["device_class"] = sensor.device_class;
        }
        if (!sensor.icon.empty()) {
            config["icon"] = sensor.icon;
        }
        if (!sensor.state_class.empty()) {
            config["state_class"] = sensor.state_class;
        }

        std::string discovery_topic = "homeassistant/sensor/" + device_id_ + "/hist_" + sensor.name + "/config";

        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string config_json = Json::writeString(builder, config);

        if (!mqtt_client_->publish(discovery_topic, config_json, 1, true)) {
            std::cerr << "❌ MQTT: Failed to publish historical discovery for " << sensor.name << std::endl;
            return false;
        }
    }

    std::cout << "    ✓ 32 historical sensors" << std::endl;
    return true;
}

namespace {
struct BilevelDef { std::string name, unit, icon, prefix, label, ns; };

/// Per night, from the stored minutes (hist_*), and per STR day (daily_*).
const std::vector<BilevelDef>& bilevelDefs() {
    static const std::vector<BilevelDef> defs = {
        {"ipap",                 "cmH2O", "mdi:gauge-full",  "hist_",  "HIST ", "historical"},
        {"epap",                 "cmH2O", "mdi:gauge-low",   "hist_",  "HIST ", "historical"},
        {"pressure_support",     "cmH2O", "mdi:arrow-expand-vertical", "hist_", "HIST ", "historical"},
        {"str_max_ipap",         "cmH2O", "mdi:gauge-full",  "daily_", "STR ",  "daily"},
        {"str_min_epap",         "cmH2O", "mdi:gauge-low",   "daily_", "STR ",  "daily"},
        {"str_pressure_support", "cmH2O", "mdi:arrow-expand-vertical", "daily_", "STR ", "daily"},
        {"str_tgt_ipap_95",      "cmH2O", "mdi:chart-bell-curve", "daily_", "STR ", "daily"},
        {"str_tgt_epap_95",      "cmH2O", "mdi:chart-bell-curve", "daily_", "STR ", "daily"},
    };
    return defs;
}
}  // namespace

void DataPublisherService::setMachineFamily(MachineFamily family) {
    if (family == machine_family_) return;
    const bool was_bilevel = machine_family_ == MachineFamily::BiLevel;
    machine_family_ = family;
    if (!mqtt_client_) return;
    if (family == MachineFamily::BiLevel) {
        std::cout << "MQTT: bi-level machine, announcing IPAP/EPAP sensors" << std::endl;
        publishBilevelDiscovery();
        // SDD-048 D4: the waveform mean is not a bi-level pressure. Its
        // entity and retained value go, the way the bi-level ones go below.
        mqtt_client_->publish("homeassistant/sensor/" + device_id_ + "/hist_avg_pressure/config",
                              "", 1, true);
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_pressure", "", 0, true);
    } else if (was_bilevel) {
        // SDD-023's rule: a user who changes machines must not be left with an
        // entity frozen on the last bi-level night. An empty retained payload
        // is how MQTT deletes a retained message; the discovery clear removes
        // the entity from Home Assistant.
        std::cout << "MQTT: no longer a bi-level machine, removing IPAP/EPAP sensors" << std::endl;
        for (const auto& d : bilevelDefs()) {
            mqtt_client_->publish("homeassistant/sensor/" + device_id_ + "/" + d.prefix + d.name +
                                      "/config", "", 1, true);
            mqtt_client_->publish("cpap/" + device_id_ + "/" + d.ns + "/" + d.name, "", 0, true);
        }
        // SDD-048 D4: avg_pressure is back. Startup discovery ran before the
        // family was known, so it is announced again here.
        publishHistoricalDiscovery();
    }
}

bool DataPublisherService::publishBilevelDiscovery() {
    if (!mqtt_client_) return true;
    const std::string device_json = createDeviceJson();

    bool ok = true;
    for (const auto& d : bilevelDefs()) {
        Json::Value config;
        config["name"] = d.label + d.name;
        config["unique_id"] = device_id_ + "_" + d.prefix + d.name;
        config["state_topic"] = "cpap/" + device_id_ + "/" + d.ns + "/" + d.name;
        config["unit_of_measurement"] = d.unit;
        addDisplayHints(config, d.name, d.unit, "");
        config["icon"] = d.icon;
        config["state_class"] = "measurement";
        Json::CharReaderBuilder rb;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(rb, device_stream, &config["device"], nullptr);

        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        const std::string topic =
            "homeassistant/sensor/" + device_id_ + "/" + d.prefix + d.name + "/config";
        if (!mqtt_client_->publish(topic, Json::writeString(wb, config), 1, true)) {
            std::cerr << "❌ MQTT: Failed to publish bi-level discovery for " << d.name << std::endl;
            ok = false;
        }
    }
    return ok;
}

void DataPublisherService::publishMqttState(const CPAPSession& session) {
    if (!mqtt_client_) return;
    std::cout << "MQTT: Publishing session state..." << std::endl;

    // Publish realtime metrics (session is always IN_PROGRESS during parsing).
    // Historical metrics and completion status are published separately
    // from the checkpoint path when file sizes stop changing.
    publishRealtimeState(session);
}

const std::vector<std::string>& DataPublisherService::realtimeFigureLeaves() {
    static const std::vector<std::string> leaves = {
        "current_pressure",      "current_flow_rate",          "current_leak_rate",
        "current_respiratory_rate", "current_tidal_volume",    "current_minute_ventilation",
        "current_flow_limitation", "current_spo2",             "current_heart_rate",
        "current_mask_pressure", "current_snore",              "current_target_ventilation",
    };
    return leaves;
}

bool DataPublisherService::publishTo(const std::string& topic, const std::string& payload, int qos,
                                     bool retain) {
    if (publish_for_test_) return publish_for_test_(topic, payload, qos, retain);
    if (!mqtt_client_) return false;
    return mqtt_client_->publish(topic, payload, qos, retain);
}

void DataPublisherService::clearRetainedRealtimeFigures() {
    if (realtime_retained_cleared_) return;
    bool ok = true;
    for (const auto& leaf : realtimeFigureLeaves())
        ok = publishTo("cpap/" + device_id_ + "/realtime/" + leaf, "", 1, true) && ok;
    realtime_retained_cleared_ = ok;   // a broker that was away: tried again next discovery
}

void DataPublisherService::publishRealtimeState(const CPAPSession& session) {
    // The session's state (in progress, ON, when it started, how long so far,
    // its range) is retained: Home Assistant reads it at its own start. The
    // live figures are not (realtimeFigureLeaves): a retained figure is
    // replayed at Home Assistant's next start as if it were current.
    const auto state = [this](const std::string& leaf, const std::string& value) {
        publishTo("cpap/" + device_id_ + "/realtime/" + leaf, value, 0, true);
    };
    const auto figure = [this](const std::string& leaf, const std::string& value) {
        publishTo("cpap/" + device_id_ + "/realtime/" + leaf, value, 0, false);
    };

    // During parsing, session is always IN_PROGRESS (files still growing).
    // publishSessionCompleted() handles the transition to "completed" / OFF.
    state("session_status", "in_progress");
    state("session_active", "ON");

    // Session duration
    if (session.duration_seconds.has_value()) {
        double hours = session.duration_seconds.value() / 3600.0;
        state("session_duration", std::to_string(hours));
    }

    // Last session time (ISO 8601 with timezone)
    if (session.session_start.has_value()) {
        // SDD-074 D8: the machine's wall clock with the machine's real offset
        // at that instant, so Home Assistant places the night where it was.
        // With no setting: the host's zone, as before.
        const std::string& dev = session.device_id.empty() ? device_id_ : session.device_id;
        const long long label = wall::seconds(session.session_start.value());
        const std::string timestamp_str =
            machine_clocks::zoneFor(dev).isoText(machine_clocks::instantOf(dev, label));
        state("last_session_time", timestamp_str);
    }

    // Current/live metrics (from latest breathing summary)
    if (!session.breathing_summary.empty()) {
        const auto& latest = session.breathing_summary.back();

        // Pressure and flow, each only when the minute has a reading: an
        // unmeasured minute's 0 is a placeholder, not a value to publish.
        if (latest.pressure_measured) figure("current_pressure", std::to_string(latest.avg_pressure));
        if (latest.flow_measured) figure("current_flow_rate", std::to_string(latest.avg_flow_rate));

        if (latest.leak_rate.has_value())
            figure("current_leak_rate", std::to_string(latest.leak_rate.value()));
        if (latest.respiratory_rate.has_value())
            figure("current_respiratory_rate", std::to_string(latest.respiratory_rate.value()));
        if (latest.tidal_volume.has_value())
            figure("current_tidal_volume", std::to_string(latest.tidal_volume.value()));
        if (latest.minute_ventilation.has_value())
            figure("current_minute_ventilation", std::to_string(latest.minute_ventilation.value()));
        if (latest.flow_limitation.has_value())
            figure("current_flow_limitation", std::to_string(latest.flow_limitation.value()));

        // Min/max pressure/flow (from session so far): the session's range.
        if (session.metrics.has_value()) {
            if (session.metrics->min_pressure.has_value())
                state("min_pressure", std::to_string(session.metrics->min_pressure.value()));
            if (session.metrics->max_pressure.has_value())
                state("max_pressure", std::to_string(session.metrics->max_pressure.value()));
            if (session.metrics->max_flow_rate.has_value())
                state("max_flow_rate", std::to_string(session.metrics->max_flow_rate.value()));
        }
    }

    // Current vitals (from latest vitals)
    if (!session.vitals.empty()) {
        const auto& latest_vital = session.vitals.back();
        if (latest_vital.spo2.has_value())
            figure("current_spo2", std::to_string(latest_vital.spo2.value()));
        if (latest_vital.heart_rate.has_value())
            figure("current_heart_rate", std::to_string(latest_vital.heart_rate.value()));
    }

    // PLD-derived realtime metrics
    if (!session.breathing_summary.empty()) {
        const auto& latest = session.breathing_summary.back();
        if (latest.mask_pressure.has_value())
            figure("current_mask_pressure", std::to_string(latest.mask_pressure.value()));
        if (latest.snore_index.has_value())
            figure("current_snore", std::to_string(latest.snore_index.value()));
        if (latest.target_ventilation.has_value())
            figure("current_target_ventilation", std::to_string(latest.target_ventilation.value()));
    }

    std::cout << "  ✓ Real-time state published" << std::endl;
}

void DataPublisherService::publishHistoricalState(const CPAPSession& session) {
    publishHistoricalState(session.metrics.value());
}

/// SDD-023. The rule, on its own, so it can be tested without a broker.
///
/// The value itself is the same number either way -- what changes is what it is
/// ALLOWED TO BE CALLED. An S.Box scores apneas and not hypopneas, so its
/// events-per-hour is not an apnea-hypopnea index and must not arrive in Home
/// Assistant wearing that name, where it would be graded against ResMed
/// thresholds by every dashboard card and automation built on it.
std::pair<std::string, std::string> DataPublisherService::indexSensorsFor(
    SessionMetrics::IndexKind kind) {
    if (kind == SessionMetrics::IndexKind::AHI)
        return {"ahi", "apnea_index"};
    return {"apnea_index", "ahi"};
}

/// Remove a historical sensor from Home Assistant, retained-message and all.
///
/// SDD-023. NOT the same as not publishing. Discovery configs go out retained
/// (QoS 1) and states go out retained, so a topic that has ever been written
/// keeps its last value on the broker until something replaces or clears it.
/// An entity nobody publishes to any more does not disappear; it sits on the
/// dashboard showing a stale number and looking current.
///
/// An empty retained payload is how MQTT deletes a retained message. The
/// DISCOVERY clear is what actually removes the entity from Home Assistant; the
/// STATE clear is for anything subscribed directly to the topic.
///
/// One helper rather than four hand-written publishes, because doing this in
/// two branches by hand is how one of them ends up forgotten.
void DataPublisherService::clearHistoricalSensor(const std::string& name) {
    if (!mqtt_client_) return;
    mqtt_client_->publish(
        "homeassistant/sensor/" + device_id_ + "/hist_" + name + "/config",
        "", 1, true);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/" + name,
                          "", 0, true);
}

void DataPublisherService::publishHistoricalState(const SessionMetrics& m) {
    if (!mqtt_client_) return;

    // USAGE
    if (m.usage_hours.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/usage_hours",
                             std::to_string(m.usage_hours.value()), 0, true);
    }
    if (m.usage_percent.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/usage_percent",
                             std::to_string(m.usage_percent.value()), 0, true);
    }

    // EVENTS
    //
    // SDD-023: the index goes to ONE of two entities depending on whether it is
    // an AHI at all, and the other is CLEARED rather than merely skipped.
    //
    // Skipping is not enough because discovery and state are both retained: an
    // install that has ever published `ahi` keeps that entity in Home Assistant
    // showing its last value forever. The person that hurts most is a ResMed
    // user who moves to an S.Box -- they would keep a familiar AHI card, frozen
    // on an old number, next to a machine that cannot produce one.
    const auto [live, cleared] = indexSensorsFor(m.index_kind);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/" + live,
                         std::to_string(m.ahi), 0, true);
    clearHistoricalSensor(cleared);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/total_events",
                         std::to_string(m.total_events), 0, true);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/obstructive_apneas",
                         std::to_string(m.obstructive_apneas), 0, true);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/central_apneas",
                         std::to_string(m.central_apneas), 0, true);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/hypopneas",
                         std::to_string(m.hypopneas), 0, true);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/reras",
                         std::to_string(m.reras), 0, true);
    mqtt_client_->publish("cpap/" + device_id_ + "/historical/clear_airway_apneas",
                         std::to_string(m.clear_airway_apneas), 0, true);

    if (m.avg_event_duration.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_event_duration",
                             std::to_string(m.avg_event_duration.value()), 0, true);
    }
    if (m.max_event_duration.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/max_event_duration",
                             std::to_string(m.max_event_duration.value()), 0, true);
    }
    if (m.time_in_apnea_percent.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/time_in_apnea_percent",
                             std::to_string(m.time_in_apnea_percent.value()), 0, true);
    }

    // PRESSURE
    if (m.avg_pressure.has_value() && publishesAvgPressure(machine_family_)) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_pressure",
                             std::to_string(m.avg_pressure.value()), 0, true);
    }
    if (m.pressure_p95.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/pressure_p95",
                             std::to_string(m.pressure_p95.value()), 0, true);
    }
    if (m.pressure_p50.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/pressure_p50",
                             std::to_string(m.pressure_p50.value()), 0, true);
    }

    // LEAK
    if (m.avg_leak_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_leak_rate",
                             std::to_string(m.avg_leak_rate.value()), 0, true);
    }
    if (m.max_leak_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/max_leak_rate",
                             std::to_string(m.max_leak_rate.value()), 0, true);
    }
    if (m.leak_p95.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/leak_p95",
                             std::to_string(m.leak_p95.value()), 0, true);
    }

    // FLOW
    if (m.avg_flow_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_flow_rate",
                             std::to_string(m.avg_flow_rate.value()), 0, true);
    }
    if (m.flow_p95.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/flow_p95",
                             std::to_string(m.flow_p95.value()), 0, true);
    }

    // RESPIRATORY
    if (m.avg_respiratory_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_respiratory_rate",
                             std::to_string(m.avg_respiratory_rate.value()), 0, true);
    }
    if (m.avg_tidal_volume.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_tidal_volume",
                             std::to_string(m.avg_tidal_volume.value()), 0, true);
    }
    if (m.avg_minute_ventilation.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_minute_ventilation",
                             std::to_string(m.avg_minute_ventilation.value()), 0, true);
    }
    if (m.avg_inspiratory_time.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_inspiratory_time",
                             std::to_string(m.avg_inspiratory_time.value()), 0, true);
    }
    if (m.avg_expiratory_time.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_expiratory_time",
                             std::to_string(m.avg_expiratory_time.value()), 0, true);
    }
    if (m.avg_ie_ratio.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_ie_ratio",
                             std::to_string(m.avg_ie_ratio.value()), 0, true);
    }
    if (m.avg_flow_limitation.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_flow_limitation",
                             std::to_string(m.avg_flow_limitation.value()), 0, true);
    }

    // PLD METRICS
    if (m.avg_mask_pressure.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_mask_pressure",
                             std::to_string(m.avg_mask_pressure.value()), 0, true);
    }
    if (m.avg_epr_pressure.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_epr_pressure",
                             std::to_string(m.avg_epr_pressure.value()), 0, true);
    }
    if (m.avg_snore.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_snore",
                             std::to_string(m.avg_snore.value()), 0, true);
    }
    if (m.leak_p50.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/leak_p50",
                             std::to_string(m.leak_p50.value()), 0, true);
    }
    // ASV-specific
    if (m.avg_target_ventilation.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_target_ventilation",
                             std::to_string(m.avg_target_ventilation.value()), 0, true);
    }
    // #33, the standing rule: the session's mode first, the STR's when the
    // session's is 0. Every engine stores "none" as 0 and no parser fills a
    // ResMed session's mode, so this sensor read 0 on every machine.
    last_session_mode_ = m.therapy_mode;
    if (const auto mode = therapyModeFor(m.therapy_mode, str_mode_)) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/therapy_mode",
                             std::to_string(*mode), 0, true);
    }

    // SDD-030: IPAP, EPAP and their difference, on a bi-level only.
    for (const auto& [name, value] : bilevelNightSensors(machine_family_, m)) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/" + name,
                             std::to_string(value), 0, true);
    }

    // SPO2
    if (m.avg_spo2.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_spo2",
                             std::to_string(m.avg_spo2.value()), 0, true);
    }
    if (m.min_spo2.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/min_spo2",
                             std::to_string(m.min_spo2.value()), 0, true);
    }
    if (m.max_spo2.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/max_spo2",
                             std::to_string(m.max_spo2.value()), 0, true);
    }
    if (m.spo2_p95.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/spo2_p95",
                             std::to_string(m.spo2_p95.value()), 0, true);
    }
    if (m.spo2_p50.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/spo2_p50",
                             std::to_string(m.spo2_p50.value()), 0, true);
    }

    if (m.spo2_drops.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/spo2_drops",
                             std::to_string(m.spo2_drops.value()), 0, true);
    }
    if (m.odi.has_value()) {   // SDD-001
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/odi",
                             std::to_string(m.odi.value()), 0, true);
    }

    // HEART RATE
    if (m.avg_heart_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/avg_heart_rate",
                             std::to_string(m.avg_heart_rate.value()), 0, true);
    }
    if (m.min_heart_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/min_heart_rate",
                             std::to_string(m.min_heart_rate.value()), 0, true);
    }
    if (m.max_heart_rate.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/max_heart_rate",
                             std::to_string(m.max_heart_rate.value()), 0, true);
    }
    if (m.hr_p95.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/hr_p95",
                             std::to_string(m.hr_p95.value()), 0, true);
    }
    if (m.hr_p50.has_value()) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/hr_p50",
                             std::to_string(m.hr_p50.value()), 0, true);
    }

    std::cout << "  ✓ Historical state published (39 metrics)" << std::endl;
}

bool DataPublisherService::publishSTRDiscovery() {
    std::string device_json = createDeviceJson();

    struct SensorDef {
        std::string name;
        std::string unit;
        std::string device_class;
        std::string icon;
    };

    std::vector<SensorDef> str_sensors = {
        {"str_ahi",           "events/h", "", "mdi:alert-circle-outline"},
        {"str_oai",           "events/h", "", "mdi:alert"},
        {"str_cai",           "events/h", "", "mdi:alert-octagon"},
        {"str_hi",            "events/h", "", "mdi:alert-circle"},
        {"str_rin",           "events/h", "", "mdi:alert-outline"},
        {"str_csr",           "min",      "", "mdi:chart-timeline"},
        {"str_usage_hours",   "h",        "duration", "mdi:clock-check"},
        {"str_mask_events",   "",         "", "mdi:face-mask"},
        {"str_leak_95",       "L/min",    "", "mdi:leak"},
        {"str_press_95",      "cmH2O",    "", "mdi:gauge"},
        {"str_spo2_50",       "%",        "", "mdi:heart-pulse"},
        {"str_patient_hours", "h",        "duration", "mdi:counter"},
        {"ahi_delta",         "events/h", "", "mdi:delta"},
        {"session_summary",   "",         "", "mdi:text-box-outline"},
        // SDD-019. No device_class: it is a 0-100 composite of usage, AHI and
        // leak, not a measurement of anything Home Assistant has a class for.
        {"sleep_index",       "",         "", "mdi:sleep"},
        {"sleep_index_band",  "",         "", "mdi:gauge"},
    };

    // Counted off the list rather than written in, because the two hardcoded
    // counts this replaces had already drifted from it and from each other.
    std::cout << "  📊 STR daily sensors (" << str_sensors.size() << ")..." << std::endl;

    for (const auto& sensor : str_sensors) {
        std::string object_id = device_id_ + "_daily_" + sensor.name;
        std::string state_topic = "cpap/" + device_id_ + "/daily/" + sensor.name;

        Json::Value config;
        config["name"] = "STR " + sensor.name;
        config["unique_id"] = object_id;
        config["state_topic"] = state_topic;

        Json::CharReaderBuilder reader_builder;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(reader_builder, device_stream, &config["device"], nullptr);

        if (!sensor.unit.empty())
            config["unit_of_measurement"] = sensor.unit;
        addDisplayHints(config, sensor.name, sensor.unit, sensor.device_class);
        if (!sensor.device_class.empty())
            config["device_class"] = sensor.device_class;
        if (!sensor.icon.empty())
            config["icon"] = sensor.icon;

        // Session summary is published as JSON {"summary": "..."}.
        // Use value_template for short state, json_attributes_topic for full text.
        if (sensor.name == "session_summary") {
            config["value_template"] = "{{ value_json.summary[:50] }}...";
            config["json_attributes_topic"] = state_topic;
        }

        std::string discovery_topic = "homeassistant/sensor/" + device_id_ + "/daily_" + sensor.name + "/config";

        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string config_json = Json::writeString(builder, config);

        if (!mqtt_client_->publish(discovery_topic, config_json, 1, true)) {
            std::cerr << "MQTT: Failed to publish STR discovery for " << sensor.name << std::endl;
            return false;
        }
    }

    std::cout << "    " << str_sensors.size() << " STR daily sensors" << std::endl;

    // Weekly and monthly summary sensors (same JSON pattern as daily session_summary)
    for (const auto& [period, icon] : std::vector<std::pair<std::string, std::string>>{
             {"weekly", "mdi:calendar-week"}, {"monthly", "mdi:calendar-month"}}) {

        std::string obj_id = device_id_ + "_" + period + "_summary";
        std::string state_topic = "cpap/" + device_id_ + "/" + period + "/summary";

        Json::Value cfg;
        cfg["name"] = period + " summary";
        cfg["unique_id"] = obj_id;
        cfg["state_topic"] = state_topic;
        cfg["icon"] = icon;
        cfg["value_template"] = "{{ value_json.summary[:50] }}...";
        cfg["json_attributes_topic"] = state_topic;

        Json::CharReaderBuilder rb;
        std::istringstream ds(device_json);
        Json::parseFromStream(rb, ds, &cfg["device"], nullptr);

        std::string disc_topic = "homeassistant/sensor/" + device_id_ + "/" + period + "_summary/config";
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        mqtt_client_->publish(disc_topic, Json::writeString(wb, cfg), 1, true);
    }
    std::cout << "    2 range summary sensors (weekly, monthly)" << std::endl;

    return true;
}

void DataPublisherService::publishSTRState(const STRDailyRecord& record, double nightly_ahi) {
    if (!mqtt_client_) return;
    std::string prefix = "cpap/" + device_id_ + "/daily/";

    auto pub = [&](const std::string& name, double value) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2) << value;
        mqtt_client_->publish(prefix + name, oss.str(), 0, true);
    };

    pub("str_ahi", record.ahi);
    pub("str_oai", record.oai);
    pub("str_cai", record.cai);
    pub("str_hi", record.hi);
    pub("str_rin", record.rin);
    pub("str_csr", record.csr);
    pub("str_usage_hours", record.duration_minutes / 60.0);
    pub("str_mask_events", static_cast<double>(record.mask_events / 2));  // pairs
    pub("str_leak_95", record.leak_95);
    pub("str_press_95", record.mask_press_95);
    // SDD-030 (SDD-019's rule): no oximeter writes 0 or -1 here. Not publishing
    // is not enough: an earlier version's retained 0.00 would stay on the
    // broker and on the dashboard. "None" is Home Assistant's MQTT payload for
    // unknown, and retained it replaces the stale reading; the entity stays for
    // the night an oximeter is attached.
    if (strSpo2Present(record.spo2_50))
        pub("str_spo2_50", record.spo2_50);
    else
        mqtt_client_->publish(prefix + "str_spo2_50", "None", 0, true);
    pub("str_patient_hours", record.patient_hours);
    // SDD-030: a bi-level's prescribed pressures and daily targets.
    for (const auto& [name, value] : bilevelStrSensors(record)) pub(name, value);
    // #33: the STR's mode is the fallback for the historical therapy_mode
    // sensor (the session's wins when it is not 0), whichever of the two
    // publishes arrives last.
    str_mode_ = record.mode;
    if (const auto mode = therapyModeFor(last_session_mode_, str_mode_)) {
        mqtt_client_->publish("cpap/" + device_id_ + "/historical/therapy_mode",
                              std::to_string(*mode), 0, true);
    }

    // AHI delta: str_ahi - our calculated ahi
    double delta = (nightly_ahi > 0) ? record.ahi - nightly_ahi : 0;
    pub("ahi_delta", delta);

    // SDD-019. STRDailyRecord holds plain doubles with no way to say "absent",
    // so a machine that reports no leak arrives here as 0.0, which the shared
    // definition would read as a perfect seal and award full credit. Treating
    // a non-positive leak as absent instead costs nothing on real data: of the
    // 230 daily rows on the hub, 22 have no leak at all and NOT ONE has a
    // leak_95 of exactly zero. The 95th percentile of a channel that exists is
    // never 0. This translation lives here rather than in the parser because
    // the parser is shared with consumers whose zero is a real measurement.
    const auto index = cpapdash::parser::nightlyIndex(
        record.duration_minutes > 0 ? std::optional<double>(record.duration_minutes / 60.0)
                                    : std::nullopt,
        record.ahi,
        record.leak_95 > 0 ? std::optional<double>(record.leak_95) : std::nullopt);
    if (index) {
        mqtt_client_->publish(prefix + "sleep_index", std::to_string(*index), 0, true);
        mqtt_client_->publish(prefix + "sleep_index_band",
                              cpapdash::parser::bandKey(cpapdash::parser::bandFor(*index)),
                              0, true);
    }

    std::cout << "  STR daily state published (AHI=" << record.ahi
              << ", usage=" << record.duration_minutes / 60.0 << "h"
              << ", delta=" << delta << ")" << std::endl;
}

void DataPublisherService::publishNightPartial(const std::string& date_folder,
                                               bool partial) {
    if (!mqtt_client_) return;

    // Retained, like every other state topic here, so a restarting Home
    // Assistant sees the current answer rather than nothing. Publishing "OFF"
    // rather than an empty payload on recovery is deliberate: an empty retained
    // payload REMOVES the entity, and a night that recovers should flip its
    // sensor back, not make it disappear.
    mqtt_client_->publish("cpap/" + device_id_ + "/night/" + date_folder + "/partial",
                          partial ? "ON" : "OFF", 0, true);

    std::cout << "📤 MQTT: night " << date_folder << " partial="
              << (partial ? "ON" : "OFF") << std::endl;
}

void DataPublisherService::publishCardHealth(bool reachable, long long last_answered_epoch,
                                             const std::string& health) {
    if (!mqtt_client_) return;
    const std::string base = "cpap/" + device_id_ + "/card/";

    if (!card_health_declared_) {
        const std::string device_json = createDeviceJson();
        auto declare = [&](const std::string& kind, const std::string& id, Json::Value config) {
            config["unique_id"] = device_id_ + "_" + id;
            config["state_topic"] = base + id;
            Json::CharReaderBuilder rb;
            std::istringstream ds(device_json);
            Json::parseFromStream(rb, ds, &config["device"], nullptr);
            Json::StreamWriterBuilder wb;
            wb["indentation"] = "";
            mqtt_client_->publish("homeassistant/" + kind + "/" + device_id_ + "/" + id + "/config",
                                  Json::writeString(wb, config), 1, true);
        };
        Json::Value reach;
        reach["name"] = "Card reachable";
        reach["device_class"] = "connectivity";
        reach["payload_on"] = "ON";
        reach["payload_off"] = "OFF";
        declare("binary_sensor", "card_reachable", reach);

        Json::Value last;
        last["name"] = "Card last answered";
        last["device_class"] = "timestamp";
        last["icon"] = "mdi:sd";
        declare("sensor", "card_last_answered", last);

        Json::Value h;
        h["name"] = "Card health";
        h["icon"] = "mdi:sd";
        declare("sensor", "card_health", h);
        card_health_declared_ = true;
    }

    mqtt_client_->publish(base + "card_reachable", reachable ? "ON" : "OFF", 0, true);
    mqtt_client_->publish(base + "card_health", health, 0, true);
    if (last_answered_epoch > 0) {
        const std::time_t t = static_cast<std::time_t>(last_answered_epoch);
        std::tm tm{};
        gmtime_r(&t, &tm);
        char iso[32];
        std::strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S+00:00", &tm);
        mqtt_client_->publish(base + "card_last_answered", iso, 0, true);
    }
}

bool DataPublisherService::publishSessionCompleted() {
    if (!mqtt_client_) return true;
    std::cout << "📤 MQTT: Publishing session completed status..." << std::endl;

    // Publish session_status = completed
    mqtt_client_->publish("cpap/" + device_id_ + "/realtime/session_status", "completed", 0, true);

    // Publish session_active = OFF
    mqtt_client_->publish("cpap/" + device_id_ + "/realtime/session_active", "OFF", 0, true);

    std::cout << "  ✓ Session status: completed" << std::endl;
    std::cout << "  ✓ Session active: OFF" << std::endl;

    return true;
}

bool DataPublisherService::publishSession(const CPAPSession& session) {
    std::cout << "\n" << std::string(60, '=') << std::endl;
    std::cout << "📤 Publishing session data..." << std::endl;
    std::cout << std::string(60, '=') << std::endl;

    bool db_success = true;
    bool mqtt_success = true;

    // DB save is handled by BurstCollectorService before publishSession() is called.
    // No re-save here — avoids double-inserting breathing_summary records.

    // SDD-050: a Prisma, S.Box or Luna names itself in what its parser read.
    // A ResMed session does not carry its model; the collector reads that
    // from the card's identification file, and the session only fills what
    // the file left empty (no file on the card: still ResMed, and the EDF
    // header's serial).
    if (session.manufacturer == DeviceManufacturer::RESMED) {
        const auto from_session = identityFromSession(session);
        MachineIdentity merged = identity_;
        if (merged.manufacturer.empty()) merged.manufacturer = from_session.manufacturer;
        if (merged.serial.empty()) merged.serial = from_session.serial;
        setIdentity(merged);
    } else if (session.manufacturer != DeviceManufacturer::UNKNOWN) {
        setIdentity(identityFromSession(session));
    }

    // Publish to MQTT
    static bool discovery_published = false;
    static bool was_disconnected = false;

    std::cerr << "DEBUG: Checking MQTT connection (mqtt_client_=" << (mqtt_client_ ? "valid" : "null") << ")..." << std::endl;
    // SDD-090: two questions, kept apart. The broker's own state drives the
    // re-announce after a reconnect; whether anyone (the broker or the Home
    // Assistant integration's tap) takes a publish decides whether to send.
    const bool broker_up = mqtt_client_ && mqtt_client_->isConnected();
    const bool can_publish = mqtt_client_ && mqtt_client_->canPublish();
    std::cerr << "DEBUG: MQTT check done (broker " << (broker_up ? "connected" : "disconnected")
              << ", publish " << (can_publish ? "possible" : "impossible") << ")" << std::endl;

    if (broker_up) {
        // Publish discovery on first run or after reconnection
        // Discovery messages are retained, so safe to republish
        if (!discovery_published || was_disconnected) {
            publishDiscovery();
            discovery_published = true;
            was_disconnected = false;
        }
    } else {
        was_disconnected = true;  // Mark that we were disconnected
    }

    if (can_publish) {
        // Publish state
        publishMqttState(session);
        mqtt_success = true;
    } else {
        std::cerr << "⚠️  MQTT: Not connected, skipping MQTT publish" << std::endl;
        mqtt_success = false;
    }

    std::cout << std::string(60, '=') << std::endl;
    if (db_success && mqtt_success) {
        std::cout << "✅ Session metrics published successfully (DB + MQTT)" << std::endl;
    } else if (db_success) {
        std::cout << "⚠️  Session published to DB only" << std::endl;
    } else if (mqtt_success) {
        std::cout << "⚠️  Session published to MQTT only" << std::endl;
    } else {
        std::cout << "❌ Session publish failed" << std::endl;
    }
    std::cout << std::string(60, '=') << std::endl << std::endl;

    return db_success || mqtt_success;
}

bool DataPublisherService::publishSessionSummary(const std::string& summary) {
    if (!mqtt_client_ || !mqtt_client_->canPublish()) {
        std::cerr << "MQTT: Not connected, skipping summary publish" << std::endl;
        return false;
    }

    // Publish summary as JSON (plain text exceeds HA's 255-char state limit)
    std::string topic = "cpap/" + device_id_ + "/daily/session_summary";
    Json::Value json;
    json["summary"] = summary;
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    std::string payload = Json::writeString(writer, json);
    mqtt_client_->publish(topic, payload, 0, true);

    std::cout << "  LLM summary published to " << topic << std::endl;
    return true;
}

bool DataPublisherService::publishRangeSummary(SummaryPeriod period,
                                                const std::string& summary) {
    if (!mqtt_client_ || !mqtt_client_->canPublish()) {
        std::cerr << "MQTT: Not connected, skipping range summary publish" << std::endl;
        return false;
    }

    std::string period_str = (period == SummaryPeriod::WEEKLY) ? "weekly" : "monthly";
    std::string topic = "cpap/" + device_id_ + "/" + period_str + "/summary";

    Json::Value json;
    json["summary"] = summary;
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    std::string payload = Json::writeString(writer, json);
    mqtt_client_->publish(topic, payload, 0, true);

    std::cout << "  LLM " << period_str << " summary published to " << topic << std::endl;
    return true;
}

bool DataPublisherService::publishInsightsDiscovery() {
    std::cout << "  Insights sensor (1)..." << std::endl;

    // Single sensor that holds JSON array of insights
    std::string topic = "homeassistant/sensor/" + device_id_ + "/therapy_insights/config";

    Json::Value config;
    config["name"] = "Therapy Insights";
    config["unique_id"] = device_id_ + "_therapy_insights";
    config["state_topic"] = "cpap/" + device_id_ + "/insights/state";
    config["icon"] = "mdi:lightbulb-on";
    config["value_template"] = "{{ value_json | length }}";
    config["json_attributes_topic"] = "cpap/" + device_id_ + "/insights/state";
    config["json_attributes_template"] = "{{ {'insights': value_json} | tojson }}";

    config["device"] = deviceInfo();

    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    std::string payload = Json::writeString(builder, config);

    bool ok = mqtt_client_->publish(topic, payload, 1, true);
    if (ok) std::cout << "    1 insights sensor" << std::endl;
    return ok;
}

void DataPublisherService::publishInsights(const std::vector<Insight>& insights) {
    if (!mqtt_client_) return;
    auto json = InsightsEngine::toJson(insights);

    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    std::string payload = Json::writeString(builder, json);

    std::string topic = "cpap/" + device_id_ + "/insights/state";
    mqtt_client_->publish(topic, payload, 0, true);

    std::cout << "  Insights published (" << insights.size() << " insights)" << std::endl;
}

bool DataPublisherService::publishOximetryDiscovery() {
    std::cout << "  💍 Oximetry sensors (4)..." << std::endl;

    std::string device_json = createDeviceJson();

    struct SensorDef {
        std::string name;
        std::string unit;
        std::string icon;
        bool is_binary;
    };

    std::vector<SensorDef> sensors = {
        {"spo2",             "%",   "mdi:pulse",          false},
        {"heart_rate",       "bpm", "mdi:heart-pulse",    false},
        {"motion",           "",    "mdi:motion-sensor",  false},
        {"last_spo2",        "%",   "mdi:pulse",          false},
        {"last_heart_rate",  "bpm", "mdi:heart-pulse",    false},
        {"avg_spo2",         "%",   "mdi:pulse",          false},
        {"avg_heart_rate",   "bpm", "mdi:heart-pulse",    false},
        {"odi",              "events/h", "mdi:arrow-down-bold-circle-outline", false},
        {"desat_count",      "",    "mdi:counter",        false},
    };

    for (const auto& sensor : sensors) {
        std::string object_id = device_id_ + "_oxi_" + sensor.name;
        std::string state_topic = "cpap/" + device_id_ + "/oximetry/" + sensor.name;

        Json::Value config;
        config["name"] = "O2Ring " + sensor.name;
        config["unique_id"] = object_id;
        config["state_topic"] = state_topic;
        if (!sensor.unit.empty()) config["unit_of_measurement"] = sensor.unit;
        addDisplayHints(config, sensor.name, sensor.unit, "");
        config["icon"] = sensor.icon;

        Json::CharReaderBuilder reader_builder;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(reader_builder, device_stream, &config["device"], nullptr);

        std::string discovery_topic = "homeassistant/sensor/" + device_id_ + "/oxi_" + sensor.name + "/config";

        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string config_json = Json::writeString(builder, config);
        mqtt_client_->publish(discovery_topic, config_json, 1, true);
    }

    // Binary sensor: O2Ring active
    {
        std::string object_id = device_id_ + "_oxi_active";
        std::string state_topic = "cpap/" + device_id_ + "/oximetry/active";

        Json::Value config;
        config["name"] = "O2Ring active";
        config["unique_id"] = object_id;
        config["state_topic"] = state_topic;
        config["device_class"] = "running";
        config["icon"] = "mdi:ring";

        Json::CharReaderBuilder reader_builder;
        std::istringstream device_stream(device_json);
        Json::parseFromStream(reader_builder, device_stream, &config["device"], nullptr);

        std::string discovery_topic = "homeassistant/binary_sensor/" + device_id_ + "/oxi_active/config";

        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string config_json = Json::writeString(builder, config);
        mqtt_client_->publish(discovery_topic, config_json, 1, true);
    }

    std::cout << "    ✓ 7 oximetry sensors + 1 binary" << std::endl;
    return true;
}

void DataPublisherService::publishOximetrySummary(const std::string& sleep_date_yyyymmdd) {
    if (!mqtt_client_ || !mqtt_client_->canPublish()) return;
    if (device_id_.empty()) return;

    // Build date window: sleep_date → next day (same logic as LLM context)
    struct tm day_tm = {};
    day_tm.tm_year = std::stoi(sleep_date_yyyymmdd.substr(0, 4)) - 1900;
    day_tm.tm_mon  = std::stoi(sleep_date_yyyymmdd.substr(4, 2)) - 1;
    day_tm.tm_mday = std::stoi(sleep_date_yyyymmdd.substr(6, 2));
    struct tm next_tm = day_tm;
    next_tm.tm_mday += 1;
    mktime(&next_tm);
    char next_buf[9];
    strftime(next_buf, sizeof(next_buf), "%Y%m%d", &next_tm);

    auto oxi = db_service_->getOximetrySummary(kOximetryDeviceId, sleep_date_yyyymmdd, next_buf);
    if (!oxi.found) return;
    // SDD-098: these entities are the oximeter's. A night that has only a
    // watch's spot readings has no oximeter recording to publish, and no ODI.
    if (oxi.spot_readings) return;

    std::string prefix = "cpap/" + device_id_ + "/oximetry/";
    mqtt_client_->publish(prefix + "avg_spo2",
                          std::to_string(static_cast<int>(std::round(oxi.avg_spo2))), 1, true);
    mqtt_client_->publish(prefix + "avg_heart_rate",
                          std::to_string(static_cast<int>(std::round(oxi.avg_hr))), 1, true);

    // The night's ODI (the longest ring session's, as the summary reads it) and
    // its desaturation count as stored. The count is not read back from the ODI:
    // the ODI is per hour of VALID samples, so with finger-off time the ODI times
    // the session's length overstates it.
    if (oxi.duration_seconds > 0) {
        mqtt_client_->publish(prefix + "odi", odiText(oxi.odi_3pct), 1, true);
        mqtt_client_->publish(prefix + "desat_count", std::to_string(oxi.desat_count), 1, true);
    }

    std::cout << "MQTT: O2Ring summary published (avg_spo2=" << oxi.avg_spo2
              << " avg_hr=" << oxi.avg_hr << ")" << std::endl;
}

void DataPublisherService::publishOximetryLive(const std::string& device_id,
                                                const IO2RingClient::LiveReading& live) {
    if (!mqtt_client_ || !mqtt_client_->canPublish()) return;

    std::string prefix = "cpap/" + device_id + "/oximetry/";
    mqtt_client_->publish(prefix + "active", live.active ? "ON" : "OFF", 1, true);
    mqtt_client_->publish(prefix + "spo2", std::to_string(live.spo2), 1, true);
    mqtt_client_->publish(prefix + "heart_rate", std::to_string(live.hr), 1, true);
    mqtt_client_->publish(prefix + "motion", std::to_string(live.motion), 1, true);

    // Last valid readings — only updated when ring is active with valid data
    if (live.valid) {
        mqtt_client_->publish(prefix + "last_spo2", std::to_string(live.spo2), 1, true);
        mqtt_client_->publish(prefix + "last_heart_rate", std::to_string(live.hr), 1, true);
    }
}

} // namespace hms_cpap
