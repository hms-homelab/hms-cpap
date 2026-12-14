#pragma once
//
// SDD-084: how this hms-cpap is, and how each device it reads is, in one
// model.
//
// One in-memory object holds the latest state of each part (database,
// storage, memory, mqtt, cloud, source, devices) and two facts with no status
// of their own (the newest night here, and the instance). The services tell
// it when something changes, on their own events: an engine's failure branch
// and the next success, a card file written, a night landed, the MQTT
// client's callbacks, the stream's state, a burst's card facts, a session's
// hello and close, a pull's outcome. It never asks them, and nothing in it
// runs on a clock.
//
// Every output is a projection of one snapshot, copied under the model's one
// mutex, which is held for nothing but that copy and the events' small
// updates: GET /health (healthJson), GET /health/details (detailsJson) and
// the `health` object the CpapDash stream carries in its hello and its state
// frames (cloudJson). So they cannot disagree, and none of them waits for a
// database, a disk or a network.
//
// Words (SDD-084 3.1): a part is ok, degraded, fail, off (not in use) or
// unknown (not known yet), with `since` (when its status last changed) and,
// when it is not ok, a reason from a fixed list, never free text (an engine's
// error carries hosts and paths). Only database and storage can fail: they
// are what stops a night being stored (D3). The roll-up: fail if any part
// fails, else degraded if any part is, else ok.
//
// Held here: words, serials, versions, counts and times. Never a token, a
// path, a URL, an address, a name a person typed or a therapy value (4.3).
//
#include <json/json.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::health {

enum class Status { Ok, Degraded, Fail, Off, Unknown };

/// ok, degraded, fail, off, unknown.
const char* word(Status s);

// D15's numbers.
inline constexpr long long kStorageFailBytes     = 200LL * 1024 * 1024;          // under 200 MB free
inline constexpr long long kStorageDegradedBytes = 2LL * 1024 * 1024 * 1024;     // under 2 GB free
inline constexpr double    kStorageDegradedShare = 0.05;                         // or under 5% free
inline constexpr double    kMemoryNearLimit      = 0.85;                         // over 85% of a known limit

// 5.1: the cloud's `health` carries at most this many devices, in at most
// this many bytes; 13.1: its strings' lengths.
inline constexpr std::size_t kCloudMaxDevices  = 16;
inline constexpr std::size_t kCloudMaxBytes    = 8 * 1024;
inline constexpr std::size_t kMaxIdChars       = 64;
inline constexpr std::size_t kMaxFirmwareChars = 32;

/// One part: its status, when that status last changed (epoch seconds, 0
/// while it has not been known since this start) and why when it is not ok.
struct Part {
    Status      status = Status::Unknown;
    std::string reason;
    long long   since = 0;
};

/// A device hms-cpap reads (3.3): the kinds and ids of GET /api/devices
/// (SDD-062), seen through 3.1's words.
struct Device {
    std::string kind;
    std::string id;
    std::string present = "unknown";   ///< yes, no, unknown
    long long   since = 0;             ///< when `present` last changed
    long long   last_heard = 0;        ///< the moment it went; shown only while present is "no"
    std::string firmware;              ///< when the device says it
    bool        not_compiled = false;  ///< read over Bluetooth by a build without it
    bool        signed_out = false;    ///< Garmin: not signed in
    bool        update_failed = false; ///< its last firmware update job ended failed
    /// A Sleep Bridge's capture counters from its last state message, since
    /// its last boot: ring overflows, those during a host write, and torn
    /// writes dropped. Carried to the cloud only once heard (-1: not yet), so
    /// CpapDash can tell when a machine writes faster than the bridge keeps up.
    long long   overflows = -1;
    long long   overflows_in_write = -1;
    long long   torn_dropped = -1;

    Status      status() const;
    std::string reason() const;
};

