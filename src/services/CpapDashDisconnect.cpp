#include "services/CpapDashDisconnect.h"

#include <curl/curl.h>

#include <iostream>
#include <sstream>

namespace hms_cpap {

namespace {

constexpr const char* kUnlinkPath = "/ingest/v1/hms/unlink";

Json::Value object() { return Json::Value(Json::objectValue); }

Json::Value errorBody(const std::string& error) {
    Json::Value v = object();
    v["error"] = error;
    return v;
}

size_t keepBody(char* p, size_t s, size_t n, void* out) {
    auto* b = static_cast<std::string*>(out);
    if (b->size() < 4096) b->append(p, s * n);
    return s * n;
}

// The default transport: one POST over libcurl, certificates checked, no
// redirects followed (a redirect from the cloud is not an answer to this call).
CpapDashDisconnect::Reply curlPost(const CpapDashDisconnect::Request& q) {
    CpapDashDisconnect::Reply out;
    CURL* c = curl_easy_init();
    if (!c) {
        out.reason = "libcurl could not start";
        return out;
    }
    struct curl_slist* h = nullptr;
    for (const auto& [k, v] : q.headers) h = curl_slist_append(h, (k + ": " + v).c_str());
    const long ms = static_cast<long>(q.timeout.count());
    curl_easy_setopt(c, CURLOPT_URL, q.url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, q.body.c_str());
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, static_cast<long>(q.body.size()));
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, ms);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, ms);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, keepBody);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out.body);
    const CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_OK) {
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        out.status = static_cast<int>(code);
    } else {
        out.status = 0;
        out.body.clear();
        out.reason = curl_easy_strerror(rc);
    }
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    return out;
}

}  // namespace

CpapDashDisconnect::CpapDashDisconnect(CpapDashEndpoint ep, std::string install_id, std::string version,
                                       Hooks hooks, Transport transport, std::chrono::milliseconds timeout)
    : ep_(std::move(ep)),
      install_id_(std::move(install_id)),
      version_(std::move(version)),
      hooks_(std::move(hooks)),
      transport_(transport ? std::move(transport) : Transport(curlPost)),
      timeout_(timeout) {}

CpapDashDisconnect::Request CpapDashDisconnect::makeRequest(const std::string& token) const {
    Request q;
    q.url = std::string(ep_.tls ? "https://" : "http://") + ep_.host + ":" + std::to_string(ep_.port) +
            kUnlinkPath;
    q.headers.emplace_back("Authorization", "Bearer " + token);
    if (!install_id_.empty()) q.headers.emplace_back("X-Hms-Install", install_id_);
    q.headers.emplace_back("User-Agent", "hms-cpap/" + version_);
    q.headers.emplace_back("Content-Type", "application/json");
    for (const auto& kv : ep_.headers) q.headers.push_back(kv);
    q.body    = "{}";
    q.timeout = timeout_;
    return q;
}

CpapDashDisconnect::Outcome CpapDashDisconnect::classify(const Reply& r) {
    Outcome o;
    if (r.status == 0) {
        o.unreachable = true;
        o.reason      = r.reason.empty() ? "no answer" : r.reason;
        return o;
    }
    o.status = r.status;
    if (r.status == 200) {
        // "unlinked": false means the account did not hold this install (it
        // was already unlinked). Anything else on a 200 is a success too.
        o.done  = true;
        o.cloud = "unlinked";
        Json::Value v;
        Json::CharReaderBuilder b;
        std::string errs;
        std::istringstream in(r.body);
        if (Json::parseFromStream(b, in, &v, &errs) && v.isObject() && v["unlinked"].isBool() &&
            !v["unlinked"].asBool())
            o.cloud = "not_linked";
        return o;
    }
    if (r.status == 401) {
        o.done  = true;
        o.cloud = "token_unknown";
        return o;
    }
    if (r.status == 404) {
        o.done  = true;
        o.cloud = "not_found";
        return o;
    }
    o.reason = "HTTP " + std::to_string(r.status);
    return o;
}

