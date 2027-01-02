#include "clients/AirSense11BleClient.h"
#include "health/Health.h"
#include "mqtt/LiveState.h"
#include "services/As11Settings.h"
#include "services/As11StrWriter.h"
#include "services/CardFileFeed.h"
#include "utils/KeepAwake.h"
#include "utils/MachineClocks.h"

#include <algorithm>
#include <filesystem>
#include <chrono>
#include <ctime>
#include <iostream>
#include <thread>

namespace hms_cpap {

// SDD-057. The conversation is as11::Session; the link is a ble::ITransport.
// Nothing here logs the clientId, the key, the code or a payload.

namespace {
constexpr const char* kTag = "AirSense11 BLE: ";
} // namespace

AirSense11BleClient::AirSense11BleClient(std::string data_dir, std::string address,
                                         std::shared_ptr<ble::ITransport> transport, as11::Timeouts timeouts)
    : data_dir_(std::move(data_dir)),
      address_(ble::lower(std::move(address))),
      transport_(transport ? std::move(transport) : ble::makeHostTransport(kTag)),
      session_([this](const std::vector<uint8_t>& f) { return writeFrame(f); }, timeouts) {
    if (!transport_ || !transport_->available()) {
        std::cerr << kTag << "no Bluetooth adapter: the machine cannot be read directly" << std::endl;
        return;
    }
    const auto radio = transport_->radio(false);
    std::cout << kTag << "initialized (" << transport_->backend()
              << (radio.adapter.empty() ? "" : ", adapter " + radio.adapter) << ")" << std::endl;
}

AirSense11BleClient::~AirSense11BleClient() {
    stopNightLoop();
    std::lock_guard<std::timed_mutex> lk(op_mtx_);
    session_.pairCancel();
    dropLink();
    transport_.reset();
}

void AirSense11BleClient::note(const std::string& what) {
    {
        std::lock_guard<std::mutex> lk(err_mtx_);
        last_error_ = what;
    }
    std::cerr << kTag << what << std::endl;
}

std::string AirSense11BleClient::lastError() const {
    std::lock_guard<std::mutex> lk(err_mtx_);
    return last_error_;
}

bool AirSense11BleClient::paired() const {
    return as11::loadCredentials(as11::credentialsPath(data_dir_)).has_value();
}

bool AirSense11BleClient::pairPending() const { return session_.pairPending(); }

IAirSense11Pairing::Presence AirSense11BleClient::presence() const {
    Presence p;
    p.connected    = link_up_;
    p.therapy      = link_up_ && therapy_;
    p.streaming    = streaming_;
    p.last_contact = last_contact_;
    p.bluetooth_stuck = bluetooth_stuck_;
    return p;
}

// ── issue #108: one machine, the paired one ──

namespace {
// "ResMed 535441" names the machine by its serial's tail. True when the
// advert's name could be the machine with `serial` (an advert without the
// name, or with another form of name, is not ruled out by it).
bool nameFitsSerial(const std::string& name, const std::string& serial) {
    static const std::string kPrefix = "ResMed ";
    if (serial.empty() || name.size() <= kPrefix.size() || name.compare(0, kPrefix.size(), kPrefix) != 0)
        return true;
    const std::string tail = name.substr(kPrefix.size());
    return tail.size() <= serial.size() && serial.compare(serial.size() - tail.size(), tail.size(), tail) == 0;
}
} // namespace

void AirSense11BleClient::setPairedSerial(const std::string& serial) {
    std::lock_guard<std::timed_mutex> op(op_mtx_);
    std::lock_guard<std::mutex> lk(seen_mtx_);
    serial_ = serial;
}

bool AirSense11BleClient::ours(const ble::Device& d) const {
    if (!address_.empty()) return ble::lower(d.address) == address_;
    return nameFitsSerial(d.name, serial_);
}

bool AirSense11BleClient::isSavedMachine(const ble::Device& d) const {
    // Positively the saved one: its address, or (no address saved) an advert
    // name that carries the saved serial's tail. An unnamed advert with only
    // a serial saved is not proof: its refusal is a neighbour's.
    if (!address_.empty()) return ble::lower(d.address) == address_;
    if (serial_.empty() || d.name.rfind("ResMed ", 0) != 0) return false;
    return nameFitsSerial(d.name, serial_);
}

bool AirSense11BleClient::refused(const ble::Device& d) const {
    if (pairing_scan_) return false;
    std::lock_guard<std::mutex> lk(seen_mtx_);
    const std::string a = ble::lower(d.address);
    return std::any_of(others_.begin(), others_.end(),
                       [&](const Machines::Other& o) { return o.refused && o.address == a; });
}

void AirSense11BleClient::noteOther(const ble::Device& d, bool refusal) {
    const std::string a = ble::lower(d.address);
    const std::string name = d.name.empty() ? "<unnamed AirSense 11>" : d.name;
    const auto now = static_cast<long long>(std::time(nullptr));
    bool first = false;
    bool newly_refused = false;
    {
        std::lock_guard<std::mutex> lk(seen_mtx_);
        auto it = std::find_if(others_.begin(), others_.end(),
                               [&](const Machines::Other& o) { return o.address == a; });
        if (it == others_.end()) {
            others_.push_back({name, a, now, refusal});
            first = true;
            newly_refused = refusal;
        } else {
            if (!d.name.empty()) it->name = d.name;
            it->last_seen = now;
            newly_refused = refusal && !it->refused;
            it->refused = it->refused || refusal;
        }
    }
    // Once per machine per run, not on every scan.
    if (newly_refused)
        std::cerr << kTag << name << " (" << a << ") does not know this pairing: it is another machine, "
                  << "passed over from now on; looking for the paired one" << std::endl;
    else if (first)
        std::cout << kTag << "another ResMed machine is in range, " << name << " (" << a
                  << "): only the paired one is used" << std::endl;
}

IAirSense11Pairing::Machines AirSense11BleClient::machines() const {
    Machines m;
    std::lock_guard<std::mutex> lk(seen_mtx_);
    m.address = address_;
    m.serial = serial_;
    m.pairing_lost = pairing_lost_;
    for (const auto& o : others_)
        if (o.address != address_) m.others.push_back(o);
    return m;
}

void AirSense11BleClient::sessionOpened(const std::string& serial) {
    const std::string a = ble::lower(device_.address);
    bool changed = false;
    std::string address, saved_serial;
    {
        std::lock_guard<std::mutex> lk(seen_mtx_);
        if (address_.empty() && !a.empty()) { address_ = a; changed = true; }
        if (!serial.empty() && serial_ != serial) { serial_ = serial; changed = true; }
        address = address_;
        saved_serial = serial_;
        // A machine that opened a session knows the pairing: not an "other".
        others_.erase(std::remove_if(others_.begin(), others_.end(),
                                     [&](const Machines::Other& o) { return o.address == a; }),
                      others_.end());
    }
    pairing_lost_ = false;
    // SDD-084: the paired machine connected (a session with this pairing's keys).
    health::model().deviceHeard("as11_ble", saved_serial.empty() ? std::string("as11_ble") : saved_serial);
    if (!changed) return;
    std::cout << kTag << device_.name << " (serial " << saved_serial << ", " << address
              << ") opened a session with this pairing: it is the saved machine now, and other ResMed "
              << "machines are passed over" << std::endl;
    if (machine_saved_) machine_saved_(address, saved_serial);
}

as11::Result AirSense11BleClient::openSession(const as11::Credentials& creds, int scan_ms, std::string* serial,
                                              bool* flag) {
    for (int refusals = 0;; ++refusals) {
        if (!connectLink(kConnectMs, scan_ms)) return link_failure_;
        as11::Result r = session_.open(creds);
        if (r == as11::Result::Verify) {
            const std::string why = session_.lastError();
            const bool saved = isSavedMachine(device_);
            dropLink();
            if (saved) {
                // The paired machine itself: a real lost pairing. Said once,
                // and it is not asked again until it is paired again.
                pairing_lost_ = true;
                note("the paired machine " + device_.name + " no longer knows this pairing (" + why +
                     "): pair it again from the Devices page");
                return r;
            }
            // Not the saved machine (none is saved yet, on an install paired
            // before 7.1.1) and it does not know the keys: a neighbour's
            // machine. Passed over for the run; the scan goes on.
            note(device_.name + " refused the session: " + why);
            noteOther(device_, true);
            if (refusals + 1 >= kMaxRefusalsPerConnect) return r;
            continue;
        }
        if (r == as11::Result::Ok) r = session_.getState(serial, flag);
        if (r != as11::Result::Ok) {
            note(std::string("session failed: ") + session_.lastError());
            dropLink();
            return r;
        }
        sessionOpened(*serial);
        return r;
    }
}

bool AirSense11BleClient::busy() const {
    if (pairPending()) return true;
    // A pull or a pairing holds the operation lock while it talks to the machine.
    if (!op_mtx_.try_lock()) return true;
    op_mtx_.unlock();
    return false;
}

// ── adapter, scan, connect ──

bool AirSense11BleClient::scan(int timeout_ms) {
    device_ = {};
    have_device_ = false;
    link_failure_ = as11::Result::Connect;
    // The computer's own radio first: an adapter that is off cannot discover,
    // and the OS's refusal reads like the machine being away.
    const auto radio = transport_->radio(true);
    if (radio.state != ble::Radio::Ready) {
        if (radio.state == ble::Radio::RfKilled || radio.state == ble::Radio::Off ||
            radio.state == ble::Radio::Unauthorized)
            link_failure_ = as11::Result::RadioOff;
        {
            std::lock_guard<std::mutex> lk(err_mtx_);
            last_error_ = radio.detail;
        }
        return false;   // radio(true) has logged why
    }
    // `advertising`: only a device seen in this discovery. Off, the OS's
    // cache counts too, but only under the machine's own name once that is
    // known.
    auto wanted = [this](const ble::Device& d, bool advertising) {
        if (!as11::advertIsAirSense(d.name, d.uuids)) return false;
        if (advertising && !d.advertising) return false;
        // #108: only the paired machine. Another ResMed machine in range is
        // noted (said once per run) and passed over, and so is one that
        // refused this pairing earlier in the run.
        if (!ours(d) || refused(d)) {
            if (advertising) noteOther(d, false);
            return false;
        }
        if (!advertising && !machine_name_.empty() && d.name != machine_name_) return false;
        // #67: recovering, the fresh advert must be the same machine.
        if (advertising && match_name_ && !machine_name_.empty() && !d.name.empty() && d.name != machine_name_)
            return false;
        return true;
    };
    auto take = [this](const ble::Device& d) {
        device_ = d;
        // An advert without its name (matched by the machine's service): the
        // name it had when it was paired, which is the same machine.
        if (device_.name.empty()) device_.name = machine_name_.empty() ? "<unnamed AirSense 11>" : machine_name_;
        have_device_ = true;
    };

    if (!rediscover_) {
        for (const auto& d : transport_->known()) {
            if (!wanted(d, false)) continue;
            take(d);
            std::cout << kTag << "found " << device_.name << " (already known)" << std::endl;
            return true;
        }
    }
    const auto res = transport_->discover([&](const ble::Device& d) { return wanted(d, true); }, timeout_ms);
    if (!res.started) {
        note("scan start failed: " + res.error);
        return false;
    }
    const bool found = res.device.has_value();
    if (found) take(*res.device);
    if (found) {
        rediscover_ = false;
        match_name_ = false;
        std::cout << kTag << "found " << device_.name << " (advertising now)" << std::endl;
    } else {
        note("machine not advertising (asleep, out of range, or connected elsewhere)");
    }
    return found;
}

bool AirSense11BleClient::connectLink(int timeout_ms, int scan_ms) {
    if (!transport_ || !transport_->available()) {
        note("no Bluetooth adapter");
        return false;
    }
    // A pairing removed while a link was up: its OS object goes now.
    if (forget_pending_.exchange(false)) {
        forgetCachedMachine();
        rediscover_ = true;
        clearRefusals();
    }
    if (forget_saved_pending_.exchange(false)) forgetSavedMachine();
    if (!scan(scan_ms)) return false;

    auto attempt = [this, timeout_ms] {
        ble::LinkHandlers handlers;
        // A fresh conversation before the first notification can land.
        handlers.ready = [this] { session_.onConnected(); };
        handlers.notify = [this](const std::vector<uint8_t>& v) { session_.onNotify(v); };
        // The link dropping wakes whatever the session waits on.
        handlers.disconnected = [this] { session_.onDisconnect(); };
        ble::ConnectOptions options;
        options.resolve_timeout_ms = timeout_ms;
        options.resolve_poll_ms = 250;
        return transport_->connect(device_, {as11::kWriteUuid, as11::kNotifyUuid}, std::move(handlers), options);
    };
    auto res = attempt();
    // A remembered machine that would not connect: find it again by its
    // advert and connect to what that advert names, once.
    if (!res.link && !device_.advertising) {
        std::cerr << kTag << "the remembered " << device_.name
                  << " did not connect; looking for it by its advert" << std::endl;
        session_.onDisconnect();
        rediscover_ = true;
        if (!scan(kScanMs)) return false;
        res = attempt();
    }
    // #67: the machine is in sight and will not link. Each counted failure
    // moves the recovery one rung; a rung that does something is followed at
    // once by a fresh attempt. Only failures drive it, never a timer.
    while (!res.link) {
        noteLinkError(res);
        if (!ble::countsTowardRecovery(res.error)) break;
        if (!recover(recovery_.onFailure())) break;
        session_.onDisconnect();
        if (!scan(kScanMs)) return false;
        res = attempt();
    }
    if (!res.link) {
        dropLink();
        return false;
    }
    if (recovery_.failures() > 0)
        std::cout << kTag << "the link is back after " << recovery_.failures() << " failed attempt(s)" << std::endl;
    recovery_.onSuccess();
    bluetooth_stuck_ = false;
    link_ = std::move(res.link);
    const uint16_t mtu = link_->mtu();
    write_chunk_ = mtu > 23 ? mtu - 3 : 20;
    std::cout << kTag << "connected to " << device_.name << std::endl;
    link_up_      = true;
    last_contact_ = static_cast<long long>(std::time(nullptr));
    return true;
}

void AirSense11BleClient::noteLinkError(const ble::ConnectResult& res) {
    std::string what;
    switch (res.error) {
    case ble::LinkError::Resolve: what = "services not resolved in time"; break;
    case ble::LinkError::NoCharacteristics:
        what = "the machine's characteristics were not found" + (res.detail.empty() ? "" : " (" + res.detail + ")");
        break;
    case ble::LinkError::Notify: what = "notifications could not be enabled: " + res.detail; break;
    default: what = "connect failed"; break;
    }
    // #67: still not recovering, and the page and the log keep saying so.
    note(bluetooth_stuck_ ? "Bluetooth adapter not recovering (" + what + ")" : what);
}

// ── #67: a machine in sight that will not link ──

namespace {
std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : ", ") + x;
    return s;
}
} // namespace

