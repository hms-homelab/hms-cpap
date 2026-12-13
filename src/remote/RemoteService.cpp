#include "remote/RemoteService.h"

#include <curl/curl.h>

#include <filesystem>
#include <iostream>
#include <sstream>

namespace hms_cpap::remote {

namespace {

constexpr const char* kTag = "Remote: ";

Answer err(int status, const std::string& error, const std::string& message) {
    Answer a;
    a.status           = status;
    a.body             = Json::Value(Json::objectValue);
    a.body["error"]    = error;
    a.body["message"]  = message;
    return a;
}

}  // namespace

RemoteService::RemoteService(std::string data_dir, RemoteRelay::LinkFactory factory, std::string install_id,
                             std::string version, Forwarder forward)
    : data_dir_(std::move(data_dir)),
      install_id_(std::move(install_id)),
      phones_((std::filesystem::path(data_dir_) / "remote_phones.json").string()),
      forward_(std::move(forward)) {
    relay_ = std::make_unique<RemoteRelay>(std::move(factory), install_id_, std::move(version), [this] {
        ChannelDeps d;
        d.install_key = installKey();
        d.is_paired   = [this](const Bytes& k) { return phones_.has(k); };
        d.used        = [this](const Bytes& k) { phones_.touch(k, isoNow()); };
        d.forward     = forward_;
        return d;
    });
}

RemoteService::~RemoteService() { relay_->stop(); }

void RemoteService::setListener(std::function<void(const Json::Value&)> l) {
    listener_ = std::move(l);
    relay_->setListener([this] { changed(); });
}

void RemoteService::changed() {
    if (listener_) listener_(get().body);
}

const KeyPair& RemoteService::installKey() {
    std::lock_guard<std::mutex> lk(key_mu_);
    if (!key_) key_ = loadOrCreateInstallKey(data_dir_);
    return *key_;
}

void RemoteService::apply(bool enabled, const std::string& token) {
    if (enabled) installKey();
    relay_->apply({enabled, token});
}

Answer RemoteService::refusedThroughTunnel() {
    return err(403, "pair_at_home", "Pair a phone at home, on the same network as this hms-cpap.");
}

namespace {
size_t keepBody(char* p, size_t s, size_t n, void* out) {
    auto* b = static_cast<std::string*>(out);
    if (b->size() < 4096) b->append(p, s * n);
    return s * n;
}
}  // namespace

bool RemoteService::probeRelay(const std::string& host) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    std::string body;
    const std::string url = "https://" + host + "/v1/status";
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, keepBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    const CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || code != 200) return false;
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream in(body);
    return Json::parseFromStream(b, in, &v, &errs) && v.isObject() &&
           v["service"].isString() && v["service"].asString() == "cpapdash-relay";
}

Answer RemoteService::getForPage() {
    // platform SDD-080 D10: the relay asked when the page asks. Connected
    // already says it answers.
    const bool connected = relay_->status()["state"].asString() == "connected";
    relay_available_ = connected || (probe_ && probe_());
    return get();
}

Answer RemoteService::get() {
    Answer a;
    a.body = relay_->status();
    // platform SDD-080 D10: "This feature is not available yet" when the
    // relay does not answer (as last asked by the page).
    a.body["relay_available"] = relay_available_.load();
    a.body["install_id"] = install_id_;
    a.body["phones"] = Json::Value(Json::arrayValue);
    for (const auto& p : phones_.list()) a.body["phones"].append(p.toJson());
    a.body["pairing"] = Json::Value(Json::arrayValue);
    for (const auto& r : pairings_.waiting(std::chrono::steady_clock::now())) {
        Json::Value v(Json::objectValue);
        v["id"]   = r.id;
        v["name"] = r.name;
        v["code"] = r.code;
        a.body["pairing"].append(v);
    }
    return a;
}

Answer RemoteService::pair(const Json::Value& body, bool through_tunnel) {
    if (through_tunnel) return refusedThroughTunnel();
    if (!body.isObject() || !body["phone_key"].isString())
        return err(400, "bad_request", "phone_key (64 hex characters) is required.");
    const Bytes key = fromHex(body["phone_key"].asString());
    if (key.size() != kKeyLen) return err(400, "bad_request", "phone_key must be 64 hex characters.");
    std::string name = body.get("name", "").isString() ? body.get("name", "").asString() : "";
    if (name.size() > 64) name.resize(64);
    if (name.empty()) name = "Phone";
    const KeyPair& ik = installKey();
    const auto r = pairings_.start(key, name, ik.pub, std::chrono::steady_clock::now());
    std::cout << kTag << "phone " << keyId(key).substr(0, 8) << " asked to pair (code shown on Settings)" << std::endl;
    Answer a;
    a.body["request_id"]  = r.id;
    a.body["install_key"] = toHex(ik.pub);
    a.body["install_id"]  = install_id_;
    a.body["code"]        = r.code;
    a.body["expires_in"]  = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(Pairings::kLifetime).count());
    changed();
    return a;
}

Answer RemoteService::pairState(const std::string& id, bool through_tunnel) {
    if (through_tunnel) return refusedThroughTunnel();
    const auto s = pairings_.state(id, std::chrono::steady_clock::now());
    if (s == Pairings::State::Unknown) return err(404, "not_found", "No such pairing.");
    Answer a;
    a.body["state"] = Pairings::name(s);
    return a;
}

Answer RemoteService::answer(const std::string& id, bool confirm) {
    const auto r = pairings_.answer(id, confirm, std::chrono::steady_clock::now());
    if (!r) return err(404, "not_found", "That pairing is no longer waiting.");
    if (confirm) {
        phones_.add(fromHex(r->phone_key_hex), r->name, isoNow());
        std::cout << kTag << "phone " << keyId(fromHex(r->phone_key_hex)).substr(0, 8) << " paired" << std::endl;
    } else {
        std::cout << kTag << "phone " << keyId(fromHex(r->phone_key_hex)).substr(0, 8) << " declined" << std::endl;
    }
    changed();
    Answer a;
    a.body["state"] = confirm ? "paired" : "declined";
    return a;
}

Answer RemoteService::removePhone(const std::string& id) {
    if (!phones_.remove(id)) return err(404, "not_found", "No paired phone has that id.");
    relay_->closePhone(id);
    std::cout << kTag << "phone " << id.substr(0, 8) << " removed" << std::endl;
    changed();
    Answer a;
    a.body["removed"] = id;
    return a;
}

}  // namespace hms_cpap::remote
