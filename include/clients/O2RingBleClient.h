#pragma once

#include <atomic>
#include <functional>
#include "clients/IO2RingClient.h"
#include "clients/ble/BleTransport.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap {

namespace oxyii { struct DateTime; }

/**
 * O2RingBleClient: the ring read directly over the host's Bluetooth.
 *
 * Same interface as O2RingClient (HTTP) but connects directly to the O2 Ring
 * through a ble::ITransport (BlueZ, CoreBluetooth or WinRT, by OS). The test
 * binary drives it with a fake transport.
 *
 * Speaks two protocols, chosen when the scan matches the ring: the original
 * O2Ring family's 0xAA protocol, and the O2Ring-S's "OxyII" (OxyIIProtocol.h),
 * whose files are named "<YYYYMMDDhhmmss>.o2s", in plaintext or in the
 * encrypted session newer O2Ring-S firmware opens (SDD-057).
 */
class O2RingBleClient : public IO2RingClient {
public:
    /// The ring clock's wall time now, as seconds since 1970 read as a wall
    /// time (the label form). With one, a connection, and
    /// checkClock(), set an O2Ring-S whose clock is off by more than
    /// kClockToleranceS to it, unless the ring is measuring (a recording is not
    /// given a jump in time); without one the ring's clock is never written.
    ///
    /// The ring reports no zone. Unless `zone_chosen` says the Ring clock
    /// setting names a time zone, only a difference up to kDefaultZoneLimitS is
    /// set: a larger one may be a ring on another zone, or one that has moved
    /// for daylight saving.
    using WallNowFn = std::function<long long()>;
    void setWallNow(WallNowFn fn, std::function<bool()> zone_chosen = nullptr) {
        wall_now_ = std::move(fn);
        zone_chosen_ = std::move(zone_chosen);
    }
    long long clockOffUncorrected() const override { return clock_off_; }
    void checkClock() override;
    ClockFacts clockFacts() const override {
        std::lock_guard<std::mutex> lk(clock_facts_mtx_);
        return clock_facts_;
    }

    /// `transport`: the host's when null; a test passes a fake.
    explicit O2RingBleClient(std::shared_ptr<ble::ITransport> transport = nullptr);
    ~O2RingBleClient() override;

    bool isConnected() override;
    std::vector<std::string> listFiles() override;
    std::vector<uint8_t> downloadFile(const std::string& filename) override;
    LiveReading getLive() override;
    int getBattery() const override { return cached_battery_; }

    // Which protocol the matched ring speaks.
    enum class Proto { Legacy, OxyII };

    /// Which protocol a scanned device speaks, if it is a ring at all;
    /// *by_t8520 says an O2Ring-S matched only by its worn-mode name.
    static std::optional<Proto> classifyDevice(const std::string& name, const std::vector<std::string>& uuids,
                                               bool* by_t8520 = nullptr);
    /// True if a scanned device looks like a Viatom/Wellue oximeter.
    static bool deviceMatches(const std::string& name, const std::vector<std::string>& uuids);

    /// How long an O2Ring-S is given to answer the file list (0xF1), in ms.
    /// A seam for tests; the default is what the ring needs.
    void setListTimeoutMs(int ms) { oxy_list_timeout_ms_ = ms; }

    static constexpr const char* SVC_UUID = "14839ac4-7d7e-415c-9a42-167340cf2339";
    static constexpr const char* WRITE_UUID = "8b00ace7-eb0b-49b0-bbe9-9aee0a26e1a3";
    static constexpr const char* NOTIFY_UUID = "0734594a-a8e7-4b1a-a6b1-cd5243059a57";

private:
    std::shared_ptr<ble::ITransport> transport_;
    std::unique_ptr<ble::ILink> link_;
    ble::Device device_;
    bool have_device_ = false;

    // One operation on the ring at a time. The burst loop's live poll and a
    // file pull asked from the web page run on different threads, and the
    // ring holds one link: overlapped, the second connect tore down the first.
    std::mutex op_mtx_;

    // State
    std::mutex mtx_;
    std::condition_variable cv_;
    bool connected_ = false;
    int cached_battery_ = -1;

