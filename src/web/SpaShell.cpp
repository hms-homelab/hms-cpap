#include "web/SpaShell.h"

#include <json/json.h>

namespace hms_cpap::spa {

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
