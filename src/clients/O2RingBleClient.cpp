#include "clients/O2RingBleClient.h"
#include "clients/OxyIIProtocol.h"
#include "clients/ble/LinkRecovery.h"
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <iostream>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <ctime>
#include <thread>
#include <sstream>

namespace hms_cpap {

// ── Device match ──────────────────────────────────────────────────────
//
// The Viatom/Wellue oximeter line (O2Ring, Checkme O2 / O2 Ultra, SleepU,
// PO1-PO4, ...) shares one GATT profile, but every model advertises a
// different name. Match any known name substring case-insensitively, then
// fall back to the advertised service UUID for the models that drop their
// name from adverts once they have been paired.
//
// "band-wu" is the Checkme O2 Ultra, which advertises neither "checkme" nor
// the Viatom service — its advertisement carries only 16-bit Heart Rate
// (180D), so the UUID fallback cannot see it and the name is the only hook
// we get. Kept specific rather than a bare "band", which would match any
// fitness tracker in range and have us connect to a stranger's device only
// to fail GATT discovery against it.
static const char* const KNOWN_NAME_SUBSTRINGS[] = {
    // Advertised BLE names, NOT the storage device_id (see kOximetryDeviceId).
    "o2ring", "checkme", "checko2", "viatom", "wellue", "sleepu", "oxyring",
    "band-wu",
};

std::optional<O2RingBleClient::Proto> O2RingBleClient::classifyDevice(
        const std::string& name, const std::vector<std::string>& uuids, bool* by_t8520) {
    if (by_t8520) *by_t8520 = false;

    // The O2Ring-S first, by its name or the OxyII service. Not by the
    // manufacturer ID 0xF34E: the original O2Ring advertises it too, and
    // matching on it sent that ring down the O2Ring-S path.
    bool svc = false;
    for (const auto& uuid : uuids)
        if (ble::normalizeUuid(uuid) == oxyii::kServiceUuid) svc = true;
    const bool named = oxyii::nameMatches(name);
    if (svc || named) {
        if (by_t8520 && !svc) {
            std::string lower = name.substr(0, 5);
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            *by_t8520 = lower == "t8520";
        }
        return Proto::OxyII;
    }

    if (deviceMatches(name, uuids)) return Proto::Legacy;
    return std::nullopt;
}

bool O2RingBleClient::deviceMatches(const std::string& name, const std::vector<std::string>& uuids) {
    const std::string lower = ble::lower(name);
    for (const char* needle : KNOWN_NAME_SUBSTRINGS)
        if (lower.find(needle) != std::string::npos) return true;

    // Every transport hands advertised service UUIDs up lower-case and in
    // full, which is the same form as SVC_UUID.
    for (const auto& uuid : uuids)
        if (ble::normalizeUuid(uuid) == SVC_UUID) return true;
    return false;
}

std::string O2RingBleClient::describeDevice(const ble::Device& d) {
    if (!d.name.empty()) return d.name;
    return "<unnamed, matched by service UUID>";
}

// ── Viatom CRC-8 ──────────────────────────────────────────────────────

uint8_t O2RingBleClient::crc8(const uint8_t* data, size_t len) {
    uint8_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t chk = crc ^ data[i];
        crc = 0;
        if (chk & 0x01) crc  = 0x07;
        if (chk & 0x02) crc ^= 0x0e;
        if (chk & 0x04) crc ^= 0x1c;
        if (chk & 0x08) crc ^= 0x38;
        if (chk & 0x10) crc ^= 0x70;
        if (chk & 0x20) crc ^= 0xe0;
        if (chk & 0x40) crc ^= 0xc7;
        if (chk & 0x80) crc ^= 0x89;
    }
    return crc;
}

std::vector<uint8_t> O2RingBleClient::buildCmd(uint8_t cmd, uint16_t block,
                                                 const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> frame;
    frame.push_back(0xAA);
    frame.push_back(cmd);
    frame.push_back(cmd ^ 0xFF);
    frame.push_back(block & 0xFF);
    frame.push_back((block >> 8) & 0xFF);
    uint16_t plen = static_cast<uint16_t>(payload.size());
    frame.push_back(plen & 0xFF);
    frame.push_back((plen >> 8) & 0xFF);
    frame.insert(frame.end(), payload.begin(), payload.end());
    frame.push_back(crc8(frame.data(), frame.size()));
    return frame;
}

// ── Constructor / Destructor ───────────────────────────────────────────

O2RingBleClient::O2RingBleClient(std::shared_ptr<ble::ITransport> transport)
    : transport_(transport ? std::move(transport) : ble::makeHostTransport("O2Ring BLE: ")) {
    if (!transport_ || !transport_->available()) {
        std::cerr << "O2Ring BLE: No Bluetooth adapter detected: plug in a USB BLE adapter or switch to HTTP mode" << std::endl;
        return;
    }
    const auto radio = transport_->radio(false);
    std::cout << "O2Ring BLE: Initialized (" << transport_->backend()
              << (radio.adapter.empty() ? "" : ", adapter: " + radio.adapter) << ")" << std::endl;
}