/// The kinds that are always on (a Sleep Bridge, a Mule & Miner, the card):
/// away is degraded at once. The rest (the ring, a machine read over
/// Bluetooth, Garmin) are read on demand: away is ok (D15).
bool alwaysOn(const std::string& kind);

struct Via {
    std::string kind;
    std::string id;
};

struct Machine {
    std::string manufacturer;
    std::string model;
    std::string serial;
};

/// What feeds this install, from its settings (start, Settings).
struct SourceFacts {
    std::string kind;        ///< ezshare, bridge, ble: the hello's word
    std::string transport;   ///< local, ezshare, flashair
    std::string format;      ///< resmed, bmc, philips, sefam, lowenstein
    std::optional<Via> via;  ///< the Sleep Bridge, Mule & Miner or Bluetooth reader behind it
    bool bluetooth_compiled = true;   ///< kind ble: this build reads Bluetooth
};

/// Where this instance runs (start).
struct InstanceFacts {
    std::string release;    ///< this version
    std::string platform;   ///< linux-x64, linux-arm64, linux-armhf, darwin-arm64, darwin-x64, windows-x64, windows-arm64
    std::string install;    ///< ha_addon, docker, native, desktop
};

/// The newest night here.
struct Night {
    std::string day;     ///< YYYY-MM-DD
    std::string state;   ///< live, complete, partial
    bool operator==(const Night& o) const { return day == o.day && state == o.state; }
};

/// A configured device the settings name (the card, the ring, a machine read
/// over Bluetooth, Garmin), as the settings are now.
struct DeviceSpec {
    std::string kind;
    std::string id;
    bool        not_compiled = false;
};

/// One copy of the whole model, the only thing every output reads.
struct Snapshot {
    long long at = 0;               ///< when it was taken
    long long started_at = 0;
    InstanceFacts instance;
    std::string latest;             ///< the newest release the update check saw; "" = none
    Part database;
    std::string engine;             ///< sqlite, mysql, postgresql
    Part storage;
    long long free_mb = -1;         ///< -1: not read yet
    Part memory;
    long long rss_mb = -1;          ///< -1: not read yet
    long long limit_mb = -1;        ///< -1: no limit known
    Part mqtt;
    Part cloud;
    std::string cloud_state;        ///< the stream's own word
    long long cloud_queued = 0;
    Part source;
    SourceFacts source_facts;
    std::optional<Machine> machine;
    Part devices;                   ///< the roll-up of `device_list`
    std::vector<Device> device_list;   ///< in the Devices page's fixed order
    std::optional<Night> night;
    /// cpapdash-sleephq SDD-005 D2: this install uploads to SleepHQ itself;
    /// nullopt until told. The cloud's `exports.sleephq`.
    std::optional<bool> sleephq_sends;
    bool ui = false;                ///< GET /health's `ui`, worked out at start and on Settings
    long long changed_at = 0;       ///< the last change of what the cloud carries
};

/// What the services read now, at their events, installed at start (a fake
/// in a test). Each is asked on the event's own thread, off the model's lock.
struct Readers {
    /// The data folder's volume: free and total bytes; nullopt when it
    /// cannot be read.
    struct Space {
        long long free_bytes = 0;
        long long total_bytes = 0;
    };
    /// The process: resident bytes, and the limit it runs under (-1: none).
    struct Memory {
        long long resident_bytes = -1;
        long long limit_bytes = -1;
    };
    std::function<std::optional<Space>()>  space;
    std::function<std::optional<Memory>()> memory;
    /// The newest night as the night list shows it; nullopt when there is none.
    std::function<std::optional<Night>()>  night;
};

class Health {
public:
    /// Epoch seconds. Empty: the system clock.
    using Clock = std::function<long long()>;

    explicit Health(Clock clock = {});

    Health(const Health&) = delete;
    Health& operator=(const Health&) = delete;

    // ── instance (start, the update check's answer) ──
    void start(const InstanceFacts& f);
    void latestRelease(const std::string& version);

