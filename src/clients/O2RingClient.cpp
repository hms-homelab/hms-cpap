#include "clients/O2RingClient.h"
#include "clients/OxyIIProtocol.h"   // epochOf
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <nlohmann/json.hpp>

namespace hms_cpap {

O2RingClient::O2RingClient(const std::string& base_url)
    : curl_(curl_easy_init()),
      base_url_(base_url) {
    if (!curl_) {
        throw std::runtime_error("Failed to initialize CURL");
    }
}

O2RingClient::~O2RingClient() {
    if (curl_) {
        curl_easy_cleanup(curl_);
    }
}

// No exception may leave a callback: it would unwind through curl's C frames
// and leave the handle mid-transfer. A short count makes curl end the transfer
// with a write error instead, and a failed request then gets a fresh handle
// (renewHandle), so whatever a failure left behind does not reach the next one.
size_t O2RingClient::WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total_size = size * nmemb;
    try {
        auto* target = static_cast<WriteTarget*>(userp);
        target->self->onBodyChunk(total_size);
        target->text->append(static_cast<char*>(contents), total_size);
    } catch (...) {
        return 0;
    }
    return total_size;
}

size_t O2RingClient::WriteBinaryCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total_size = size * nmemb;
    try {
        auto* target = static_cast<WriteTarget*>(userp);
        target->self->onBodyChunk(total_size);
        auto* bytes = static_cast<uint8_t*>(contents);
        target->bytes->insert(target->bytes->end(), bytes, bytes + total_size);
    } catch (...) {
        return 0;
    }
    return total_size;
}

void O2RingClient::renewHandle() {
    if (curl_) curl_easy_cleanup(curl_);
    curl_ = curl_easy_init();
}

std::string O2RingClient::httpText(const std::string& url, const std::string* post_json) {
    const std::string method = post_json ? "POST" : "GET";
    std::string response;
    std::lock_guard<std::mutex> lk(curl_mtx_);
    if (!curl_) renewHandle();
    if (!curl_) throw std::runtime_error("HTTP " + method + " failed (" + url + "): no curl handle");
    WriteTarget target{this, &response, nullptr};

    // The handle is reused, so what a POST sets is taken back after it.
    struct PostOptions {
        CURL*& curl;
        curl_slist* headers = nullptr;
        ~PostOptions() {
            if (!headers) return;
            if (curl) {
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, nullptr);
                curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
            }
            curl_slist_free_all(headers);
        }
    } post{curl_};
    if (post_json) {
        post.headers = curl_slist_append(nullptr, "Content-Type: application/json");
        curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, post.headers);
        curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE, static_cast<long>(post_json->size()));
        curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, post_json->c_str());
    }

    curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &target);
    curl_easy_setopt(curl_, CURLOPT_TIMEOUT, DOWNLOAD_TIMEOUT);
    curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT, CONNECTION_TIMEOUT);
    curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, 0L);

    CURLcode res;
    try {
        res = curl_easy_perform(curl_);
    } catch (...) {
        renewHandle();
        throw;
    }
    if (res != CURLE_OK) {
        renewHandle();
        std::string error = "HTTP " + method + " failed (" + url + "): " + curl_easy_strerror(res);
        // An offline device fails every poll cycle; log the first one, then
        // summarise instead of repeating the same line thousands of times.
        auto decision = http_fail_log_.onFailure(error);
        if (decision.log) std::cerr << decision.message << std::endl;
        throw std::runtime_error(error);
    }

    if (auto recovered = http_fail_log_.onSuccess(); recovered.log)
        std::cerr << "O2Ring " << recovered.message << std::endl;

    return response;
}

bool O2RingClient::isConnected() {
    try {
        std::string url = base_url_ + "/o2ring/status";
        std::string response = httpGet(url);

        auto json = nlohmann::json::parse(response);
        if (json.contains("battery") && json["battery"].is_number()) {
            cached_battery_ = json["battery"].get<int>();
        }
        return json.value("connected", false);

    } catch (const std::exception& e) {
        std::cerr << "O2Ring: Status check failed: " << e.what() << std::endl;
        return false;
    }
}

std::vector<std::string> O2RingClient::listFiles() {
    std::vector<std::string> files;

    try {
        std::string url = base_url_ + "/o2ring/files";
        std::string response = httpGet(url);

        auto json = nlohmann::json::parse(response);

        if (json.contains("battery") && json["battery"].is_number()) {
            cached_battery_ = json["battery"].get<int>();
        }

        if (json.contains("files") && json["files"].is_array()) {
            for (const auto& f : json["files"]) {
                if (f.is_string()) {
                    files.push_back(f.get<std::string>());
                }
            }
        }

        if (json.contains("clock") && json["clock"].is_object()) noteClock(json["clock"]);

    } catch (const std::exception& e) {
        std::cerr << "O2Ring: List files failed: " << e.what() << std::endl;
    }

    return files;
}

