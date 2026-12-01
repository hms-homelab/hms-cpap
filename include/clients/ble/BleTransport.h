#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::ble {

/**
 * The host's Bluetooth LE, as the two direct clients (AirSense11BleClient and
 * O2RingBleClient) need it: is the radio usable, what is around, connect to
 * one device's write and notify characteristics, write, hear notifications,
 * let go. Nothing above this line knows which OS it runs on.
 *
 * Three backends implement it, one per OS, chosen at build time:
 *   - BlueZ over D-Bus (Linux), src/clients/ble/BlueZTransport.cpp
 *   - CoreBluetooth (macOS), src/clients/ble/CoreBluetoothTransport.mm
 *   - WinRT (Windows 10/11), src/clients/ble/WinRtBleTransport.cpp
 * and the test binary drives the clients with a fake.
 *
 * Threads: notify and disconnected callbacks arrive on the backend's own
 * thread (the D-Bus loop, a dispatch queue, the WinRT thread pool), as BlueZ
 * signals always have. A callback must not block on the caller of connect().
 */

/// "FD56", "0xfd56", "0000FD56-0000-1000-8000-00805F9B34FB" and
/// "{0000fd56-...}" all become "0000fd56-0000-1000-8000-00805f9b34fb". Every
/// backend hands UUIDs up in this form, which is the one BlueZ uses.
std::string normalizeUuid(const std::string& uuid);

std::string lower(std::string s);

/// One device, as a scan or the OS's cache sees it.
struct Device {
    std::string id;       // the backend's handle: BlueZ object path, CoreBluetooth identifier, WinRT address
    std::string address;  // the MAC on Linux and Windows; the CoreBluetooth identifier on macOS (no MAC there)
    std::string name;
    std::vector<std::string> uuids;   // advertised services, normalizeUuid form
    std::optional<int> rssi;
    bool advertising = false;         // seen advertising in this discovery, not only remembered
    bool connected = false;           // the OS holds a link to it now (anyone's: Home Assistant's too)
};

enum class Radio {
    Ready,         // usable now
    Off,           // switched off by the user (macOS, Windows: never switched on from here)
    RfKilled,      // Linux: held off by rf-kill
    Unauthorized,  // macOS: Bluetooth permission denied to this app
    NoAdapter,     // no Bluetooth adapter on this computer
    Failed,        // anything else; detail says what
};

struct RadioStatus {
    Radio state = Radio::Failed;
    std::string detail;    // for the log and lastError(): the OS's own advice when there is one
    std::string adapter;   // the adapter's name or path, when there is one
    bool switched_on = false;   // this call switched the radio on
};

/// Switching a radio that is off on, where the OS lets this process: Linux
/// (BlueZ, BlueZAdapter.h) and Windows. macOS has no public way for an
/// unbundled process, so it keeps the advice. Every callback may be missing;
/// a missing one reads as "cannot".
struct RadioSwitchOps {
    std::function<Radio()> state;                 // as it reads now
    std::function<std::string()> request_access;  // "" allowed, else why not
    std::function<std::string()> switch_on;       // "" done, else why not
};

/// Off: ask for access, switch it on, read it again. Anything other than Off
/// is returned as it is. `advice` is the detail when it stays off.
RadioStatus switchOn(const RadioSwitchOps& ops, const std::string& advice);

/// Why connect() gave no link.
enum class LinkError { None, Connect, Resolve, NoCharacteristics, Notify };

struct WriteResult {
    bool ok = false;
    bool timed_out = false;   // the device never acknowledged: the link is as good as dead
    std::string error;
};

/// One connected device's two characteristics.
class ILink {
public:
    virtual ~ILink() = default;
    /// One ATT write; the caller splits to mtu() - 3. With response waits for
    /// the device's acknowledgement (bounded by the backend's call timeout).
    virtual WriteResult write(const std::vector<uint8_t>& piece, bool with_response) = 0;
    /// The link's ATT MTU, 0 when the OS does not say.
    virtual uint16_t mtu() const = 0;
    virtual bool connected() const = 0;
    /// Notifications off, link down. Safe to call twice.
    virtual void close() = 0;
    /// SDD-085: one write to the side characteristic (GattSpec::side_write_uuid).
    /// Fails where the link has none.
    virtual WriteResult writeSide(const std::vector<uint8_t>& piece, bool with_response) {
        (void)piece;
        (void)with_response;
        WriteResult r;
        r.error = "this link has no side characteristic";
        return r;
    }
};

