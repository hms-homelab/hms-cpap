#include "controllers/LiveController.h"

#include <memory>
#include <mutex>

#include "services/LiveHub.h"

namespace hms_cpap {

LiveController::LiveController() {
    // The hub's one timer (D4): a comment line, no news. Armed once, when
    // Drogon creates the controller at start.
    static std::once_flag armed;
    std::call_once(armed, [] {
        drogon::app().getLoop()->runEvery(kKeepAliveSeconds,
                                          [] { LiveHub::instance().keepAlive(); });
    });
}

void LiveController::live(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    (void)req;
    auto resp = drogon::HttpResponse::newAsyncStreamResponse(
        [](drogon::ResponseStreamPtr stream) {
            // Shared so the hub's write and close both reach the one stream;
            // the mutex keeps a close from racing a write.
            struct Shared {
                std::mutex mu;
                drogon::ResponseStreamPtr stream;
            };
            auto shared = std::make_shared<Shared>();
            shared->stream = std::move(stream);
            // Tell EventSource how soon to come back after a drop, and open
            // the stream with a first line so proxies pass the headers on.
            {
                std::lock_guard<std::mutex> lk(shared->mu);
                shared->stream->send("retry: 3000\n: open\n\n");
            }
            LiveHub::instance().subscribe(
                [shared](const std::string& text) {
                    std::lock_guard<std::mutex> lk(shared->mu);
                    return shared->stream && shared->stream->send(text);
                },
                [shared] {
                    std::lock_guard<std::mutex> lk(shared->mu);
                    if (shared->stream) {
                        shared->stream->close();
                        shared->stream.reset();
                    }
                });
        },
        /*disableKickoffTimeout=*/true);
    resp->setContentTypeString("text/event-stream");
    resp->addHeader("Cache-Control", "no-cache");
    // nginx and HA ingress buffer responses unless told not to.
    resp->addHeader("X-Accel-Buffering", "no");
    callback(resp);
}

}  // namespace hms_cpap
