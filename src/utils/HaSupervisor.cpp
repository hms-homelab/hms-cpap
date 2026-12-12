#include "utils/HaSupervisor.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <mutex>

namespace hms_cpap::ha_supervisor {

namespace {
size_t appendBody(char* ptr, size_t size, size_t nmemb, void* userdata) {
    static_cast<std::string*>(userdata)->append(ptr, size * nmemb);
    return size * nmemb;
}

std::optional<std::string> fetchSelfInfo() {
    const char* token = std::getenv("SUPERVISOR_TOKEN");
    if (!token || !*token) return std::nullopt;
    CURL* c = curl_easy_init();
    if (!c) return std::nullopt;
    std::string body;
    const std::string auth = std::string("Authorization: Bearer ") + token;
    curl_slist* headers = curl_slist_append(nullptr, auth.c_str());
    curl_easy_setopt(c, CURLOPT_URL, "http://supervisor/addons/self/info");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, appendBody);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 4L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    const CURLcode rc = curl_easy_perform(c);
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) return std::nullopt;
    return body;
}
}  // namespace

std::optional<int> publishedPortIn(const std::string& info_body,
                                   const std::string& container_port) {
    const auto j = nlohmann::json::parse(info_body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return std::nullopt;
    const auto data = j.find("data");
    if (data == j.end() || !data->is_object()) return std::nullopt;
    const auto net = data->find("network");
    if (net == data->end() || !net->is_object()) return std::nullopt;
    const auto port = net->find(container_port);
    if (port == net->end() || !port->is_number_integer()) return std::nullopt;
    const int p = port->get<int>();
    if (p < 1 || p > 65535) return std::nullopt;
    return p;
}

bool isAddon() {
    const char* token = std::getenv("SUPERVISOR_TOKEN");
    return token && *token;
}

std::optional<int> publishedWebPort(int web_port) {
    static std::mutex mu;
    static bool known = false;
    static std::optional<int> port;
    std::lock_guard<std::mutex> lk(mu);
    if (known) return port;
    const auto body = fetchSelfInfo();
    if (!body) return std::nullopt;  // no answer: ask again next time
    port  = publishedPortIn(*body, std::to_string(web_port) + "/tcp");
    known = true;
    return port;
}

}  // namespace hms_cpap::ha_supervisor
