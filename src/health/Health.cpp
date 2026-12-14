#include "health/Health.h"
#include "ha/HaWatch.h"

#include <algorithm>
#include <chrono>
#include <ctime>

namespace hms_cpap::health {

namespace {

constexpr long long kMiB = 1024LL * 1024LL;

// The Devices page's fixed order (SDD-062): the CPAP side first, the
// accessories after, units of one kind by id.
int kindRank(const std::string& kind) {
    if (kind == "as11_ble") return 0;
    if (kind == "ds2_ble") return 1;
    if (kind == "prisma_ble") return 1;   // SDD-085
    if (kind == "mule") return 2;
    if (kind == "sleepbridge") return 3;
    if (kind == "ezshare") return 4;
    if (kind == "flashair") return 5;
    if (kind == "o2ring") return 100;
    if (kind == "garmin") return 101;
    return 50;
}

bool before(const Device& a, const Device& b) {
    const int ra = kindRank(a.kind), rb = kindRank(b.kind);
    if (ra != rb) return ra < rb;
    return a.id < b.id;
}

// One device of the kind at most: its id may change (a serial becomes known).
bool singleInstance(const std::string& kind) {
    return kind == "ezshare" || kind == "flashair" || kind == "o2ring" || kind == "as11_ble" ||
           kind == "ds2_ble" || kind == "prisma_ble" || kind == "garmin";
}

// Is [id] this device's? The bare kind as an id says "its serial is not known
// here", which never undoes the serial the device itself gave.
bool sameId(const Device& d, const std::string& id) {
    return d.id == id || (singleInstance(d.kind) && id == d.kind);
}

// At most [n] bytes, never cutting a UTF-8 sequence.
std::string clip(const std::string& s, std::size_t n) {
    if (s.size() <= n) return s;
    std::size_t cut = n;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    return s.substr(0, cut);
}

Json::Value partJson(const Part& p, bool with_since) {
    Json::Value o(Json::objectValue);
    o["status"] = word(p.status);
    if (with_since && p.since > 0) o["since"] = isoUtc(p.since);
    if (!p.reason.empty()) o["reason"] = p.reason;
    return o;
}

Json::Value deviceJson(const Device& d) {
    Json::Value o(Json::objectValue);
    o["kind"]    = d.kind;
    o["id"]      = clip(d.id, kMaxIdChars);
    o["status"]  = word(d.status());
    const std::string why = d.reason();
    if (!why.empty()) o["reason"] = why;
    o["present"] = d.present;
    if (d.since > 0) o["since"] = isoUtc(d.since);
    if (d.present == "no" && d.last_heard > 0) o["last_heard"] = isoUtc(d.last_heard);
    if (!d.firmware.empty()) o["firmware"] = clip(d.firmware, kMaxFirmwareChars);
    if (d.overflows >= 0 && d.overflows_in_write >= 0 && d.torn_dropped >= 0) {
        Json::Value c(Json::objectValue);
        c["overflows"]          = static_cast<Json::Int64>(d.overflows);
        c["overflows_in_write"] = static_cast<Json::Int64>(d.overflows_in_write);
        c["torn_dropped"]       = static_cast<Json::Int64>(d.torn_dropped);
        o["capture"] = c;
    }
    return o;
}

Json::Value nightJson(const std::optional<Night>& n) {
    if (!n || n->day.empty()) return Json::Value(Json::nullValue);
    Json::Value o(Json::objectValue);
    o["day"]   = n->day;
    o["state"] = n->state;
    return o;
}

Json::Value sourceJson(const Snapshot& s, bool with_manufacturer) {
    Json::Value o = partJson(s.source, false);
    const auto& f = s.source_facts;
    if (!f.kind.empty()) o["kind"] = f.kind;
    if (!f.transport.empty()) o["transport"] = f.transport;
    if (!f.format.empty()) o["format"] = f.format;
    if (f.via && !f.via->kind.empty()) {
        Json::Value v(Json::objectValue);
        v["kind"] = f.via->kind;
        v["id"]   = clip(f.via->id, kMaxIdChars);
        o["via"]  = v;
    }
    if (s.machine) {
        Json::Value m(Json::objectValue);
        if (with_manufacturer) m["manufacturer"] = clip(s.machine->manufacturer, kMaxIdChars);
        m["model"]  = clip(s.machine->model, kMaxIdChars);
        m["serial"] = clip(s.machine->serial, kMaxIdChars);
        o["machine"] = m;
    }
    return o;
}

Status worst(std::initializer_list<Status> all) {
    bool degraded = false;
    for (Status s : all) {
        if (s == Status::Fail) return Status::Fail;
        if (s == Status::Degraded) degraded = true;
    }
    return degraded ? Status::Degraded : Status::Ok;
}

Json::Value mbOrNull(long long mb) { return mb >= 0 ? Json::Value(static_cast<Json::Int64>(mb)) : Json::Value(); }

}  // namespace

const char* word(Status s) {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::Degraded: return "degraded";
        case Status::Fail: return "fail";
        case Status::Off: return "off";
        case Status::Unknown: break;
    }
    return "unknown";
}