O2RingBleClient::~O2RingBleClient() {
    disconnect();
    transport_.reset();
}

// ── Scan ───────────────────────────────────────────────────────────────

bool O2RingBleClient::scan(int timeout_ms, bool fresh_only) {
    if (!transport_ || !transport_->available()) return false;
    have_device_ = false;

    // The computer's own radio first: an adapter that is off cannot discover,
    // and the OS's refusal would read as the ring being away.
    if (transport_->radio(true).state != ble::Radio::Ready) return false;

    auto pick = [this, fresh_only](const ble::Device& d) {
        if (skip_ids_.count(d.id)) return false;
        if (fresh_only && !d.advertising) return false;
        bool by_t8520 = false;
        auto proto = classifyDevice(d.name, d.uuids, &by_t8520);
        if (!proto) return false;
        device_ = d;
        have_device_ = true;
        proto_ = *proto;
        oxy_by_t8520_ = by_t8520;
        return true;
    };

    // Already-known devices first (only BlueZ remembers any; macOS and
    // Windows always find the ring by its advert).
    for (const auto& d : fresh_only ? std::vector<ble::Device>{} : transport_->known()) {
        if (!pick(d)) continue;
        std::cout << "O2Ring BLE: Found cached " << describeDevice(device_)
                  << (proto_ == Proto::OxyII ? " (O2Ring-S)" : "") << std::endl;
        return true;
    }

    const auto res = transport_->discover([&](const ble::Device& d) { return pick(d); }, timeout_ms);
    if (!res.started) {
        std::cerr << "O2Ring BLE: StartDiscovery failed: " << res.error << std::endl;
        return false;
    }
    if (!res.device) {
        have_device_ = false;
        return false;
    }
    std::cout << "O2Ring BLE: Found " << describeDevice(device_)
              << (proto_ == Proto::OxyII ? " (O2Ring-S)" : "") << std::endl;
    return true;
}

// ── Connect ────────────────────────────────────────────────────────────

bool O2RingBleClient::connect(int timeout_ms) {
    if (!have_device_ || !transport_) return false;

    const bool oxy = proto_ == Proto::OxyII;
    ble::LinkHandlers handlers;
    handlers.notify = [this](const std::vector<uint8_t>& v) { onNotification(v); };
    handlers.disconnected = [this] { connected_ = false; };
    ble::ConnectOptions options;
    options.resolve_timeout_ms = timeout_ms;
    options.resolve_poll_ms = 500;
    auto res = transport_->connect(device_,
                                   {oxy ? oxyii::kWriteUuid : WRITE_UUID, oxy ? oxyii::kNotifyUuid : NOTIFY_UUID},
                                   std::move(handlers), options);
    if (!res.link) {
        switch (res.error) {
        case ble::LinkError::Resolve:
            std::cerr << "O2Ring BLE: Services not resolved (timeout)" << std::endl;
            break;
        case ble::LinkError::NoCharacteristics:
            if (oxy) {
                std::cerr << "O2Ring BLE: OxyII characteristics not found" << std::endl;
                if (oxy_by_t8520_) {
                    // The worn identity without the service, as the protocol
                    // write-up warns: pass it over until this process restarts.
                    std::cerr << "O2Ring BLE: T8520 identity has no OxyII service; "
                                 "waiting for its S8-AW identity" << std::endl;
                    skip_ids_.insert(device_.id);
                }
            } else {
                std::cerr << "O2Ring BLE: Viatom characteristics not found" << std::endl;
            }
            break;
        case ble::LinkError::Notify:
            std::cerr << "O2Ring BLE: StartNotify failed: " << res.detail << std::endl;
            break;
        default:
            std::cerr << "O2Ring BLE: connect failed" << (res.detail.empty() ? "" : ": " + res.detail)
                      << std::endl;
            break;
        }
        disconnect();
        // A remembered device that would not connect: find the ring again by
        // its advert, as the Mule & Miner does, and connect to what that
        // advert names. Once: a ring found advertising is not retried here.
        if (!device_.advertising) {
            std::cerr << "O2Ring BLE: the remembered " << describeDevice(device_)
                      << " did not connect; looking for it by its advert" << std::endl;
            if (scan(15000, true)) return connect(timeout_ms);
        }
        return false;
    }
    link_ = std::move(res.link);
    connected_ = true;
    oxy_session_ = false;
    oxy_key_.reset();
    reasm_buf_.clear();
    std::cout << "O2Ring BLE: Connected, services resolved" << std::endl;
    if (const uint16_t mtu = link_->mtu(); mtu > 3) {
        write_chunk_ = mtu - 3;
        std::cout << "O2Ring BLE: MTU " << mtu << std::endl;
        // An O2Ring-S refuses file opens below 517, so say so.
        if (oxy && mtu < 517)
            std::cerr << "O2Ring BLE: MTU " << mtu << " is under the 517 O2Ring-S file reads need" << std::endl;
    }
    std::cout << "O2Ring BLE: Notifications enabled" << std::endl;
    return true;
}

