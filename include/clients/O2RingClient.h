#pragma once

#include "clients/IO2RingClient.h"
#include <functional>
#include <string>
#include <vector>
#include <cstdint>
#include <mutex>
#include <curl/curl.h>
#include <nlohmann/json_fwd.hpp>
#include "utils/FailureLogThrottle.h"

namespace hms_cpap {

/**
 * O2RingClient - HTTP client for O2 Ring mule ESP32-C3
 *
 * Mule API:
 *   Status:   GET /o2ring/status  -> JSON {"connected":true,"model":"1652",...}
 *   List:     GET /o2ring/files   -> JSON {"files":["20260412065307.vld",...],"battery":74}
 *   Download: GET /o2ring/files?name=X -> raw binary .vld (application/octet-stream)
 *   Clock:    POST /o2ring/clock {"utc":<epoch s>,"offset_min":<east of UTC>}
 *             -> JSON {"o2_clock":{...,"before":"..."}} or {"o2_clock":{"error":"recording"}}
 *
 * A mule that can set the ring's clock says what it reads in the file list:
 *   "clock":{"local":"2026-12-28T07:15:02","set":true,"recording":false,
 *            "read_at":"2026-12-28T12:15:01Z","model":"...","firmware":"..."}
 * One that does not is never sent the order.
 */
class O2RingClient : public IO2RingClient {
public:
    explicit O2RingClient(const std::string& base_url);
    ~O2RingClient();

    O2RingClient(const O2RingClient&) = delete;
    O2RingClient& operator=(const O2RingClient&) = delete;

    /**
     * Check if O2 Ring is connected to the mule.
     * @return true if mule reports connected=true
     */
    bool isConnected() override;

    /**
     * List available .vld files on the O2 Ring.
     * @return filenames (e.g. "20260412065307.vld")
     */
    std::vector<std::string> listFiles() override;

    /**
     * Download a .vld file as raw bytes.
     * @param filename e.g. "20260412065307.vld"
     * @return file contents, empty on failure
     */
    std::vector<uint8_t> downloadFile(const std::string& filename) override;

    LiveReading getLive() override;

    /**
     * Get battery level from last status/list call.
     * @return 0-100 percent, or -1 if unknown
     */
    int getBattery() const override { return cached_battery_; }

    std::string getBaseURL() const { return base_url_; }

    /// `wall_now`: the Ring clock's time now, as seconds since 1970 read as a
    /// wall time. `zone_chosen`: whether that setting names a time zone.
    /// `correct` false (Settings, o2ring.set_clock): the clock is read and
    /// shown, never set. Without a wall_now it is never set either.
    void setClockSource(std::function<long long()> wall_now, std::function<bool()> zone_chosen,
                        bool correct) {
        wall_now_      = std::move(wall_now);
        zone_chosen_   = std::move(zone_chosen);
        correct_clock_ = correct;
    }
    long long clockOffUncorrected() const override;
    bool clockCorrectionOwed() const override;
    ClockFacts clockFacts() const override;
    /// Sends the correction the last file list asked for, once. The mule
    /// refuses while the ring records; the next list decides again.
    void checkClock() override;

protected:
    /// Called for each piece of a reply body before it is kept. Does nothing;
    /// a test overrides it to throw, which is what a failed append looks like
    /// (#135: a std::bad_alloc inside the write callback).
    virtual void onBodyChunk(size_t /*bytes*/) {}

private:
    /// Where a reply body goes: one of the two, and the client for onBodyChunk.
    struct WriteTarget {
        O2RingClient* self = nullptr;
        std::string* text = nullptr;
        std::vector<uint8_t>* bytes = nullptr;
    };

    /// A fresh handle after a failed request, so no failure sticks to the
    /// handle. Called with curl_mtx_ held.
    void renewHandle();

    CURL* curl_;
    // The one handle, one request at a time. The collect endpoint downloads on
    // a web thread while the collection cycle polls /o2ring/live; a poll that
    // set the handle's options mid-download sent the file's bytes into its own
    // buffer, and the exception that threw out of curl's callback left the
    // handle answering "Failed initialization" to every request after.
    std::mutex curl_mtx_;
    // Collapses repeated identical HTTP failures (offline device) into one
    // line plus periodic summaries, instead of one error per poll cycle.
    FailureLogThrottle http_fail_log_;
    std::string base_url_;
    int cached_battery_ = -1;

    // A full night does not fit in 60s. Measured on the bench 2026-08-25 against
    // a real O2Ring through the mule: ~620 B/s of streaming once connected, plus
    // ~15s of connect + service discovery + FILE_OPEN before the first byte. A
    // 3885-byte file took 22s end to end; Lee's real overnight .vld is 37,995
    // bytes, which lands around 75-80s and would have been abandoned mid-transfer.
    static constexpr long DOWNLOAD_TIMEOUT  = 300L;
    static constexpr long CONNECTION_TIMEOUT = 5L;

    static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp);
    static size_t WriteBinaryCallback(void* contents, size_t size, size_t nmemb, void* userp);

    /** Fetch string response from URL; with a body, POST it as JSON. */
    std::string httpGet(const std::string& url) { return httpText(url, nullptr); }
    std::string httpText(const std::string& url, const std::string* post_json);

    std::function<long long()> wall_now_;
    std::function<bool()>      zone_chosen_;
    bool                       correct_clock_ = false;

    /// Reads a "clock" (or "o2_clock") object into clock_. clock_mtx_ held.
    /// Returns whether the ring says it is recording, or does not say.
    bool readClock(const nlohmann::json& clock);
    /// The file list's "clock": kept, and whether a correction is owed.
    void noteClock(const nlohmann::json& clock);

    mutable std::mutex clock_mtx_;   // the web thread reads these
    ClockFacts clock_;
    bool       clock_owed_ = false;
    long long  clock_left_ = 0;      // clockOffUncorrected()
};

} // namespace hms_cpap
