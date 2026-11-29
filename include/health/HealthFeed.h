#pragma once
//
// SDD-084: what feeds the health model from outside it.
//
//   - The readings its events call for: the data folder's free space
//     (std::filesystem::space), the process's resident size and the limit it
//     runs under (a container's cgroup). Read at the event, on its thread:
//     never on a clock, never on GET /health.
//   - The settings, at start and at every Settings save: what the source is,
//     which devices are configured, MQTT on or off, the SDD-067 fallback.
//   - The MQTT client's connected and connection-lost callbacks. The client
//     (hms-shared's MqttClient) keeps those callbacks private and says each
//     one in its log as it runs, so its log line is the event here.
//
#include "health/Health.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap {
struct AppConfig;
}

namespace hms_cpap::health::feed {

/// The readers for [data_dir]: its volume's free and total bytes, the
/// resident size and the memory limit; the night is [night]'s (the night
/// list's newest row, which only the caller can read).
Readers readersFor(const std::string& data_dir, std::function<std::optional<Night>()> night = {});

/// This process's resident size in bytes; -1 when it cannot be read.
long long residentBytes();

/// The memory limit this process runs under (its cgroup's), in bytes; -1
/// when there is none.
long long memoryLimitBytes();

/// A cgroup limit file's text ("max", or bytes) as bytes; -1 for none.
long long parseCgroupLimit(const std::string& text);

/// The newest night of the night list (QueryService::getSessions(1, 0)'s
/// first row): its day and night_state; nullopt for none.
std::optional<Night> nightOfSessionsRow(const Json::Value& row);

/// What [c] says feeds this install. [bluetooth_compiled]: this build reads
/// Bluetooth.
SourceFacts sourceFacts(const AppConfig& c, const std::string& data_dir, bool bluetooth_compiled);

/// The devices [c] configures: the card, the ring, a machine read over this
/// host's Bluetooth, Garmin.
std::vector<DeviceSpec> configuredDevices(const AppConfig& c, bool bluetooth_compiled);

/// Start and every Settings save: the source, MQTT on or off, the configured
/// devices, the SDD-067 fallback, and the volume and memory read now.
void configure(Health& h, const AppConfig& c, const std::string& data_dir, bool bluetooth_compiled);

/// ha_addon, docker, desktop or native.
std::string installKind(bool add_on, bool containerised, bool desktop_supervised);

/// What one MQTT client log line says: true connected, false lost or failed,
/// nullopt neither.
std::optional<bool> mqttLine(const std::string& line);

/// Routes the MQTT client's callback lines to this process's model. Once, at
/// start, before any client exists; a second call does nothing.
void watchMqtt();

}  // namespace hms_cpap::health::feed
