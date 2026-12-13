#include "controllers/RemoteRoutes.h"

#ifdef BUILD_WITH_WEB

#include "remote/Channel.h"

#include <drogon/drogon.h>

#include <thread>

namespace hms_cpap {

namespace {

using Callback = std::function<void(const drogon::HttpResponsePtr&)>;

void reply(const Callback& cb, const remote::Answer& a) {
    auto resp = drogon::HttpResponse::newHttpJsonResponse(a.body);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(a.status));
    cb(resp);
}

bool throughTunnel(const drogon::HttpRequestPtr& req) {
    return remote::cameThroughTunnel(req->getHeader("X-Hms-Remote"));
}

}  // namespace

void installRemoteRoutes(std::shared_ptr<remote::RemoteService> service) {
    auto& app = drogon::app();

    app.registerHandler(
        "/api/remote",
        [service](const drogon::HttpRequestPtr&, Callback&& cb) {
            // platform SDD-080 D10: the relay is asked (up to 5 s) off the
            // event loop.
            std::thread([service, cb = std::move(cb)] { reply(cb, service->getForPage()); }).detach();
        },
        {drogon::Get});

    app.registerHandler(
        "/api/remote/pair",
        [service](const drogon::HttpRequestPtr& req, Callback&& cb) {
            const auto body = req->getJsonObject();
            reply(cb, service->pair(body ? *body : Json::Value(), throughTunnel(req)));
        },
        {drogon::Post});

    app.registerHandler(
        "/api/remote/pair/{1}",
        [service](const drogon::HttpRequestPtr& req, Callback&& cb, const std::string& id) {
            reply(cb, service->pairState(id, throughTunnel(req)));
        },
        {drogon::Get});

    app.registerHandler(
        "/api/remote/pair/{1}/confirm",
        [service](const drogon::HttpRequestPtr&, Callback&& cb, const std::string& id) {
            reply(cb, service->answer(id, true));
        },
        {drogon::Post});

    app.registerHandler(
        "/api/remote/pair/{1}/decline",
        [service](const drogon::HttpRequestPtr&, Callback&& cb, const std::string& id) {
            reply(cb, service->answer(id, false));
        },
        {drogon::Post});

    app.registerHandler(
        "/api/remote/phones/{1}",
        [service](const drogon::HttpRequestPtr&, Callback&& cb, const std::string& id) {
            reply(cb, service->removePhone(id));
        },
        {drogon::Delete});
}

}  // namespace hms_cpap

#else

namespace hms_cpap {
void installRemoteRoutes(std::shared_ptr<remote::RemoteService>) {}
}  // namespace hms_cpap

#endif
