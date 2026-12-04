#pragma once
#ifdef BUILD_WITH_WEB
//
// SDD-090: the CpapDash Home Assistant integration's push route.
//
//   ws://<host>:<web port>/api/ha/watch
//
// On connect: the snapshot (ha/HaWatch.h: server, devices, entities with their
// states, actions). Then one frame per change, as it happens: {"t":"state"},
// {"t":"available"}, or a new snapshot when the set of entities changes.
// Nothing is sent on a clock; the 30 s websocket ping only keeps the link open.
//
// From the integration:
//   {"t":"hello","ha_id":..,"version":..}  on connect: presence starts
//   {"t":"ping","seq":n}                   every 30 s: answered {"t":"pong","seq":n}
// Presence is shown on Devices and in /health/details; it never releases a
// machine (ownership changes only on /api/ha/owner).
//
// The owner routes (installHaRoutes):
//   GET    /api/ha/owner           owners and presence
//   PUT    /api/ha/owner           {"machines":[..],"ha_id":..,"name":..}  claim (409 if another owns it)
//   DELETE /api/ha/owner           {"ha_id":..,"machines":[..]?}           the integration gives them back
//   POST   /api/ha/owner/release   {"device_id":..}                        the Devices page's "Send over MQTT again"
//
#include <drogon/WebSocketController.h>

#include <functional>
#include <string>

namespace hms_cpap {

class HaWatchSocket : public drogon::WebSocketController<HaWatchSocket> {
public:
    /// Points HaWatch's frames at every open watch socket. Once, at start.
    static void install();

    void handleNewMessage(const drogon::WebSocketConnectionPtr& conn, std::string&& message,
                          const drogon::WebSocketMessageType& type) override;
    void handleNewConnection(const drogon::HttpRequestPtr& req,
                             const drogon::WebSocketConnectionPtr& conn) override;
    void handleConnectionClosed(const drogon::WebSocketConnectionPtr& conn) override;

    WS_PATH_LIST_BEGIN
    WS_PATH_ADD("/api/ha/watch");
    WS_PATH_LIST_END
};

/// The owner routes above.
void installHaRoutes();

/// Asked before a claim: empty means go ahead, otherwise the reason it cannot
/// happen now (the MQTT broker that must remove the old entities is away).
/// Unset: always go ahead.
void setHaClaimGate(std::function<std::string()> gate);

}  // namespace hms_cpap

#endif  // BUILD_WITH_WEB