int AirSense11BleClient::forgetCachedMachine() {
    if (!transport_ || !transport_->available()) return 0;
    std::vector<std::string> dropped;
    auto drop = [&](const ble::Device& d) {
        if (d.id.empty() || std::find(dropped.begin(), dropped.end(), d.id) != dropped.end()) return;
        if (!transport_->forget(d)) return;
        dropped.push_back(d.id);
        std::cout << kTag << "forgot the cached object for " << (d.name.empty() ? d.id : d.name) << std::endl;
    };
    if (have_device_) drop(device_);
    // Every object that is this machine: the one just used, and any other
    // the OS still holds under its address or its name.
    for (const auto& d : transport_->known()) {
        if (!address_.empty() && ble::lower(d.address) != address_) continue;
        if (!as11::advertIsAirSense(d.name, d.uuids)) continue;
        if (!machine_name_.empty() && !d.name.empty() && d.name != machine_name_) continue;
        drop(d);
    }
    have_device_ = false;
    return static_cast<int>(dropped.size());
}

std::vector<std::string> AirSense11BleClient::othersConnected() {
    std::vector<std::string> out;
    if (!transport_) return out;
    for (const auto& d : transport_->known()) {
        if (!d.connected) continue;
        if (have_device_ && d.id == device_.id) continue;
        if (as11::advertIsAirSense(d.name, d.uuids) && (machine_name_.empty() || d.name == machine_name_)) continue;
        out.push_back(d.name.empty() ? d.address : d.name + " (" + d.address + ")");
    }
    return out;
}