bool alwaysOn(const std::string& kind) {
    return kind == "sleepbridge" || kind == "mule" || kind == "ezshare" || kind == "flashair";
}

Status Device::status() const {
    if (not_compiled) return Status::Degraded;
    if (present == "no" && alwaysOn(kind)) return Status::Degraded;
    if (signed_out) return Status::Degraded;
    if (update_failed) return Status::Degraded;
    if (present == "unknown") return Status::Unknown;
    return Status::Ok;
}

std::string Device::reason() const {
    if (not_compiled) return "not_compiled";
    if (present == "no" && alwaysOn(kind)) return "away";
    if (signed_out) return "signed_out";
    if (update_failed) return "update_failed";
    return "";
}

std::string isoUtc(long long epoch_seconds) {
    const std::time_t t = static_cast<std::time_t>(epoch_seconds);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// ── the model ────────────────────────────────────────────────────────────────

Health::Health(Clock clock) : clock_(std::move(clock)) {}

Health& model() {
    // Never destroyed: a service's thread still finishing a query while the
    // process exits tells it after every static is gone.
    static Health* h = new Health;
    return *h;
}

long long Health::now() const {
    if (clock_) return clock_();
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void Health::setClock(Clock clock) {
    std::lock_guard<std::mutex> lk(mu_);
    clock_ = std::move(clock);
}

void Health::reset() {
    std::lock_guard<std::mutex> lk(mu_);
    st_      = State{};
    readers_ = Readers{};
    database_ok_ = false;
    writes_ok_   = true;
}

void Health::listen(std::function<void()> on_change) {
    if (!on_change) return;
    std::lock_guard<std::mutex> lk(mu_);
    listeners_.push_back(std::move(on_change));
}

void Health::clearListeners() {
    std::lock_guard<std::mutex> lk(mu_);
    listeners_.clear();
}

void Health::notify() {
    std::vector<std::function<void()>> to;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to = listeners_;
    }
    for (const auto& f : to) f();
}

void Health::setPart(Part& p, Status status, const std::string& reason, long long t) {
    if (p.status != status) {
        p.status = status;
        p.since  = t;
    }
    p.reason = (status == Status::Degraded || status == Status::Fail) ? reason : std::string();
}

bool Health::settle(long long t) {
    Snapshot s = snapshotLocked(t);
    s.changed_at = 0;
    Json::Value carried = cloudJson(s);
    carried.removeMember("changed_at");
    std::string key = compact(carried);
    if (key == st_.cloud_key) return false;
    st_.cloud_key  = std::move(key);
    st_.changed_at = t;
    return true;
}

// Each event below changes its own facts under the lock, then settles: when
// what the cloud carries changed, changed_at moves and the listeners are told,
// off the lock. A reading that moves only a local figure (free space, the
// resident size, the stream's own word) tells nobody.

void Health::start(const InstanceFacts& f) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        st_.started_at = t;
        st_.instance   = f;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::latestRelease(const std::string& version) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (version.empty() || version == st_.latest) return;
        st_.latest = version;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::databaseEngine(const std::string& engine) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (engine == st_.engine) return;
        st_.engine = engine;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::databaseAnswered() {
    if (database_ok_.load(std::memory_order_acquire)) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        database_ok_ = true;
        if (st_.database.status == Status::Ok) return;
        const long long t = now();
        setPart(st_.database, Status::Ok, "", t);
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::databaseFailed() {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        database_ok_ = false;
        if (st_.database.status == Status::Fail) return;
        const long long t = now();
        setPart(st_.database, Status::Fail, "not_answering", t);
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::evaluateStorage(long long t) {
    Status s = Status::Unknown;
    std::string why;
    const bool read = st_.storage_read;
    if (st_.storage_write_failed) {
        s = Status::Fail, why = "not_writable";
    } else if (read && st_.free_bytes < kStorageFailBytes) {
        s = Status::Fail, why = "no_space";
    } else if (read && (st_.free_bytes < kStorageDegradedBytes ||
                        (st_.total_bytes > 0 &&
                         static_cast<double>(st_.free_bytes) <
                             kStorageDegradedShare * static_cast<double>(st_.total_bytes)))) {
        s = Status::Degraded, why = "low_space";
    } else if (st_.storage_fallback) {
        s = Status::Degraded, why = "data_dir_fallback";
    } else if (read) {
        s = Status::Ok;
    }
    setPart(st_.storage, s, why, t);
}

void Health::storageFallback(bool fallback) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (fallback == st_.storage_fallback) return;
        const long long t = now();
        st_.storage_fallback = fallback;
        const Part was = st_.storage;
        evaluateStorage(t);
        if (st_.storage.status == was.status && st_.storage.reason == was.reason) return;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::storageSpace(long long free_bytes, long long total_bytes) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        st_.storage_read = true;
        st_.free_bytes   = free_bytes;
        st_.total_bytes  = total_bytes;
        const Part was = st_.storage;
        evaluateStorage(t);
        if (st_.storage.status == was.status && st_.storage.reason == was.reason) return;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::storageWrite(bool ok) {
    if (ok && writes_ok_.load(std::memory_order_acquire)) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        writes_ok_ = ok;
        if (st_.storage_write_failed == !ok) return;
        const long long t = now();
        st_.storage_write_failed = !ok;
        const Part was = st_.storage;
        evaluateStorage(t);
        if (st_.storage.status == was.status && st_.storage.reason == was.reason) return;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::evaluateMemory(long long t) {
    if (st_.rss_bytes < 0) {
        setPart(st_.memory, Status::Unknown, "", t);
        return;
    }
    const bool near = st_.limit_bytes > 0 && static_cast<double>(st_.rss_bytes) >
                                                 kMemoryNearLimit * static_cast<double>(st_.limit_bytes);
    setPart(st_.memory, near ? Status::Degraded : Status::Ok, near ? "near_limit" : "", t);
}

void Health::memoryUse(long long resident_bytes, long long limit_bytes) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        st_.rss_bytes   = resident_bytes;
        st_.limit_bytes = limit_bytes;
        const Part was = st_.memory;
        evaluateMemory(t);
        if (st_.memory.status == was.status && st_.memory.reason == was.reason) return;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::mqttUse(bool on) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        st_.mqtt_on = on;
        const Part was = st_.mqtt;
        if (!on) setPart(st_.mqtt, Status::Off, "", t);
        else if (st_.mqtt.status == Status::Off) setPart(st_.mqtt, Status::Unknown, "", t);
        if (st_.mqtt.status == was.status) return;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::mqttConnected(bool connected) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!st_.mqtt_on) return;
        const long long t = now();
        const Part was = st_.mqtt;
        setPart(st_.mqtt, connected ? Status::Ok : Status::Degraded, "not_connected", t);
        if (st_.mqtt.status == was.status) return;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::cloudState(const std::string& state, long long queued) {
    // Not carried to the cloud (it knows its own socket): nobody is told.
    std::lock_guard<std::mutex> lk(mu_);
    const long long t = now();
    st_.cloud_state  = state;
    st_.cloud_queued = queued;
    if (state == "connected") {
        setPart(st_.cloud, Status::Ok, "", t);
    } else if (state == "unreachable" || state == "refused" || state == "revoked" || state == "closed") {
        setPart(st_.cloud, Status::Degraded, state, t);
    } else if (state == "off" || state == "no_token" || state == "unavailable") {
        // Switched off, or it cannot run at all (no token, no WebSocket client).
        setPart(st_.cloud, Status::Off, "", t);
    }
    // "connecting": on its way between two of the above; the part stays.
}

void Health::evaluateSource(long long t) {
    if (!st_.source_set) {
        setPart(st_.source, Status::Unknown, "", t);
        return;
    }
    const auto& f = st_.source_facts;
    if (f.kind == "ble") {
        if (!f.bluetooth_compiled) setPart(st_.source, Status::Degraded, "not_compiled", t);
        else if (!st_.paired) setPart(st_.source, Status::Unknown, "", t);
        else if (!*st_.paired) setPart(st_.source, Status::Degraded, "not_paired", t);
        else setPart(st_.source, Status::Ok, "", t);
        return;
    }
    if (f.transport == "local") {
        if (!st_.folder_ok) setPart(st_.source, Status::Unknown, "", t);
        else if (!*st_.folder_ok) setPart(st_.source, Status::Degraded, "folder_problem", t);
        else setPart(st_.source, Status::Ok, "", t);
        return;
    }
    // ez Share, FlashAir: cardHealth's words (ListingPlan.cpp).
    const std::string& w = st_.card_word;
    if (w.empty()) setPart(st_.source, Status::Unknown, "", t);
    else if (w == "OK") setPart(st_.source, Status::Ok, "", t);
    else if (w == "Not answering for 12 h") setPart(st_.source, Status::Degraded, "not_answering_12h", t);
    else if (w == "Not answering for 1 h") setPart(st_.source, Status::Degraded, "not_answering_1h", t);
    else setPart(st_.source, Status::Degraded, "not_answering", t);
}

void Health::sourceIs(const SourceFacts& f) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        const auto& was = st_.source_facts;
        if (!st_.source_set || f.kind != was.kind || f.transport != was.transport || f.format != was.format) {
            // Another source: what the old one's collections found is not its.
            st_.card_word.clear();
            st_.folder_ok.reset();
            st_.paired.reset();
        }
        st_.source_facts = f;
        st_.source_set   = true;
        evaluateSource(t);
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::sourceMachine(const Machine& m) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (m.manufacturer.empty() && m.model.empty() && m.serial.empty()) return;
        if (st_.machine && st_.machine->manufacturer == m.manufacturer && st_.machine->model == m.model &&
            st_.machine->serial == m.serial)
            return;
        st_.machine = m;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::cardAnswered(bool answering, const std::string& card_health) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        st_.card_word = card_health.empty() ? std::string(answering ? "OK" : "Not answering") : card_health;
        evaluateSource(t);
        // The card is a device too: present while the last burst answered.
        const std::string kind = st_.source_facts.transport;
        if (kind == "ezshare" || kind == "flashair") {
            Device& d = deviceFor(kind, "card");
            const std::string present = answering ? "yes" : "no";
            if (d.present != present) {
                d.present    = present;
                d.since      = t;
                d.last_heard = answering ? 0 : t;
            }
        }
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::folderChecked(bool card_root) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (st_.folder_ok && *st_.folder_ok == card_root) return;
        const long long t = now();
        st_.folder_ok = card_root;
        evaluateSource(t);
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::bluetoothPaired(bool paired) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (st_.paired && *st_.paired == paired) return;
        const long long t = now();
        st_.paired = paired;
        evaluateSource(t);
        changed = settle(t);
    }
    if (changed) notify();
}

Device* Health::findDevice(const std::string& kind, const std::string& id) {
    for (auto& d : st_.devices)
        if (d.kind == kind && (d.id == id || singleInstance(kind))) return &d;
    return nullptr;
}

Device& Health::deviceFor(const std::string& kind, const std::string& id) {
    if (Device* d = findDevice(kind, id)) {
        if (!sameId(*d, id) && !id.empty()) {
            // One of its kind: the same device under the id it has now.
            Device moved = *d;
            moved.id = id;
            st_.devices.erase(st_.devices.begin() + (d - st_.devices.data()));
            const auto at = std::lower_bound(st_.devices.begin(), st_.devices.end(), moved, before);
            return *st_.devices.insert(at, moved);
        }
        return *d;
    }
    Device fresh;
    fresh.kind = kind;
    fresh.id   = id.empty() ? kind : id;
    const auto at = std::lower_bound(st_.devices.begin(), st_.devices.end(), fresh, before);
    return *st_.devices.insert(at, fresh);
}

void Health::configuredDevices(const std::vector<DeviceSpec>& specs) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const long long t = now();
        for (const auto& s : specs) {
            Device& d      = deviceFor(s.kind, s.id);
            d.not_compiled = s.not_compiled;
        }
        // A configured kind no longer in the settings goes; units stay.
        st_.devices.erase(std::remove_if(st_.devices.begin(), st_.devices.end(),
                                         [&](const Device& d) {
                                             if (!singleInstance(d.kind)) return false;
                                             return std::none_of(specs.begin(), specs.end(),
                                                                 [&](const DeviceSpec& s) { return s.kind == d.kind; });
                                         }),
                          st_.devices.end());
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::deviceKnown(const std::string& kind, const std::string& id, const std::string& firmware) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (findDevice(kind, id)) return;
        Device& d = deviceFor(kind, id);
        if (!firmware.empty()) d.firmware = firmware;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::deviceHeard(const std::string& kind, const std::string& id, const std::string& firmware) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (const Device* d = findDevice(kind, id);
            d && sameId(*d, id) && d->present == "yes" && (firmware.empty() || d->firmware == firmware))
            return;
        const long long t = now();
        Device& d = deviceFor(kind, id);
        if (d.present != "yes") {
            d.present    = "yes";
            d.since      = t;
            d.last_heard = 0;
        }
        if (!firmware.empty()) d.firmware = firmware;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::deviceAway(const std::string& kind, const std::string& id) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (const Device* d = findDevice(kind, id); d && sameId(*d, id) && d->present == "no") return;
        const long long t = now();
        Device& d = deviceFor(kind, id);
        if (d.present != "no") {
            d.present    = "no";
            d.since      = t;
            d.last_heard = t;
        }
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::deviceUpdateEnded(const std::string& kind, const std::string& id, bool ok) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (const Device* d = findDevice(kind, id); d && sameId(*d, id) && d->update_failed == !ok) return;
        Device& d       = deviceFor(kind, id);
        d.update_failed = !ok;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::deviceCapture(const std::string& kind, const std::string& id, long long overflows,
                           long long overflows_in_write, long long torn_dropped) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (const Device* d = findDevice(kind, id);
            d && sameId(*d, id) && d->overflows == overflows &&
            d->overflows_in_write == overflows_in_write && d->torn_dropped == torn_dropped)
            return;
        Device& d            = deviceFor(kind, id);
        d.overflows          = overflows;
        d.overflows_in_write = overflows_in_write;
        d.torn_dropped       = torn_dropped;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::deviceForgotten(const std::string& kind, const std::string& id) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto n = st_.devices.size();
        st_.devices.erase(std::remove_if(st_.devices.begin(), st_.devices.end(),
                                         [&](const Device& d) { return d.kind == kind && d.id == id; }),
                          st_.devices.end());
        if (st_.devices.size() == n) return;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::garminSignedIn(bool signed_in) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        Device* d = findDevice("garmin", "garmin");
        if (!d) return;   // Garmin is not configured: no card for it
        const std::string present = signed_in ? "yes" : "no";
        if (d->present == present && d->signed_out == !signed_in) return;
        const long long t = now();
        if (d->present != present) {
            d->present    = present;
            d->since      = t;
            d->last_heard = signed_in ? 0 : t;
        }
        d->signed_out = !signed_in;
        changed = settle(t);
    }
    if (changed) notify();
}

