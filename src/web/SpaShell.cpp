#include "web/SpaShell.h"

#include <drogon/drogon.h>
#include <json/json.h>

namespace hms_cpap::spa {

bool isServerPath(const std::string& path) {
    // SDD-080: /health/details is a server route too. SDD-104: the card routes.
    return path.rfind("/api/", 0) == 0 || path == "/health" || path == "/health/details" ||
           path == "/dir" || path == "/download";
}

void installShellFallback(std::function<drogon::HttpResponsePtr(const drogon::HttpRequestPtr&)> serve_index,
                          int web_port) {
    drogon::app().registerPreRoutingAdvice(
        [serve_index = std::move(serve_index), web_port](const drogon::HttpRequestPtr& req,
                                                         drogon::AdviceCallback&& stop,
                                                         drogon::AdviceChainCallback&& carry_on) {
            if (req->getLocalAddr().toPort() != web_port) {
                carry_on();
                return;
            }
            const std::string path = req->path();
            const size_t slash = path.find_last_of('/');
            const bool has_extension =
                path.find_last_of('.') != std::string::npos && path.find_last_of('.') > slash;
            if (isServerPath(path) || has_extension) {
                carry_on();
                return;
            }
            if (auto resp = serve_index(req)) {
                stop(resp);
                return;
            }
            carry_on();
        });
}

drogon::HttpResponsePtr shellResponse(std::string html) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setContentTypeCode(drogon::CT_TEXT_HTML);
    resp->addHeader("Cache-Control", kShellCacheControl);
    resp->setBody(std::move(html));
    return resp;
}

drogon::HttpResponsePtr errorResponse(drogon::HttpStatusCode code) {
    Json::Value err;
    err["error"] = static_cast<int>(code);
    auto resp = drogon::HttpResponse::newHttpJsonResponse(err);
    resp->setStatusCode(code);
    return resp;
}

} // namespace hms_cpap::spa
