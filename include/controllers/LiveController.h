#pragma once
// SDD-092: GET /api/live, the web UI's change stream (Server-Sent Events).
//
// Open on the same port and under the same rule as every /api/* route (no
// auth on the LAN). The stream carries LiveHub frames: `event: changed`
// with {kind, ids}, and a `: keep-alive` comment every 25 s.

#include <drogon/HttpController.h>

namespace hms_cpap {

class LiveController : public drogon::HttpController<LiveController> {
public:
    METHOD_LIST_BEGIN
    ADD_METHOD_TO(LiveController::live, "/api/live", drogon::Get);
    METHOD_LIST_END

    LiveController();

    void live(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// The keep-alive period (D4): under the idle timeouts of HA ingress and
    /// common proxies.
    static constexpr double kKeepAliveSeconds = 25.0;
};

}  // namespace hms_cpap