void Health::night(const std::optional<Night>& n) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (st_.night == n) return;
        st_.night = n;
        changed = settle(now());
    }
    if (changed) notify();
}

void Health::sleephqSends(bool on) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (st_.sleephq_sends == on) return;
        st_.sleephq_sends = on;
        changed = settle(now());   // it is in what the cloud carries
    }
    if (changed) notify();
}

void Health::uiReady(bool ready) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.ui = ready;
}

void Health::setReaders(Readers r) {
    std::lock_guard<std::mutex> lk(mu_);
    readers_ = std::move(r);
}

void Health::storageEvent() {
    std::function<std::optional<Readers::Space>()> space;
    {
        std::lock_guard<std::mutex> lk(mu_);
        space = readers_.space;
    }
    if (space) {
        if (const auto s = space()) storageSpace(s->free_bytes, s->total_bytes);
    }
    memoryEvent();
}

void Health::memoryEvent() {
    std::function<std::optional<Readers::Memory>()> memory;
    {
        std::lock_guard<std::mutex> lk(mu_);
        memory = readers_.memory;
    }
    if (!memory) return;
    if (const auto m = memory()) memoryUse(m->resident_bytes, m->limit_bytes);
}

void Health::nightEvent() {
    std::function<std::optional<Night>()> reader;
    {
        std::lock_guard<std::mutex> lk(mu_);
        reader = readers_.night;
    }
    if (!reader) return;
    try {
        night(reader());
    } catch (...) {
        // Not read this time: the night stands as it was.
    }
}

