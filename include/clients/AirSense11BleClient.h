#pragma once

#include "clients/As11Capture.h"
#include "clients/As11Session.h"
#include "clients/IAirSense11Client.h"
#include "clients/IAirSense11Pairing.h"
#include "clients/ble/BleTransport.h"
#include "clients/ble/LinkRecovery.h"
#include "links/LinkWatch.h"
#include "services/As11NightWriter.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace hms_cpap {

/**
 * AirSense11BleClient: the AirSense 11's own Bluetooth, read directly through
 * the host's adapter, SDD-057. Answers IAirSense11Client::fetchSummary as the
 * bridge's HTTP client does, so AirSense11Pull works unchanged.
 *
 * Only the link's decisions live here: which device, when to rediscover,
 * writes split to the MTU, notifications in. The link itself is a
 * ble::ITransport (BlueZ, CoreBluetooth or WinRT, by OS), and everything said
 * over it is as11::Session, so the test binary covers this class with a fake
 * transport and no Bluetooth.
 *
 * The pairing (clientId and masterPairKey) is kept in <data_dir>/as11.json,
 * mode 0600, and never written to a log.
 */
class AirSense11BleClient : public IAirSense11Client, public IAirSense11Pairing {
public:
    /// `address`: the machine's Bluetooth address (on macOS, the system's
    /// identifier for it), or empty for the first AirSense 11 the scan finds.
    /// Issue #108: empty, the first machine whose session opens with the
    /// pairing's keys becomes the saved one (setMachineSavedHook), and only
    /// it is connected to from then on.
    /// `transport`: the host's when null; a test passes a fake.
    explicit AirSense11BleClient(std::string data_dir, std::string address = "",
                                 std::shared_ptr<ble::ITransport> transport = nullptr,
                                 as11::Timeouts timeouts = {});
    ~AirSense11BleClient() override;
    AirSense11BleClient(const AirSense11BleClient&) = delete;
    AirSense11BleClient& operator=(const AirSense11BleClient&) = delete;

    std::vector<uint8_t> fetchSummary(const std::string& from) override;
    /// Issue #214: the machine's FGState was "Therapy" when the last Summary was read.
    bool inTherapyAtLastSummary() const override { return summary_in_therapy_; }
    /// Issue #212: nights whose stored pages were not read to the end.
    std::vector<std::string> nightsNotRecovered() const override {
        std::lock_guard<std::mutex> lk(unrecovered_mtx_);
        return {unrecovered_.begin(), unrecovered_.end()};
    }

    /// One spool by name, from `from` ("YYYY-MM-DD"), on its own link: a
    /// bench probe (`--as11-spool-probe`). Never while a night streams.
    struct SpoolProbe {
        as11::Result result = as11::Result::Protocol;
        std::string status;   // the spool's last status (SPOOL_COMPLETE...)
        std::string error;    // why it failed, when it did
        std::vector<uint8_t> bytes;
        double seconds = 0;   // StartSpool to the last fragment
    };
    SpoolProbe probeSpool(const std::string& name, const std::string& from);

    /// Pairing, step 1: connects and starts the key exchange. WaitCode means
    /// the machine's screen shows the code now; the link stays up for
    /// pairConfirm, which must follow within the machine's window (under a
    /// minute). Any other result leaves the link down.
    as11::Result pairStart() override;
    /// Pairing, step 2: the code from the machine's screen. Ok saves the
    /// pairing. The link is down on return, whatever happened.
    as11::Result pairConfirm(const std::string& code) override;
    void pairCancel() override;
    bool pairPending() const override;
    bool paired() const override;
    std::string lastError() const override;
    Presence presence() const override;
    bool busy() const override;
    void forgetMachine() override;
    BluetoothReset resetBluetooth() override;
    Machines machines() const override;
    void forgetPairedMachine() override;

    /// Issue #108: the saved machine's serial (airsense11_ble.paired_serial),
    /// before the night loop starts. With no address, the scan passes over a
    /// machine whose advert names another serial.
    void setPairedSerial(const std::string& serial);
    /// Issue #108: called when the machine the pairing belongs to becomes
    /// known or its serial does: after a pairing (address, serial still
    /// empty) and on the first session that opens with the keys. The caller
    /// saves it in the config. On the thread that talked to the machine.
    using MachineSaved = std::function<void(const std::string& address, const std::string& serial)>;
    void setMachineSavedHook(MachineSaved hook) { machine_saved_ = std::move(hook); }

