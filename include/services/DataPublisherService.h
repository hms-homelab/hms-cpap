#pragma once

#include "parsers/CpapdashBridge.h"
#include "services/BilevelSensors.h"
#include "services/InsightsEngine.h"
#include "mqtt_client.h"
#include "database/IDatabase.h"
#include "utils/MachineIdentity.h"
#include <json/json.h>
#include "clients/IO2RingClient.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hms_cpap {

/**
 * DataPublisherService - Publishes CPAP data to MQTT and PostgreSQL
 *
 * Coordinates data publishing to:
 * - MQTT (Home Assistant sensors via Discovery)
 * - PostgreSQL (historical data storage)
 *
 * Features:
 * - Non-blocking MQTT operations
 * - Graceful reconnection with exponential backoff
 * - Republishes discovery on MQTT reconnect
 * - Thread-safe operations
 */
class DataPublisherService {
public:
    /**
     * Constructor
     *
     * @param mqtt_client Shared MQTT client
     * @param db_service Database service
     */
    DataPublisherService(std::shared_ptr<hms::MqttClient> mqtt_client,
                         std::shared_ptr<IDatabase> db_service);

    /**
     * Destructor
     */
    ~DataPublisherService();

    /**
     * Initialize service (setup MQTT callbacks)
     *
     * @return true if initialized successfully
     */
    bool initialize();

    /// Also run when Home Assistant comes online (its birth message), after
    /// this service has said its own discovery again: for the entities it
    /// does not own (the AirSense 11's live figures). Set before initialize().
    void setOnHomeAssistantOnline(std::function<void()> fn) { on_ha_online_ = std::move(fn); }

    /**
     * Publish complete CPAP session
     *
     * - Saves to database
     * - Publishes to MQTT (sensors + discovery)
     *
     * @param session CPAPSession object
     * @return true if published successfully
     */
    bool publishSession(const CPAPSession& session);

    /**
     * Publish discovery messages to Home Assistant
     *
     * Called automatically on MQTT reconnect.
     *
     * @return true if published successfully
     */
    bool publishDiscovery();

    /**
     * Publish session completed status to MQTT
     *
     * Called when session is detected as stopped (checkpoint files unchanged).
     * Updates session_active=OFF and session_status=completed without full session data.
     *
     * @return true if published successfully
     */
    bool publishSessionCompleted();

    /**
     * Publish historical MQTT sensors from pre-loaded metrics
     *
     * Called after session completion to republish event/AHI data
     * that was not yet published when the session was still IN_PROGRESS.
     */
    /// SDD-023: clear a historical sensor's retained discovery config and
    /// state, which is what actually removes it from Home Assistant. Not
    /// publishing is not the same as clearing.
    void clearHistoricalSensor(const std::string& name);

    /// Which of the two index sensors carries the value for this kind, and
    /// which one must be cleared. Returns {live, cleared}.
    ///
    /// PURE AND STATIC so the rule can be tested without a broker.
    /// MqttClient::publish is not virtual, so the publisher cannot be mocked,
    /// and the suites that drive a real broker are excluded from the coverage
    /// run for being flaky under instrumentation. Putting the decision here
    /// means the part that can be wrong is the part that is tested; the
    /// publisher below is then just two publishes and a clear.
    ///
    /// The pair is always BOTH sensors, never one. A user switching machines in
    /// either direction must not be left with the other entity frozen on a
    /// stale value.
    static std::pair<std::string, std::string> indexSensorsFor(
        cpapdash::parser::SessionMetrics::IndexKind kind);


    void publishHistoricalState(const SessionMetrics& m);

    /// SDD-030: the machine's family, from the STR the collector just parsed.
    /// On the first report of a bi-level the bi-level sensors are announced
    /// to Home Assistant; from then on the historical and STR publishes carry
    /// them. Unknown until an STR has been read, which leaves the publisher as
    /// it was.
    void setMachineFamily(MachineFamily family);

    /// SDD-050: what the card says the machine is. The device block's
    /// manufacturer, model, serial_number and sw_version come from it, and a
    /// field it does not give is sent empty. A change re-announces discovery so
    /// Home Assistant's device card follows; an empty identity is ignored, so
    /// a card that stops saying does not erase what an earlier one said.
    void setIdentity(const MachineIdentity& identity);

    /// The device block every discovery config carries. Public for tests.
    Json::Value deviceInfo() const;

    /// #94 follow-up: Home Assistant's name for the device, by the dashboard
    /// title's rule (machineName): the configured name when one was chosen,
    /// else the machine's maker and model, else "CPAP". Every publisher that
    /// announces this device uses it, so they never disagree.
    std::string deviceName() const;

    /**
     * Publish STR daily summary to MQTT (daily/ namespace).
     *
     * @param record Latest STR daily record
     * @param nightly_ahi Our calculated AHI for delta comparison (0 = unavailable)
     */
    void publishSTRState(const STRDailyRecord& record, double nightly_ahi = 0);

    /**
     * Publish therapy insights to MQTT.
     *
     * @param insights Vector of insights from InsightsEngine
     */
    void publishInsights(const std::vector<Insight>& insights);