Snapshot Health::snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return snapshotLocked(now());
}

Snapshot Health::snapshotLocked(long long t) const {
    Snapshot s;
    s.at           = t;
    s.started_at   = st_.started_at;
    s.instance     = st_.instance;
    s.latest       = st_.latest;
    s.database     = st_.database;
    s.engine       = st_.engine;
    s.storage      = st_.storage;
    s.free_mb      = st_.storage_read && st_.free_bytes >= 0 ? st_.free_bytes / kMiB : -1;
    s.memory       = st_.memory;
    s.rss_mb       = st_.rss_bytes >= 0 ? st_.rss_bytes / kMiB : -1;
    s.limit_mb     = st_.limit_bytes > 0 ? st_.limit_bytes / kMiB : -1;
    s.mqtt         = st_.mqtt;
    s.cloud        = st_.cloud;
    s.cloud_state  = st_.cloud_state;
    s.cloud_queued = st_.cloud_queued;
    s.source       = st_.source;
    s.source_facts = st_.source_facts;
    s.machine      = st_.machine;
    s.device_list  = st_.devices;
    s.night        = st_.night;
    s.sleephq_sends = st_.sleephq_sends;
    s.ui           = st_.ui;
    s.changed_at   = st_.changed_at;
    bool degraded = false;
    for (const auto& d : st_.devices) degraded = degraded || d.status() == Status::Degraded;
    s.devices.status = degraded ? Status::Degraded : Status::Ok;
    return s;
}

