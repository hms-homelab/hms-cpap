#ifdef BUILD_WITH_WEB
#include "controllers/HaWatchSocket.h"

#include "ha/HaWatch.h"

#include <drogon/HttpAppFramework.h>
#include <json/json.h>

#include <chrono>
#include <ctime>
#include <map>
#include <mutex>
#include <set>

namespace hms_cpap {

namespace {

std::mutex                                                   g_mu;
std::set<drogon::WebSocketConnectionPtr>                     g_watchers;
std::map<drogon::WebSocketConnectionPtr, std::string>        g_ha_of;   // connection -> ha_id after hello
std::function<std::string()>                                 g_claim_gate;

int64_t nowSeconds() { return static_cast<int64_t>(std::time(nullptr)); }

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

void sendAll(const std::string& frame) {
    std::set<drogon::WebSocketConnectionPtr> to;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        to = g_watchers;
    }
    for (const auto& c : to)
        if (c->connected()) c->send(frame, drogon::WebSocketMessageType::Text);
}

using Callback = std::function<void(const drogon::HttpResponsePtr&)>;

void reply(Callback& cb, const Json::Value& body, int status = 200) {
    auto resp = drogon::HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(status));
    cb(resp);
}

Json::Value error(const std::string& why) {
    Json::Value e(Json::objectValue);
    e["ok"] = false;
    e["error"] = why;
    return e;
}

std::vector<std::string> stringList(const Json::Value& v) {
    std::vector<std::string> out;
    if (v.isArray())
        for (const auto& s : v)
            if (s.isString() && !s.asString().empty()) out.push_back(s.asString());
    return out;
}

}  // namespace

void setHaClaimGate(std::function<std::string()> gate) { g_claim_gate = std::move(gate); }

void HaWatchSocket::install() {
    HaWatch::instance().setFrameSink([](const std::string& frame) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_watchers.empty()) return;
        }
        sendAll(frame);
    });
}

void HaWatchSocket::handleNewConnection(const drogon::HttpRequestPtr&, const drogon::WebSocketConnectionPtr& conn) {
    conn->setPingMessage("", std::chrono::seconds(30));   // keeps the link open; never news
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_watchers.insert(conn);
    }
    conn->send(HaWatch::instance().snapshotFrame(), drogon::WebSocketMessageType::Text);
}

void HaWatchSocket::handleNewMessage(const drogon::WebSocketConnectionPtr& conn, std::string&& message,
                                     const drogon::WebSocketMessageType& type) {
    if (type != drogon::WebSocketMessageType::Text) return;
    Json::Value frame;
    Json::CharReaderBuilder b;
    std::string errs;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    if (!r->parse(message.data(), message.data() + message.size(), &frame, &errs) || !frame.isObject()) return;
    const std::string t = frame["t"].asString();
    if (t == "hello") {
        const std::string ha_id = frame["ha_id"].asString();
        if (ha_id.empty()) return;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_ha_of[conn] = ha_id;
        }
        HaWatch::instance().hello(ha_id, frame["version"].asString(), nowSeconds());
    } else if (t == "ping") {
        Json::Value pong(Json::objectValue);
        pong["t"] = "pong";
        pong["seq"] = frame["seq"];
        conn->send(compact(pong), drogon::WebSocketMessageType::Text);
        std::string ha_id;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_ha_of.find(conn);
            if (it != g_ha_of.end()) ha_id = it->second;
        }
        if (!ha_id.empty()) HaWatch::instance().ping(ha_id, nowSeconds(), frame.get("rtt_ms", -1).asInt64());
    }
}

void HaWatchSocket::handleConnectionClosed(const drogon::WebSocketConnectionPtr& conn) {
    std::string ha_id;
    bool another = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_watchers.erase(conn);
        auto it = g_ha_of.find(conn);
        if (it != g_ha_of.end()) {
            ha_id = it->second;
            g_ha_of.erase(it);
            for (const auto& [c, id] : g_ha_of) another |= (id == ha_id);
        }
    }
    // Presence only: the machine stays owned (SDD-090: ownership changes only
    // on an explicit claim or release).
    if (!ha_id.empty() && !another) HaWatch::instance().disconnected(ha_id);
}

void installHaRoutes() {
    drogon::app().registerHandler(
        "/api/ha/owner",
        [](const drogon::HttpRequestPtr&, Callback&& cb) {
            Json::Value body(Json::objectValue);
            body["owners"] = HaWatch::instance().presenceJson(nowSeconds());
            reply(cb, body);
        },
        {drogon::Get});

    drogon::app().registerHandler(
        "/api/ha/owner",
        [](const drogon::HttpRequestPtr& req, Callback&& cb) {
            const auto body = req->getJsonObject();
            if (!body) return reply(cb, error("the body is {\"machines\":[...],\"ha_id\":...,\"name\":...}"), 400);
            const auto machines = stringList((*body)["machines"]);
            const std::string ha_id = (*body)["ha_id"].asString();
            if (machines.empty() || ha_id.empty())
                return reply(cb, error("machines and ha_id are required"), 400);
            if (g_claim_gate) {
                const std::string why = g_claim_gate();
                if (!why.empty()) return reply(cb, error(why), 503);
            }
            std::string other;
            const auto result = HaWatch::instance().claim(machines, ha_id, (*body)["name"].asString(), &other);
            if (result == HaWatch::ClaimResult::OwnedByOther) {
                Json::Value e = error("This machine is already sent to another Home Assistant (" + other +
                                      "). Remove the integration there, or press Send over MQTT again on the CpapDash Devices page.");
                e["owner"] = other;
                return reply(cb, e, 409);
            }
            Json::Value ok(Json::objectValue);
            ok["ok"] = true;
            ok["owners"] = HaWatch::instance().presenceJson(nowSeconds());
            reply(cb, ok);
        },
        {drogon::Put});

    drogon::app().registerHandler(
        "/api/ha/owner",
        [](const drogon::HttpRequestPtr& req, Callback&& cb) {
            const auto body = req->getJsonObject();
            const std::string ha_id = body ? (*body)["ha_id"].asString() : std::string();
            if (ha_id.empty()) return reply(cb, error("ha_id is required"), 400);
            HaWatch::instance().release(ha_id, stringList((*body)["machines"]));
            Json::Value ok(Json::objectValue);
            ok["ok"] = true;
            reply(cb, ok);
        },
        {drogon::Delete});

    // The Devices page's button: gives a machine back to MQTT whoever owns it,
    // for when the integration was removed while this server could not hear it.
    drogon::app().registerHandler(
        "/api/ha/owner/release",
        [](const drogon::HttpRequestPtr& req, Callback&& cb) {
            const auto body = req->getJsonObject();
            const std::string device_id = body ? (*body)["device_id"].asString() : std::string();
            if (device_id.empty()) return reply(cb, error("device_id is required"), 400);
            std::string ha_id;
            for (const auto& o : HaWatch::instance().owners())
                if (o.device_id == device_id) ha_id = o.ha_id;
            if (ha_id.empty()) return reply(cb, error("This machine is not sent through the integration"), 404);
            HaWatch::instance().release(ha_id, {device_id});
            Json::Value ok(Json::objectValue);
            ok["ok"] = true;
            reply(cb, ok);
        },
        {drogon::Post});
}

}  // namespace hms_cpap

#endif  // BUILD_WITH_WEB