void O2RingBleClient::disconnect() {
    if (link_) link_->close();
    link_.reset();
    connected_ = false;
    oxy_session_ = false;
    oxy_key_.reset();
    reasm_buf_.clear();
}

// ── Write + Notification ───────────────────────────────────────────────

bool O2RingBleClient::writeCharacteristic(const std::vector<uint8_t>& data) {
    if (!link_) return false;

    // The original O2Ring has always been written in 20-byte pieces; the
    // O2Ring-S takes a whole frame per write once the MTU allows it.
    const size_t chunk_max = (proto_ == Proto::OxyII) ? std::max<size_t>(write_chunk_, 20) : 20;
    for (size_t i = 0; i < data.size(); i += chunk_max) {
        size_t end = std::min(i + chunk_max, data.size());
        std::vector<uint8_t> chunk(data.begin() + i, data.begin() + end);

        // Without response, as the ring has always been written. A piece the
        // OS cannot hand over fails the write after the transport's call
        // timeout instead of waiting on its own, much longer, default.
        const auto w = link_->write(chunk, false);
        if (!w.ok) {
            std::cerr << "O2Ring BLE: write failed" << (w.timed_out ? " (timed out)" : "")
                      << (w.error.empty() ? "" : ": " + w.error) << std::endl;
            return false;
        }

        if (end < data.size())
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

void O2RingBleClient::onNotification(const std::vector<uint8_t>& value) {
    reasm_buf_.insert(reasm_buf_.end(), value.begin(), value.end());
    if (proto_ != Proto::OxyII) {
        processReassembly();
        return;
    }
    // OxyII: the reply the caller waits for lands in resp_buf_; anything else
    // (a late reply to an earlier request) is dropped.
    while (auto frame = oxyii::takeFrame(reasm_buf_)) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (static_cast<int>(frame->op) != oxy_wait_op_) continue;
        resp_buf_ = std::move(frame->payload);
        resp_ready_ = true;
        oxy_wait_op_ = -1;
        cv_.notify_all();
    }
}

void O2RingBleClient::processReassembly() {
    while (!reasm_buf_.empty()) {
        while (!reasm_buf_.empty() && reasm_buf_[0] != 0xAA && reasm_buf_[0] != 0x55) {
            reasm_buf_.erase(reasm_buf_.begin());
        }
        if (reasm_buf_.size() < 7) return;

        if ((reasm_buf_[1] ^ 0xFF) != reasm_buf_[2]) {
            reasm_buf_.erase(reasm_buf_.begin());
            continue;
        }

        uint16_t plen = reasm_buf_[5] | (static_cast<uint16_t>(reasm_buf_[6]) << 8);
        size_t total = 7 + plen + 1;
        if (reasm_buf_.size() < total) return;

        uint8_t want = reasm_buf_[total - 1];
        uint8_t got = crc8(reasm_buf_.data(), total - 1);
        if (want != got) {
            reasm_buf_.erase(reasm_buf_.begin());
            continue;
        }

        dispatchFrame(reasm_buf_.data(), total);
        reasm_buf_.erase(reasm_buf_.begin(), reasm_buf_.begin() + total);
    }
}

void O2RingBleClient::dispatchFrame(const uint8_t* frame, size_t len) {
    if (len < 8) return;
    uint16_t payload_len = frame[5] | (static_cast<uint16_t>(frame[6]) << 8);

    if (dl_active_) {
        const uint8_t* data = frame + 7;
        size_t to_copy = std::min(static_cast<size_t>(payload_len),
                                   static_cast<size_t>(dl_file_size_ - dl_offset_));
        if (to_copy > 0 && dl_offset_ + to_copy <= dl_buf_.size()) {
            std::copy(data, data + to_copy, dl_buf_.begin() + dl_offset_);
            dl_offset_ += to_copy;
        }

        if (dl_offset_ >= dl_file_size_) {
            std::lock_guard<std::mutex> lk(mtx_);
            resp_ready_ = true;
            cv_.notify_all();
        } else {
            dl_block_++;
            writeCharacteristic(buildCmd(0x04, dl_block_));
        }
        return;
    }

    std::lock_guard<std::mutex> lk(mtx_);
    resp_buf_.assign(frame + 7, frame + 7 + payload_len);
    resp_ready_ = true;
    cv_.notify_all();
}

bool O2RingBleClient::sendAndWait(uint8_t cmd, uint16_t block,
                                    const std::vector<uint8_t>& payload,
                                    int timeout_ms) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        resp_ready_ = false;
        resp_buf_.clear();
    }

    if (!writeCharacteristic(buildCmd(cmd, block, payload))) return false;

    std::unique_lock<std::mutex> lk(mtx_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                         [this]() { return resp_ready_; });
}

