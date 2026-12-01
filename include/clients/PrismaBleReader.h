#pragma once

#include "clients/PrismaProtocol.h"
#include "clients/ble/BleTransport.h"
#include "services/PrismaLiveStats.h"
#include "services/PrismaStore.h"

#include <json/json.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace hms_cpap {

/// How long PrismaBleReader waits for each step.
struct PrismaTimeouts {
    int scan_ms = 20000;
    int pair_ms = 60000;          // the OS bond
    int machine_ms = 15000;       // the machine's first word once the link is up
    int code_ms = 180000;         // the user typing the code from the machine's screen
    int answer_ms = 10000;        // one read's answer
    int bundle_ms = 45000;        // sd2cloud_get, a multipart answer
    int reconnect_ms = 10000;     // after a link that dropped
    int not_found_ms = 60000;     // after a scan that found nothing
};

/**
 * SDD-085: a Löwenstein prisma read over its own Bluetooth.
 *
 * Pairing (D3, once): the OS bonds Just Works, the machine asks for the code
 * on its screen (the user types it on the Devices page), and hms-cpap
 * registers a key it generates itself. The key and the bond's identity are
 * kept in <data_dir>/prisma/prisma.json (0600). The machine keeps one bond:
 * pairing hms-cpap stops the prisma app from connecting.
 *
 * The link (D1): while paired, one thread holds a connection whenever the
 * machine is in reach. Each connection re-sends the registered key; the
 * machine asking for a code again, or refusing the key, means the pairing
 * is gone and the link stops until the user pairs again. While therapy runs
 * the 1 Hz values feed the live figures and the night's run file; a run's
 * end writes the summary-only night (D4).
 *
 * The after-night read (D2): requestRead() asks for the bundle, the
 * configuration, the duration counters and the log info; they are stored raw
 * on the next connection, never while therapy runs. WHEN to ask is the
 * caller's (the SDD-064 rule, in BurstCollectorService).
 *
 * Amendment A (2026-12-01): the machine drops Bluetooth in standby, soon
 * after therapy stops, so the read also runs by itself the moment therapy
 * goes on -> idle on the held link: sd2cloud first, then the durations.
 * The bundle's per-day statistics become the night's provisional
 * "machine_statistics".
 *
 * Only allow-listed reads ever go out (prisma::allowed).
 */
class PrismaBleReader {
public:
    using Timeouts = PrismaTimeouts;

    /// `address`: the machine's (MAC; on macOS the system's identifier), or
    /// empty for the first prisma a scan finds. `transport`: the host's when
    /// null; a test passes a fake.
    explicit PrismaBleReader(std::string data_dir, std::string address = "",
                             std::shared_ptr<ble::ITransport> transport = nullptr, Timeouts t = {});
    ~PrismaBleReader();
    PrismaBleReader(const PrismaBleReader&) = delete;
    PrismaBleReader& operator=(const PrismaBleReader&) = delete;

    // ── pairing ─────────────────────────────────────────────────────────

    enum class PairState {
        Idle,
        Scanning,     // looking for the machine
        Bonding,      // the OS bond (Just Works, no code at this step)
        Connecting,   // opening the link
        NeedCode,     // the machine shows a code: the user types it
        Registering,  // the code went; registering this reader's key
        Paired,
        NotFound,     // no prisma advertising
        RadioOff,     // this computer's Bluetooth is off or not allowed
        Unsupported,  // this build cannot pair
        CodeRefused,  // the machine did not take the code
        KeyRefused,   // the machine holds another reader's key
        TimedOut,
        Failed,
        Cancelled,
    };
    static const char* stateCode(PairState s);

    struct PairStatus {
        PairState state = PairState::Idle;
        int seconds_left = 0;       // while NeedCode
        std::string error;          // English detail, for the log
        std::string machine_name;   // once found
    };

    /// Starts pairing on the reader's thread (the link stops meanwhile).
    /// False when a pairing runs already.
    bool pairStart();
    /// The four digits on the machine's screen. False unless NeedCode.
    bool pairCode(const std::string& code);
    void pairCancel();
    PairStatus pairStatus() const;
    bool pairing() const;

    // ── the link ────────────────────────────────────────────────────────

    /// Holds the link while paired (the reader's thread). Idempotent.
    void start();
    /// Lets go of the link and ends the thread.
    void stop();

    enum class LinkState {
        Off,         // not started, or not paired
        Looking,     // scanning for the machine
        Connecting,
        Connected,
        Away,        // not in reach; trying again later
        RadioOff,
        PairAgain,   // the machine asked for a code again or refused the key
    };
    static const char* linkCode(LinkState s);
    struct LinkStatus {
        LinkState state = LinkState::Off;
        std::string detail;              // English, for the log and the page's hint
        long long connected_since = 0;
        long long last_heard = 0;        // the machine's last message
        std::string therapy = "unknown";
    };
    LinkStatus linkStatus() const;