bool AirSense11BleClient::recover(ble::RecoveryStep step) {
    switch (step) {
    case ble::RecoveryStep::None:
        return false;
    case ble::RecoveryStep::Forget:
        std::cerr << kTag << device_.name << " is in sight but did not link " << recovery_.failures()
                  << " times in a row: forgetting the OS's cached object and finding it again by a fresh advert"
                  << std::endl;
        if (machine_name_.empty() && !device_.name.empty() && device_.name[0] != '<') machine_name_ = device_.name;
        forgetCachedMachine();
        rediscover_ = true;
        match_name_ = true;
        return true;
    case ble::RecoveryStep::ResetAdapter: {
        // Never under a transfer hms-cpap itself has running on the radio.
        const auto in_use = ble::radioInUse();
        if (!in_use.empty()) {
            std::cerr << kTag << "the link still fails after the forget, but the adapter is not reset while "
                      << joined(in_use) << ": the next failure asks again" << std::endl;
            recovery_.resetDeferred();
            return false;
        }
        const auto others = othersConnected();
        if (!others.empty())
            std::cerr << kTag << "WARNING: resetting the Bluetooth adapter now; these devices are linked on it and "
                      << "lose their link too: " << joined(others) << std::endl;
        else
            std::cerr << kTag << "the link still fails after the forget: resetting the Bluetooth adapter "
                      << "(no other device is linked on it)" << std::endl;
        forgetCachedMachine();
        const auto r = transport_->resetAdapter();
        if (r.ok) std::cout << kTag << "the adapter was reset: finding the machine again by a fresh advert" << std::endl;
        else std::cerr << kTag << "the adapter could not be reset: " << r.detail << std::endl;
        rediscover_ = true;
        match_name_ = true;
        // One more fresh attempt decides it, reset or not.
        return true;
    }
    case ble::RecoveryStep::NotRecovering:
        bluetooth_stuck_ = true;
        note("Bluetooth adapter not recovering: the machine is in sight but will not link, after forgetting it "
             "and resetting the adapter. Use Reset Bluetooth on the Devices page.");
        return false;
    }
    return false;
}