// ── OxyII (O2Ring-S) ───────────────────────────────────────────────────

// In an encrypted session a non-empty request goes as ciphertext (auth never
// does), and the reply is decrypted here, in the caller's thread.
bool O2RingBleClient::oxyRequest(uint8_t op, const std::vector<uint8_t>& payload,
                                 int timeout_ms) {
    std::vector<uint8_t> body = payload;
    if (oxy_key_ && !payload.empty() && op != oxyii::kOpAuth) {
        body = oxyii::encrypt(*oxy_key_, payload);
        if (body.empty()) {
            std::cerr << "O2Ring BLE: OxyII 0x" << std::hex << int(op) << std::dec
                      << " did not encrypt" << std::endl;
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        resp_ready_ = false;
        resp_buf_.clear();
        oxy_wait_op_ = op;
    }
    if (!writeCharacteristic(oxyii::encode(op, oxy_seq_++, body))) {
        std::cerr << "O2Ring BLE: OxyII write 0x" << std::hex << int(op) << std::dec
                  << " failed" << std::endl;
        std::lock_guard<std::mutex> lk(mtx_);
        oxy_wait_op_ = -1;
        return false;
    }
    std::unique_lock<std::mutex> lk(mtx_);
    const bool ok = cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                 [this]() { return resp_ready_; });
    oxy_wait_op_ = -1;
    if (!ok) return false;

    if (oxy_key_ && !resp_buf_.empty() && oxyii::replyEncrypted(op)) {
        auto plain = oxyii::decrypt(*oxy_key_, resp_buf_);
        if (!plain) {
            std::cerr << "O2Ring BLE: OxyII reply to 0x" << std::hex << int(op) << std::dec
                      << " (" << resp_buf_.size() << " bytes) did not decrypt" << std::endl;
            resp_buf_.clear();
            return false;
        }
        resp_buf_ = std::move(*plain);
    }
    return true;
}

// The per-connection handshake, once per link. A ring that answers GET_INFO
// at once is in a plaintext session, as the vendor phone app finds it, and
// goes on to GET_CONFIG. A ring that does not gets the vendor SDK's order:
// auth 0xFF, setup 0x10, GET_INFO, GET_CONFIG 0x00. Set time 0xC0 goes before
// GET_CONFIG, only when the clock is being corrected.
// The ring refuses file opens without one or the other.
//
// GET_INFO first skips auth, so a ring that would have answered auth with a
// session key (firmware 1.13.x, SDD-057) and also answers a plaintext GET_INFO
// never gets one. Whether any such ring exists is untested. If one does, its
// file list fails, and oxyListFiles then reconnects and sets
// oxy_vendor_order_, after which every handshake on this client starts with
// auth.
//
// Auth waits a second for an answer, as the vendor apps do. Older rings never
// give one and the session stays plaintext; newer ones answer with a session
// key and everything after is encrypted. The auth timestamp is a nonce the ring
// does not check. The ring's own clock is never written back to it: it is
// late by the round trip when it lands, and written at every poll it set a
// ring some 26 s slow over a night.
bool O2RingBleClient::oxySession() {
    if (oxy_session_) return true;
    oxy_key_.reset();
    oxy_authed_ = false;

    // The vendor phone app starts with GET_INFO and sends neither auth nor
    // setup, and a ring that answers it is in a plaintext session. Only a
    // ring that does not answer, or one already found to need it, gets the
    // auth and setup handshake.
    bool info_ok = !oxy_vendor_order_ && oxyRequest(oxyii::kOpGetInfo, {}, 3000);
    if (!info_ok && connected_) {
        oxy_authed_ = true;
        const auto now = static_cast<uint32_t>(std::time(nullptr));
        if (oxyRequest(oxyii::kOpAuth, oxyii::authPayload(now), 1000)) {
            oxy_key_ = oxyii::parseAuthReply(resp_buf_);
            std::cout << "O2Ring BLE: O2Ring-S auth answered with " << resp_buf_.size()
                      << " bytes: " << (oxy_key_ ? "AES-128 session" : "no key, plaintext session")
                      << std::endl;
        }
        if (!connected_) return false;

        // Required on a plaintext ring; on an encrypted one the vendor apps only
        // log its failure, and so does this.
        if (!oxyRequest(oxyii::kOpSetup, {0x00}, 3000)) {
            std::cerr << "O2Ring BLE: O2Ring-S setup: no reply" << std::endl;
            if (!oxy_key_) return false;
        }
        info_ok = oxyRequest(oxyii::kOpGetInfo, {}, 5000);
    }
    if (!info_ok) {
        std::cerr << "O2Ring BLE: O2Ring-S GET_INFO timeout" << std::endl;
        return false;
    }
    auto info = oxyii::parseInfo(resp_buf_);
    if (info) {
        const auto& c = info->clock;
        std::cout << "O2Ring BLE: O2Ring-S SN=" << info->serial << " fw=" << info->firmware
                  << " clock=" << c.year << "-" << int(c.month) << "-" << int(c.day) << " "
                  << int(c.hour) << ":" << int(c.minute) << ":" << int(c.second)
                  << (info->clock_valid ? "" : " (NOT SET)")
                  << (oxy_key_ ? " (encrypted)" : "") << std::endl;
        noteClockRead(info->firmware, info->clock, info->clock_valid);
    }
    const bool clock_ok = info && info->clock_valid;

    if (clock_ok) {
        oxyCorrectClock(info->clock);
    } else {
        std::cerr << "O2Ring BLE: the O2Ring-S clock is not set; file reads may be refused "
                     "until its app has set it once" << std::endl;
    }
    if (!oxyRequest(oxyii::kOpGetConfig, {}, 3000))
        std::cerr << "O2Ring BLE: O2Ring-S GET_CONFIG: no reply" << std::endl;
    // Once per link: a request that dropped the link leaves no session.
    oxy_session_ = connected_;
    return oxy_session_;
}