// ── the ring's clock, read and set through the mule ─────────────────────────

namespace {

std::string textOf(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/// "YYYY-MM-DDTHH:MM:SS", with a Z or without, as seconds since 1970 read as
/// written. nullopt for a date that is none: a ring never set reports zeros.
std::optional<long long> secondsOf(const std::string& s) {
    unsigned y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    int n = 0;
    if (std::sscanf(s.c_str(), "%4u-%2u-%2uT%2u:%2u:%2u%n", &y, &mo, &d, &h, &mi, &sec, &n) != 6)
        return std::nullopt;
    const std::string rest = s.substr(static_cast<size_t>(n));
    if ((!rest.empty() && rest != "Z") || y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
        h > 23 || mi > 59 || sec > 59)
        return std::nullopt;
    oxyii::DateTime t;
    t.year   = static_cast<uint16_t>(y);
    t.month  = static_cast<uint8_t>(mo);
    t.day    = static_cast<uint8_t>(d);
    t.hour   = static_cast<uint8_t>(h);
    t.minute = static_cast<uint8_t>(mi);
    t.second = static_cast<uint8_t>(sec);
    return static_cast<long long>(oxyii::epochOf(t));
}

std::string aheadText(long long ahead) {
    return std::to_string(std::llabs(ahead)) + " s " + (ahead < 0 ? "behind" : "ahead");
}

}  // namespace

bool O2RingClient::readClock(const nlohmann::json& clock) {
    const long long now = static_cast<long long>(std::time(nullptr));
    const std::string local = textOf(clock, "local");
    const auto ring = secondsOf(local);
    const auto said_set = clock.find("set");
    const bool says_unset = said_set != clock.end() && said_set->is_boolean() && !said_set->get<bool>();
    if (const auto m = textOf(clock, "model"); !m.empty()) clock_.model = m;
    if (const auto f = textOf(clock, "firmware"); !f.empty()) clock_.firmware = f;
    // A mule with no time of its own leaves read_at out: it was just now.
    clock_.read_at = secondsOf(textOf(clock, "read_at")).value_or(now);
    clock_.set     = ring && !says_unset;
    clock_.time    = clock_.set ? local : std::string();
    clock_.ahead_s.reset();
    if (clock_.set && wall_now_) clock_.ahead_s = *ring - (wall_now_() - (now - clock_.read_at));
    const auto rec = clock.find("recording");
    return rec == clock.end() || !rec->is_boolean() || rec->get<bool>();
}

void O2RingClient::noteClock(const nlohmann::json& clock) {
    std::lock_guard<std::mutex> lk(clock_mtx_);
    const bool recording = readClock(clock);
    clock_owed_ = false;
    clock_left_ = 0;

    std::string line = "O2Ring: the ring's clock ";
    if (!clock_.set) line += "is not set";
    else line += "reads " + clock_.time + (clock_.ahead_s ? ", " + aheadText(*clock_.ahead_s) : "");
    const bool wrong = wall_now_ && (!clock_.set || std::llabs(*clock_.ahead_s) > kClockToleranceS);
    if (wrong) {
        // A ring that was never set is on no other zone.
        if (clock_.set && std::llabs(*clock_.ahead_s) > kDefaultZoneLimitS &&
            !(zone_chosen_ && zone_chosen_())) {
            clock_left_ = correct_clock_ ? -*clock_.ahead_s : 0;
            line += ", which may be another time zone; choose a time zone under Ring clock on "
                    "the Devices page to have it set";
        } else if (!correct_clock_) {
            line += "; left alone, as Settings ask";
        } else if (recording) {
            line += "; not set while it is recording";
        } else {
            clock_owed_ = true;
            line += "; it is set once its recordings are in";
        }
    }
    std::cout << line << std::endl;
}

void O2RingClient::checkClock() {
    {
        std::lock_guard<std::mutex> lk(clock_mtx_);
        if (!clock_owed_ || !wall_now_) return;
        clock_owed_ = false;   // once: the next list decides again
    }
    const long long now = static_cast<long long>(std::time(nullptr));
    const long long offset_s = wall_now_() - now;
    // The two readings can fall either side of a second.
    const long long offset_min = (offset_s + (offset_s < 0 ? -30 : 30)) / 60;
    const std::string body = nlohmann::json{{"utc", now}, {"offset_min", offset_min}}.dump();

    std::string error;
    nlohmann::json clock;
    try {
        const auto json = nlohmann::json::parse(httpText(base_url_ + "/o2ring/clock", &body));
        if (json.contains("o2_clock") && json["o2_clock"].is_object()) clock = json["o2_clock"];
        error = clock.is_object() ? textOf(clock, "error") : textOf(json, "error");
    } catch (const std::exception&) {
        // Said below, as any other refusal.
    }
    // Without the clock read back there is no knowing that it was set.
    if (error.empty() && (!clock.is_object() || !secondsOf(textOf(clock, "local")))) error = "no reply";

    std::lock_guard<std::mutex> lk(clock_mtx_);
    if (!error.empty()) {
        clock_.last_refused_at = now;
        clock_.last_refused    = error;
        std::cerr << "O2Ring: the ring's clock was not set: " << error << std::endl;
        return;
    }
    clock_.last_set_before = textOf(clock, "before");
    if (clock_.last_set_before.empty()) clock_.last_set_before = clock_.time;
    readClock(clock);
    clock_.last_set_at    = now;
    clock_.last_set_after = clock_.time;
    std::cout << "O2Ring: the ring's clock was set, from "
              << (clock_.last_set_before.empty() ? "not set" : clock_.last_set_before) << " to "
              << clock_.last_set_after << std::endl;
}

long long O2RingClient::clockOffUncorrected() const {
    std::lock_guard<std::mutex> lk(clock_mtx_);
    return clock_left_;
}

bool O2RingClient::clockCorrectionOwed() const {
    std::lock_guard<std::mutex> lk(clock_mtx_);
    return clock_owed_;
}

IO2RingClient::ClockFacts O2RingClient::clockFacts() const {
    std::lock_guard<std::mutex> lk(clock_mtx_);
    return clock_;
}

std::vector<uint8_t> O2RingClient::downloadFile(const std::string& filename) {
    std::vector<uint8_t> data;
    std::lock_guard<std::mutex> lk(curl_mtx_);

    try {
        if (!curl_) renewHandle();
        if (!curl_) {
            std::cerr << "O2Ring: Download failed (" << filename << "): no curl handle" << std::endl;
            return data;
        }
        // URL-encode the filename parameter
        char* encoded = curl_easy_escape(curl_, filename.c_str(),
                                          static_cast<int>(filename.size()));
        std::string url = base_url_ + "/o2ring/files?name=" + std::string(encoded ? encoded : "");
        curl_free(encoded);

        WriteTarget target{this, nullptr, &data};
        curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, WriteBinaryCallback);
        curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &target);
        curl_easy_setopt(curl_, CURLOPT_TIMEOUT, DOWNLOAD_TIMEOUT);
        curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT, CONNECTION_TIMEOUT);
        curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, 0L);

        CURLcode res = curl_easy_perform(curl_);
        if (res != CURLE_OK) {
            renewHandle();
            std::cerr << "O2Ring: Download failed (" << filename << "): "
                      << curl_easy_strerror(res) << std::endl;
            data.clear();
            return data;
        }

        long http_code = 0;
        curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &http_code);
        if (http_code != 200) {
            std::cerr << "O2Ring: HTTP " << http_code << " for " << filename << std::endl;
            data.clear();
            return data;
        }

        if (data.empty()) {
            std::cerr << "O2Ring: Empty file " << filename << std::endl;
            return data;
        }

        std::cout << "O2Ring: " << filename << " -> " << data.size() << " bytes" << std::endl;

    } catch (const std::exception& e) {
        renewHandle();
        std::cerr << "O2Ring: Download error (" << filename << "): " << e.what() << std::endl;
        data.clear();
    }

    return data;
}

O2RingClient::LiveReading O2RingClient::getLive() {
    LiveReading reading;

    try {
        std::string url = base_url_ + "/o2ring/live";
        std::string response = httpGet(url);
        if (response.empty()) return reading;

        auto json = nlohmann::json::parse(response);
        reading.spo2 = json.value("spo2", 0);
        reading.hr = json.value("hr", 0);
        reading.motion = json.value("motion", 0);
        reading.vibration = json.value("vibration", 0);
        reading.active = json.value("active", false);
        reading.valid = reading.active && reading.spo2 > 0 && reading.hr > 0;

    } catch (const std::exception&) {
        // Deliberately silent: httpGet() already reported this failure through
        // the throttle. Re-logging here doubled every offline-device error.
    }

    return reading;
}

} // namespace hms_cpap
