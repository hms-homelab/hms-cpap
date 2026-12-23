#include "controllers/CardServeRoutes.h"

#ifdef BUILD_WITH_WEB

#include "remote/Channel.h"
#include "services/CardTree.h"
#include "utils/AppConfig.h"

#include <drogon/drogon.h>
#include <json/json.h>

#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

namespace hms_cpap {

namespace {

namespace cardtree = hms_cpap::cardtree;
namespace fs = std::filesystem;

using Callback = std::function<void(const drogon::HttpResponsePtr&)>;

drogon::HttpResponsePtr notFound() {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k404NotFound);
    resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
    resp->setBody("Not Found");
    return resp;
}

/// The routes answer only when the switch is on, and never to a request that
/// came through the paired-phone relay (SDD-104 D3).
bool refused(const drogon::HttpRequestPtr& req, const CardServe& s) {
    return !s.enabled() || remote::cameThroughTunnel(req->getHeader("X-Hms-Remote"));
}

drogon::HttpResponsePtr listingPage(const std::string& page) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k200OK);
    resp->setContentTypeCode(drogon::CT_TEXT_HTML);
    resp->setBody(page);
    return resp;
}

void handleDir(const drogon::HttpRequestPtr& req, Callback&& cb, const CardServe& s) {
    if (refused(req, s)) return cb(notFound());
    const auto card = cardtree::dirParameter(req->getParameter("dir"));
    if (!card) return cb(notFound());
    const std::string root = s.root();
    const auto hit = cardtree::lookup(root, *card);
    switch (hit.kind) {
        case cardtree::Found::Refused:
            return cb(notFound());
        case cardtree::Found::Missing:   // a folder the card does not hold: the card's empty page
            return cb(listingPage(cardtree::renderPage({})));
        case cardtree::Found::Yes:
            break;
    }
    if (!hit.is_dir) return cb(notFound());
    const auto rows = cardtree::listFolder(root, hit.path, *card, !card->empty());
    cb(listingPage(cardtree::renderPage(rows)));
}

void handleDownload(const drogon::HttpRequestPtr& req, Callback&& cb, const CardServe& s) {
    if (refused(req, s)) return cb(notFound());
    const auto hit = cardtree::lookup(s.root(), req->getParameter("file"));
    if (hit.kind != cardtree::Found::Yes || hit.is_dir) return cb(notFound());

    std::error_code ec;
    const uint64_t size = fs::file_size(hit.path, ec);
    if (ec) return cb(notFound());
    const cardtree::Span span = cardtree::planSpan(size, req->getHeader("Range"));
    const std::string path = hit.path.string();
    const std::string octet = "application/octet-stream";

    drogon::HttpResponsePtr resp;
    if (span.status == 416) {
        resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k416RequestedRangeNotSatisfiable);
        resp->addHeader("Content-Range", "bytes */" + std::to_string(size));
    } else if (size == 0) {
        resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k200OK);
        resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, octet);
        resp->addHeader("Content-Length", "0");
    } else if (span.ranged) {
        // Streamed from disk: Drogon sends the span. A span from byte 0 that
        // is the whole file would come back as a 200, so the 206 and the
        // Content-Range are set here, whatever the span.
        resp = drogon::HttpResponse::newFileResponse(path, span.first, span.length, false, "",
                                                     drogon::CT_CUSTOM, octet);
        resp->setStatusCode(drogon::k206PartialContent);
        resp->removeHeader("Content-Range");
        resp->addHeader("Content-Range", "bytes " + std::to_string(span.first) + "-" +
                                             std::to_string(span.first + span.length - 1) + "/" +
                                             std::to_string(size));
    } else {
        resp = drogon::HttpResponse::newFileResponse(path, "", drogon::CT_CUSTOM, octet);
    }
    resp->addHeader("Accept-Ranges", "bytes");
    cb(resp);
}

void handleStatus(const drogon::HttpRequestPtr& req, Callback&& cb, const CardServe& s) {
    if (refused(req, s)) return cb(notFound());
    Json::Value v(Json::objectValue);
    v["serial"] = s.serial();
    v["fw"] = s.version;
    v["mode"] = "hms-cpap";
    cb(drogon::HttpResponse::newHttpJsonResponse(v));
}

}  // namespace

void installCardServeRoutes(CardServe serve) {
    auto& app = drogon::app();
    app.registerHandler(
        "/dir",
        [serve](const drogon::HttpRequestPtr& req, Callback&& cb) { handleDir(req, std::move(cb), serve); },
        {drogon::Get});
    app.registerHandler(
        "/download",
        [serve](const drogon::HttpRequestPtr& req, Callback&& cb) { handleDownload(req, std::move(cb), serve); },
        {drogon::Get});
    app.registerHandler(
        "/api/status",
        [serve](const drogon::HttpRequestPtr& req, Callback&& cb) { handleStatus(req, std::move(cb), serve); },
        {drogon::Get});
}

void applyCardServeSetting(const Json::Value& body, AppConfig& config) {
    if (!body.isMember("serve_cards") || !body["serve_cards"].isMember("enabled")) return;
    config.serve_cards.enabled = body["serve_cards"]["enabled"].asBool();
}

}  // namespace hms_cpap

#else

namespace hms_cpap {

void installCardServeRoutes(CardServe) {}

}  // namespace hms_cpap

#endif