// Left alone, unless it has drifted: then the time now on the ring's clock
// setting, so its files and this app's agree.
void O2RingBleClient::oxyCorrectClock(const oxyii::DateTime& ring) {
    std::optional<oxyii::DateTime> to_send;
    if (wall_now_) {
        auto differs = [&](const oxyii::DateTime& t) {
            const auto& r = ring;
            return t.second != r.second || t.minute != r.minute || t.hour != r.hour ||
                   t.day != r.day || t.month != r.month || t.year != r.year;
        };
        long long off = 0;
        const auto wanted = oxyii::clockToSend(ring, wall_now_(), kClockToleranceS, &off);
        long long left_off = 0;
        if (differs(wanted)) {
            const std::string drift = "the O2Ring-S clock is " + std::to_string(std::llabs(off)) +
                                      " s " + (off > 0 ? "behind" : "ahead");
            if (std::llabs(off) > kDefaultZoneLimitS && !(zone_chosen_ && zone_chosen_())) {
                left_off = off;
                std::cout << "O2Ring BLE: " << drift << ", which may be another time zone; "
                             "choose a time zone under Ring clock on the Devices page to have it set"
                          << std::endl;
            } else if (oxyMeasuring()) {
                std::cout << "O2Ring BLE: " << drift << "; not set while it is measuring"
                          << std::endl;
                noteClockOutcome(ring, nullptr, "recording");
            } else {
                // The time again: the question above took a while.
                to_send = oxyii::clockToSend(ring, wall_now_(), kClockToleranceS);
                std::cout << "O2Ring BLE: " << drift << "; setting it to " << to_send->year
                          << "-" << int(to_send->month) << "-" << int(to_send->day) << " "
                          << int(to_send->hour) << ":" << int(to_send->minute) << ":"
                          << int(to_send->second) << std::endl;
            }
        }
        clock_off_ = left_off;
    }
    if (!to_send) return;
    if (oxyRequest(oxyii::kOpSetTime, oxyii::timePayload(*to_send), 3000)) {
        noteClockOutcome(ring, &*to_send, "");
    } else {
        std::cerr << "O2Ring BLE: O2Ring-S set time: no reply" << std::endl;
        noteClockOutcome(ring, nullptr, "no reply");
    }
}

namespace {
std::string clockText(const oxyii::DateTime& t) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d", int(t.year), int(t.month),
                  int(t.day), int(t.hour), int(t.minute), int(t.second));
    return buf;
}
}  // namespace

void O2RingBleClient::noteClockRead(const std::string& firmware, const oxyii::DateTime& ring,
                                    bool set) {
    std::lock_guard<std::mutex> lk(clock_facts_mtx_);
    clock_facts_.model    = "O2Ring-S";
    clock_facts_.firmware = firmware;
    clock_facts_.read_at  = static_cast<long long>(std::time(nullptr));
    clock_facts_.set      = set;
    clock_facts_.time     = set ? clockText(ring) : std::string();
    clock_facts_.ahead_s.reset();
    if (set && wall_now_)
        clock_facts_.ahead_s = static_cast<long long>(oxyii::epochOf(ring)) - wall_now_();
}