struct GattSpec {
    std::string write_uuid;    // normalizeUuid form
    std::string notify_uuid;
    /// SDD-085: a second pair, for a device that carries flow control beside
    /// its data (the prisma's credits). Both empty for every other device.
    /// When set, the side notify (or indicate) is turned on BEFORE the main
    /// one: on the prisma it is the protected one whose refusal starts the
    /// bond. Its values arrive on LinkHandlers::side_notify.
    std::string side_write_uuid;
    std::string side_notify_uuid;
    bool hasSide() const { return !side_write_uuid.empty() && !side_notify_uuid.empty(); }
    /// The side pair as a spec of its own (for pickCharacteristics).
    GattSpec side() const {
        GattSpec g;
        g.write_uuid = side_write_uuid;
        g.notify_uuid = side_notify_uuid;
        return g;
    }
};

/// Which of a device's characteristics [spec] wants: the index (into
/// [uuids], each in normalizeUuid form, in the order the OS listed them) of
/// the first write and the first notify match, -1 for none. The two are
/// matched independently, so one characteristic can be both: the DreamStation
/// 2 writes and notifies on the same one (#87).
struct CharacteristicPick {
    int write = -1;
    int notify = -1;
    bool found() const { return write >= 0 && notify >= 0; }
};
CharacteristicPick pickCharacteristics(const std::vector<std::string>& uuids, const GattSpec& spec);

struct LinkHandlers {
    /// The characteristics were found, notifications are about to be turned on.
    std::function<void()> ready;
    std::function<void(const std::vector<uint8_t>&)> notify;
    std::function<void()> disconnected;
    /// SDD-085: values of GattSpec::side_notify_uuid.
    std::function<void(const std::vector<uint8_t>&)> side_notify;
};

struct ConnectOptions {
    int resolve_timeout_ms = 15000;   // connected to services resolved
    int resolve_poll_ms = 250;
    /// SDD-085 amendment A: when the OS holds no bond with the device yet,
    /// bond Just Works INSIDE this connection (within this many ms) and keep
    /// the link up for what the device asks next. 0: never (every device but
    /// the prisma). The prisma drops a bond made on a link that closed before
    /// its own code step: on Windows a pair() and then a fresh connect() (or
    /// a bond made in Windows Settings) never worked, the same bond made in
    /// the connection that then sends the code did.
    ///   - WinRT: custom pairing (ConfirmOnly) on the held BluetoothLEDevice,
    ///     before the GATT session, as bleak's pair=True does.
    ///   - BlueZ: Device1.Pair (with the Just Works agent) is the connect;
    ///     Connect is skipped while the link it made is up.
    ///   - CoreBluetooth: the OS bonds on demand when the protected side
    ///     subscription is refused; the subscription is retried on the same
    ///     link until it holds or the time is up.
    int bond_in_link_ms = 0;
};

struct ConnectResult {
    std::unique_ptr<ILink> link;
    LinkError error = LinkError::None;
    std::string detail;
    /// ConnectOptions::bond_in_link_ms: this connection made the OS bond.
    bool bonded_in_link = false;
};

struct DiscoverResult {
    std::optional<Device> device;
    bool started = true;      // false: the scan could not start (error says why)
    std::string error;
};

/// SDD-064: an OS bond, made by LE Secure Connections numeric comparison.
/// Only the DreamStation 2 and the prisma (SDD-085, Just Works) ask for one;
/// the AirSense 11 and the rings never call pair() (SDD-063 D4 stands for them).
enum class PairOutcome {
    Paired,        // bonded now
    Rejected,      // the user said the codes differ, or the device refused
    TimedOut,      // nobody answered in time, or the device never asked
    Failed,        // anything else; detail says what
    Unsupported,   // this backend cannot pair
};

struct PairResult {
    PairOutcome outcome = PairOutcome::Failed;
    std::string detail;
};

