// The Linux backend: BlueZ over D-Bus (sdbus-c++). What both direct clients
// did with D-Bus before the transport seam, moved here unchanged: the adapter
// made ready (power, rf-kill), a timeout on every call, three connect
// attempts, the wait for ServicesResolved, the characteristics by UUID with
// the MTU BlueZ publishes, and RemoveDevice to forget a stale object.
#if defined(HMS_BLE_BLUEZ)

#include "clients/BlueZAdapter.h"
#include "clients/ble/BleTransport.h"

#include <sdbus-c++/sdbus-c++.h>

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <map>
#include <thread>

namespace hms_cpap::ble {

namespace {

const sdbus::ServiceName kBlueZ{"org.bluez"};
const sdbus::ObjectPath kRoot{"/"};
constexpr const char* kObjectManager = "org.freedesktop.DBus.ObjectManager";
constexpr const char* kProps = "org.freedesktop.DBus.Properties";
constexpr const char* kAdapter1 = "org.bluez.Adapter1";
constexpr const char* kDevice1 = "org.bluez.Device1";
constexpr const char* kChar1 = "org.bluez.GattCharacteristic1";

using Props = std::map<std::string, sdbus::Variant>;
using Objects = std::map<sdbus::ObjectPath, std::map<std::string, Props>>;

template <typename T>
std::optional<T> prop(const Props& p, const char* key) {
    auto it = p.find(key);
    if (it == p.end()) return std::nullopt;
    try { return it->second.get<T>(); } catch (...) { return std::nullopt; }
}

Device toDevice(const std::string& path, const Props& p) {
    Device d;
    d.id = path;
    d.address = lower(prop<std::string>(p, "Address").value_or(""));
    d.name = prop<std::string>(p, "Name").value_or("");
    for (const auto& u : prop<std::vector<std::string>>(p, "UUIDs").value_or(std::vector<std::string>{}))
        d.uuids.push_back(normalizeUuid(u));
    if (auto rssi = prop<int16_t>(p, "RSSI")) d.rssi = *rssi;
    // BlueZ sets RSSI on an object while its adverts come in.
    d.advertising = d.rssi.has_value();
    d.connected = prop<bool>(p, "Connected").value_or(false);
    return d;
}

// True when BlueZ answers a read of the device's own Address as for a path it
// no longer holds. Any other failure (a timeout, a busy daemon) is not taken
// as proof, so the retry it would have had is kept.
bool deviceGone(sdbus::IProxy& dev) {
    try {
        sdbus::Variant v;
        dev.callMethod("Get")
            .onInterface(kProps)
            .withTimeout(bluez::kCallTimeout)
            .withArguments(std::string(kDevice1), std::string("Address"))
            .storeResultsTo(v);
        return false;
    } catch (const sdbus::Error& e) {
        return bluez::objectGone(e.getName());
    } catch (...) {
        return false;
    }
}

class BlueZLink : public ILink {
public:
    BlueZLink(std::unique_ptr<sdbus::IProxy> device, std::unique_ptr<sdbus::IProxy> write,
              std::unique_ptr<sdbus::IProxy> notify, uint16_t mtu, std::shared_ptr<std::atomic<bool>> up,
              std::unique_ptr<sdbus::IProxy> side_write = nullptr, std::unique_ptr<sdbus::IProxy> side_notify = nullptr)
        : device_(std::move(device)), write_(std::move(write)), notify_(std::move(notify)),
          side_write_(std::move(side_write)), side_notify_(std::move(side_notify)), mtu_(mtu), up_(std::move(up)) {}
    ~BlueZLink() override { close(); }

    WriteResult write(const std::vector<uint8_t>& piece, bool with_response) override {
        return writeTo(write_.get(), piece, with_response);
    }

    // SDD-085: the side characteristic (the prisma's credits).
    WriteResult writeSide(const std::vector<uint8_t>& piece, bool with_response) override {
        return writeTo(side_write_.get(), piece, with_response);
    }

    uint16_t mtu() const override { return mtu_; }
    bool connected() const override { return up_->load(); }