void O2RingBleClient::noteClockOutcome(const oxyii::DateTime& ring, const oxyii::DateTime* set_to,
                                       const std::string& refused) {
    std::lock_guard<std::mutex> lk(clock_facts_mtx_);
    const auto now = static_cast<long long>(std::time(nullptr));
    if (!set_to) {
        clock_facts_.last_refused_at = now;
        clock_facts_.last_refused    = refused;
        return;
    }
    clock_facts_.last_set_at     = now;
    clock_facts_.last_set_before = clockText(ring);
    clock_facts_.last_set_after  = clockText(*set_to);
    clock_facts_.time            = clock_facts_.last_set_after;
    clock_facts_.ahead_s         = 0;
}

// A connection made as the ring is put on finds it measuring already, and that
// is most of them, so the check on connect alone could be passed over night
// after night. Once a night's file is in, the measurement is over and the link
// is still up.
void O2RingBleClient::checkClock() {
    std::lock_guard<std::mutex> op(op_mtx_);
    ble::RadioInUse in_use("o2ring_transfer", "an O2 Ring clock check");   // #67: no adapter reset under it
    // A link that is gone is not made again for this: the next one checks.
    if (!linkUp() || proto_ != Proto::OxyII || !oxy_session_) return;
    if (!oxyRequest(oxyii::kOpGetInfo, {}, 3000)) {
        std::cerr << "O2Ring BLE: O2Ring-S clock check: no reply" << std::endl;
        return;
    }
    const auto info = oxyii::parseInfo(resp_buf_);
    if (!info || !info->clock_valid) return;
    noteClockRead(info->firmware, info->clock, true);
    const auto& c = info->clock;
    std::cout << "O2Ring BLE: O2Ring-S clock after its recording: " << c.year << "-"
              << int(c.month) << "-" << int(c.day) << " " << int(c.hour) << ":"
              << int(c.minute) << ":" << int(c.second) << std::endl;
    oxyCorrectClock(c);
}

// Run status 1 (measure prep) and 2 (measuring) are a recording in progress;
// 0 and 3 are before and after one. No answer counts as one.
bool O2RingBleClient::oxyMeasuring() {
    if (!oxyRequest(oxyii::kOpLive, {}, 3000)) return true;
    const auto live = oxyii::parseLive(resp_buf_);
    return !live || live->run == 1 || live->run == 2;
}

// 0xF4 clears a handle left open, without which 0xF1 hangs: the ring's own
// overnight recording can leave one, and so can a download cut off by a
// disconnect. A no-op when nothing is open, and some firmware does not answer
// it then, so no reply is not a failure. Sent before a file is opened and
// after one is read, and before the file list is asked again when its first
// ask timed out; not before the first ask, as the phone app lists first.
void O2RingBleClient::oxyCloseFile() {
    oxyRequest(oxyii::kOpFileEnd, {}, 2000);
}

std::vector<std::string> O2RingBleClient::oxyListFiles() {
    std::vector<std::string> files;
    if (!oxySession()) return files;

    // List first, as the phone app does. When that times out the likely cause
    // is a file left open (see oxyCloseFile): close it and list again.
    bool listed = oxyRequest(oxyii::kOpFileList, {}, oxy_list_timeout_ms_);
    if (!listed && connected_) {
        std::cerr << "O2Ring BLE: O2Ring-S file list timeout; closing any open file and asking again"
                  << std::endl;
        oxyCloseFile();
        listed = oxyRequest(oxyii::kOpFileList, {}, oxy_list_timeout_ms_);
    }
    // Still nothing, on a handshake that skipped auth: this ring may want the
    // vendor SDK's order (and its session key). Reconnect and try it once; if
    // that lists, keep it for this ring.
    if (!listed && connected_ && !oxy_authed_ && !oxy_vendor_order_) {
        std::cerr << "O2Ring BLE: O2Ring-S file list still timing out; trying the vendor "
                     "handshake (auth first) on a new link" << std::endl;
        disconnect();
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        if (connect()) {
            oxy_vendor_order_ = true;
            if (oxySession()) {
                oxyCloseFile();
                listed = oxyRequest(oxyii::kOpFileList, {}, oxy_list_timeout_ms_);
            }
            if (listed)
                std::cout << "O2Ring BLE: O2Ring-S lists after auth; auth first from now on"
                          << std::endl;
            else
                oxy_vendor_order_ = false;
        }
    }
    if (!listed) {
        std::cerr << "O2Ring BLE: O2Ring-S file list timeout" << std::endl;
        disconnect();
        return files;
    }
    files = oxyii::parseFileList(resp_buf_);
    if (oxyRequest(oxyii::kOpGetBattery, {}, 3000) && resp_buf_.size() >= 2)
        cached_battery_ = resp_buf_[1];
    std::cout << "O2Ring BLE: O2Ring-S " << files.size() << " files, battery "
              << cached_battery_ << "%" << std::endl;
    return files;
}