/// #67: what resetAdapter() did.
struct AdapterReset {
    bool ok = false;      // powered off and on again, and on now
    std::string detail;   // why not, when it did not
};

struct PairHandlers {
    /// The OS asks whether these six digits match the ones on the device.
    /// Called on the backend's thread; it blocks until the user answers and
    /// returns their answer (false when they did not answer in time). Never
    /// called where the OS asks the user itself (osShowsPairingCode()).
    std::function<bool(const std::string& code)> confirm;
    /// Where the OS shows its own pairing window (macOS): called each time
    /// the device asked for a bond and the OS is asking the user now.
    std::function<void()> os_prompt;
    /// SDD-085: the device bonds "Just Works" (no code at the link level; the
    /// prisma asks for its code later, in its own protocol). The backend
    /// accepts the OS's yes/no question itself instead of calling confirm.
    bool just_works = false;
};

class ITransport {
public:
    virtual ~ITransport() = default;

    /// "bluez", "corebluetooth", "winrt" (or "fake").
    virtual const char* backend() const = 0;
    /// An adapter was there when this transport was made.
    virtual bool available() const = 0;
    /// The radio's state. make_ready: on Linux power the adapter on and lift
    /// a soft rf-kill when possible; macOS and Windows never switch it on.
    virtual RadioStatus radio(bool make_ready) = 0;
    /// What the OS (BlueZ) or this process already knows, without a scan.
    virtual std::vector<Device> known() = 0;
    /// Scans until match() accepts a device or timeout_ms passes. Every
    /// device the scan sees is offered, the known ones included on BlueZ.
    virtual DiscoverResult discover(const std::function<bool(const Device&)>& match, int timeout_ms) = 0;
    virtual ConnectResult connect(const Device& device, const GattSpec& spec, LinkHandlers handlers,
                                  const ConnectOptions& options) = 0;
    /// Drops the OS's cached object for a device, so the next scan sees it as
    /// it advertises now. False when there is nothing to drop.
    virtual bool forget(const Device&) { return false; }
    /// #67: powers the adapter off and on again (BlueZ: Adapter1 Powered
    /// false, then true), which drops every link on it and BlueZ's state for
    /// the controller. The last resort after forget() did not help. Every
    /// other device on the adapter loses its link too, whoever holds it.
    virtual AdapterReset resetAdapter() {
        return {false, std::string("resetting the adapter is not supported by ") + backend()};
    }

    // ── SDD-064: OS bonding, for a device that requires it ──────────────

    /// The OS shows the comparison code to the user itself (macOS): pair()
    /// then never calls confirm, and the page tells the user to look for the
    /// system's window.
    virtual bool osShowsPairingCode() const { return false; }
    /// Bonds with the device by numeric comparison, within timeout_ms. `spec`
    /// is the characteristic the device protects: where the OS pairs only on
    /// demand (macOS), subscribing to it is what makes the OS ask.
    virtual PairResult pair(const Device&, const GattSpec&, PairHandlers, int /*timeout_ms*/) {
        return {PairOutcome::Unsupported, std::string("pairing is not supported by ") + backend()};
    }
    /// The OS holds a bond with this device. nullopt: the OS does not say.
    virtual std::optional<bool> bonded(const Device&) { return std::nullopt; }
    /// Removes the OS's bond. False when it could not, or the OS has no way.
    virtual bool unpair(const Device&) { return false; }
};

/// This build has a Bluetooth backend (BUILD_WITH_BLE).
bool compiled();
/// The backend this build has, "" when none.
const char* backendName();

/// The host's transport, or nullptr in a build without Bluetooth. Made only
/// when a Bluetooth feature is on: on macOS the first one asks the user for
/// Bluetooth permission. `tag` prefixes its log lines.
std::shared_ptr<ITransport> makeHostTransport(const std::string& tag);

/// For Settings' check: compiled, backend, radio state, without switching
/// anything on.
struct Probe {
    bool compiled = false;
    std::string backend;
    RadioStatus radio;
};
Probe probe();

/// `hms_cpap --ble-scan [seconds]`: every device that advertises within the
/// time, printed one per line with what it looks like. Never connects.
int runScan(int seconds);

} // namespace hms_cpap::ble