    /**
     * SDD-008: publish ONLY the fact that a night is partial.
     *
     * Deliberately not accompanied by metrics. A truncated night's AHI and usage
     * hours are WRONG rather than uncertain, and MQTT values are retained, so
     * Home Assistant keeps them in its history where they are hard to retract.
     * Publishing the state and nothing else is the honest option.
     *
     * @param partial true while the night is short of its STR; false publishes
     *                the recovery, because partial is never terminal.
     */
    void publishNightPartial(const std::string& date_folder, bool partial);

    /**
     * One way to survive an ez Share, D9: the card's health in Home Assistant.
     *
     * Three entities, declared on the first call: "Card reachable"
     * (connectivity), "Card last answered" (a timestamp) and "Card health"
     * ("OK", "Not answering", "Not answering for 1 h", "Not answering for
     * 12 h", the same thresholds the cloud raises its faults at).
     */
    void publishCardHealth(bool reachable, long long last_answered_epoch,
                           const std::string& health);

    /**
     * Publish LLM-generated session summary to MQTT.
     *
     * @param summary Generated summary text
     * @return true if published successfully
     */
    bool publishSessionSummary(const std::string& summary);

    /**
     * Publish weekly or monthly LLM summary to MQTT.
     * Topic: cpap/{device_id}/weekly/summary or cpap/{device_id}/monthly/summary
     *
     * @param period WEEKLY or MONTHLY (DAILY goes through publishSessionSummary)
     * @param summary Generated summary text
     * @return true if published successfully
     */
    bool publishRangeSummary(SummaryPeriod period, const std::string& summary);

    /**
     * Publish live O2 Ring reading to MQTT.
     * Topics: cpap/{device_id}/oximetry/{spo2,hr,motion}
     */
    void publishOximetryLive(const std::string& device_id,
                              const IO2RingClient::LiveReading& live);

    /**
     * Publish O2Ring session summary to MQTT (retained).
     * Fetches avg_spo2 + avg_hr from DB for the given sleep date and publishes
     * to cpap/{device_id}/oximetry/avg_spo2 and avg_heart_rate.
     */
    void publishOximetrySummary(const std::string& sleep_date_yyyymmdd);

    /// The live figures a session publishes while it is recorded, on
    /// cpap/<device_id>/realtime/<leaf>. Never retained: a retained figure
    /// is replayed to Home Assistant at its next start as if it were current.
    static const std::vector<std::string>& realtimeFigureLeaves();

    /// One MQTT publish: topic, payload, qos, retain; false when not sent.
    using PublishFn = std::function<bool(const std::string&, const std::string&, int, bool)>;
    /// Test seam: the realtime publishes go to [fn] instead of the client.
    void setPublishForTest(PublishFn fn) { publish_for_test_ = std::move(fn); }
    void publishRealtimeStateForTest(const CPAPSession& s) { publishRealtimeState(s); }
    void clearRetainedRealtimeFiguresForTest() { clearRetainedRealtimeFigures(); }

private:
    std::function<void()> on_ha_online_;
    PublishFn publish_for_test_;
    /// The client, or the test seam. False when nothing was sent.
    bool publishTo(const std::string& topic, const std::string& payload, int qos, bool retain);
    /// Versions before 7.4.0 published the figures retained, so a broker can
    /// still hold one. Cleared (an empty retained payload deletes it) once a
    /// run, with the first discovery.
    void clearRetainedRealtimeFigures();
    bool realtime_retained_cleared_ = false;

    /// The card-health entities are declared once per run.
    bool card_health_declared_ = false;
    std::shared_ptr<hms::MqttClient> mqtt_client_;
    std::shared_ptr<IDatabase> db_service_;

    std::string device_id_;
    std::string device_name_;
    MachineIdentity identity_;   // SDD-050

    MachineFamily machine_family_ = MachineFamily::Unknown;   // SDD-030

    /// #33: the two inputs of therapyModeFor, kept so whichever of the
    /// historical and STR publishes runs last applies the same rule.
    std::optional<int> last_session_mode_;
    std::optional<int> str_mode_;

    /// SDD-030: discovery for ipap/epap/pressure_support and the STR bi-level
    /// settings. Only ever published for a bi-level, so an AirSense's Home
    /// Assistant gains no entities that could never have a value.
    bool publishBilevelDiscovery();


    /**
     * Publish realtime discovery (15 sensors)
     *
     * @return true if published successfully
     */
    bool publishRealtimeDiscovery();

    /**
     * Publish historical discovery (39 sensors)
     *
     * @return true if published successfully
     */
    bool publishHistoricalDiscovery();

    /**
     * Publish insights discovery (1 sensor)
     *
     * @return true if published successfully
     */
    bool publishInsightsDiscovery();
    bool publishOximetryDiscovery();

    /**
     * Publish STR daily discovery (13 sensors)
     *
     * @return true if published successfully
     */
    bool publishSTRDiscovery();

    /**
     * Publish session state to MQTT (realtime + historical)
     *
     * @param session Session data
     */
    void publishMqttState(const CPAPSession& session);

    /**
     * Publish realtime state (current/live metrics)
     *
     * @param session Session data
     */
    void publishRealtimeState(const CPAPSession& session);

    /**
     * Publish historical state (aggregated metrics)
     *
     * @param session Session data
     */
    void publishHistoricalState(const CPAPSession& session);

    /**
     * Create device info JSON for HA
     *
     * @return Device JSON object
     */
    std::string createDeviceJson() const;
};

} // namespace hms_cpap