IO2RingClient::LiveReading O2RingBleClient::oxyLive() {
    LiveReading r;
    if (!oxySession() || !oxyRequest(oxyii::kOpLive, {}, 5000)) {
        disconnect();
        return r;
    }
    if (auto l = oxyii::parseLive(resp_buf_)) {
        r.spo2 = l->reading ? l->spo2 : 0xFF;
        r.hr = l->reading ? l->hr : 0xFF;
        r.motion = l->motion;
        r.run = l->run;
        r.active = l->reading;
        r.valid = l->reading;
        cached_battery_ = l->battery;
    }
    return r;
}

// Firmware 2D010003 caps what one connection may transfer, so a pull that
// stalls part-way reconnects and carries on at its offset.
std::vector<uint8_t> O2RingBleClient::oxyDownload(const std::string& filename) {
    std::vector<uint8_t> data;
    auto start = oxyii::fileStartPayload(filename);
    if (!start) {
        std::cerr << "O2Ring BLE: " << filename << " is not an O2Ring-S file name" << std::endl;
        return data;
    }

    constexpr int kMaxResumes = 3;
    constexpr uint32_t kMaxSize = 1024 * 1024;
    uint32_t size = 0;
    bool sized = false;
    int resumes = 0;

    for (;;) {
        bool ok = oxySession();
        if (ok) {
            oxyCloseFile();
            ok = oxyRequest(oxyii::kOpFileStart, *start, 5000) && resp_buf_.size() >= 4;
        }
        if (ok) {
            const uint32_t sz = oxyii::le32(resp_buf_.data());
            if (!sized) {
                if (sz == 0 || sz > kMaxSize) {
                    std::cerr << "O2Ring BLE: " << filename << " size " << sz << " refused" << std::endl;
                    break;
                }
                size = sz;
                sized = true;
                data.reserve(size);
                std::cout << "O2Ring BLE: Downloading " << filename << " (" << size << " bytes)"
                          << std::endl;
            } else if (sz != size) {
                // Still being recorded: the next poll pulls it again.
                std::cerr << "O2Ring BLE: " << filename << " changed size " << size << " -> "
                          << sz << " across a resume" << std::endl;
                data.clear();
                break;
            }
        }

        bool ended = false;
        while (ok && data.size() < size) {
            ok = oxyRequest(oxyii::kOpFileData,
                            oxyii::fileDataPayload(static_cast<uint32_t>(data.size())), 5000);
            if (!ok) break;
            if (resp_buf_.empty()) { ended = true; break; }  // the ring has nothing more
            const size_t n = std::min(resp_buf_.size(), static_cast<size_t>(size) - data.size());
            data.insert(data.end(), resp_buf_.begin(), resp_buf_.begin() + n);
        }
        if (ok || ended) break;

        // Before the size is known there is nothing to resume.
        if (!sized || ++resumes > kMaxResumes) break;
        std::cerr << "O2Ring BLE: " << filename << " stalled at " << data.size() << "/" << size
                  << "; reconnect and resume " << resumes << "/" << kMaxResumes << std::endl;
        disconnect();
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        if (!connect()) break;
    }

    if (connected_) oxyCloseFile();
    if (sized && data.size() < size) {
        std::cerr << "O2Ring BLE: Download incomplete: " << data.size() << "/" << size << std::endl;
        data.clear();
    } else if (!data.empty()) {
        std::cout << "O2Ring BLE: Downloaded " << data.size() << " bytes" << std::endl;
    }
    return data;
}

// ── Public API ─────────────────────────────────────────────────────────

bool O2RingBleClient::isConnected() {
    return connected_;
}

bool O2RingBleClient::linkUp() {
    if (connected_ && link_ && link_->connected()) return true;
    if (link_ || connected_) {
        // Off the finger, charging or out of range: the ring let go.
        std::cout << "O2Ring BLE: the ring's link went down" << std::endl;
        disconnect();
    }
    return false;
}

bool O2RingBleClient::ensureLink() {
    if (linkUp()) return true;
    if (!scan()) { std::cout << "O2Ring BLE: scan failed" << std::endl; return false; }
    std::cout << "O2Ring BLE: found, connecting..." << std::endl;
    if (!connect()) { std::cout << "O2Ring BLE: connect failed" << std::endl; return false; }
    return true;
}