    void close() override {
        for (auto* n : {notify_.get(), side_notify_.get()}) {
            if (!n) continue;
            try {
                n->callMethod("StopNotify").onInterface(kChar1).withTimeout(bluez::kCallTimeout);
            } catch (...) {}
        }
        if (device_) {
            try {
                device_->callMethod("Disconnect").onInterface(kDevice1).withTimeout(bluez::kCallTimeout);
            } catch (...) {}
        }
        up_->store(false);
        notify_.reset();
        write_.reset();
        side_notify_.reset();
        side_write_.reset();
        device_.reset();
    }

private:
    static WriteResult writeTo(sdbus::IProxy* proxy, const std::vector<uint8_t>& piece, bool with_response) {
        WriteResult r;
        if (!proxy) {
            r.error = "the link is closed";
            return r;
        }
        std::map<std::string, sdbus::Variant> options;
        options["type"] = sdbus::Variant{std::string(with_response ? "request" : "command")};
        try {
            proxy->callMethod("WriteValue")
                .onInterface(kChar1)
                .withTimeout(bluez::kCallTimeout)
                .withArguments(piece, options);
            r.ok = true;
        } catch (const sdbus::Error& e) {
            r.timed_out = bluez::timedOut(e);
            r.error = e.getMessage();
        } catch (const std::exception& e) {
            r.error = e.what();
        }
        return r;
    }

    std::unique_ptr<sdbus::IProxy> device_, write_, notify_, side_write_, side_notify_;
    uint16_t mtu_;
    std::shared_ptr<std::atomic<bool>> up_;
};

class BlueZTransport : public ITransport {
public:
    explicit BlueZTransport(std::string tag) : tag_(std::move(tag)) {
        try {
            conn_ = sdbus::createSystemBusConnection();
        } catch (const std::exception& e) {
            std::cerr << tag_ << "no system D-Bus: " << e.what() << std::endl;
            return;
        }
        adapter_path_ = findAdapter();
        if (adapter_path_.empty()) {
            conn_.reset();
            return;
        }
        conn_->enterEventLoopAsync();
    }
    ~BlueZTransport() override {
        if (conn_) conn_->leaveEventLoop();
        conn_.reset();
    }

    const char* backend() const override { return "bluez"; }
    bool available() const override { return conn_ && !adapter_path_.empty(); }

    RadioStatus radio(bool make_ready) override {
        RadioStatus s;
        s.adapter = adapter_path_;
        if (!available()) {
            s.state = Radio::NoAdapter;
            s.detail = "no Bluetooth adapter";
            return s;
        }
        if (!make_ready) {
            const auto on = bluez::hostOps(*conn_, adapter_path_).powered();
            if (!on) {
                s.state = Radio::Failed;
                s.detail = "the adapter's Powered state could not be read";
            } else if (*on) {
                s.state = Radio::Ready;
            } else {
                s.state = bluez::softBlockedBluetooth().empty() ? Radio::Off : Radio::RfKilled;
                s.detail = s.state == Radio::RfKilled ? bluez::rfkillAdvice() : "the adapter is powered off";
            }
            return s;
        }
        const auto out = bluez::ensurePowered(*conn_, adapter_path_, tag_.c_str());
        s.detail = out.detail;
        s.state = out.power == bluez::Power::Ready      ? Radio::Ready
                  : out.power == bluez::Power::RfKilled ? Radio::RfKilled
                                                        : Radio::Failed;
        return s;
    }

    std::vector<Device> known() override {
        std::vector<Device> out;
        if (!available()) return out;
        try {
            for (const auto& [path, ifaces] : objects()) {
                auto it = ifaces.find(kDevice1);
                if (it != ifaces.end()) out.push_back(toDevice(std::string(path), it->second));
            }
        } catch (...) {}
        return out;
    }

    DiscoverResult discover(const std::function<bool(const Device&)>& match, int timeout_ms) override {
        DiscoverResult res;
        if (!available()) {
            res.started = false;
            res.error = "no Bluetooth adapter";
            return res;
        }
        auto adapter = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{adapter_path_});
        try {
            adapter->callMethod("StartDiscovery").onInterface(kAdapter1).withTimeout(bluez::kCallTimeout);
        } catch (const std::exception& e) {
            res.started = false;
            res.error = e.what();
            // A scan of ours still registered refuses every later one: end it,
            // and the next scan starts.
            try {
                adapter->callMethod("StopDiscovery").onInterface(kAdapter1).withTimeout(bluez::kCallTimeout);
            } catch (...) {}
            return res;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(bluez::scanMs(timeout_ms));
        while (!res.device && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            try {
                for (const auto& [path, ifaces] : objects()) {
                    auto it = ifaces.find(kDevice1);
                    if (it == ifaces.end()) continue;
                    Device d = toDevice(std::string(path), it->second);
                    if (match(d)) {
                        res.device = std::move(d);
                        break;
                    }
                }
            } catch (...) {}
        }
        try {
            adapter->callMethod("StopDiscovery").onInterface(kAdapter1).withTimeout(bluez::kCallTimeout);
        } catch (...) {}
        return res;
    }