void AirSense11BleClient::forgetMachine() {
    // Never wait here for a link to end: the Devices page's request would
    // hang for it. Held, the forget happens on the next connect instead.
    std::unique_lock<std::timed_mutex> lk(op_mtx_, std::try_to_lock);
    if (!lk.owns_lock()) {
        forget_pending_ = true;
        std::cout << kTag << "the machine's cached object is dropped on the next connect" << std::endl;
        return;
    }
    const int n = forgetCachedMachine();
    rediscover_ = true;
    // #108: the saved machine stays: the next pairing goes to it (the usual
    // case is pairing it again after it lost the pairing). A different
    // machine is forgetPairedMachine.
    clearRefusals();
    std::cout << kTag << "the pairing was removed: " << n << " cached object(s) for the machine forgotten" << std::endl;
}

void AirSense11BleClient::clearRefusals() {
    // New keys, or none: no machine has refused them yet.
    std::lock_guard<std::mutex> lk(seen_mtx_);
    pairing_lost_ = false;
    for (auto& o : others_) o.refused = false;
}

void AirSense11BleClient::forgetPairedMachine() {
    std::unique_lock<std::timed_mutex> lk(op_mtx_, std::try_to_lock);
    if (!lk.owns_lock()) {
        forget_saved_pending_ = true;
        return;
    }
    forgetSavedMachine();
}

void AirSense11BleClient::forgetSavedMachine() {
    // #108: "Pair a different machine": the next pairing may find another
    // one. Under op_mtx_.
    {
        std::lock_guard<std::mutex> lk(seen_mtx_);
        address_.clear();
        serial_.clear();
    }
    machine_name_.clear();
    clearRefusals();
    std::cout << kTag << "the saved machine was forgotten: the next pairing takes the machine it reaches"
              << std::endl;
}

IAirSense11Pairing::BluetoothReset AirSense11BleClient::resetBluetooth() {
    BluetoothReset out;
    if (!transport_ || !transport_->available()) {
        out.detail = "no Bluetooth adapter";
        out.reason = "no_adapter";
        return out;
    }
    if (streaming_) {
        out.state = BluetoothReset::State::Busy;
        out.detail = "not reset: a night is streaming from the machine";
        out.reason = "streaming";
        return out;
    }
    struct Want {
        AirSense11BleClient* c;
        explicit Want(AirSense11BleClient* x) : c(x) { c->want_radio_ = true; c->wake_.notify_all(); }
        ~Want() { c->want_radio_ = false; c->wake_.notify_all(); }
    } want(this);
    std::lock_guard<std::timed_mutex> lk(op_mtx_);
    if (session_.pairPending()) {
        out.state = BluetoothReset::State::Busy;
        out.detail = "not reset: a pairing is open";
        out.reason = "pairing_open";
        return out;
    }
    if (const auto in_use = ble::radioInUse(); !in_use.empty()) {
        out.state = BluetoothReset::State::Busy;
        out.detail = "not reset: " + joined(in_use) + " is running";
        out.reason = ble::radioInUseCodes().front();
        return out;
    }
    std::cerr << kTag << "Reset Bluetooth (Devices page)" << std::endl;
    out.others_connected = othersConnected();
    if (!out.others_connected.empty())
        std::cerr << kTag << "WARNING: resetting the Bluetooth adapter; these devices are linked on it and lose "
                  << "their link too: " << joined(out.others_connected) << std::endl;
    out.forgot = forgetCachedMachine() > 0;
    const auto r = transport_->resetAdapter();
    out.adapter_reset = r.ok;
    // A new start: the next failures climb the ladder from the bottom.
    recovery_.restart();
    bluetooth_stuck_ = false;
    rediscover_ = true;
    match_name_ = !machine_name_.empty();
    if (r.ok) {
        out.state = BluetoothReset::State::Done;
        std::cout << kTag << "Bluetooth reset: the next connect finds the machine by a fresh advert" << std::endl;
    } else {
        out.state = BluetoothReset::State::Failed;
        out.detail = r.detail;
        out.reason = "reset_failed";
        note("Reset Bluetooth: the adapter could not be reset: " + r.detail);
    }
    return out;
}

void AirSense11BleClient::dropLink() {
    if (link_up_.exchange(false)) {
        last_contact_ = static_cast<long long>(std::time(nullptr));
        // SDD-084: its disconnect.
        std::string serial;
        {
            std::lock_guard<std::mutex> lk(seen_mtx_);
            serial = serial_;
        }
        health::model().deviceAway("as11_ble", serial.empty() ? std::string("as11_ble") : serial);
        if (!serial.empty()) links::watch().closed(LiveState::kAs11Ble, serial);
    }
    session_.onDisconnect();
    if (link_) link_->close();
    link_.reset();
}