    // ── database: the engines' own outcomes ──
    void databaseEngine(const std::string& engine);
    /// A query, a write or a connect succeeded.
    void databaseAnswered();
    /// One failed (not_answering until the next success).
    void databaseFailed();

    // ── storage ──
    /// SDD-067: this run is on the fallback data folder.
    void storageFallback(bool fallback);
    /// The data folder's volume as read now.
    void storageSpace(long long free_bytes, long long total_bytes);
    /// A write in the data folder: failed is not_writable until one succeeds.
    void storageWrite(bool ok);

    // ── memory ──
    /// The resident size, and the limit (-1: none known).
    void memoryUse(long long resident_bytes, long long limit_bytes);

    // ── mqtt ──
    /// Settings: MQTT on or off.
    void mqttUse(bool on);
    /// The client's connected and connection-lost callbacks.
    void mqttConnected(bool connected);

    // ── cloud: the stream's state listener ──
    void cloudState(const std::string& state, long long queued);

    // ── source ──
    /// Settings: what feeds it. A change of kind, transport or format forgets
    /// what the old source's collections found.
    void sourceIs(const SourceFacts& f);
    /// The machine, as its card or its stream names it.
    void sourceMachine(const Machine& m);
    /// A collection's outcome: the card answered or not, and cardHealth's words.
    void cardAnswered(bool answering, const std::string& card_health);
    /// SDD-010's check at a collection: the local folder is a card root or not.
    void folderChecked(bool card_root);
    /// A Bluetooth pull or read's outcome: the machine is paired or not.
    void bluetoothPaired(bool paired);

    // ── devices ──
    /// Settings: the configured devices as they are now. One of a kind that
    /// is no longer configured goes; a Sleep Bridge or Mule & Miner stays.
    void configuredDevices(const std::vector<DeviceSpec>& specs);
    /// A device known from before this start, not heard yet: listed, unknown.
    void deviceKnown(const std::string& kind, const std::string& id, const std::string& firmware = "");
    /// A hello, a connect, a pull or read that answered.
    void deviceHeard(const std::string& kind, const std::string& id, const std::string& firmware = "");
    /// A close (the 90 s silence included), a disconnect, a pull or read that
    /// did not answer.
    void deviceAway(const std::string& kind, const std::string& id);
    /// A firmware update job ended.
    void deviceUpdateEnded(const std::string& kind, const std::string& id, bool ok);
    /// A Sleep Bridge's capture counters, from each of its state messages. The
    /// cloud is told only when one of them changed (an overflow, a reboot's
    /// reset), never for the same numbers again.
    void deviceCapture(const std::string& kind, const std::string& id, long long overflows,
                       long long overflows_in_write, long long torn_dropped);
    /// Forgotten on the Devices page.
    void deviceForgotten(const std::string& kind, const std::string& id);
    /// Garmin's sign-in state.
    void garminSignedIn(bool signed_in);

    // ── night ──
    void night(const std::optional<Night>& n);

    // ── exports ──
    /// cpapdash-sleephq SDD-005 D2: whether this install uploads its nights to
    /// SleepHQ itself (SleepHQ connected and automatic upload on), told at
    /// start and on every Settings save. The cloud carries it as
    /// `exports.sleephq`, so CpapDash does not send the same night again.
    void sleephqSends(bool on);

    // ── GET /health's ui ──
    void uiReady(bool ready);

    // ── the readings, at the events that call for them ──
    void setReaders(Readers r);
    /// A card file written, a night landed, Settings, start: the volume and
    /// the memory, read now.
    void storageEvent();
    /// The memory, read now (GET /health/details, and the events above).
    void memoryEvent();
    /// The newest night, read now (a burst's end).
    void nightEvent();

    /// The one copy every output reads. Taken under the model's mutex.
    Snapshot snapshot() const;