    ConnectResult connect(const Device& device, const GattSpec& spec, LinkHandlers handlers,
                          const ConnectOptions& options) override {
        ConnectResult res;
        res.error = LinkError::Connect;
        if (!available() || device.id.empty()) {
            res.detail = "no Bluetooth adapter";
            return res;
        }
        auto up = std::make_shared<std::atomic<bool>>(false);
        auto dev = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{device.id});
        // The link dropping wakes whatever waits on it.
        dev->uponSignal("PropertiesChanged")
            .onInterface(kProps)
            .call([up, cb = handlers.disconnected](const std::string& iface, const Props& changed,
                                                   const std::vector<std::string>&) {
                if (iface != kDevice1) return;
                auto it = changed.find("Connected");
                if (it == changed.end()) return;
                try {
                    if (!it->second.get<bool>()) {
                        up->store(false);
                        if (cb) cb();
                    }
                } catch (...) {}
            });

        // SDD-085 amendment A: Device1.Pair is the connect, and the link it
        // made stays up for the device's own code step (bleak's pair=True
        // order: Trusted, Pair, then no Connect while connected).
        bool connected = false;
        if (options.bond_in_link_ms > 0 && !bonded(device).value_or(false)) {
            PairHandlers jw;
            jw.just_works = true;
            const auto pr = pair(device, spec, jw, options.bond_in_link_ms);
            if (pr.outcome != PairOutcome::Paired) {
                try {
                    dev->callMethod("Disconnect").onInterface(kDevice1).withTimeout(bluez::kCallTimeout);
                } catch (...) {}
                res.detail = "bonding in the link failed: " + pr.detail;
                return res;
            }
            res.bonded_in_link = true;
            try {
                sdbus::Variant v;
                dev->callMethod("Get")
                    .onInterface(kProps)
                    .withTimeout(bluez::kCallTimeout)
                    .withArguments(std::string(kDevice1), std::string("Connected"))
                    .storeResultsTo(v);
                connected = v.get<bool>();
            } catch (...) {}
        }
        // BlueZ often aborts the first LE connect (le-connection-abort-by-local).
        for (int attempt = 0; attempt < 3 && !connected; attempt++) {
            try {
                dev->callMethod("Connect").onInterface(kDevice1).withTimeout(bluez::kConnectTimeout);
                connected = true;
            } catch (const sdbus::Error& e) {
                std::cerr << tag_ << "connect attempt " << (attempt + 1) << "/3 "
                          << (bluez::timedOut(e) ? "timed out" : "failed: " + e.getMessage()) << std::endl;
                try {
                    dev->callMethod("Disconnect").onInterface(kDevice1).withTimeout(bluez::kCallTimeout);
                } catch (...) {}
                // A connect that timed out has often outlived BlueZ's hold on
                // an unpaired device, and every later Connect on its path
                // fails at once. The caller is told now, so it can find the
                // device again by its advert.
                if (attempt < 2 && (bluez::objectGone(e.getName()) || deviceGone(*dev))) {
                    std::cerr << tag_ << "BlueZ no longer holds " << device.name
                              << "; not retrying on its old path" << std::endl;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            }
        }
        if (!connected) {
            res.detail = "connect failed";
            return res;
        }
        up->store(true);

        auto disconnect = [&dev] {
            try {
                dev->callMethod("Disconnect").onInterface(kDevice1).withTimeout(bluez::kCallTimeout);
            } catch (...) {}
        };

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(options.resolve_timeout_ms);
        bool resolved = false;
        while (!resolved && std::chrono::steady_clock::now() < deadline) {
            try {
                sdbus::Variant v;
                dev->callMethod("Get")
                    .onInterface(kProps)
                    .withTimeout(bluez::kCallTimeout)
                    .withArguments(std::string(kDevice1), std::string("ServicesResolved"))
                    .storeResultsTo(v);
                resolved = v.get<bool>();
            } catch (...) {}
            if (!resolved) std::this_thread::sleep_for(std::chrono::milliseconds(options.resolve_poll_ms));
        }
        if (!resolved) {
            disconnect();
            res.error = LinkError::Resolve;
            res.detail = "services not resolved in time";
            return res;
        }

        std::string write_path, notify_path, side_write_path, side_notify_path;
        uint16_t mtu = 0;
        try {
            std::vector<std::string> paths, uuids;
            std::vector<uint16_t> mtus;
            for (const auto& [path, ifaces] : objects()) {
                const std::string p(path);
                if (p.rfind(device.id + "/", 0) != 0) continue;
                auto it = ifaces.find(kChar1);
                if (it == ifaces.end()) continue;
                paths.push_back(p);
                uuids.push_back(normalizeUuid(prop<std::string>(it->second, "UUID").value_or("")));
                // BlueZ 5.62+ publishes the link's ATT MTU on the characteristic.
                mtus.push_back(prop<uint16_t>(it->second, "MTU").value_or(0));
            }
            const auto pick = pickCharacteristics(uuids, spec);
            if (pick.write >= 0) {
                write_path = paths[pick.write];
                mtu = mtus[pick.write];
            }
            if (pick.notify >= 0) notify_path = paths[pick.notify];
            if (spec.hasSide()) {
                const auto side = pickCharacteristics(uuids, spec.side());
                if (side.write >= 0) side_write_path = paths[side.write];
                if (side.notify >= 0) side_notify_path = paths[side.notify];
            }
        } catch (const std::exception& e) {
            disconnect();
            res.error = LinkError::NoCharacteristics;
            res.detail = std::string("GATT discovery failed: ") + e.what();
            return res;
        }
        if (write_path.empty() || notify_path.empty() ||
            (spec.hasSide() && (side_write_path.empty() || side_notify_path.empty()))) {
            disconnect();
            res.error = LinkError::NoCharacteristics;
            res.detail = "the characteristics were not found";
            return res;
        }

        auto write = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{write_path});
        std::unique_ptr<sdbus::IProxy> notify, side_write, side_notify;
        // SDD-085: the side pair first; its indications are the protected
        // ones, and they must flow before the data does.
        if (spec.hasSide()) {
            try {
                side_write = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{side_write_path});
                side_notify = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{side_notify_path});
                side_notify->uponSignal("PropertiesChanged")
                    .onInterface(kProps)
                    .call([cb = handlers.side_notify](const std::string& iface, const Props& changed,
                                                      const std::vector<std::string>&) {
                        if (iface != kChar1 || !cb) return;
                        auto it = changed.find("Value");
                        if (it == changed.end()) return;
                        try {
                            cb(it->second.get<std::vector<uint8_t>>());
                        } catch (...) {}
                    });
                side_notify->callMethod("StartNotify").onInterface(kChar1).withTimeout(bluez::kCallTimeout);
            } catch (const std::exception& e) {
                disconnect();
                res.error = LinkError::Notify;
                res.detail = e.what();
                return res;
            }
        }
        try {
            notify = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{notify_path});
            notify->uponSignal("PropertiesChanged")
                .onInterface(kProps)
                .call([cb = handlers.notify](const std::string& iface, const Props& changed,
                                             const std::vector<std::string>&) {
                    if (iface != kChar1 || !cb) return;
                    auto it = changed.find("Value");
                    if (it == changed.end()) return;
                    try {
                        cb(it->second.get<std::vector<uint8_t>>());
                    } catch (...) {}
                });
            // Before the first notification can land.
            if (handlers.ready) handlers.ready();
            notify->callMethod("StartNotify").onInterface(kChar1).withTimeout(bluez::kCallTimeout);
        } catch (const std::exception& e) {
            disconnect();
            res.error = LinkError::Notify;
            res.detail = e.what();
            return res;
        }
        res.error = LinkError::None;
        res.link = std::make_unique<BlueZLink>(std::move(dev), std::move(write), std::move(notify), mtu, up,
                                               std::move(side_write), std::move(side_notify));
        return res;
    }

    bool forget(const Device& device) override {
        if (!available()) return false;
        return bluez::forgetDevice(*conn_, adapter_path_, device.id);
    }

    // #67: Powered false then true on Adapter1, the same Properties.Set the
    // power-on before every scan already makes.
    AdapterReset resetAdapter() override {
        if (!available()) return {false, "no Bluetooth adapter"};
        const auto out = bluez::cyclePower(*conn_, adapter_path_, tag_.c_str());
        if (out.power == bluez::Power::Ready) return {true, ""};
        return {false, out.detail};
    }

    // ── SDD-064: an OS bond by numeric comparison (the DreamStation 2) ──
    //
    // BlueZ asks the agent of the D-Bus client that called Device1.Pair, so
    // hms-cpap registers its own org.bluez.Agent1 (DisplayYesNo) on a second
    // connection, calls Pair from that same connection, and answers
    // RequestConfirmation with what the user said about the six digits. The
    // agent lives only for the length of the pairing.
    PairResult pair(const Device& device, const GattSpec&, PairHandlers h, int timeout_ms) override {
        PairResult r;
        if (!available()) {
            r.detail = "no Bluetooth adapter";
            return r;
        }
        if (bonded(device).value_or(false)) {
            r.outcome = PairOutcome::Paired;
            r.detail = "BlueZ already holds a bond with it";
            return r;
        }
        const sdbus::ObjectPath agent_path{"/org/hmscpap/ds2agent"};
        const sdbus::Error::Name rejected{"org.bluez.Error.Rejected"};
        std::unique_ptr<sdbus::IConnection> aconn;
        std::unique_ptr<sdbus::IObject> agent;
        std::atomic<bool> asked{false};
        const auto pair_started = std::chrono::steady_clock::now();
        const auto since_start = [&] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - pair_started).count();
        };
        try {
            aconn = sdbus::createSystemBusConnection();
            agent = sdbus::createObject(*aconn, agent_path);
            agent->addVTable(
                    sdbus::registerMethod("Release").implementedAs([] {}),
                    sdbus::registerMethod("Cancel").implementedAs([] {}),
                    sdbus::registerMethod("RequestConfirmation")
                        .implementedAs([&](const sdbus::ObjectPath&, uint32_t passkey) {
                            asked = true;
                            // SDD-085: a Just Works device; its code comes later, in its protocol.
                            if (h.just_works) return;
                            char code[16];
                            std::snprintf(code, sizeof code, "%06u", passkey);
                            std::cout << tag_ << "pairing: the machine's code reached the agent "
                                      << since_start() << " ms after Pair" << std::endl;
                            if (!(h.confirm && h.confirm(code)))
                                throw sdbus::Error(rejected, "the codes do not match");
                        }),
                    // Anything but numeric comparison is not what this device
                    // does: refused.
                    sdbus::registerMethod("RequestAuthorization").implementedAs([&](const sdbus::ObjectPath&) {
                        asked = true;
                        if (h.just_works) return;   // SDD-085: Just Works is this device's bond
                        throw sdbus::Error(rejected, "only numeric comparison is accepted");
                    }),
                    sdbus::registerMethod("RequestPinCode").implementedAs([&](const sdbus::ObjectPath&) -> std::string {
                        throw sdbus::Error(rejected, "only numeric comparison is accepted");
                    }),
                    sdbus::registerMethod("RequestPasskey").implementedAs([&](const sdbus::ObjectPath&) -> uint32_t {
                        throw sdbus::Error(rejected, "only numeric comparison is accepted");
                    }),
                    sdbus::registerMethod("DisplayPasskey").implementedAs([](const sdbus::ObjectPath&, uint32_t, uint16_t) {}),
                    sdbus::registerMethod("DisplayPinCode").implementedAs([](const sdbus::ObjectPath&, const std::string&) {}),
                    sdbus::registerMethod("AuthorizeService").implementedAs([&](const sdbus::ObjectPath&, const std::string&) {
                        throw sdbus::Error(rejected, "not asked for");
                    }))
                .forInterface("org.bluez.Agent1");
            aconn->enterEventLoopAsync();
        } catch (const std::exception& e) {
            r.detail = std::string("could not make a pairing agent: ") + e.what();
            return r;
        }

        auto manager = sdbus::createProxy(*aconn, kBlueZ, sdbus::ObjectPath{"/org/bluez"});
        bool registered = false;
        try {
            manager->callMethod("RegisterAgent")
                .onInterface("org.bluez.AgentManager1")
                .withTimeout(bluez::kCallTimeout)
                .withArguments(agent_path, std::string("DisplayYesNo"));
            registered = true;
            auto dev = sdbus::createProxy(*aconn, kBlueZ, sdbus::ObjectPath{device.id});
            // #83: Pair goes out ASYNC on the agent's connection. A blocking
            // call held that connection, so BlueZ's RequestConfirmation (the
            // six digits) reached the agent only once Pair had timed out: the
            // page showed the code after the machine had given up. The
            // connection's own loop now delivers both the code and the reply.
            auto done = dev->callMethodAsync("Pair")
                            .onInterface(kDevice1)
                            .withTimeout(std::chrono::milliseconds(timeout_ms))
                            .getResultAsFuture<>();
            // BlueZ answers by the timeout given; the margin only covers a
            // reply that never comes at all.
            if (done.wait_for(std::chrono::milliseconds(timeout_ms) + bluez::kCallTimeout) !=
                std::future_status::ready)
                throw sdbus::Error(sdbus::Error::Name{"org.freedesktop.DBus.Error.Timeout"},
                                   "no answer to Pair");
            done.get();
            r.outcome = PairOutcome::Paired;
        } catch (const sdbus::Error& e) {
            const std::string name = e.getName();
            r.detail = name + ": " + e.getMessage();
            if (name == "org.bluez.Error.AlreadyExists") {
                r.outcome = PairOutcome::Paired;
                r.detail.clear();
            } else if (name == "org.bluez.Error.AuthenticationRejected" ||
                       name == "org.bluez.Error.AuthenticationCanceled" ||
                       name == "org.bluez.Error.AuthenticationFailed") {
                r.outcome = PairOutcome::Rejected;
            } else if (name == "org.bluez.Error.AuthenticationTimeout" || bluez::timedOut(e)) {
                r.outcome = PairOutcome::TimedOut;
                if (!asked) r.detail = "the machine never asked to pair (" + r.detail + ")";
            } else {
                r.outcome = PairOutcome::Failed;
            }
        } catch (const std::exception& e) {
            r.detail = e.what();
        }
        if (registered) {
            try {
                manager->callMethod("UnregisterAgent")
                    .onInterface("org.bluez.AgentManager1")
                    .withTimeout(bluez::kCallTimeout)
                    .withArguments(agent_path);
            } catch (...) {}
        }
        try { aconn->leaveEventLoop(); } catch (...) {}
        agent.reset();

        if (r.outcome == PairOutcome::Paired) {
            // Trusted, so BlueZ lets the bonded machine back in on its own.
            try {
                auto dev = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{device.id});
                dev->callMethod("Set")
                    .onInterface(kProps)
                    .withTimeout(bluez::kCallTimeout)
                    .withArguments(std::string(kDevice1), std::string("Trusted"), sdbus::Variant{true});
            } catch (...) {}
        } else {
            std::cerr << tag_ << "pairing: " << r.detail << std::endl;
        }
        return r;
    }

    std::optional<bool> bonded(const Device& device) override {
        if (!available()) return std::nullopt;
        try {
            auto dev = sdbus::createProxy(*conn_, kBlueZ, sdbus::ObjectPath{device.id});
            sdbus::Variant v;
            dev->callMethod("Get")
                .onInterface(kProps)
                .withTimeout(bluez::kCallTimeout)
                .withArguments(std::string(kDevice1), std::string("Paired"))
                .storeResultsTo(v);
            return v.get<bool>();
        } catch (...) {
            return std::nullopt;
        }
    }

    /// RemoveDevice drops the object and its bond together.
    bool unpair(const Device& device) override { return forget(device); }

private:
    Objects objects() {
        auto proxy = sdbus::createProxy(*conn_, kBlueZ, kRoot);
        Objects out;
        proxy->callMethod("GetManagedObjects")
            .onInterface(kObjectManager)
            .withTimeout(bluez::kCallTimeout)
            .storeResultsTo(out);
        return out;
    }

    // On the system bus, always. sdbus's default connection is the session
    // bus whenever one exists (a desktop or an SSH login), where BlueZ is not,
    // so the lookup found no adapter outside systemd and Docker.
    std::string findAdapter() {
        try {
            Objects objects = this->objects();
            for (const auto& [path, ifaces] : objects)
                if (ifaces.count(kAdapter1)) return std::string(path);
        } catch (const std::exception& e) {
            std::cerr << tag_ << "adapter lookup failed: " << e.what() << std::endl;
        }
        return {};
    }

    std::string tag_;
    std::string adapter_path_;
    std::unique_ptr<sdbus::IConnection> conn_;
};

} // namespace

std::shared_ptr<ITransport> makeBlueZTransport(const std::string& tag) {
    return std::make_shared<BlueZTransport>(tag);
}

} // namespace hms_cpap::ble

#endif // HMS_BLE_BLUEZ