    // Response buffer (filled by notification handler)
    std::vector<uint8_t> resp_buf_;
    bool resp_ready_ = false;

    // File download state
    std::vector<uint8_t> dl_buf_;
    uint32_t dl_file_size_ = 0;
    uint32_t dl_offset_ = 0;
    uint16_t dl_block_ = 0;
    bool dl_active_ = false;

    // Frame reassembly
    std::vector<uint8_t> reasm_buf_;

    Proto proto_ = Proto::Legacy;
    // The O2Ring-S matched only by its worn-mode name ("T8520_..."), which may
    // not expose the OxyII service. Such a device, once it proves that, is
    // passed over so the scan finds its idle identity ("S8-AW ...").
    bool oxy_by_t8520_ = false;
    std::set<std::string> skip_ids_;

    // Largest write the link takes (ATT MTU - 3), from the link.
    size_t write_chunk_ = 20;

    // OxyII request/reply: the reply carries the request's opcode.
    uint8_t oxy_seq_ = 0;
    int oxy_wait_op_ = -1;
    // Per connection: the handshake has run, and the session key when the
    // ring answered auth with one (every payload after it is AES, SDD-057).
    bool oxy_session_ = false;
    std::optional<std::array<uint8_t, 16>> oxy_key_;
    // Set once a ring that answered GET_INFO first would not list its files,
    // and the vendor SDK's order (auth first) did: from then on this ring gets
    // the vendor order straight away. Held for this client's life, not per link.
    bool oxy_vendor_order_ = false;
    WallNowFn wall_now_;
    std::function<bool()> zone_chosen_;
    std::atomic<long long> clock_off_{0};
    mutable std::mutex clock_facts_mtx_;   // the web thread reads them
    ClockFacts clock_facts_;
    /// What GET_INFO said of the clock, for the Devices page.
    void noteClockRead(const std::string& firmware, const oxyii::DateTime& ring, bool set);
    /// What became of a correction: the time it was set to, or why it was not.
    void noteClockOutcome(const oxyii::DateTime& ring, const oxyii::DateTime* set_to,
                          const std::string& refused);
    /// Sets the ring's clock when `ring`, what it just read, is too far off.
    void oxyCorrectClock(const oxyii::DateTime& ring);
    /// Whether the ring says a measurement is running, or does not say.
    bool oxyMeasuring();
    // Whether the handshake on this link sent auth.
    bool oxy_authed_ = false;
    int oxy_list_timeout_ms_ = 5000;

    // Viatom protocol (the original O2Ring family)
    static uint8_t crc8(const uint8_t* data, size_t len);
    static std::vector<uint8_t> buildCmd(uint8_t cmd, uint16_t block = 0,
                                          const std::vector<uint8_t>& payload = {});

    // BLE operations
    /// fresh_only: ignore what the OS remembers and take only a ring
    /// advertising now (the retry after a remembered device would not connect).
    bool scan(int timeout_ms = 15000, bool fresh_only = false);
    bool connect(int timeout_ms = 15000);
    void disconnect();
    bool writeCharacteristic(const std::vector<uint8_t>& data);
    // The link is held between calls, as the Push-C3 miner holds it: a scan
    // and a connect every poll took the radio from the AirSense 11's stream
    // on the same adapter. True when the transport still has the ring linked.
    bool linkUp();
    // The held link, or a fresh scan and connect when it is down.
    bool ensureLink();
    bool sendAndWait(uint8_t cmd, uint16_t block = 0,
                      const std::vector<uint8_t>& payload = {},
                      int timeout_ms = 10000);

    // Notification handling
    void onNotification(const std::vector<uint8_t>& value);
    void processReassembly();
    void dispatchFrame(const uint8_t* frame, size_t len);

    // OxyII (O2Ring-S)
    bool oxyRequest(uint8_t op, const std::vector<uint8_t>& payload, int timeout_ms);
    bool oxySession();
    void oxyCloseFile();
    std::vector<std::string> oxyListFiles();
    LiveReading oxyLive();
    std::vector<uint8_t> oxyDownload(const std::string& filename);

    // Human-readable label for logs; a UUID-matched device may carry no Name.
    static std::string describeDevice(const ble::Device& d);
};

} // namespace hms_cpap