CpapDashDisconnect::Answer CpapDashDisconnect::finish(const Done& d, int save_attempts) {
    bool saved = false;
    for (int i = 0; i < save_attempts && !saved; ++i) saved = hooks_.persist();
    // Said to the open tabs either way: their copy of the switch is stale now.
    if (hooks_.announce) hooks_.announce();

    Answer a;
    if (!saved) {
        save_pending_ = true;
        pending_      = d;
        std::cout << "CpapDash: unlinked (cloud " << d.http_status << ", " << d.cloud
                  << "), but the setting could not be saved; press Disconnect again to save it" << std::endl;
        a.status        = 500;
        a.body          = errorBody("save_failed");
        a.body["cloud"] = d.cloud;
        return a;
    }
    save_pending_ = false;
    std::cout << "CpapDash: disconnected (cloud " << d.http_status << ", " << d.cloud << ")" << std::endl;
    a.status        = 200;
    a.body          = object();
    a.body["state"] = "disconnected";
    a.body["cloud"] = d.cloud;
    return a;
}

CpapDashDisconnect::Answer CpapDashDisconnect::disconnect(bool through_tunnel) {
    // SDD-105 Q2: a paired phone's tunnel never disconnects the install.
    if (through_tunnel) {
        Answer a;
        a.status = 403;
        a.body   = errorBody("disconnect_at_home");
        return a;
    }
    std::unique_lock<std::mutex> run(run_mu_, std::try_to_lock);
    if (!run.owns_lock()) {
        Answer a;
        a.status = 409;
        a.body   = errorBody("busy");
        return a;
    }

    // Step 6: the cloud has already unlinked this install; only the save is
    // retried, and the cloud is not called again.
    // A token set since then means the install was linked again: the pending
    // save would store that token and answer "disconnected" while it is linked,
    // so it is dropped and this press runs in full for the new token.
    if (save_pending_) {
        if (hooks_.load().token.empty()) return finish(pending_, 1);
        save_pending_ = false;
        std::cout << "CpapDash: a new token was set since the unsaved disconnect; disconnecting it in full"
                  << std::endl;
    }

    const Settings original = hooks_.load();
    if (original.token.empty()) {
        Answer a;
        a.status = 409;
        a.body   = errorBody("no_token");
        return a;
    }

    // Step 2: nothing that dials may run until the cloud has answered. The
    // stream is paused rather than switched off: flipping its switch would
    // clear its index and send the whole card again after a "not done".
    Settings quiet    = original;
    quiet.remote      = false;
    if (hooks_.pause_stream) hooks_.pause_stream(true);
    hooks_.apply(quiet);

    // Step 3.
    const Outcome o = classify(transport_(makeRequest(original.token)));

    // Step 4: not done. Nothing was changed, so the services go back as the
    // config says, and the stream carries on with its index intact.
    if (!o.done) {
        hooks_.apply(original);
        if (hooks_.pause_stream) hooks_.pause_stream(false);
        std::cout << "CpapDash: disconnect not done (" << o.reason << "); nothing changed" << std::endl;
        Answer a;
        a.status = 502;
        if (o.unreachable) {
            a.body           = errorBody("unreachable");
            a.body["reason"] = o.reason;
        } else {
            a.body                = errorBody("cloud_refused");
            a.body["http_status"] = o.status;
        }
        return a;
    }

    // Step 5: done. The config is cleared first, so the services are applied
    // from it and stay cleared even when the save fails.
    Settings cleared   = original;
    cleared.token.clear();
    cleared.stream  = false;
    cleared.enabled = false;
    cleared.remote  = false;
    hooks_.store(cleared);
    hooks_.apply(cleared);
    // The switch is off now, so lifting the pause dials nothing.
    if (hooks_.pause_stream) hooks_.pause_stream(false);
    return finish(Done{o.status, o.cloud}, 2);
}

}  // namespace hms_cpap