    // ── the after-night read ────────────────────────────────────────────

    /// Asks for one read on the next connection with therapy off. False when
    /// nothing is paired or a pairing runs.
    bool requestRead(const std::string& why);
    /// A read is waiting or running.
    bool readPending() const { return read_requested_.load() || stop_pull_due_.load() || reading_.load(); }

    struct ReadResult {
        bool ok = false;
        std::string code;     // ok, not_paired, protocol, storage, link_lost, in_therapy (sd2cloud refused)
        std::string error;    // English detail
        long long at = 0;
        int files = 0;        // answers stored raw
    };
    std::optional<ReadResult> lastRead() const;

    // ── state ───────────────────────────────────────────────────────────

    bool paired() const;
    std::optional<PrismaStore::Paired> pairedMachine() const;
    /// Lets go of the link, removes the OS bond where the OS allows it and
    /// forgets the pairing and the key. Returns whether the OS bond went.
    bool forget();

    PrismaStore& store() { return store_; }
    const PrismaStore& store() const { return store_; }
    std::shared_ptr<PrismaLiveStats> live() const { return live_; }

    /// Called on the reader's thread each time a night was (re)written.
    void setNightListener(std::function<void(const Json::Value&)> f);
    /// Called on the reader's thread on every therapy change (mask on/off).
    void setTherapyListener(std::function<void(prisma::Therapy)> f);

    /// For tests: wall clock seconds.
    void setClock(std::function<long long()> now) { now_ = std::move(now); }

private:
    struct Conn;   // one connection's queues and session

    void ensureThread();
    void run();
    void doPair();
    void linkOnce();
    void waitOrWake(int ms);
    bool interrupted() const;   // quit, a pairing asked for, or cancelled
    template <typename Done>
    bool until(Conn& c, int ms, Done done, const std::string& serial);
    std::optional<prisma::Message> ask(Conn& c, const std::string& name, int ms, const std::string& serial);
    std::shared_ptr<ble::ITransport> transport();
    bool radioReady(std::string* why);
    std::optional<ble::Device> find(bool any, int timeout_ms);
    /// `bond_in_link_ms` > 0 (pairing only): the OS bond is made inside this
    /// connection when there is none (ConnectOptions::bond_in_link_ms).
    std::unique_ptr<Conn> open(const ble::Device& dev, const prisma::PrismaKey& key, std::string* why,
                               ble::LinkError* err, int bond_in_link_ms = 0);
    void setPair(PairState s, const std::string& error = "");
    void setLink(LinkState s, const std::string& detail = "");
    void dispatch(Conn& c, const prisma::Message& m, const std::string& serial);
    void openRun(const std::string& serial, long long at);
    void closeRun(const std::string& serial, long long at, const std::string& by);
    void rebuildNight(const std::string& serial, const std::string& sleep_day);
    void doRead(Conn& c, const std::string& serial);
    long long nowS() const { return now_ ? now_() : static_cast<long long>(std::time(nullptr)); }

    std::string data_dir_;
    std::string address_;
    std::shared_ptr<ble::ITransport> transport_;
    Timeouts t_;
    PrismaStore store_;
    std::shared_ptr<PrismaLiveStats> live_;
    std::function<long long()> now_;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::thread thread_;
    bool thread_started_ = false;
    bool quit_ = false;
    bool linking_ = false;            // start() was called
    bool pair_requested_ = false;
    bool pair_running_ = false;
    bool cancel_ = false;
    bool wake_ = false;
    bool pair_again_ = false;         // the machine wants a new pairing: the link waits for one
    std::optional<std::string> code_;
    PairStatus pair_;
    std::chrono::steady_clock::time_point code_deadline_{};
    LinkStatus link_;
    std::optional<ReadResult> last_read_;
    std::function<void(const Json::Value&)> on_night_;
    std::function<void(prisma::Therapy)> on_therapy_;

    std::atomic<bool> read_requested_{false};
    std::atomic<bool> reading_{false};
    /// Amendment A: therapy went on -> idle on the held link. The machine
    /// drops Bluetooth soon after (standby), so the bundle is asked for at
    /// once, on the same link; if that link is gone first, the next one does
    /// it. An event, never a timer.
    std::atomic<bool> stop_pull_due_{false};
    /// Amendment A: a link that failed, was weak or dropped is made again
    /// after reconnect_ms, not not_found_ms (the reader's thread only).
    bool quick_retry_ = false;
    int weak_links_ = 0;
    static constexpr uint16_t kFullLinkMtu = 64;      // a full link had MTU 128, a weak one 23
    static constexpr int kWeakLinksRefused = 5;       // then a weak link is taken as it is
    std::string read_why_;

    // The therapy run being recorded (the reader's thread only).
    prisma::Therapy therapy_ = prisma::Therapy::Unknown;
    long long run_start_ = 0;
    long long run_last_ = 0;
};

}  // namespace hms_cpap