    /// Told, off the lock, after each change of what the cloud carries
    /// (a status, a reason, a firmware, a presence; the source, the night,
    /// the instance). The listener only takes the event and returns.
    void listen(std::function<void()> on_change);
    void clearListeners();

    /// Back to how a start finds it (tests).
    void reset();
    void setClock(Clock clock);

private:
    struct State {
        long long started_at = 0;
        InstanceFacts instance;
        std::string latest;
        Part database;
        std::string engine;
        Part storage;
        bool storage_fallback = false;
        bool storage_write_failed = false;
        bool storage_read = false;
        long long free_bytes = -1;
        long long total_bytes = -1;
        Part memory;
        long long rss_bytes = -1;
        long long limit_bytes = -1;
        Part mqtt;
        bool mqtt_on = false;
        Part cloud;
        std::string cloud_state;
        long long cloud_queued = 0;
        Part source;
        SourceFacts source_facts;
        bool source_set = false;
        std::optional<Machine> machine;
        std::string card_word;          ///< "" until a collection said
        std::optional<bool> folder_ok;  ///< nullopt until SDD-010 checked
        std::optional<bool> paired;     ///< nullopt until a collection said
        std::vector<Device> devices;
        std::optional<Night> night;
        std::optional<bool> sleephq_sends;   ///< nullopt until told (SDD-005 D2)
        bool ui = false;
        long long changed_at = 0;
        std::string cloud_key;          ///< what the cloud carries, but changed_at
    };

    long long now() const;
    /// Under mu_: a part takes [status] and [reason]; `since` moves only when
    /// the status does.
    void setPart(Part& p, Status status, const std::string& reason, long long t);
    void evaluateStorage(long long t);
    void evaluateMemory(long long t);
    void evaluateSource(long long t);
    Device* findDevice(const std::string& kind, const std::string& id);
    Device& deviceFor(const std::string& kind, const std::string& id);
    /// Under mu_: was what the cloud carries changed? Then changed_at moves.
    bool settle(long long t);
    void notify();
    Snapshot snapshotLocked(long long t) const;

    mutable std::mutex mu_;
    Clock clock_;
    State st_;
    Readers readers_;
    std::vector<std::function<void()>> listeners_;
    // Every query and every write tells the model; while nothing changes,
    // that is one load of these, not the mutex.
    std::atomic<bool> database_ok_{false};
    std::atomic<bool> writes_ok_{true};
};

/// This process's model.
Health& model();

// ── the projections ──────────────────────────────────────────────────────────

/// UTC "YYYY-MM-DDTHH:MM:SSZ".
std::string isoUtc(long long epoch_seconds);

/// Every part's roll-up (GET /health and /health/details).
Status rollUp(const Snapshot& s);
/// The roll-up of what the cloud carries: every part but `cloud` (the cloud
/// knows its own socket), and the devices.
Status cloudRollUp(const Snapshot& s);

/// The `health` object of the hello's state and the state frame (13.1).
Json::Value cloudJson(const Snapshot& s);

/// GET /health/details (4.2).
Json::Value detailsJson(const Snapshot& s);

/// What GET /health says beside the model, as it always did.
struct Liveness {
    bool        has_config = false;
    bool        setup_complete = false;
    std::string source;     ///< the config's source word
    std::string database;   ///< the config's database type
};

/// GET /health (4.1): today's keys, `status` from the model, plus
/// `components` (a word per part), `started_at` and `uptime_s`.
Json::Value healthJson(const Snapshot& s, const Liveness& l);

/// Compact, keys sorted: what both routes send.
std::string compact(const Json::Value& v);

/// One route's answer.
struct Answer {
    int         code = 200;
    std::string body;
};
/// GET /health: always 200.
Answer healthAnswer(const Health& h, const Liveness& l);
/// GET /health/details: the memory read now, then 200 when ok, 503 otherwise.
Answer detailsAnswer(Health& h);

}  // namespace hms_cpap::health