bool AirSense11BleClient::writeFrame(const std::vector<uint8_t>& frame) {
    if (!link_) return false;
    // Write with response, piece by piece at the MTU, as the machine was
    // proven with: each piece is acknowledged before the next goes. A piece
    // the machine never acknowledges fails the write after the transport's
    // call timeout, and with it the pull, instead of holding the pull.
    for (size_t at = 0; at < frame.size(); at += write_chunk_) {
        const size_t end = std::min(at + write_chunk_, frame.size());
        const std::vector<uint8_t> piece(frame.begin() + static_cast<long>(at),
                                         frame.begin() + static_cast<long>(end));
        const auto w = link_->write(piece, true);
        if (w.ok) continue;
        if (w.timed_out)
            note("write to the machine timed out: the link is dead, the pull is abandoned");
        else
            note("write to the machine failed: " + w.error);
        session_.onDisconnect();
        return false;
    }
    return true;
}

// ── the machine's operations ──

std::vector<uint8_t> AirSense11BleClient::fetchSummary(const std::string& from) {
    // A night in progress keeps the radio; its end asks for the summary.
    if (streaming_) {
        note("the machine is streaming a night: the summary is read when it ends");
        return {};
    }
    struct Want {
        AirSense11BleClient* c;
        explicit Want(AirSense11BleClient* x) : c(x) { c->want_radio_ = true; c->wake_.notify_all(); }
        ~Want() { c->want_radio_ = false; c->wake_.notify_all(); }
    } want(this);
    // The night loop may have reconnected for a night still in therapy (the
    // machine let go and came back): it streams until morning and never lets
    // go. Waiting on it froze the whole burst loop for 2 h 20 min once.
    std::unique_lock<std::timed_mutex> lk(op_mtx_, std::chrono::milliseconds(kRadioWaitMs));
    if (!lk.owns_lock()) {
        note("the machine is streaming a night: the summary is read when it ends");
        return {};
    }
    if (session_.pairPending()) {
        note("a pairing is open: the summary waits for it");
        return {};
    }
    auto creds = as11::loadCredentials(as11::credentialsPath(data_dir_));
    if (!creds) {
        note("not paired with the machine yet");
        return {};
    }
    // #108: the saved machine said it no longer knows the pairing: it is not
    // asked again until it is paired again.
    if (pairing_lost_) {
        note("the paired machine no longer knows this pairing: pair it again from the Devices page");
        return {};
    }
    // After a night the machine can be silent for a while: wait for its
    // advert rather than giving the night's Summary up after one short scan.
    const bool after_night = after_night_.load();
    if (after_night) std::cout << kTag << "the night ended: waiting for the machine to advertise for its summary" << std::endl;

    std::vector<uint8_t> out;
    std::string serial, ident;
    bool recording = false;
    as11::Result r = openSession(*creds, after_night ? kAfterNightScanMs : kScanMs, &serial, &recording);
    if (r == as11::Result::Connect || r == as11::Result::RadioOff) return {};   // connectLink said why
    if (pairing_lost_) return {};   // #108: openSession said "pair it again"; that stays the last word
    after_night_ = false;
    // Issue #214: a Summary read during therapy ends no night.
    summary_in_therapy_ = recording;
    if (r == as11::Result::Ok && !recording) endHeld(serial);   // it ended while the link was down
    if (r == as11::Result::Ok && writer_ && session_.getIdentification(&ident) == as11::Result::Ok)
        writeIdentification(writer_->rootFor(serial), ident);
    // The settings, for the STR.edf the Summary is laid into: not needed for
    // the Summary itself, so a machine that will not give them costs nothing.
    if (r == as11::Result::Ok && writer_ && !serial.empty()) {
        std::string settings;
        if (session_.getSettings(&settings) == as11::Result::Ok) {
            if (writeSettings(writer_->rootFor(serial), settings))
                std::cout << kTag << "settings kept as SETTINGS/CurrentSettings.json" << std::endl;
        } else {
            std::cout << kTag << "settings not read: " << session_.lastError() << std::endl;
        }
    }
    if (r == as11::Result::Ok) r = session_.pullSpool("Summary", from, &out);
    const std::string why = session_.lastError();
    const std::string status = session_.lastSpoolStatus();
    if (r == as11::Result::Ok && !serial.empty()) {
        afterPull(serial, from, out);
        // SDD-070 D1: the nights this Summary brings, from the machine's
        // stored pages, on the same link (the machine's clock is set now).
        pullStoredNights(serial, out, recording);
    }
    dropLink();
    if (r != as11::Result::Ok) {
        note(std::string("summary from ") + from + " failed: " + as11::resultText(r) +
             (why.empty() ? "" : " (" + why + ")"));
        return {};
    }
    std::cout << kTag << "summary from " << from << ": " << out.size() << " bytes ("
              << (status.empty() ? "complete" : status) << ")" << std::endl;
    return out;
}