// ── the projections ──────────────────────────────────────────────────────────

Status rollUp(const Snapshot& s) {
    return worst({s.database.status, s.storage.status, s.memory.status, s.mqtt.status, s.cloud.status,
                  s.source.status, s.devices.status});
}

Status cloudRollUp(const Snapshot& s) {
    return worst({s.database.status, s.storage.status, s.memory.status, s.mqtt.status, s.source.status,
                  s.devices.status});
}

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, v);
}

Json::Value cloudJson(const Snapshot& s) {
    Json::Value h(Json::objectValue);
    h["v"]          = 1;
    h["status"]     = word(cloudRollUp(s));
    h["changed_at"] = isoUtc(s.changed_at > 0 ? s.changed_at : s.at);

    Json::Value inst(Json::objectValue);
    inst["started_at"] = isoUtc(s.started_at > 0 ? s.started_at : s.at);
    inst["platform"]   = s.instance.platform;
    inst["install"]    = s.instance.install;
    inst["latest"]     = s.latest.empty() ? Json::Value() : Json::Value(clip(s.latest, kMaxIdChars));
    h["instance"] = inst;

    // 5.1: the parts by status, no figures that move every minute; never `cloud`.
    Json::Value c(Json::objectValue);
    c["database"] = partJson(s.database, true);
    if (!s.engine.empty()) c["database"]["engine"] = s.engine;
    c["storage"] = partJson(s.storage, true);
    c["memory"]  = partJson(s.memory, false);
    c["mqtt"]    = partJson(s.mqtt, true);
    c["source"]  = sourceJson(s, false);
    h["components"] = c;

    h["night"] = nightJson(s.night);

    // cpapdash-sleephq SDD-005 D2: whether this install sends SleepHQ its
    // nights itself, so CpapDash sends them only when it does not.
    if (s.sleephq_sends) {
        Json::Value ex(Json::objectValue);
        ex["sleephq"] = *s.sleephq_sends;
        h["exports"] = ex;
    }

    Json::Value devs(Json::arrayValue);
    for (const auto& d : s.device_list) {
        if (devs.size() >= kCloudMaxDevices) break;
        devs.append(deviceJson(d));
    }
    h["devices"] = devs;
    // 8 KiB at most: the last devices go first.
    while (compact(h).size() > kCloudMaxBytes && !h["devices"].empty()) {
        Json::Value removed;
        h["devices"].removeIndex(h["devices"].size() - 1, &removed);
    }
    return h;
}

