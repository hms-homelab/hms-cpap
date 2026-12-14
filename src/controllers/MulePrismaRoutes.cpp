#ifdef BUILD_WITH_WEB
#include "controllers/MulePrismaRoutes.h"

#include <drogon/HttpAppFramework.h>

namespace hms_cpap::mule {

void installPrismaRoutes(MulePrisma* prisma) {
    if (!prisma) return;

    drogon::app().registerHandler(
        "/api/mule/{serial}/prisma/read",
        [prisma](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                 const std::string& serial) {
            CommandAnswer a;
            if (!validSerial(serial)) {
                a.status = 400;
                a.body["ok"] = false;
                a.body["error"] = "not a unit serial";
            } else {
                // The person's own act ("Read now"), for after the night.
                a = prisma->readNow(serial);
            }
            auto resp = drogon::HttpResponse::newHttpJsonResponse(a.body);
            resp->setStatusCode(static_cast<drogon::HttpStatusCode>(a.status == 200 ? 202 : a.status));
            cb(resp);
        },
        {drogon::Post});
}

}  // namespace hms_cpap::mule

#endif  // BUILD_WITH_WEB