    static constexpr int kScanMs = 15000;
    /// The Summary pull that follows a night: the machine may not advertise for
    /// a while after the stream ends (Windows was seen holding the link), so
    /// the scan stays open until its advert arrives. It returns the moment it
    /// does; this only bounds the wait.
    static constexpr int kAfterNightScanMs = 180000;
    static constexpr int kConnectMs = 15000;

    /// The live night (SDD-057 step 4): a thread that stays connected while
    /// the machine is awake, streams while it is in therapy into `writer`,
    /// and calls `night_ended` when a night's stream ends (the cue for the
    /// Summary pull). It yields the radio to a summary pull or a pairing
    /// while it only waits; a night in progress is never interrupted.
    void startNightLoop(std::shared_ptr<As11NightWriter> writer, std::function<void()> night_ended);
    void stopNightLoop();

    /// The night, live, for the house's MQTT: therapy when the stream starts
    /// and ends, and each of the machine's events as it arrives. Set before
    /// startNightLoop; either may be empty.
    struct LiveHooks {
        std::function<void(const std::string& serial, bool on)>                  therapy;
        std::function<void(const std::string& serial, const as11::RespEvent& e)> event;
        /// Each one-second block, for the live figures. Runs on the
        /// stream's thread, so it must be quick.
        std::function<void(const as11::StreamBlock& b)>                          block;
    };
    void setLiveHooks(LiveHooks hooks) { live_ = std::move(hooks); }

    /// SDD-071: record each night's stream to a capture file
    /// (airsense11_ble.capture). Set live from Settings; read when a connect
    /// opens its session and again just before StartStream, so a change
    /// made while the machine waits for therapy applies to that night. A
    /// stream already running keeps the file it has (or has none) until it
    /// ends: a capture is a whole stream from its StartStream on.
    void setCapture(bool on) override { capture_on_ = on; }
    bool captureOn() const { return capture_on_; }
    /// The capture file being written, or the last one kept, and its size.
    std::string capturePath() const { return capture_.path(); }
    long long captureBytes() const { return capture_.bytes(); }

    static constexpr int kStallMs = 30000;       // no report this long: the stream is dead
    static constexpr int kRetryMs = 30000;       // after the machine was not found
    // How long a pull or a pairing waits for the night loop to let go of the
    // radio: its connect, then the second its wait takes to see the ask. A
    // night that is streaming does not let go, and the caller gives up.
    static constexpr int kRadioWaitMs = kConnectMs + 10000;

    /// SDD-070 D1/D7: why the machine's stored pages may not be read now (the
    /// machine is recording, or a night streaming has the radio), or empty
    /// when they may. An O2 Ring being read does not hold them off. A night held off is asked for by
    /// the next Summary pull.
    static std::string storedPullHeldBy(bool recording);

private:
    void nightLoop();
    bool streamOnce();                            // false when the machine was not reached
    void afterPull(const std::string& serial, const std::string& from, const std::vector<uint8_t>& bytes);
    // SDD-070: each night with usage in `summary` not yet done, from the
    // machine's stored pages, then written into its folder. Under op_mtx_,
    // on the Summary's open session.
    void pullStoredNights(const std::string& serial, const std::vector<uint8_t>& summary, bool recording);

    std::shared_ptr<As11NightWriter> writer_;
    std::function<void()> night_ended_;
    LiveHooks live_;
    /// Therapy said on and the link lost: on until the machine says otherwise.
    links::TherapyHold hold_;
    /// The machine, or the hold's limit, says therapy is over.
    void endHeld(const std::string& serial);
    std::atomic<bool> capture_on_{false};
    as11::As11Capture capture_;
    std::thread night_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> want_radio_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<bool> therapy_{false};
    std::atomic<uint64_t> reports_{0};
    std::atomic<bool> link_up_{false};             // the GATT link is up now
    std::atomic<long long> last_contact_{0};       // epoch s: connected, or a report heard
    std::mutex wake_mtx_;
    std::condition_variable wake_;

    std::string data_dir_;
    // The machine to connect to: set by hand, or saved after the pairing or
    // the first session (#108). Changed under op_mtx_ and seen_mtx_ both.
    std::string address_;
    std::string serial_;
    std::shared_ptr<ble::ITransport> transport_;