// A request the ring does not answer drops the link, so the next call starts
// from a fresh connect; an answered one leaves it up.
IO2RingClient::LiveReading O2RingBleClient::getLive() {
    std::lock_guard<std::mutex> op(op_mtx_);
    ble::RadioInUse in_use("o2ring_transfer", "an O2 Ring live reading");   // #67: no adapter reset under it
    LiveReading r;
    if (!ensureLink()) return r;

    if (proto_ == Proto::OxyII) return oxyLive();

    if (!sendAndWait(0x17, 0, {}, 10000)) {
        disconnect();
        return r;
    }
    if (resp_buf_.size() >= 12) {
        r.spo2 = resp_buf_[0];
        r.hr = resp_buf_[1];
        r.motion = (resp_buf_.size() > 9) ? resp_buf_[9] : 0;
        r.active = (r.spo2 != 0xFF && r.hr != 0xFF);
        r.valid = r.active && r.spo2 > 0 && r.hr > 0;
        if (resp_buf_.size() > 7) cached_battery_ = resp_buf_[7];
    }
    return r;
}

std::vector<std::string> O2RingBleClient::listFiles() {
    std::lock_guard<std::mutex> op(op_mtx_);
    ble::RadioInUse in_use("o2ring_transfer", "an O2 Ring transfer");   // #67: no adapter reset under it
    std::vector<std::string> files;
    if (!ensureLink()) return files;

    if (proto_ == Proto::OxyII) return oxyListFiles();

    if (!sendAndWait(0x14, 0, {}, 10000)) {
        disconnect();
        return files;
    }
    {
        size_t json_len = resp_buf_.size();
        while (json_len > 0 && resp_buf_[json_len - 1] == 0) json_len--;
        if (json_len == 0) return files;

        std::string json_str(resp_buf_.begin(), resp_buf_.begin() + json_len);
        try {
            auto j = nlohmann::json::parse(json_str);
            if (j.contains("CurBAT")) {
                cached_battery_ = std::atoi(j["CurBAT"].get<std::string>().c_str());
            }
            if (j.contains("FileList") && !j["FileList"].get<std::string>().empty()) {
                std::istringstream ss(j["FileList"].get<std::string>());
                std::string tok;
                while (std::getline(ss, tok, ',')) {
                    while (!tok.empty() && tok[0] == ' ') tok.erase(0, 1);
                    if (!tok.empty()) files.push_back(tok);
                }
            }
            std::cout << "O2Ring BLE: INFO — " << files.size() << " files, battery "
                      << cached_battery_ << "%" << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "O2Ring BLE: INFO parse error: " << e.what() << std::endl;
        }
    }
    return files;
}

std::vector<uint8_t> O2RingBleClient::downloadFile(const std::string& filename) {
    std::lock_guard<std::mutex> op(op_mtx_);
    ble::RadioInUse in_use("o2ring_transfer", "an O2 Ring transfer");   // #67: no adapter reset under it
    std::vector<uint8_t> result;
    if (!ensureLink()) return result;

    if (proto_ == Proto::OxyII) {
        result = oxyDownload(filename);
        if (result.empty()) disconnect();
        return result;
    }

    std::vector<uint8_t> name_payload(filename.begin(), filename.end());
    name_payload.push_back(0x00);

    if (!sendAndWait(0x03, 0, name_payload, 10000)) {
        std::cerr << "O2Ring BLE: FILE_OPEN timeout" << std::endl;
        disconnect();
        return result;
    }

    if (resp_buf_.size() < 4) {
        writeCharacteristic(buildCmd(0x05));
        return result;
    }

    uint32_t file_size = resp_buf_[0] | (static_cast<uint32_t>(resp_buf_[1]) << 8) |
                          (static_cast<uint32_t>(resp_buf_[2]) << 16) |
                          (static_cast<uint32_t>(resp_buf_[3]) << 24);

    if (file_size == 0 || file_size > 256 * 1024) {
        writeCharacteristic(buildCmd(0x05));
        return result;
    }

    std::cout << "O2Ring BLE: Downloading " << filename << " (" << file_size << " bytes)" << std::endl;

    dl_buf_.resize(file_size);
    dl_file_size_ = file_size;
    dl_offset_ = 0;
    dl_block_ = 0;
    dl_active_ = true;

    {
        std::lock_guard<std::mutex> lk(mtx_);
        resp_ready_ = false;
    }

    writeCharacteristic(buildCmd(0x04, 0));

    {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait_for(lk, std::chrono::seconds(120), [this]() { return resp_ready_; });
    }

    dl_active_ = false;

    if (dl_offset_ >= file_size) {
        result.assign(dl_buf_.begin(), dl_buf_.begin() + dl_offset_);
        std::cout << "O2Ring BLE: Downloaded " << dl_offset_ << " bytes" << std::endl;
    } else {
        std::cerr << "O2Ring BLE: Download incomplete: " << dl_offset_ << "/" << file_size << std::endl;
    }

    writeCharacteristic(buildCmd(0x05));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    if (result.empty()) disconnect();
    return result;
}

} // namespace hms_cpap