Json::Value detailsJson(const Snapshot& s) {
    Json::Value v(Json::objectValue);
    v["service"] = "hms-cpap";
    v["status"]  = word(rollUp(s));
    v["at"]      = isoUtc(s.at);

    const long long started = s.started_at > 0 ? s.started_at : s.at;
    Json::Value inst(Json::objectValue);
    inst["release"]    = s.instance.release;
    inst["started_at"] = isoUtc(started);
    inst["uptime_s"]   = static_cast<Json::Int64>(std::max(0LL, s.at - started));
    inst["platform"]   = s.instance.platform;
    inst["install"]    = s.instance.install;
    inst["latest"]     = s.latest.empty() ? Json::Value() : Json::Value(s.latest);
    v["instance"] = inst;

    Json::Value c(Json::objectValue);
    c["database"] = partJson(s.database, true);
    if (!s.engine.empty()) c["database"]["engine"] = s.engine;
    c["storage"]            = partJson(s.storage, true);
    c["storage"]["free_mb"] = mbOrNull(s.free_mb);
    c["memory"]             = partJson(s.memory, false);
    c["memory"]["rss_mb"]   = mbOrNull(s.rss_mb);
    c["memory"]["limit_mb"] = mbOrNull(s.limit_mb);
    c["mqtt"]               = partJson(s.mqtt, true);
    c["cloud"]              = partJson(s.cloud, true);
    c["cloud"]["state"]     = s.cloud_state.empty() ? std::string("off") : s.cloud_state;
    c["cloud"]["queued"]    = static_cast<Json::Int64>(s.cloud_queued);
    c["source"]             = sourceJson(s, true);
    // SDD-090: the Home Assistant integration's presence. Information only:
    // it never counts toward the roll-up, and an integration that went quiet
    // still owns its machines.
    {
        const Json::Value owners = HaWatch::instance().presenceJson(s.at);
        Json::Value ha(Json::objectValue);
        std::string state = owners.empty() ? "off" : "away";
        long long last = 0;
        for (const auto& o : owners) {
            if (o["connected"].asBool()) state = "connected";
            if (o["last_ping"].isInt64()) last = std::max<long long>(last, o["last_ping"].asInt64());
        }
        ha["state"] = state;
        ha["last_seen"] = last > 0 ? Json::Value(isoUtc(last)) : Json::Value();
        ha["owners"] = owners;
        c["ha_integration"] = ha;
    }
    v["components"] = c;

    v["night"] = nightJson(s.night);
    if (s.sleephq_sends) v["exports"]["sleephq"] = *s.sleephq_sends;   // SDD-005 D2, as the cloud has it
    Json::Value devs(Json::arrayValue);
    for (const auto& d : s.device_list) devs.append(deviceJson(d));
    v["devices"] = devs;
    return v;
}