    // ── issue #108: one machine, the paired one ──
    MachineSaved machine_saved_;
    // The saved machine said it no longer knows the pairing: nothing asks
    // it again until a pairing, a forget or a restart.
    std::atomic<bool> pairing_lost_{false};
    // Other ResMed machines the scans saw, by lowercased address; `refused`
    // ones said they do not know the pairing and are passed over this run.
    mutable std::mutex seen_mtx_;
    std::vector<Machines::Other> others_;
    // True while a pairing scans: a refusal from an earlier session does not
    // hide a machine from it (the person may be pairing that very one).
    std::atomic<bool> pairing_scan_{false};
    bool ours(const ble::Device& d) const;
    // Positively the saved machine (its address, or its serial in the advert
    // name): only its refusal is a lost pairing.
    bool isSavedMachine(const ble::Device& d) const;
    bool refused(const ble::Device& d) const;
    void noteOther(const ble::Device& d, bool refused);
    // Connects and opens the session with `creds`, then reads the serial
    // and the therapy state. A machine that does not know the pairing is
    // passed over and the scan goes on for the paired one; the saved one
    // refusing is pairing_lost_. On anything but Ok the link is down.
    as11::Result openSession(const as11::Credentials& creds, int scan_ms, std::string* serial, bool* flag);
    void sessionOpened(const std::string& serial);
    void forgetSavedMachine();
    void clearRefusals();
    // forgetPairedMachine while the operation lock was held: done at the
    // next connect.
    std::atomic<bool> forget_saved_pending_{false};
    static constexpr int kMaxRefusalsPerConnect = 4;

    ble::Device device_;
    bool have_device_ = false;
    // The machine's own name, as seen when it was paired in this process. A
    // device the OS has cached under another name is not reused: the first
    // pull after a pairing once connected to a stale one and hung.
    std::string machine_name_;
    // Set when a pairing ends: the next scan ignores what the OS has cached
    // and finds the machine by its advertisement.
    bool rediscover_ = false;
    // #67: set while recovering: the advert must carry machine_name_ (when
    // it carries a name at all), so the rediscovery finds the same machine.
    bool match_name_ = false;
    // #67: consecutive link failures with the machine in sight, and what
    // they have led to. Under op_mtx_; bluetooth_stuck_ mirrors
    // notRecovering() for presence().
    ble::LinkRecovery recovery_;
    std::atomic<bool> bluetooth_stuck_{false};
    // The pairing was removed while the operation lock was held: the OS's
    // object is dropped at the next connect.
    std::atomic<bool> forget_pending_{false};
    size_t write_chunk_ = 20;
    std::unique_ptr<ble::ILink> link_;

    as11::Session session_;
    // One operation on the machine at a time. A night's stream holds it all
    // night, so a pull or a pairing waits for it no longer than kRadioWaitMs.
    mutable std::timed_mutex op_mtx_;
    mutable std::mutex err_mtx_;
    std::string last_error_;
    // Why connectLink last failed: Connect (the machine), or RadioOff (this
    // computer's Bluetooth is off, held off by rf-kill, or not allowed to
    // this app). Under op_mtx_.
    as11::Result link_failure_ = as11::Result::Connect;

    bool scan(int timeout_ms);
    bool connectLink(int timeout_ms, int scan_ms = kScanMs);
    // #67: one rung of the recovery ladder; true when a new attempt follows.
    bool recover(ble::RecoveryStep step);
    // Drops every OS object that is this machine. How many it dropped.
    int forgetCachedMachine();
    // Other devices linked on the adapter now, for the log before a reset.
    std::vector<std::string> othersConnected();
    void noteLinkError(const ble::ConnectResult& res);
    // Set when a night's stream ends: the next Summary pull waits for the
    // machine's advert instead of giving up after one short scan.
    std::atomic<bool> after_night_{false};
    std::atomic<bool> summary_in_therapy_{false};   // issue #214
    mutable std::mutex unrecovered_mtx_;            // issue #212
    std::set<std::string> unrecovered_;
    void noteRecovered(const std::string& night, bool recovered) {
        std::lock_guard<std::mutex> lk(unrecovered_mtx_);
        if (recovered) unrecovered_.erase(night);
        else unrecovered_.insert(night);
    }
    void dropLink();
    bool writeFrame(const std::vector<uint8_t>& frame);
    void note(const std::string& what);
};

} // namespace hms_cpap