AirSense11BleClient::SpoolProbe AirSense11BleClient::probeSpool(const std::string& name,
                                                               const std::string& from) {
    SpoolProbe p;
    if (streaming_) {
        p.error = "the machine is streaming a night";
        return p;
    }
    struct Want {
        AirSense11BleClient* c;
        explicit Want(AirSense11BleClient* x) : c(x) { c->want_radio_ = true; c->wake_.notify_all(); }
        ~Want() { c->want_radio_ = false; c->wake_.notify_all(); }
    } want(this);
    std::lock_guard<std::timed_mutex> lk(op_mtx_);
    auto creds = as11::loadCredentials(as11::credentialsPath(data_dir_));
    if (!creds) {
        p.result = as11::Result::NotPaired;
        p.error = "not paired with the machine yet";
        return p;
    }
    if (!connectLink(kConnectMs, kScanMs)) {
        p.error = "machine not reached: " + lastError();
        return p;
    }
    p.result = session_.open(*creds);
    if (p.result == as11::Result::Ok) {
        const auto t0 = std::chrono::steady_clock::now();
        p.result = session_.pullSpool(name, from, &p.bytes);
        p.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    p.error = session_.lastError();
    p.status = session_.lastSpoolStatus();
    dropLink();
    return p;
}

as11::Result AirSense11BleClient::pairStart() {
    if (streaming_) {
        note("the machine is in therapy: pair it when the night is over");
        return as11::Result::Connect;
    }
    want_radio_ = true;
    wake_.notify_all();
    std::unique_lock<std::timed_mutex> lk(op_mtx_, std::chrono::milliseconds(kRadioWaitMs));
    want_radio_ = false;   // the pending pairing itself holds the night loop off now
    if (!lk.owns_lock()) {
        note("the machine is in therapy: pair it when the night is over");
        return as11::Result::Connect;
    }
    if (session_.pairPending()) {
        session_.pairCancel();
        dropLink();
    }
    // #108: a machine that refused the old keys may be the one being paired.
    pairing_scan_ = true;
    const bool linked = connectLink(kConnectMs);
    pairing_scan_ = false;
    if (!linked) return link_failure_;
    const as11::Result r = session_.pairStart();
    if (r != as11::Result::WaitCode) {
        note(std::string("pairing could not start: ") + session_.lastError());
        dropLink();
        return r;
    }
    std::cout << kTag << "key exchange open with " << device_.name
              << ": the machine shows its code now" << std::endl;
    return r;
}

as11::Result AirSense11BleClient::pairConfirm(const std::string& code) {
    std::lock_guard<std::timed_mutex> lk(op_mtx_);
    as11::Credentials creds;
    as11::Result r = session_.pairConfirm(code, &creds);
    dropLink();
    // The pairing is over, whichever way: the object the OS cached for it is
    // dropped, and the first pull finds the machine by its advertisement
    // under its own name. A stale object under a generic name once took the
    // connect and then swallowed the pull.
    machine_name_ = device_.name;
    rediscover_ = true;
    if (have_device_ && transport_ && transport_->forget(device_))
        std::cout << kTag << "forgot the cached object for " << device_.name
                  << ": the next pull rediscovers the machine" << std::endl;
    have_device_ = false;
    if (r != as11::Result::Ok) {
        note(std::string("pairing failed: ") + session_.lastError());
        return r;
    }
    if (!as11::saveCredentials(as11::credentialsPath(data_dir_), creds)) {
        note("paired, but the pairing could not be saved");
        return as11::Result::Protocol;
    }
    std::cout << kTag << "paired with " << device_.name << std::endl;
    // #108: this machine is the saved one from now on (an address set by
    // hand stays); its serial follows from its first session. New keys: no
    // machine has refused them yet.
    std::string address;
    {
        std::lock_guard<std::mutex> lk(seen_mtx_);
        const std::string a = ble::lower(device_.address);
        if (address_.empty() && !a.empty()) {
            address_ = a;
            serial_.clear();   // its own comes with its first session
        }
        address = address_;
        for (auto& o : others_) o.refused = false;
        others_.erase(std::remove_if(others_.begin(), others_.end(),
                                     [&](const Machines::Other& o) { return o.address == a; }),
                      others_.end());
    }
    pairing_lost_ = false;
    std::cout << kTag << "the paired machine is saved (" << address
              << "): only it is connected to from now on" << std::endl;
    if (machine_saved_) machine_saved_(address, "");
    return r;
}

// ── the live night ──

void AirSense11BleClient::afterPull(const std::string& serial, const std::string& from,
                                    const std::vector<uint8_t>& bytes) {
    if (!writer_) return;
    const std::string root = writer_->rootFor(serial);
    if (!bytes.empty()) keepSummary(root, from, bytes);
    // The machine's own offset, from its noon: the night's files are named on
    // its clock, as its card's are.
    int off = 0;
    if (machineOffsetFromSummaries(root, &off)) {
        writer_->setClock(serial, fixedOffsetClock(off));
        // SDD-101 D2: the card's nights of this machine are stored on it too.
        const std::string device = machine_clocks::primaryDevice();
        if (!device.empty()) machine_clocks::setReported(device, static_cast<long long>(off) * 60);
    }
    const auto str = writeStrFromSummaries(root, strLayoutDir(data_dir_));
    if (str.written && str.created)
        std::cout << kTag << "STR.edf created: " << str.total << " day(s)" << std::endl;
    else if (str.written)
        std::cout << kTag << "STR.edf: " << str.appended << " day(s) appended, " << str.replaced
                  << " revised, " << str.total << " in the file" << std::endl;
    else std::cout << kTag << "STR.edf unchanged: " << str.why << std::endl;
    // platform SDD-059 D3: STR.edf, Identification and SETTINGS are on disk.
    card_feed::rootWritten(root, serial, card_feed::kSourceBleAs11);   // SDD-079 D1
}

std::string AirSense11BleClient::storedPullHeldBy(bool recording) {
    if (recording) return "the machine is recording a night";
    // D7, the #67 rule: a night streaming has the radio. An O2 Ring does not
    // hold this off: it has its own connection, and the stack shares the adapter.
    const auto held = ble::radioInUse("o2ring_transfer");
    return held.empty() ? "" : held.front();
}

void AirSense11BleClient::pullStoredNights(const std::string& serial, const std::vector<uint8_t>& summary,
                                           bool recording) {
    using cpapdash::parser::AirSense11SummaryParser;
    if (!writer_ || summary.empty()) return;
    const std::string root = writer_->rootFor(serial);
    // Issue #212: once a night cannot be read, the nights after it in this
    // Summary are not read either; each is noted as not recovered, so none of
    // them is taken as over.
    bool stopped = false;
    for (const auto& day : AirSense11SummaryParser::parse(summary.data(), summary.size())) {
        if (!day.used()) continue;
        const auto on = maskOnSpans(day);
        if (on.empty()) continue;
        const std::string night = writer_->nightFor(serial, on.front().start_ms);
        // Issue #212: done as far as the night reached; a night that went on
        // after its last pull is pulled again.
        int64_t last_off = 0;
        for (const auto& s : on) last_off = std::max(last_off, s.end_ms);
        if (storedNightDone(root, night, last_off)) { noteRecovered(night, true); continue; }
        if (stopped) { noteRecovered(night, false); continue; }
        // Left for the next Summary pull, which asks again for every night not done.
        if (const std::string held = storedPullHeldBy(recording); !held.empty()) {
            std::cout << kTag << "stored pages of " << night << " not read now: " << held << std::endl;
            noteRecovered(night, false);
            stopped = true;
            continue;
        }
        const auto res = pullStoredNight(root, night, on,
            [this](const std::string& spool, const std::string& from, std::vector<uint8_t>* page,
                   std::string* next, std::string* why) {
                const as11::Result pr = session_.pullSpoolPage(spool, from, page, next);
                if (pr == as11::Result::Ok) return true;
                *why = std::string(as11::resultText(pr)) +
                       (session_.lastError().empty() ? "" : " (" + session_.lastError() + ")");
                return false;
            });
        if (!res.complete) {
            note("stored pages of " + night + " not read to the end: " + res.why);
            noteRecovered(night, false);   // issue #212: the night stays partial
            stopped = true;   // the link is likely gone: the next pull asks again
            continue;
        }
        noteRecovered(night, true);
        const int written = writer_->writeStoredGaps(serial, night, on);
        if (!markStoredNightDone(root, night, last_off))
            note("stored pages of " + night + " read, but the night could not be marked done");
        std::cout << kTag << "stored pages of " << night << ": " << res.pages << " page(s) kept, " << written
                  << " file(s) written for the minutes the stream missed" << std::endl;
    }
}

void AirSense11BleClient::startNightLoop(std::shared_ptr<As11NightWriter> writer,
                                         std::function<void()> night_ended) {
    stopNightLoop();
    writer_ = std::move(writer);
    night_ended_ = std::move(night_ended);
    if (!transport_ || !transport_->available() || !writer_) return;
    running_ = true;
    night_thread_ = std::thread([this] { nightLoop(); });
}

void AirSense11BleClient::stopNightLoop() {
    running_ = false;
    wake_.notify_all();
    if (night_thread_.joinable()) night_thread_.join();
    for (const auto& serial : hold_.all())
        if (live_.therapy) live_.therapy(serial, false);
}

void AirSense11BleClient::endHeld(const std::string& serial) {
    if (hold_.release(serial) && live_.therapy) live_.therapy(serial, false);
}

void AirSense11BleClient::nightLoop() {
    while (running_) {
        {
            // Out of the way while a pull or a pairing has the radio, or
            // before there is a pairing to open a session with, or (#108)
            // while the saved machine says it no longer knows the pairing.
            std::unique_lock<std::mutex> lk(wake_mtx_);
            wake_.wait_for(lk, std::chrono::seconds(5), [this] {
                return !running_ || (!want_radio_ && !session_.pairPending() && !pairing_lost_ && paired());
            });
        }
        if (!running_) break;
        for (const auto& serial : hold_.expired()) {
            std::cout << kTag << "the machine did not come back: therapy is taken as ended" << std::endl;
            if (live_.therapy) live_.therapy(serial, false);
        }
        if (want_radio_ || session_.pairPending() || pairing_lost_ || !paired()) continue;
        const bool reached = streamOnce();
        if (!reached && running_) {
            // Asleep, out of range or in use elsewhere: look again later.
            std::unique_lock<std::mutex> lk(wake_mtx_);
            wake_.wait_for(lk, std::chrono::milliseconds(kRetryMs), [this] { return !running_ || want_radio_.load(); });
        }
    }
}

bool AirSense11BleClient::streamOnce() {
    std::unique_lock<std::timed_mutex> op(op_mtx_);
    if (want_radio_ || session_.pairPending()) return true;
    auto creds = as11::loadCredentials(as11::credentialsPath(data_dir_));
    if (!creds || pairing_lost_) return true;   // the loop waits for a pairing

    std::string serial;
    bool therapy = false;
    // #108: only the paired machine; one that does not know the pairing is
    // passed over for the run, never asked again every 30 s.
    if (openSession(*creds, kScanMs, &serial, &therapy) != as11::Result::Ok) return false;   // it said why
    links::watch().current(LiveState::kAs11Ble, serial);
    if (!therapy) endHeld(serial);   // it ended while the link was down
    // SDD-071: a capture night records from here, once the session is open
    // (nothing of the pairing or the session's opening is ever seen). A new
    // connect is a new file; one that never reached a stream leaves none.
    // The setting is read here and again before StartStream (Settings set it
    // live, ticket 179): a change while the machine waits for therapy counts
    // for this night.
    bool streamed = false;
    bool capturing = false;
    auto beginCapture = [&] {
        capturing = capture_.open(as11::As11Capture::pathFor(data_dir_, serial, std::time(nullptr)));
        if (!capturing) { note("capture: could not open a capture file"); return; }
        session_.setCaptureTap([this](const char* dir, const std::string& text) {
            capture_.record(dir, text);
        });
        std::string ident;   // the machine's Identification, once per file (D3)
        session_.getIdentification(&ident);
    };
    struct EndCapture {
        AirSense11BleClient* c;
        bool* on;
        const bool* streamed;
        void now(bool keep) {
            if (!*on) return;
            c->session_.setCaptureTap({});
            c->capture_.close(keep);
            *on = false;
        }
        ~EndCapture() { now(*streamed); }
    } end_capture{this, &capturing, &streamed};
    if (capture_on_) beginCapture();
    if (std::string ident; !std::filesystem::exists(std::filesystem::path(writer_->rootFor(serial)) / "Identification.json") &&
                           session_.getIdentification(&ident) == as11::Result::Ok)
        writeIdentification(writer_->rootFor(serial), ident);
    // The settings too, until the machine has given them once: the STR's
    // settings fields come from them. A machine that did not answer is asked
    // again on the next connect, not only at the next Summary pull.
    if (std::string settings; !std::filesystem::exists(settingsPath(writer_->rootFor(serial)))) {
        if (session_.getSettings(&settings) == as11::Result::Ok && writeSettings(writer_->rootFor(serial), settings))
            std::cout << kTag << "settings kept as SETTINGS/CurrentSettings.json" << std::endl;
        else
            std::cout << kTag << "settings not read yet (" << session_.lastError()
                      << "): asked again on the next connect" << std::endl;
    }
    card_feed::rootWritten(writer_->rootFor(serial), serial,
                           card_feed::kSourceBleAs11);   // platform SDD-059 D3, SDD-079 D1

    as11::SecondAssembler assembler([this](as11::StreamBlock&& b) {
        writer_->onBlock(b);
        if (live_.block) live_.block(b);
    });
    assembler.setSerial(serial);
    therapy_ = therapy;
    session_.setStreamHandlers({
        [this, &assembler](const nlohmann::ordered_json& p) {
            if (streaming_) { assembler.onStreamData(p); reports_++; }
            last_contact_ = static_cast<long long>(std::time(nullptr));
        },
        [this](bool t) {
            therapy_      = t;
            last_contact_ = static_cast<long long>(std::time(nullptr));
            wake_.notify_all();
        },
        [this, serial](const as11::RespEvent& e) {
            writer_->onEvent(serial, e);
            if (live_.event) live_.event(serial, e);
        },
    });
    struct Clear {
        AirSense11BleClient* c;
        ~Clear() { c->session_.setStreamHandlers({}); c->streaming_ = false; }
    } clear{this};

    if (session_.subscribe() != as11::Result::Ok) {
        note(std::string("subscription failed: ") + session_.lastError());
        dropLink();
        return true;
    }
    // Awake, not breathing yet: stay connected until therapy, a pull or a
    // pairing wants the radio, or the machine lets go.
    while (running_ && !therapy_ && !want_radio_ && session_.connected()) {
        std::unique_lock<std::mutex> lk(wake_mtx_);
        wake_.wait_for(lk, std::chrono::seconds(1));
    }
    if (!therapy_ || !running_ || !session_.connected()) {
        dropLink();
        return true;
    }

    // Settings may have switched the recording while the machine waited.
    // Switched off: the file has no stream yet, so it is not kept.
    if (capture_on_ && !capturing) beginCapture();
    else if (!capture_on_ && capturing) end_capture.now(false);

    streaming_ = true;
    as11::Result started = as11::Result::Protocol;
    if (capturing) {
        // D2: the 13 and the candidates. A machine that refuses the call over
        // them is asked again with the 13, so a capture night is never lost.
        started = session_.startStream(as11::captureStreamIds());
        if (started != as11::Result::Ok) {
            const std::string why = session_.lastError();
            capture_.note("StartStream with the candidate ids failed (" + why +
                          "); asked again with the 13");
            note("capture: the stream with the candidate ids failed (" + why +
                 "), asking for the usual 13");
            started = session_.startStream();
        }
    } else {
        // The 13 and _TGT (an ASV's target ventilation, kept in the PLD as
        // the card's TgtVent.2s). A machine that refuses the call over _TGT
        // is asked again with the 13.
        started = session_.startStream(as11::nightStreamIds());
        if (started != as11::Result::Ok) {
            note(std::string("the stream with target ventilation failed (") + session_.lastError() +
                 "), asking for the usual 13");
            started = session_.startStream();
        }
    }
    if (started != as11::Result::Ok) {
        note(std::string("stream refused: ") + session_.lastError());
        dropLink();
        return true;
    }
    streamed = true;
    if (capturing) std::cout << kTag << "capturing the night to " << capture_.path() << std::endl;
    std::cout << kTag << "streaming the night from " << device_.name << std::endl;
    // The same night when the link came back to it: it was never said off.
    if (!hold_.release(serial) && live_.therapy) live_.therapy(serial, true);
    bool stalled = false;
    {
        // The computer stays awake while the night streams, and only then: a
        // computer that idle-sleeps drops the link. Released as this block
        // ends, when the stream ends or the link drops; on the same thread,
        // which Windows requires.
        KeepAwake awake("a night streams from the AirSense 11");
        // #67: and the adapter is never reset under it.
        ble::RadioInUse in_use("streaming", "an AirSense 11 night streaming");
        uint64_t last = reports_;
        auto last_progress = std::chrono::steady_clock::now();
        while (running_ && therapy_ && session_.connected()) {
            {
                std::unique_lock<std::mutex> lk(wake_mtx_);
                wake_.wait_for(lk, std::chrono::seconds(1));
            }
            if (reports_ != last) { last = reports_; last_progress = std::chrono::steady_clock::now(); }
            else if (std::chrono::steady_clock::now() - last_progress > std::chrono::milliseconds(kStallMs)) {
                note("the stream stalled");
                stalled = true;
                break;
            }
        }
    }
    const bool still_up = session_.connected();
    // The machine says when therapy ends. A stream that ended without that
    // word is the link's fault, and therapy is held on until it is heard.
    const bool fault = running_ && therapy_;
    streaming_ = false;
    assembler.flush();
    if (still_up) session_.stopStream();
    session_.setStreamHandlers({});
    writer_->onStreamEnd(serial);
    if (fault) hold_.begin(serial);
    else if (live_.therapy) live_.therapy(serial, false);
    dropLink();
    if (fault)
        links::watch().fault(LiveState::kAs11Ble, serial,
                             stalled ? links::Fault::Stalled : links::Fault::LinkLost);
    std::cout << kTag
              << (fault ? "the stream broke in therapy: the night is held open" : "the night's stream ended")
              << (still_up ? "" : " (the machine let go)") << std::endl;
    after_night_ = true;
    op.unlock();
    if (night_ended_) night_ended_();
    return true;
}

void AirSense11BleClient::pairCancel() {
    // A pairing holds the night loop off, so a night holding the radio means
    // no pairing is open: nothing to cancel, and no reason to wait for it.
    std::unique_lock<std::timed_mutex> lk(op_mtx_, std::chrono::milliseconds(kRadioWaitMs));
    if (!lk.owns_lock()) return;
    if (!session_.pairPending()) return;
    session_.pairCancel();
    dropLink();
    std::cout << kTag << "pairing cancelled" << std::endl;
}

} // namespace hms_cpap
