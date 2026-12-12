#pragma once
//
// What Home Assistant's Supervisor says about this add-on (issue #225).
//
// Behind Ingress the web UI is reached through a Home Assistant session, which
// a phone cannot use. A route the iPhone must open directly (the Apple Watch's
// phone page, its Shortcut, its upload) is therefore reachable only when the
// person published the web port in the add-on's Network panel. The Supervisor
// tells the add-on which host port that is: GET http://supervisor/addons/self/info,
// data.network = {"8893/tcp": <host port or null>, ...}. Every add-on may read
// its own info with its SUPERVISOR_TOKEN; no extra permission is asked for.
//
#include <optional>
#include <string>

namespace hms_cpap::ha_supervisor {

/// The host port `container_port` ("8893/tcp") is published on, read from the
/// body of /addons/self/info. Empty when it is not published (null), absent,
/// or the body is not that answer.
std::optional<int> publishedPortIn(const std::string& info_body,
                                   const std::string& container_port);

/// True when running as a Home Assistant add-on (SUPERVISOR_TOKEN is set).
bool isAddon();

/// The host port the web port is published on, asked of the Supervisor once
/// and remembered: a mapping changes only with a restart of the add-on.
/// Empty outside the add-on, when not published, or when the Supervisor did
/// not answer (then asked again next time).
std::optional<int> publishedWebPort(int web_port);

}  // namespace hms_cpap::ha_supervisor