Json::Value healthJson(const Snapshot& s, const Liveness& l) {
    Json::Value j(Json::objectValue);
    j["status"]  = word(rollUp(s));
    j["version"] = HMS_CPAP_VERSION;
    j["service"] = "hms-cpap";
    j["ui"]      = s.ui;
    j["setup_complete"] = l.has_config && l.setup_complete;
    if (l.has_config) {
        j["source"]   = l.source;
        j["database"] = l.database;
    }
    Json::Value c(Json::objectValue);
    c["database"] = word(s.database.status);
    c["storage"]  = word(s.storage.status);
    c["memory"]   = word(s.memory.status);
    c["mqtt"]     = word(s.mqtt.status);
    c["cloud"]    = word(s.cloud.status);
    c["source"]   = word(s.source.status);
    c["devices"]  = word(s.devices.status);
    j["components"] = c;
    const long long started = s.started_at > 0 ? s.started_at : s.at;
    j["started_at"] = isoUtc(started);
    j["uptime_s"]   = static_cast<Json::Int64>(std::max(0LL, s.at - started));
    return j;
}

Answer healthAnswer(const Health& h, const Liveness& l) {
    Answer a;
    a.code = 200;   // whenever it answers (D4): the add-on restarts and the updaters roll back on anything else
    a.body = compact(healthJson(h.snapshot(), l));
    return a;
}

Answer detailsAnswer(Health& h) {
    h.memoryEvent();
    const Snapshot s = h.snapshot();
    Answer a;
    a.code = rollUp(s) == Status::Ok ? 200 : 503;
    a.body = compact(detailsJson(s));
    return a;
}

}  // namespace hms_cpap::health
