#pragma once

#include "clients/IDataSource.h"
#include "clients/EzShareClient.h"
#include "llm_client.h"
#include "parsers/CpapdashBridge.h"
#include "services/ComputedEvents.h"
#include "services/DataPublisherService.h"
#include "services/SupplyPublisher.h"
#include "services/CpapDashSyncService.h"
#include "services/MyAirService.h"
#include "services/AirSense11Pull.h"
#include "clients/IAirSense11Pairing.h"
#include "services/As11LiveStats.h"
#include "services/As11NightImport.h"
#include "services/As11NightWriter.h"
#include "clients/Ds2BleReader.h"
#include "services/Ds2NightImport.h"
#include "services/Ds2ReadTime.h"
#include "web/Ds2BleApi.h"
#include "clients/PrismaBleReader.h"
#include "web/PrismaBleApi.h"
#include "services/OximetryImport.h"
#include "services/O2RingSource.h"
#include "services/OximetryService.h"
#include "services/PrismaIngestion.h"
#include "services/SefamIngestion.h"
#include "services/BmcIngestion.h"
#include "services/PhilipsCardIngestion.h"
#include "services/ResventIngestion.h"
#include "services/OscarCardReader.h"
#include "services/SessionDiscoveryService.h"
#include "services/ListingPlan.h"
#include "utils/MachineClock.h"
#include "utils/MachineClocks.h"
#include "utils/CardMask.h"
#include "utils/FolderListingStore.h"
#include "utils/RunLock.h"
#include "mqtt/LiveState.h"
#include "mule/LivePublisher.h"
#include "mqtt_client.h"
#include "database/IDatabase.h"
#include "services/DailyOnlySummary.h"
#include "utils/AppConfig.h"
#include "utils/CardLayout.h"
#include "utils/FailureLogThrottle.h"
#include <memory>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>
#include <json/json.h>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace hms_cpap {

/**
 * BurstCollectorService - Main service for CPAP data collection
 *
 * Implements periodic collection pattern:
 * 1. Wait for burst interval
 * 2. Access ez Share via EZSHARE_BASE_URL
 * 3. Download session EDF files
 * 4. Parse EDF files
 * 5. Publish to MQTT / save to database
 *
 * Runs continuously in background thread.
 * Note: No WiFi switching needed - ez Share is bridged to local network!
 */
class BurstCollectorService {
public:
    /**
     * Constructor
     *
     * @param burst_interval_seconds Interval between burst cycles (default: 300s = 5 min)
     */
    explicit BurstCollectorService(int burst_interval_seconds = 300);

    /**
     * SDD-011: is every one of this session's files already in the archive?
     *
     * Guards the "nothing changed, skip the download" shortcut. That shortcut
     * used to fire on "the files stopped changing" alone, which skipped the
     * download, which left downloaded_sessions empty, which returned before the
     * archive block ever ran. A session that went stable without being archived
     * could then NEVER be archived, because the only code that writes the
     * archive sits behind a branch that will never be taken for it again. The
     * night showed in the dashboard and the folder never appeared on disk
     * (Michael, ticket 67).
     *
     * Static and side-effect free: it asks the filesystem a question and
     * answers it. True when no archive is configured, because then there is
     * nothing to assert.
     */
    static bool sessionFilesArchived(const SessionFileSet& session,
                                     const std::string& archive_base_dir);

    /// Initialize all subsystems (call once after construction, before start())
    void initialize(AppConfig* cfg);

    /// Set live config pointer for hot-reload only (does NOT reinit subsystems)
    void setAppConfig(AppConfig* cfg) { app_config_ = cfg; }
    /// Where the config is saved when the service itself changes it (#108:
    /// the AirSense 11 the pairing belongs to). Empty: <data dir>/config.json.
    void setConfigPath(std::string path) { config_path_ = std::move(path); }

    /// SDD-041 §3.5: did any session data arrive within [window]? True through
    /// a night being recorded and through a first import, which is exactly when
    /// an update must not swap the program out.
    bool dataArrivedWithin(std::chrono::steady_clock::duration window) const {
        const auto at = last_data_at_.load();
        if (at == 0) return false;
        const auto last = std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(at));
        return std::chrono::steady_clock::now() - last < window;
    }

    /// Signal that config changed (called from controller thread, safe)
    void markConfigDirty() { config_dirty_ = true; }

    /**
     * Destructor - cleanup and stop service
     */
    ~BurstCollectorService();

    // Disable copy
    BurstCollectorService(const BurstCollectorService&) = delete;
    BurstCollectorService& operator=(const BurstCollectorService&) = delete;

    /**
     * Start service (spawns worker thread)
     */
    void start();

    /**
     * Stop service (joins worker thread)
     */
    void stop();

    /**
     * SDD-004: inject the optional cloud-sync service. When left unset the burst
     * cycle simply never calls sweep(), so the equipment feature stays entirely
     * local — which is the default and the supported offline path.
     */
    void setCpapDashSync(std::shared_ptr<CpapDashSyncService> sync) {
        cpapdash_sync_ = std::move(sync);
    }

    /**
     * SDD-020: inject the optional myAir pull. Left unset, the burst cycle never
     * calls sweep() and nothing about myAir runs, which is the default. The
     * service throttles itself to myair.poll_minutes, so calling it every cycle
     * is deliberate and cheap.
     */
    void setMyAirService(std::shared_ptr<MyAirService> myair) {
        myair_ = std::move(myair);
    }

    /// SDD-078 D2: told the DATALOG folder (YYYYMMDD) of each night
    /// announceQuietNights closes, on the burst's thread; it must only take
    /// the event and return. More than one may listen, each told in the
    /// order added. (The local sleep model hears every landed night through
    /// services/NightLanded.h instead, SDD-013 D-701-3.)
    void addNightClosedListener(std::function<void(const std::string&)> f) {
        std::lock_guard<std::mutex> lk(night_closed_mu_);
        if (f) night_closed_.push_back(std::move(f));
    }
    void clearNightClosedListeners() {
        std::lock_guard<std::mutex> lk(night_closed_mu_);
        night_closed_.clear();
        night_ended_.clear();
    }

    /// SDD-099 H5: told the card root this collector reads and the folder of
    /// each night announced as COMPLETED (the machine ended it), on the
    /// burst's thread. Never for a partial night. It must only take the event
    /// and return. A Sleep Bridge's card root names the bridge, which stops
    /// reading as recording then.
    void addNightEndedListener(
        std::function<void(const std::string& card_root, const std::string& date_folder)> f) {
        std::lock_guard<std::mutex> lk(night_closed_mu_);
        if (f) night_ended_.push_back(std::move(f));
    }

    /// Issue #96: told true when a burst leaves a night live in the ledger
    /// that the previous burst did not (and false when none is live any
    /// more), on the burst's thread; the first burst always tells. It must
    /// only take the event and return.
    void addLiveNightListener(std::function<void(bool live)> f) {
        std::lock_guard<std::mutex> lk(night_closed_mu_);
        if (f) live_night_.push_back(std::move(f));
    }
    /// Is any night in the ledger live (SyncFolderState nightState)?
    bool anyNightLive();
    /// The check the burst loop makes after each cycle (tests call it).
    void tellLiveNight();

    /// SDD-013: the STR row of day [yyyymmdd] from the last STR read, the one
    /// the daily summary is given, or none. On the burst's thread only (a
    /// night-closed listener), where that STR is written.
    std::optional<STRDailyRecord> strRecordForDay(const std::string& yyyymmdd) const;

    /**
     * Check if service is running
     *
     * @return true if worker thread is active
     */
    bool isRunning() const;
    bool forceCompleteSession(const std::string& sleep_day);
    /// The MQTT command/force_complete: closes the newest session and its
    /// night (#136). False when there is no session.
    bool forceCompleteLastSession();
    bool generateSummaryForDate(const std::string& sleep_day);
    /// Who writes a night's summary when Regenerate is pressed and no LLM is
    /// configured: asked for the night (YYYY-MM-DD), answers "" once it has
    /// taken it, else why not. Set once, before the collector starts.
    void setSummaryFallback(std::function<std::string(const std::string&)> f) {
        summary_fallback_ = std::move(f);
    }

    /// Issue #74: the configured LLM's summary of a summary-only night (no
    /// session files, a myAir or STR daily record), skipped when written
    /// before from the same facts. Called from Regenerate and from the
    /// summary-only queue a landed night feeds.
    /// [force]: D-082-6, Regenerate writes a new text from unchanged facts.
    daily_only::Result summarizeDailyOnlyNight(const std::string& sleep_day, bool force = false);

    // ── SDD-005: sync now ────────────────────────────────────────────────
    /// What a "sync now" request did.
    enum class SyncNowOutcome {
        Requested,         ///< worker will cut its sleep short and cycle
        AlreadyRunning,    ///< a cycle is mid-flight; not queued, not doubled
        AlreadyRequested,  ///< a request is already pending; collapsed into it
        NotRunning         ///< worker is stopped; nothing to wake
    };

    /// Pure decision. The test binary excludes controllers/ and web/ (tests/CMakeLists.txt),
    /// so the only way sync-now is unit-testable at all is if the reasoning
    /// lives here, in a function that touches no thread and no socket.
    static SyncNowOutcome decideSyncNow(bool service_running,
                                        bool cycle_in_flight,
                                        bool request_pending);

    /// SDD-077 D5: the night the machine is writing, as the source shows it:
    /// the newest DATALOG date folder, named on the machine's own clock
    /// (SDD-074). [card_folders] is the last index, [sessions] what this burst
    /// found; the newest folder of either. Never the server's today. Only a
    /// session in this night may reopen. Empty when the source shows none.
    static std::string currentNightFolder(const std::vector<std::string>& card_folders,
                                          const std::vector<SessionFileSet>& sessions);

    /// Ask the worker to run a burst cycle now rather than waiting out the
    /// rest of its interval. Never starts a second concurrent cycle, and
    /// repeated calls collapse into the one pending request.
    SyncNowOutcome requestSyncNow();

    /// Settings, "Recompute every night's summary": ask the worker to
    /// re-derive the daily summary of every night from its sessions, between
    /// two cycles. It was an upgrade step run at every start (SDD-026) until
    /// 8.2.1. False when the worker is not running.
    bool requestDailySummaryRederive();
    /// The worker's side of it: does the re-derive when one was asked for.
    /// True when it ran and every night was written.
    bool rederiveDailySummaryIfAsked();

    /// SDD-048: a backfill saved sessions; publish the newest night again on
    /// the worker thread, after the current cycle. Only sets a flag, so it is
    /// safe from the backfill thread, and repeated calls collapse into one.
    void requestRepublish() { republish_requested_.store(true); }

    /// Issue #164: hands one night (YYYY-MM-DD) to the re-parse once the
    /// archive repair pass has replaced a short copy of it. Returns false when
    /// the re-parse is busy; the night is then offered again on a later burst.
    /// Unset (no re-parse in this install): repaired nights wait.
    void setReparseNight(std::function<bool(const std::string&)> fn) {
        reparse_night_ = std::move(fn);
    }

    /// Stable string for the API response body.
    static const char* syncNowOutcomeString(SyncNowOutcome outcome);

    /// Which sleep day a generated summary is filed under.
    ///
    /// `requested` wins whenever the caller named a night. Empty means the
    /// automatic end-of-night path, where "the night that just ended" is
    /// `now - 12h`: a session that ended this morning started last night.
    ///
    /// Pure and static for the same reason decideSyncNow above is: the test
    /// binary cannot reach the LLM path (llm_enabled_ has no setter), so the
    /// only way this decision is testable at all is if it lives somewhere that
    /// touches no LLM and no database. It was wrong for as long as it was
    /// because it was buried mid-function: a summary generated for 2026-08-12
    /// on the 13th was stamped with the 13th, overwriting that day's row and
    /// leaving the requested night with none. Issue 24.
    static std::string resolveSleepDay(const std::string& requested,
                                       std::chrono::system_clock::time_point now);

    // ── Card-stamp change detection ──────────────────────────────────────
    // Shared by the two paths that pull a CSL or EVE: the per-burst download
    // and the close-time refetch. They MUST agree -- one stamps what it stores
    // and the other reads that stamp back -- so the test lives in one place.

    /**
     * The card's stamp for one file of a set, or 0 when the listing did not
     * carry one. 0 always means "fetch": an unknown stamp can never be shown
     * to match.
     */
    static std::time_t cardStampFor(const SessionFileSet& session,
                                    const std::string& filename);

    /**
     * Do we already hold the exact copy the card is currently offering?
     *
     * The listing's size is KB-ROUNDED, so a file under a kilobyte cannot show
     * that it grew. CSL and EVE are under a kilobyte and DO grow -- they are
     * appended all night -- so size can never answer the question for exactly
     * the files that need it asked. The card's own per-file stamp can, and it
     * has been parsed out of the listing all along and thrown away.
     *
     * The stamp of the copy we hold is the LOCAL FILE'S OWN MTIME, written by
     * stampLocalCopy() after each successful download. That means the store
     * needs no table, no map and no cache: it survives a restart because it is
     * the filesystem, and a file deleted underneath us reads as absent and is
     * fetched again, which is correct.
     *
     * EQUALITY, never ordering. We never compare the card's clock against
     * ours -- we compare the card's stamp against the card stamp we ourselves
     * recorded, so a wrong or jumped card clock costs a redundant fetch
     * instead of a missed append. An ordering test would, on a card whose
     * clock ran backwards, decide our copy was newer than a write that had
     * actually happened and skip it forever.
     *
     * Absent, empty or unstamped copy, or card_stamp 0: false, i.e. fetch.
     */
    static bool holdCurrentCopy(std::time_t card_stamp,
                                const std::string& local_path);

    /**
     * Record the card's stamp on a copy we just stored, so the next burst --
     * and the close pass -- can recognise it.
     *
     * Best effort: a filesystem that refuses is a filesystem that makes us
     * re-download, which is the old behaviour and not a failure.
     *
     * Only ever called for bytes ACTUALLY FETCHED. Stamping a file we merely
     * decided looked big enough would adopt the card's new timestamp for
     * growth we never pulled, and lose it silently.
     */
    static void stampLocalCopy(std::time_t card_stamp,
                               const std::string& local_path);

    // ── Test seam (unit tests only) ──────────────────────────────────────
    // Inject collaborators directly, bypassing initialize() (which opens real
    // DB/MQTT/network connections). Lets the burst cycle, completion, archive
    // and summary logic be unit-tested with a MockDatabase, a fake IDataSource,
    // and a DataPublisherService built with a null MqttClient (publishes no-op).
    // Production code never calls this.
    void injectDependenciesForTest(
        std::shared_ptr<IDatabase> db,
        std::unique_ptr<IDataSource> source,
        std::unique_ptr<DataPublisherService> publisher,
        std::unique_ptr<SessionDiscoveryService> discovery = nullptr,
        std::unique_ptr<PrismaIngestion> prisma = nullptr);

    /// A small computer's rule on any computer, with the lock file to use.
    /// Test-only.
    void setOneHeavyJobForTest(bool on, const std::string& lock_path) {
        one_heavy_job_ = on;
        run_lock_path_ = lock_path;
    }
    /// True while this cycle holds the summary's lock for a backlog. Test-only.
    bool holdsBacklogTurnForTest() const { return backlog_turn_ != nullptr; }
    std::set<std::string> historyCatchUpFoldersForTest(const std::vector<std::string>& card_folders, size_t cap) {
        return historyCatchUpFolders(card_folders, cap);
    }
    void endBacklogTurnForTest() { backlog_turn_.reset(); }

    /// What requestDailySummaryRederive() leaves for the worker, without a
    /// running worker. Test-only.
    void askDailySummaryRederiveForTest() { rederive_daily_summary_due_.store(true); }

    /// Run a single burst cycle synchronously (no worker thread). Test-only.
    bool runBurstCycleForTest() { return executeBurstCycle(); }

    /// Apply a pending config change synchronously. Test-only — drives the same
    /// reloadConfig() path the worker thread runs when markConfigDirty() fires.
    void reloadConfigForTest() { reloadConfig(); }
    /// Build the source from CPAP_TRANSPORT/CPAP_FORMAT as a start does. Test-only.
    void initDataSourceForTest() { initDataSource(); }
    void setAirSense11PairingForTest(std::shared_ptr<IAirSense11Pairing> p) {
        std::lock_guard<std::mutex> lk(airsense11_mtx_);
        airsense11_pairing_ = std::move(p);
    }

    /// The run loop's SDD-048 step, synchronously. Test-only.
    void runRequestedRepublishForTest() { runRequestedRepublish(); }

    /// SDD-049: read a BMC card from [root] on the next burst. Test-only.
    void useBmcCardForTest(const std::string& root) {
        bmc_ingestion_ = std::make_unique<BmcIngestion>(root);
        cpap_source_ = "bmc";
    }

    /// Read a Philips card with plain files from [root] on the next burst. Test-only.
    void usePhilipsCardForTest(const std::string& root) {
        philips_ingestion_ = std::make_unique<PhilipsCardIngestion>(root);
        cpap_source_ = "philips";
    }

    /// Read a Resvent iBreeze card from [root] on the next burst. Test-only.
    void useResventCardForTest(const std::string& root) {
        resvent_ingestion_ = std::make_unique<ResventIngestion>(root);
        cpap_source_ = "resvent";
    }

    /// SDD-058 D2: how long a live card session may go without growing before
    /// it is closed. Test-only.
    void setCardMaskQuietForTest(std::chrono::seconds quiet) { card_mask_quiet_ = quiet; }
    /// SDD-058 D6: the gate is closed in every build; only a test opens it,
    /// to exercise what the computed events would do.
    void setComputedEventsOpenForTest(bool open) { computed_events_open_ = open; }

    /// Test-only: the card client the collector reads through, by the name its
    /// log lines use ("ez Share", "the FlashAir"), "" when it has none.
    std::string dataSourceNameForTest() const {
        return data_source_ ? data_source_->sourceName() : std::string();
    }
    /// Test-only: the source everything downstream compares against.
    const std::string& cpapSourceForTest() const { return cpap_source_; }

    /// Test-only: the id nights are being stored under (SDD-042).
    const std::string& deviceIdForTest() const { return device_id_; }
    const std::string& deviceNameForTest() const { return device_name_; }

    /// #77: the summary prompt, read now from AppConfig::llmPromptPath(cfg)
    /// (the file the Settings editor saves). Falls back to the built-in prompt
    /// when there is no readable, non-empty file. `source` (optional) names the
    /// file used, or says the built-in prompt was used and why.
    static std::string summaryPromptTemplate(const AppConfig* cfg, std::string* source = nullptr);

    /// Test-only thin wrappers over the private LLM-prompt formatters so their
    /// many optional-field branches can be unit-tested without a live LLM/MQTT.
    std::string buildMetricsStringForTest(const SessionMetrics& metrics,
                                          const STRDailyRecord* str_record = nullptr,
                                          const std::string& sleep_day = "") const {
        return buildMetricsString(metrics, str_record, sleep_day);
    }
    std::string buildRangeMetricsStringForTest(const std::vector<SessionMetrics>& nights,
                                               SummaryPeriod period,
                                               std::vector<NightFacts> str_only = {}) const {
        return buildRangeMetricsString(nights, period, std::move(str_only));
    }

    /// Test-only: SDD-040 D7, which directory a night is parsed from.
    std::string parseDirForNightForTest(const SessionFileSet& session,
                                        const std::string& folder_dir,
                                        bool folder_has_one_group) {
        return parseDirForNight(session, folder_dir, folder_has_one_group);
    }

    /// SDD-096 D2: a Sleep Bridge rebuild step wrote these card paths
    /// (card-relative, "DATALOG/<night>/<file>") under [card_root]. Callable
    /// from any thread. Nothing is parsed here: the paths are kept until the
    /// collector's worker thread stores the sessions they belong to, within a
    /// second when it is waiting and right after the cycle when it is not. A
    /// step is never dropped, and steps that pile up cost one parse a session.
    void noteBridgeStep(const std::string& card_root,
                        const std::vector<std::string>& written_paths);
    /// SDD-096 D3: a Sleep Bridge said the mask came off (the STR written at
    /// mask-off, or its quiet rule). Callable from any thread. The worker
    /// walks the card once for it, and the session, no longer held open by
    /// its steps, closes where its data ends.
    void noteBridgeMaskOff() { bridge_ended_.store(true); }
    /// The source is a Sleep Bridge's rebuilt card (a folder under
    /// <data>/sleepbridge). Such a card is never walked on the clock: the
    /// bridge tells, so it is walked when something happened (a step, the
    /// mask off, a start, a Sync now) and at no other time.
    bool bridgeFed() const;
    /// Test-only: what the worker does with the steps noted so far.
    int storeBridgeStepsForTest() { return storeBridgeSteps(); }
    /// Test-only: the worker's look at what a bridge said; true when it asks
    /// for a walk of the card.
    bool takeBridgeEventsForTest() { return takeBridgeEvents(); }
    /// Test-only: the next cycle is one the clock started (true: something
    /// asked for it).
    void setWalkAskedForTest(bool asked) { walk_this_cycle_ = asked; }

    /// Test-only: SDD-040 D7, did a folder resolve to one group?
    static bool folderHasOneGroupForTest(const std::vector<SessionFileSet>& sessions,
                                         const std::string& date_folder) {
        return folderHasOneGroup(sessions, date_folder);
    }

    /// Test-only: the burst's archive step (SDD-032 repairs its signal files).
    bool archiveSessionFilesForTest(const std::string& date_folder,
                                    const std::string& temp_base_dir,
                                    const std::string& archive_base_dir) {
        return archiveSessionFiles(date_folder, temp_base_dir, archive_base_dir);
    }

private:
    // Configuration
    int burst_interval_seconds_;
    /// SleepHQ fallback: queue archive date folders that hold files but produced
    /// no session (our parser rejected them). SleepHQ parses independently, so
    /// dropping these loses real nights. Ported from hms-cpapdash-api 6bc1a2a.
    void markUnparsedNightsForExport();

    std::string device_id_;
    /// SDD-004 optional cloud mirror; null when the feature is off.
    std::shared_ptr<CpapDashSyncService> cpapdash_sync_;
    std::shared_ptr<MyAirService> myair_;
    std::mutex night_closed_mu_;
    std::vector<std::function<void(const std::string&)>> night_closed_;   // SDD-078 D2, SDD-013
    std::vector<std::function<void(const std::string&, const std::string&)>> night_ended_;   // SDD-099 H5
    std::vector<std::function<void(bool)>> live_night_;                   // issue #96
    int live_night_told_{-1};                                             // -1 never told
    std::string device_name_;
    /// SDD-010: the card ROOT when CPAP_SOURCE=local. STR.edf and DATALOG are
    /// siblings INSIDE it. Never the DATALOG folder itself: that was the old
    /// contract, and reaching up out of DATALOG to find STR is the bug SDD-010
    /// removes. Use datalogDirFor() to get the session folders beneath it.
    std::string local_source_dir_;
    std::string cpap_source_;       // "ezshare", "local", "lowenstein", or "sefam"

    /// SDD-028: what the card-folder .vld scan remembers between bursts: each
    /// file's size and modified time when stored or refused, so a changed file
    /// is read again and an unchanged one is not, and the summary last logged.
    VldScanState vld_scan_;

    /// SDD-029: the nights an operator removed, re-read at the start of every
    /// burst. The STR write, every store loop, the .vld scan and the SleepHQ
    /// queue skip them, or a removed night is back within one burst.
    std::set<std::string> removed_nights_;

    /// SDD-010: what local_source_dir_ turned out to be. Anything but Root means
    /// the configuration is wrong and NOTHING may be ingested: the dashboard
    /// keeps serving what is already stored, and the UI carries a banner naming
    /// the fix. Re-evaluated every burst so a share that mounts late recovers on
    /// its own, without a restart.
    LocalDirLayout local_layout_ = LocalDirLayout::Unusable;

    /// One log line when the configuration goes wrong, one on recovery, and a
    /// periodic reminder in between. A 65-second burst loop shouting the same
    /// line forever is how real signal gets buried (see FailureLogThrottle).
    FailureLogThrottle local_layout_log_;

    /// Issue #59: the Bluetooth-only line is said once per stretch, not every
    /// burst; it is a fact about the setup, not a fault.
    bool bluetooth_only_logged_ = false;

    // Data source (ezShare HTTP or a local folder, both behind IDataSource)
    std::unique_ptr<IDataSource> data_source_;
    std::unique_ptr<PrismaIngestion> prisma_ingestion_;
    std::unique_ptr<SefamIngestion> sefam_ingestion_;
    std::unique_ptr<BmcIngestion> bmc_ingestion_;   // SDD-049
    std::unique_ptr<PhilipsCardIngestion> philips_ingestion_;
    std::unique_ptr<ResventIngestion> resvent_ingestion_;   // SDD-095

    // ── A card read whole each burst, whose newest session grows: a Luna
    //    (SDD-049) and a Philips card with plain files. One source at a time.

    /// What this process last saved for each session, by start (epoch
    /// seconds): its seconds x 2, plus 1 once its summary is on the card, and
    /// how many machine events it had. A stored session is read again once
    /// per process, every one of them, and then whenever either changed: a
    /// Luna writes its .evt at the stop, after the last second it grew by
    /// (SDD-058 D2, D4), and only growth is the session being written now.
    struct CardSeen {
        int growth = 0;
        size_t events = 0;
        /// SDD-058 D4: the set its index was saved from (gate open only); a
        /// session that stops being written is saved again when it changes.
        IndexEvents index_from = IndexEvents::Machine;
    };
    std::map<long long, CardSeen> card_seen_;
    /// Philips card sessions kept beside a DreamStation 2 Bluetooth night
    /// (Ds2BluetoothNight.h), so each is said once in the log.
    std::set<long long> ds2_kept_beside_;

    /// SDD-058 D6: kComputedEventsOpen, false.
    bool computed_events_open_ = kComputedEventsOpen;

    /// SDD-058 D2: the session being written now, so its night reads live
    /// (the night page's LIVE banner and its refresh). A session that starts or
    /// grows while this process watches is left open; it is closed on its own
    /// data end once it has not grown for card_mask_quiet_, or at once when the
    /// card says it ended (a Philips summary). The first burst of a process
    /// only imports: what it finds was written before it looked.
    long long card_live_start_ = 0;   // epoch seconds, 0 for none
    std::chrono::steady_clock::time_point card_live_grew_at_{};
    std::chrono::seconds card_mask_quiet_{300};
    bool card_first_burst_done_ = false;

    /// SDD-049: the newest changed night, until it reaches the broker. A card
    /// burst reads no network and finishes in milliseconds, so at startup it
    /// can publish before the client is connected, and the messages it drops
    /// would not come again until the next night. Held, and published on the
    /// first burst that finds the client connected.
    std::shared_ptr<const CPAPSession> card_pending_publish_;
    bool card_pending_is_new_ = false;

    /// One card session as the burst sees it. closed: the card says the
    /// session ended (1), is still being written (0), or does not say (-1, a
    /// Luna, whose end is known only from its growth stopping).
    struct CardSession {
        std::unique_ptr<CPAPSession> session;
        int closed = -1;
        /// SDD-058 D3: its computed_events were asked for (the gate is open).
        bool computed = false;
        /// SDD-058 D4: the card carries the machine's event file.
        bool card_has_event_file = true;
    };

    /// Save what changed, keep the session being written open, close the
    /// rest on their data, then the daily summary and the publish. [what]
    /// names the machine in the log. Shared by the BMC and Philips bursts.
    void storeCardSessions(std::vector<CardSession> sessions, const char* what,
                           std::chrono::steady_clock::time_point cycle_start);

    /// SDD-049: one BMC burst. Split out so a test can run it on a synthetic card.
    bool executeBmcBurst();

    /// One burst of a Philips card with plain files (a folder, or the copy
    /// an ez Share or a Mule & Miner in proxy mode keeps).
    bool executePhilipsBurst();

    /// SDD-095: one burst of a Resvent iBreeze card in a folder. Only the day
    /// folders that changed are read; every session is closed, as the machine
    /// writes one only when it has ended.
    bool executeResventBurst();
    /// A card that cannot be read is said once per stretch, not every burst.
    std::string resvent_error_logged_;

    /// A Philips card behind an ez Share, or a Mule & Miner in proxy mode:
    /// data_source_ is the client; each burst copies the card's session files
    /// into philips_mirror_dir_ (<archive>/philips) first.
    bool philips_over_ezshare_ = false;
    std::string philips_mirror_dir_;
    /// An encrypted card is said once per stretch, not every burst.
    bool philips_encrypted_logged_ = false;
    void startPhilipsOverEzShare(const std::string& archive_dir);

    /// SDD-080: an encrypted DreamStation 2 card is read through the user's
    /// OSCAR. Built on the first burst that finds one; its sessions are
    /// stored on its own thread, the newest published on the worker.
    mutable std::mutex oscar_mu_;
    std::shared_ptr<oscar::OscarCardReader> oscar_reader_;
    std::shared_ptr<oscar::IProcessRunner> oscar_runner_;   // null: the system's
    std::shared_ptr<oscar::IRemoteOscar> oscar_remote_;      // SDD-081
    std::string oscar_slice_dir_;
    oscar::Settings oscar_settings_;
    bool oscar_settings_set_ = false;   // setOscarSettings ran: the config's copy is older
    std::string oscar_card_root_;
    std::optional<CPAPSession> oscar_pending_publish_;
    int oscar_pending_count_ = 0;
    std::atomic<bool> oscar_publish_due_{false};
    /// The card is encrypted: the reader exists for [card_root], and every
    /// session close on it not yet noted starts a read.
    void oscarCardSeen(const std::string& card_root);
    /// The reader, built on first use (oscar_mu_ held). Null with no database.
    std::shared_ptr<oscar::OscarCardReader> oscarReaderLocked();
    /// SDD-083: the uploaded card's root, read when the source has none.
    std::string oscar_upload_root_;
    /// On the worker: the newest stored session is published, as a
    /// Bluetooth DreamStation 2 night is.
    void publishOscarNight();

    /// The client for a card read over WiFi: a FlashAir, or an ez Share (the
    /// card, or a Mule and Miner serving the same pages).
    std::unique_ptr<IDataSource> makeWifiCardClient(bool flashair) const;

    /// SDD-031: a Sefam card behind an ez Share, or behind a FlashAir.
    /// data_source_ is that card's client; each burst copies the card into
    /// sefam_archive_dir_ and the Sefam ingestion reads it there. The flag's
    /// name is from when an ez Share was the only such card.
    bool sefam_over_ezshare_ = false;
    std::string sefam_archive_dir_;
    void startSefamOverCard(const std::string& archive_dir, bool flashair);

    /// SDD-060: a Luna card behind an ez Share (or a Mule and Miner in local
    /// mode), or behind a FlashAir. data_source_ is that card's client; each
    /// burst copies the card's root files into bmc_mirror_dir_ (<archive>/bmc)
    /// and the BMC ingestion reads them there.
    bool bmc_over_ezshare_ = false;
    std::string bmc_mirror_dir_;
    void startBmcOverCard(const std::string& archive_dir, bool flashair);

    // Services
    std::unique_ptr<SessionDiscoveryService> discovery_service_;

    // Publishers
    std::shared_ptr<hms::MqttClient> mqtt_client_;
    std::shared_ptr<IDatabase> db_service_;
    std::unique_ptr<DataPublisherService> data_publisher_;

    // O2 Ring oximetry
public:
    OximetryService* getOximetryService() const { return oximetry_service_.get(); }
    /// SDD-107: the Mule & Miners this host knows (MuleService::units()). Read
    /// on the burst thread, each cycle, to choose the O2 ring's source.
    void setMuleUnits(std::function<std::vector<MuleUnitFacts>()> units);
    /// SDD-107 D3: a night landed on a Mule & Miner (MuleService::setNightLandedHook).
    /// Any thread: the burst thread asks for the ring's files on its next cycle.
    void muleNightLanded(const std::string& serial);
    /// SDD-107 D6: where the O2 ring is read from, for the Settings page: the
    /// source as applied, the O2 settings and the Mule & Miners whose ring is on.
    /// Any thread.
    Json::Value o2RingSource() const;
    /// The house broker's client, for a live publisher beside this service's
    /// own (the Mule & Miner's events); null when MQTT is off.
    std::shared_ptr<hms::MqttClient> getMqttClient() const { return mqtt_client_; }

    /// The live night's shared topics (mqtt/LiveState.h), for the mask a
    /// card shows (an ez Share, a FlashAir, a local folder) and the AirSense
    /// 11 read over this computer's own Bluetooth. Null: none.
    void setLiveState(std::shared_ptr<LiveState> live);

    /// The source a card's mask is reported as: ezshare, flashair or local;
    /// "" when this source has no BRP to read it from (a Lowenstein, a Sefam,
    /// a Luna) or a live source already reports it (a local folder that is a
    /// Sleep Bridge's or an AirSense 11 stream's).
    std::string cardMaskSource() const;

    /// One session the burst found grown: its newest BRP read for the mask.
    /// Public for the suite.
    void observeCardSession(const SessionFileSet& session, const std::string& session_dir,
                            long long now_s);
    /// SDD-068 D1: a burst's listings, before its downloads, for the open
    /// session's mask off (its BRP at EOF and unchanged). Public for the suite.
    void observeCardListing(const std::map<std::string, std::vector<EzShareFileEntry>>& listings,
                            const std::string& archive, bool in_place, long long now_s);
    /// After a burst: the live state's own tick (the card's off is in
    /// observeCardListing, SDD-068).
    void cardMaskTick(long long now_s);
    /// SDD-093 D2: the open session's BRP at EOF and unchanged for the first
    /// listing: the machine's STR read once; the off at its MaskOff when it
    /// is the BRP's end (an AirSense 10's STR only, D5). Public for the suite.
    std::optional<CardMask::Change> strMaskOff(const std::string& stem, bool in_place, long long now_s);
    /// The AirSense 11's live figures (leak, pressure...), fed from its
    /// stream and always kept: the Dashboard card shows them whenever the
    /// machine streams; airsense11_ble.live_stats decides only whether they
    /// also go to Home Assistant.
    std::shared_ptr<As11LiveStats> as11LiveStats() const { return as11_stats_; }
    /// The AirSense 11 over this host's Bluetooth is set up (the only source
    /// of the live figures).
    bool as11BleEnabled() const;
private:
    bool as11LiveStatsEnabled() const;
    std::shared_ptr<LiveState> liveState() const;
    std::shared_ptr<mule::LivePublisher> as11Live() const;
    /// A block of the stream, for the live figures and their MQTT sensors.
    void as11LiveBlock(const as11::StreamBlock& b);
    std::shared_ptr<As11LiveStats> as11_stats_ = std::make_shared<As11LiveStats>();
    std::shared_ptr<As11LiveStatsPublisher> as11_stats_pub_;   // under live_mtx_
    std::shared_ptr<As11LiveStatsPublisher> as11StatsPublisher() const;
    mutable std::mutex live_mtx_;
    std::shared_ptr<LiveState> live_;
    std::shared_ptr<mule::LivePublisher> as11_live_;   // the Bluetooth night, on live_
    CardMask card_mask_;
    std::string str_read_key_;   // SDD-093 D2: the session and BRP end the STR was read for
    std::unique_ptr<OximetryService> oximetry_service_;
    // SDD-107: the ring source. The burst thread owns these; the members the
    // web and Mule threads reach sit under o2_mtx_.
    /// The O2 ring settings as applied (Settings, o2ring.*).
    struct O2Settings {
        std::string policy{"auto"};   // SDD-107 D7: "auto", "off" or "set"
        bool        enabled{false};
        std::string mode{"http"};
        std::string url;
        bool        set_clock{true};
    };
    O2Settings                 o2_cfg_;             // burst thread
    O2RingSource               o2_source_;          // o2_mtx_ for other threads
    bool                       o2_mule_streaming_{false};   // burst thread: the default's night is open
    std::function<std::vector<MuleUnitFacts>()> mule_units_;   // o2_mtx_
    std::set<std::string>      mule_landed_;        // o2_mtx_: nights landed, by serial
    MuleNightAsk               mule_night_ask_;     // D3: the default's landed night, asked for
    mutable std::mutex         o2_mtx_;

    // An AirSense 11 read over its own Bluetooth, through the bridge or
    // directly (SDD-057): the machine's daily summary, pulled on a pace
    // (AirSense11Pull).
    std::unique_ptr<AirSense11Pull> airsense11_pull_;

public:
    /// The direct Bluetooth client, for Settings to pair it; null unless
    /// airsense11_ble is on in a Bluetooth build. The same client the pull
    /// uses, so a pairing and a pull never both talk to the machine.
    std::shared_ptr<IAirSense11Pairing> getAirSense11Pairing() const {
        std::lock_guard<std::mutex> lk(airsense11_mtx_);
        return airsense11_pairing_;
    }
    /// Whether this build can read the machine over Bluetooth at all.
    static bool airSense11BleCompiled();
    /// The one writer every AirSense 11 stream source feeds (SDD-057 step 4):
    /// this host's own Bluetooth now, a bridge's network stream later.
    std::shared_ptr<IAs11NightSink> getAs11NightSink();
private:
    std::shared_ptr<IAirSense11Pairing> airsense11_pairing_;
    mutable std::mutex airsense11_mtx_;
    std::shared_ptr<As11NightWriter> as11_night_writer_;
    // Set when a night's stream ended: the worker pulls the Summary at once.
    std::atomic<bool> as11_summary_due_{false};
    /// SDD-057 D9: the nights under <data dir>/as11/ go through the session
    /// import like a card's. Set when a night's files are complete (the
    /// writer's hook, whichever source fed it); the worker imports at start
    /// and whenever this is set, after the Summary so the STR day is there.
    std::atomic<bool> as11_import_due_{false};
    std::unique_ptr<As11NightImport> as11_import_;
    /// Issue #108: the machine the Bluetooth client found the pairing
    /// belongs to, handed over from its thread; the worker saves it in the
    /// config (saveAs11Machine), on the thread that owns last_config_.
    std::mutex as11_machine_mtx_;
    std::string as11_machine_address_;
    std::string as11_machine_serial_;
    std::atomic<bool> as11_machine_due_{false};
    std::atomic<bool> as11_forget_machine_due_{false};
public:
    /// Worker thread only. Public for the suite.
    void saveAs11Machine();
    void forgetAs11MachineNow();
    /// #108: "Pair a different machine": the saved machine leaves the config
    /// on the worker's next tick (within a second). Any thread.
    void forgetAs11Machine();
private:
    /// Import every Bluetooth night not yet stored (or grown) and publish the
    /// newest the way a card night is published. Worker thread only.
    As11NightImport::Result importAs11Nights();

public:
    // ── SDD-064: a DreamStation 2 read over this host's Bluetooth ──────

    /// The reader, for the Devices page; null unless ds2_ble is on in a
    /// Bluetooth build.
    std::shared_ptr<Ds2BleReader> getDs2Reader() const {
        std::lock_guard<std::mutex> lk(ds2_mtx_);
        return ds2_reader_;
    }
    static bool ds2BleCompiled() { return airSense11BleCompiled(); }
    /// The sources on this install that can say a night ended, which is
    /// what starts a read (SDD-064 D5). Empty: only "Read now".
    std::vector<std::string> ds2NightSources() const;
    /// What the page shows of what starts a read: the night sources, and the
    /// owner's choice with the next daily read (SDD-064 D5a).
    ds2api::Trigger ds2Trigger() const;
    /// "Read now" from the page: starts the read on its own thread. False
    /// when there is no reader, or a pairing or a read runs.
    bool requestDs2Read();
    /// A source says the night ended (a mask went off for the device, the
    /// ring's session ended): the read is started on the worker. Any thread.
    void ds2NightEnded(const std::string& source);
    /// SDD-065: also told when a night ended and no mask is on (on the
    /// worker), e.g. to read a DreamStation 2 through a Mule & Miner.
    void addDs2NightListener(std::function<void(const std::string& by)> listener) {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        ds2_night_listeners_.push_back(std::move(listener));
    }
    /// SDD-065 D4a: told on every daily check (each 30 s, on the worker) with
    /// the time, the owner's read choice and whether a mask is on; a Mule &
    /// Miner's DreamStation 2 decides its own daily read from it.
    void addDs2DailyListener(std::function<void(const ds2time::Input&)> listener) {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        ds2_daily_listeners_.push_back(std::move(listener));
    }
    /// The owner's read choice for every DreamStation 2, direct or through a
    /// Mule & Miner: {read_mode "daily"|"manual", read_at "HH:MM"}, normalised.
    std::pair<std::string, std::string> ds2ReadSchedule() const;
    /// Before a listener's owner goes (the worker may still be running).
    void clearDs2NightListeners() {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        ds2_night_listeners_.clear();
        ds2_daily_listeners_.clear();
    }
    /// SDD-065: records were stored by another reader: import them on the worker.
    void ds2ImportDue() { ds2_import_due_ = true; }

    // ── SDD-085: a Löwenstein prisma read over this host's Bluetooth ───

    /// The reader, for the Devices page; null unless prisma_ble is on in a
    /// Bluetooth build.
    std::shared_ptr<PrismaBleReader> getPrismaReader() const {
        std::lock_guard<std::mutex> lk(prisma_mtx_);
        return prisma_reader_;
    }
    /// D2: what starts the after-night read (the DreamStation 2's rule).
    prismaapi::Trigger prismaTrigger() const;
    /// A prisma night was written by another reader (a Mule & Miner's, into
    /// the same <data_dir>/prisma store): into the night list and, as card
    /// files for OSCAR, on the worker, as the direct reader's nights are.
    void prismaNightWritten(const std::string& serial, const std::string& sleep_day);

    // ── SDD-080: a DreamStation 2 card read through the user's OSCAR ──
    /// A Sleep Bridge's rebuild wrote these card-relative files under
    /// [card_root]: a .B01 among them is a session closing (D2).
    void oscarCardWritten(const std::string& card_root, const std::vector<std::string>& rels);
    /// "Read now" (D7), or SDD-081 D6's helper hello. False when no encrypted
    /// card has been found.
    bool requestOscarRead(const std::string& why = "Read now");
    /// SDD-083: an OSCAR source is paired: a helper remembered (SDD-081), or,
    /// outside a container, OSCAR's program, data folder and profile known
    /// (SDD-080).
    bool oscarSourcePaired() const;
    /// SDD-083: the paired source is the helper.
    bool oscarHelperPaired() const;
    /// SDD-083: an uploaded encrypted card at `card_root` (it holds
    /// P-SERIES/), read through the paired OSCAR on the reader's thread; the
    /// removed nights holding its sessions are restored first. Blocks
    /// until that read ends. nullopt, and nothing read, when none is paired.
    std::optional<oscar::OscarCardReader::ReadResult> readUploadedOscarCard(const std::string& card_root);
    /// SDD-081: the OSCAR helper, used for the read while one is remembered,
    /// and the folder its returned file is kept in for one pass. Before the
    /// first burst.
    void setOscarRemote(std::shared_ptr<oscar::IRemoteOscar> remote, std::string slice_dir) {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        oscar_remote_ = std::move(remote);
        oscar_slice_dir_ = std::move(slice_dir);
    }
    /// The Devices tile's OSCAR line; null when no encrypted card was found.
    Json::Value oscarStatus() const;
    /// The three Settings fields, after PUT /api/oscar saved them.
    void setOscarSettings(const oscar::Settings& s);
    /// Test-only: the reader as built for the encrypted card.
    std::shared_ptr<oscar::OscarCardReader> oscarReaderForTest() const {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        return oscar_reader_;
    }
    /// Test-only: the process OSCAR runs in (a fake OSCAR).
    void setOscarRunnerForTest(std::shared_ptr<oscar::IProcessRunner> r) {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        oscar_runner_ = std::move(r);
    }

private:
    mutable std::mutex ds2_mtx_;
    std::shared_ptr<Ds2BleReader> ds2_reader_;
    std::thread ds2_thread_;
    std::atomic<bool> ds2_import_due_{false};
    std::atomic<bool> ds2_night_ended_{false};
    mutable std::mutex ds2_src_mtx_;
    std::set<std::string> ds2_sources_heard_;   // sources that said a mask on/off this run
    std::string ds2_ended_by_;
    std::vector<std::function<void(const std::string&)>> ds2_night_listeners_;
    std::vector<std::function<void(const ds2time::Input&)>> ds2_daily_listeners_;
    std::unique_ptr<Ds2NightImport> ds2_import_;
    void initDs2Ble();
    /// On the worker: a night ended, so read now unless a mask is on
    /// (SDD-064 D5). No timer: nothing else starts a read but "Read now".
    void ds2OnNightEnded();
    /// D5a, on the worker: the owner's daily read, at the chosen time or at
    /// the first check after it once no mask is on. Checked every 30 s.
    void ds2DailyCheck(long long now);
    long long ds2_daily_checked_ = 0;
    std::atomic<long long> ds2_next_read_at_{0};
    /// Starts one read on ds2_thread_. False when one is running.
    bool startDs2Read(const char* why);
    void joinDs2Thread();
    /// Saves the nights the reads stored and publishes the newest. Worker only.
    Ds2NightImport::Result importDs2Nights();

    // SDD-085: the prisma reader holds its own link on its own thread; the
    // worker only asks it for the after-night read (D2).
    mutable std::mutex prisma_mtx_;
    std::shared_ptr<PrismaBleReader> prisma_reader_;
    std::atomic<bool> prisma_night_ended_{false};
    std::string prisma_ended_by_;   // under ds2_src_mtx_
    long long prisma_daily_checked_ = 0;
    std::atomic<long long> prisma_next_read_at_{0};
    /// SDD-085 section 8: summary-only nights to write into the night list.
    std::atomic<bool> prisma_import_due_{false};
    /// Parser SDD-015 W10: sleep days ("YYYY-MM-DD") whose Bluetooth night is
    /// to be written as card files (OSCAR) and sent to SleepHQ. Under prisma_mtx_.
    /// (serial, sleep day): "" for the machine this host pairs directly.
    std::set<std::pair<std::string, std::string>> prisma_tree_due_;
    void importPrismaNights();
    /// On the worker: the due nights written and exported; one still in
    /// therapy stays due.
    void writePrismaTrees();
    bool cardNightAnywhere(const std::string& serial, const std::string& sleep_day) const;
    void initPrismaBle();
    /// On the worker: another source said a night ended; read unless a mask is on.
    void prismaOnNightEnded();
    /// On the worker, every 30 s: the owner's daily read (ds2time::decide).
    void prismaDailyCheck(long long now);

    // Worker thread
    std::thread worker_thread_;
    std::atomic<bool> running_;
    std::mutex mutex_;

    /// SDD-005 sync-now. `cycle_in_flight_` brackets executeBurstCycle() so a
    /// request landing mid-cycle is REPORTED as such instead of silently
    /// starting a second one; `sync_now_requested_` is what cuts the
    /// inter-cycle sleep short. Both atomic: requestSyncNow() is called from
    /// the web thread, these are read and written by the worker.
    std::atomic<bool> cycle_in_flight_{false};
    std::atomic<bool> sync_now_requested_{false};
    std::atomic<bool> rederive_daily_summary_due_{false};   ///< requestDailySummaryRederive()

    // LLM summary
    std::unique_ptr<hms::LLMClient> llm_client_;
    bool llm_enabled_ = false;

    // Cached STR records for on-demand insights regeneration
    std::vector<STRDailyRecord> last_str_records_;
    /// The STR days as last written to the database (removed nights left
    /// out); empty until the first write since the start succeeds. The next
    /// read writes only the days that differ from these.
    std::optional<std::vector<STRDailyRecord>> str_days_saved_;
    std::function<std::string(const std::string&)> summary_fallback_;

    /// Whether the most recent STR attempt actually populated cpap_daily_summary.
    /// False means the dashboard is being fed by the session-derived fallback, so
    /// it has to be recomputed after sessions are saved — STR is attempted early
    /// in the cycle, before anything is parsed (issue #16).
    bool str_summary_ok_ = false;

    // Pending range summary requests (set by MQTT callback, executed by worker thread)
    std::atomic<int> pending_weekly_days_{0};   // >0 = generate weekly with N days
    std::atomic<int> pending_monthly_days_{0};  // >0 = generate monthly with N days

    // SDD-048: set by requestRepublish(), taken by the worker thread.
    std::atomic<bool> republish_requested_{false};

    // Connection recovery tracking
    int consecutive_failures_ = 0;
    static constexpr int MAX_FAILURES_BEFORE_RESET = 3;  // Log recovery after 3 consecutive failures
    bool recovery_logged_ = false;  // Prevent repeated recovery log messages

    /**
     * Worker thread main loop
     */
    void runLoop();

    /**
     * Execute single burst cycle
     *
     * @return true if cycle completed successfully
     */
    bool executeBurstCycle();

    /**
     * Download a single session file set
     *
     * @param session Session file set to download
     * @param local_base_dir Local base directory (/tmp/cpap_data)
     * @param on_checkpoint_stored Called after each BRP/PLD/SAD file lands, so
     *        the caller can parse and store the session as it grows on disk
     *        rather than after the last file. Sidecars (CSL/EVE) do not fire
     *        it: they are fetched first and carry nothing the parser can
     *        build a session from on their own.
     * @return true if at least required files downloaded
     */
    bool downloadSessionFiles(const SessionFileSet& session,
                             const std::string& local_base_dir,
                             const std::function<void()>& on_checkpoint_stored = {});

    /**
     * Archive downloaded files to permanent storage
     *
     * Copies files from /tmp/cpap_data/ to permanent DATALOG archive,
     * preserving original SD card structure.
     *
     * @param date_folder Date folder (YYYYMMDD format)
     * @param temp_base_dir Temporary download location (default: /tmp/cpap_data)
     * @param archive_base_dir Permanent archive location
     * @return true if files archived successfully
     */
    bool archiveSessionFiles(const std::string& date_folder,
                            const std::string& temp_base_dir,
                            const std::string& archive_base_dir);

    /**
     * Parse a session from what is on disk right now, and store it.
     *
     * Called after every checkpoint file the ezShare download loop lands, so
     * a first run against a card with many nights fills the dashboard file by
     * file as it walks the card rather than after the last folder. saveSession
     * is an upsert, so re-storing the same session as it grows is the same
     * thing a later burst does with a Range download. Records the session's
     * file set (cpap_session_files) alongside the row, and re-derives the
     * daily summary from sessions when the STR was not available this cycle,
     * for the same reason.
     *
     * @param session_dir    Directory holding this session's files
     * @param session        The discovered set: its start is the DB lookup key,
     *                       and its event window says which of the parsed
     *                       events are this stretch's (SDD-047)
     * @param parsed_sessions One entry per session, replaced on each re-parse,
     *                       so the caller can still publish the latest at the end
     * @return true if the session was parsed AND saved
     */
    bool parseAndStoreSession(const std::string& session_dir,
                              const SessionFileSet& session,
                              std::vector<CPAPSession>& parsed_sessions);

    /// SDD-096 D2: the worker's half of noteBridgeStep. Takes the steps noted
    /// so far and stores the sessions that own a written file, each parsed
    /// once however many steps named it. Worker thread only (the one thread
    /// that writes nights). Returns how many sessions it stored.
    int storeBridgeSteps();
    int storeBridgeFolder(const std::string& date_folder, const std::set<std::string>& written,
                          const std::set<std::string>& removed_nights);
    /// A step stored this session and its bridge has not said the mask is
    /// off since: its stream is still running, so an unchanged comparison is
    /// not its end. No clock in it: only the mask-off lets it go.
    bool heldOpenByItsSteps(const std::chrono::system_clock::time_point& session_start) const;
    /// The latest session in progress, to MQTT, with its night's metrics.
    void publishSessionInProgress(const CPAPSession& latest);

    /// Worker thread: the steps stored, then whether a bridge's mask-off asks
    /// for a walk of the card (it then also asks for the cycle).
    bool takeBridgeEvents();
    std::atomic<bool> bridge_ended_{false};
    /// Worker thread only: this cycle was asked for (a step, a mask off, a
    /// Sync now, the first one after a start), not started by the clock.
    bool walk_this_cycle_ = true;
    long cycles_run_ = 0;

    std::mutex bridge_steps_mu_;
    /// card root -> date folder -> the file names steps wrote there.
    std::map<std::string, std::map<std::string, std::set<std::string>>> bridge_steps_;
    /// Worker thread only: the sessions a step stored since their bridge last
    /// said the mask was off.
    /// Each with its night folder, so the mask-off closes it by itself.
    std::map<std::chrono::system_clock::time_point, std::string> held_open_;

    /**
     * SDD-037 D1: how old a local night must be before storing it also closes
     * it. Inside this window the checkpoint path still owns the night, because
     * a local folder can be a mounted card still being written.
     */
    static constexpr std::chrono::hours kLocalSettledAfter{24 * 5};

    /**
     * SDD-038 D2: how many never-imported folders one cycle takes on an ez
     * Share, where each costs a listing and its downloads on the card's WiFi.
     * A local source takes all of them: there the cost is a directory read.
     */
    static constexpr size_t kEzShareCatchUpPerCycle = 3;

    /**
     * SDD-040 D7: the directory to hand the parser for one night.
     *
     * The folder itself when it holds a single group, because the parser merges
     * a directory into one session and that merge is the night. A staged copy
     * of just this group's files when the folder split, because otherwise every
     * group parses the whole folder and the same night is stored once per
     * group.
     */
    std::string parseDirForNight(const SessionFileSet& session,
                                 const std::string& folder_dir,
                                 bool folder_has_one_group);

    /// SDD-040: is the local card root usable this cycle? Re-checked every
    /// burst (SDD-010), so a late mount or a corrected setting recovers without
    /// a restart.
    bool localSourceIsReady();

    /// SDD-040 D7: did discovery resolve [date_folder] to exactly one group?
    static bool folderHasOneGroup(const std::vector<SessionFileSet>& sessions,
                                  const std::string& date_folder);

    /**
     * SDD-038: the date folders on the card that this database has no night
     * for, oldest first, at most [cap] of them (0 means all).
     *
     * The burst asks discovery for nights AFTER the newest one stored, which is
     * right for a card that grows forward and blind to history that was already
     * there: a container rebuilt against an existing database imported exactly
     * one night and left thirteen on the card (#34), and a restart left 41 of
     * 61 folders unread (support 129). This is the question the anchor cannot
     * ask.
     *
     * Removed nights (SDD-029) are not missing, they were removed on purpose.
     * A folder that the previous cycle asked for and that still has no night is
     * remembered in history_tried_ and not asked for again (D4), so one junk
     * folder cannot be re-read on every burst forever.
     */
    std::set<std::string> historyCatchUpFolders(const std::vector<std::string>& card_folders,
                                                size_t cap);

    /// SDD-038 D4: folders asked for that yielded no night. In memory, as the
    /// SDD-028 ring scan state is: no migration, and a restart retries each of
    /// them once, which is what you want when a mount was the reason.
    std::set<std::string> history_tried_;
    /// What the last cycle asked for, so this one can see what came of it.
    std::set<std::string> history_requested_;
    /// A small computer (utils/RunLock.h, kOneHeavyJobAtATime) reads a card's
    /// backlog and writes a night's summary one after the other, never
    /// together: the cycle that takes backlog nights holds the summary's lock
    /// until it ends, and takes none while a summary holds it.
    bool one_heavy_job_ = kOneHeavyJobAtATime;
    std::string run_lock_path_;                 ///< "" until first used: the data folder's
    std::unique_ptr<RunLock> backlog_turn_;     ///< held for the rest of a backlog cycle

    /**
     * SDD-037 (ticket 129): close a local night that is older than
     * kLocalSettledAfter, with the end its own data carries. A no-op for every
     * other source, for a night inside the window, and for a session the parse
     * gave no end and no duration.
     */
    /**
     * SDD-043: close every night that is still open and older than
     * kLocalSettledAfter, at its stored start plus duration. The store-time close
     * above only sees a night once; a night first stored between two and five
     * days old was too young then and too old to be rediscovered, so it stayed
     * Live for good (ticket 129, after a restart re-imported 9/13 to 9/15).
     * A card's night needs it too: one the walk back imported is listed once
     * (SDD-054), so nothing else closes it. A span of 0 (a block whose BRPs
     * hold only the header) closes at its start (#163). Returns how many it
     * closed.
     */
    int closeSettledOpenNights(std::chrono::system_clock::time_point now);

    /// SDD-043: close one open session at start plus its STORED duration, the
    /// data's end rather than the clock's. Falls back to the clock only when no
    /// duration is stored, which is what the caller did before.
    bool closeOnStoredSpan(const std::chrono::system_clock::time_point& session_start);

    /**
     * SDD-099: announce every night the machine has ended. A night is over
     * when the STR's last mask-off is the stored end of its newest session
     * (utils/NightEnd.h), on the burst that sees it, with no quiet wait. A
     * night quiet for kNightQuiet with no such word is PARTIAL (H4): its hour
     * has passed and its exports may run, but it is not announced as
     * completed until an STR ends it. Every pending night is queued for
     * SleepHQ, which keeps its own quiet window (H6). Each night is recorded
     * before anything is published, so a restart never announces it twice;
     * only the newest publishes its outcome, because its figures are the
     * dashboard's "last night". Returns how many it announced as completed.
     */
    int announceQuietNights(std::chrono::system_clock::time_point now);

    /// One night over: marked announced, its Garmin SpO2 asked for (unless
    /// [garmin_asked]), landed, queued for SleepHQ, and with [with_outcome]
    /// its outcome published. False when the night has no session any more
    /// (SDD-029).
    bool announceNight(const std::string& date_folder, std::chrono::system_clock::time_point start,
                       std::chrono::system_clock::time_point now, bool with_outcome,
                       bool garmin_asked = false);

    /// SDD-099: per night, the growth at which its STR was last read again
    /// because the night's session had closed and the STR held did not end
    /// it. Once per growth, so a night is never re-read on a clock.
    std::map<std::string, long long> str_reread_growth_;

    /**
     * Issue #214: the AirSense 11 Bluetooth nights in progress that this
     * Summary pull says are over (utils/As11OpenNights.h), announced at once.
     * A pull that failed, or found the machine in therapy, ends none.
     * Returns how many it announced.
     */
    int endAs11Nights(const AirSense11Pull::Result& r, std::chrono::system_clock::time_point now);

    /// SDD-046 D4: a parsed STR that changed the newest announced night's
    /// record publishes that night again.
    void republishRevisedNight();

    /// #136: the card folders the night of [session_start] is stored under:
    /// the ledger rows whose str_day is its sleep day and the hour rows
    /// (cpap_night_quiet) whose newest session start is in that night, else
    /// the folder of the start's own date.
    std::vector<std::string> nightFoldersOf(std::chrono::system_clock::time_point session_start);
    /// A force_complete's close of the night (SDD-046): announced under each
    /// of its folders, and landed (SDD-013 D-701-3).
    void closeNightByHand(std::chrono::system_clock::time_point session_start);

    /// The cached STR record for the therapy day [session_start] belongs to,
    /// or null when the STR has none for it.
    const STRDailyRecord* strRecordForNight(
        const std::chrono::system_clock::time_point& session_start) const;
    /// The cached STR record of day [day] (YYYYMMDD), or null.
    const STRDailyRecord* strRecordOf(const std::string& day) const;

    /// Weekly/monthly LLM summaries, on their configured days.
    void runRangeSummariesIfDue();

    /// Set while announceQuietNights reads the STR, so the read does not
    /// republish the previous night on the way to announcing the next one.
    bool announcing_ = false;

    /**
     * Issue #57: session_active OFF / session_status completed at the
     * session's end when the night is streamed. A session whose files have
     * stopped (the burst's close) and whose mask a streaming source said off
     * (LiveState::streamSaidOff) is over: it is published on that burst, not
     * an hour later. The night's announcement (outcome, SleepHQ, summaries)
     * keeps its hour (SDD-046), and a mask back on grows the files, which
     * publishes in_progress / ON again. Once per session end, and never for
     * a session older than the last one said. True when it published.
     */
    bool publishStreamedSessionEnd(const std::chrono::system_clock::time_point& session_start);
    /// The session whose end publishStreamedSessionEnd last said; cleared
    /// when a session is published in progress again.
    std::optional<std::chrono::system_clock::time_point> session_end_said_;

public:
    /// Test-only seam for issue #57.
    bool publishStreamedSessionEndForTest(const std::chrono::system_clock::time_point& start) {
        return publishStreamedSessionEnd(start);
    }
    /// Test-only seam for the SDD-043 sweep.
    int closeSettledOpenNightsForTest(std::chrono::system_clock::time_point now) {
        return closeSettledOpenNights(now);
    }
    void setSourceForTest(const std::string& source) { cpap_source_ = source; }
    void setLocalDirForTest(const std::string& dir) { local_source_dir_ = dir; }
    /// Test-only seam for SDD-046.
    int announceQuietNightsForTest(std::chrono::system_clock::time_point now) {
        return announceQuietNights(now);
    }
    /// Test-only seam for issue #214.
    int endAs11NightsForTest(const AirSense11Pull::Result& r, std::chrono::system_clock::time_point now) {
        return endAs11Nights(r, now);
    }
    /// Test-only seam for SDD-053: a run that has already parsed an STR, so
    /// the first-run read does not stand in for the close's.
    void markStrReadForTest() { str_summary_ok_ = true; }
    /// SDD-099: the STR as if just read, so a test can give the machine's word.
    void setStrRecordsForTest(std::vector<STRDailyRecord> records) {
        last_str_records_ = std::move(records);
    }
    /// Test-only seam: the summary step as a cycle runs it, for the sessions
    /// the cycle stored.
    void processSessionSummaryForTest(const std::vector<std::chrono::system_clock::time_point>& stored = {}) {
        processSessionSummary(stored);
    }
    /// Test-only seams for SDD-054: the planner's clock (epoch seconds) and
    /// the machine clock it plans on.
    void setNowForTest(std::function<long long()> now) { now_for_test_ = std::move(now); }
    void setMachineClockForTest(const MachineClock& c) {
        machine_clock_ = c;
        machine_clock_loaded_ = true;
    }
    const MachineClock& machineClockForTest() const { return machine_clock_; }
    const std::map<std::string, FolderWatch>& folderWatchForTest() const { return folder_watch_; }
    const std::map<std::string, StoredListing>& storedListingsForTest() const { return stored_listings_; }
    std::map<std::string, StoredListing>& storedListingsMutableForTest() { return stored_listings_; }
    void repairKbOnlyArchiveForTest(const std::string& archive_root) { repairKbOnlyArchive(archive_root); }
private:

    // ── SDD-054: a folder is listed for a reason ───────────────────────────
    //
    // In memory: a restart lists everything recent once (D6), which rebuilds
    // all of it except the machine's clock, which is stored.
    std::function<long long()> now_for_test_;
    long long nowSeconds() const;
    /// Where the night's files are written while they grow: CPAP_TEMP_DIR, else
    /// <data dir>/work. Not the system temp directory, which a service manager
    /// may hand out empty on every start (systemd's PrivateTmp), so a restart
    /// lost every partial copy and the stamps recorded on them.
    static std::string workingDir();
    /// A whole file a full KB under the size the listing shows did not arrive.
    /// [listed_kb] <= 0 holds it to nothing. With [listed_bytes] (SDD-056
    /// D2 b, a source that lists exact sizes), any byte under it is short.
    static bool wholeFileIsShort(const std::string& path, int listed_kb,
                                 uint64_t listed_bytes = 0);
    /// Download a whole file beside [local_path] and move it into place only
    /// when it is not short of [listed_kb] (or [listed_bytes]); otherwise the
    /// copy held stays.
    bool fetchWholeFile(const std::string& folder, const std::string& name,
                        const std::string& local_path, int listed_kb,
                        uint64_t listed_bytes = 0);
    std::map<std::string, FolderWatch> folder_watch_;
    /// Each folder's stamps at its last listing, for learning the clock.
    std::map<std::string, std::map<std::string, long long>> folder_stamps_;
    /// The last DATALOG index (D1).
    std::vector<std::string> card_folders_;
    IndexState index_state_;
    SettingsState settings_state_;
    MachineClock machine_clock_;
    bool machine_clock_loaded_ = false;
    /// SDD-101 D2: a learned clock the machine's own stamps showed on enough
    /// nights is what machine_clocks reads this machine on when the owner has
    /// no setting. A weaker learning leaves what is there (the Summary's).
    void reportLearnedClock() const {
        if (const auto off = trustedLearnedOffset(machine_clock_)) machine_clocks::setReported(device_id_, off);
    }
    /// One way to survive an ez Share, D7: failed downloads in a row, and the
    /// files parked for an hour after three, keyed "folder/name".
    std::map<std::string, int> file_failures_;
    std::map<std::string, long long> file_parked_until_;
    /// Issue #191: the card stamp a stopped session's CSL or EVE was last
    /// fetched again for, by "<folder>/<name>". One fetch per stamp, so a copy
    /// that cannot be given the card's stamp does not keep its session open.
    std::map<std::string, std::time_t> sidecar_refetched_at_;
    /// D9: every folder listing taken, as stored in cpap_folder_listing.
    std::map<std::string, StoredListing> stored_listings_;
    bool stored_listings_loaded_ = false;
    /// D6: list everything recent once (set at start, on recovery, a swap, Sync now).
    bool relist_recent_ = true;
    /// D6: a listing or download failed since the last good burst.
    bool fault_streak_ = false;
    /// The tonight whose first growth has been seen (D5's therapy start).
    std::string therapy_night_;
    /// SDD-005 Sync now, as one of D6's reasons.
    bool sync_now_taken_ = false;
    /// D7: the no-DATALOG notice is printed once per index.
    bool no_datalog_logged_ = false;
    /// D5: "folder/stem" of every file fetched on this burst; a .crc of the
    /// same stem waits for a later burst. Cleared when a burst starts.
    std::set<std::string> fetched_this_burst_;
    /// Checkpoints the last downloadSessionFiles didn't get. They stay out of
    /// checkpoint_files: a size saved for a file we don't hold reads as
    /// unchanged from then on, and nothing asks for it again.
    std::set<std::string> checkpoints_missed_;
    /// D5: a residue .crc left for the next burst, fetched then from the
    /// listing that found it, without listing its directory again.
    struct PendingResidue {
        std::string card_path;    ///< backslash path on the card
        std::string local_path;   ///< where it lands in the archive
        std::time_t card_stamp{0};
    };
    std::vector<PendingResidue> pending_residue_;
    /// D5: fetch the .crc files the last residue walk left for this burst.
    void fetchPendingResidue();

    /// Issue #164: the one-time pass over done folders of a KB-only listing,
    /// a few folders per burst; see utils/KbRepairStore.h.
    void repairKbOnlyArchive(const std::string& archive_root);
    std::function<bool(const std::string&)> reparse_night_;
    std::map<std::string, std::string> kb_repair_;   ///< folder -> state, as stored
    bool kb_repair_loaded_ = false;
    static constexpr int kKbRepairFoldersPerBurst = 2;

    /// Mark every recent folder (and the newest stored nights) for one listing.
    void markRecentForRelist(long long now, long long offset,
                             const std::set<std::string>& also);
    /// D5: list SETTINGS\ and fetch what changed into the archive.
    void captureSettings(const std::string& archive_root, long long now);
    /// D9: is this file of this folder done on record (never fetched again)?
    bool fileDoneOnRecord(const std::string& folder, const std::string& name) const;

public:
    /// The card source's reachability as the bursts found it: what the MQTT
    /// card_* topics carry, for the Devices page. last_attempt 0:
    /// nothing tried yet since this start.
    struct CardFacts {
        long long   last_attempt = 0;
        bool        answering = false;
        long long   last_answered = 0;
        std::string health;
        int         consecutive_failures = 0;
    };
    CardFacts cardFacts() const;

    /// The AirSense 11 summary pulls: the last one asked, the newest day it
    /// brought, why nothing was written when nothing was. summary_at 0: none
    /// since this start.
    struct As11Facts {
        long long   summary_at = 0;
        std::string summary_day;
        int         days_written = 0;
        std::string error;
        bool        pull_due = false;   // a pull out of turn asked and not run yet
    };
    As11Facts as11Facts() const;
    /// Pull the machine's summary now, on the worker, out of turn. False when
    /// no pull is set up (no machine read over Bluetooth or a bridge).
    bool requestAs11Pull();

    /**
     * Issue #212: recover [night] ("YYYYMMDD") from the machine's stored
     * pages again. Only in Bluetooth mode, and only for a Bluetooth night
     * still partial. Its done marker goes and a Summary read is asked for;
     * if the machine is out of reach, the next read that reaches it does it.
     * 202 asked, 400 not a night, 404 not a partial Bluetooth night, 409 not
     * in Bluetooth mode.
     */
    int requestAs11Recover(const std::string& night);
private:
    void noteAs11Pull(const AirSense11Pull::Result& r);
    /// A Summary read's outcome noted, the minutes it recovered imported, and
    /// then the nights it ends (issues #212, #214).
    void afterAs11Pull(const AirSense11Pull::Result& r);
    /// Issue #212: a person's "Recover from the machine" lands on the next pull.
    void applyAs11ReachBack();
    std::mutex  as11_recover_mtx_;
    std::string as11_reach_back_;   ///< "YYYY-MM-DD" the next pull reaches back to, "" none
    mutable std::mutex facts_mtx_;
    CardFacts card_facts_;
    As11Facts as11_facts_;

    /// One way to survive an ez Share, D9: the card's health to Home Assistant,
    /// on a change and every 15 minutes.
    void reportCardHealth(long long now, bool answering);
    long long card_last_answered_ = 0;
    long long card_watch_started_ = 0;
    std::string card_health_said_;
    long long card_health_said_at_ = 0;

    void closeIfSettledLocalNight(const std::chrono::system_clock::time_point& session_start,
                                  const std::vector<CPAPSession>& parsed_sessions);

    /**
     * SDD-002: download the non-EDF / non-junk residue (the per-night .crc and any
     * brand-agnostic metadata) for a DATALOG date folder into the temp dir, so
     * archiveSessionFiles() copies it into the OSCAR layout. EDFs are pulled by
     * downloadSessionFiles(); this captures only what that path skips.
     */
    /// SDD-054: from the burst's own listing of the folder, never a second
    /// listing, and only a file that is new or changed (size or stamp).
    void downloadDatalogResidue(const std::string& date_folder,
                                const std::string& local_dir,
                                const std::vector<EzShareFileEntry>& files);

    /**
     * SDD-002: recursive sweep of the card root + every non-DATALOG directory
     * (Identification.*, SETTINGS/, JOURNAL, unknown vendor layouts), writing each
     * non-junk file straight into the OSCAR archive root. Backup-only (never parsed).
     * ezShare only — transports without listDir()/downloadByPath() no-op here.
     *
     * SDD-054: [start_dir] "" walks the whole card (with the daily index and on
     * a swap); "SETTINGS" walks only that directory (D5). Returns the names the
     * start directory listed, or nullopt when its listing failed.
     */
    std::optional<std::vector<std::string>> captureCardResidue(const std::string& archive_root,
                                                               const std::string& start_dir = "");

    /**
     * SDD-008: fold this burst's view of the card into the per-folder ledger.
     *
     * One observation per date folder (file count, total KB, whether every listed
     * file is stored locally), fed through advanceFolder and persisted. Acts on
     * the close edge: arms the STR and sidecar debts, and refetches the sidecars.
     *
     * Called with whatever the burst listed, so a folder the card did not report
     * this cycle simply does not advance. That is the honest answer, and it is
     * why there are no grace windows here.
     */
    void updateFolderLedgers(const std::vector<SessionFileSet>& sessions,
                             const std::string& local_base_dir);

    /**
     * SDD-008: re-download a folder's EVE and CSL files in full.
     *
     * MUST fetch from offset 0. Not an optimization gap: ezShare listings are
     * KB-rounded, so nothing can prove where the file really ends, and a ranged
     * request at or past the card's real EOF HANGS the ezShare. The regular
     * download path already does this (downloadFile, not the range-append
     * smartDownload); this exists because the close path never re-downloads at
     * all, which is how sub-KB sidecar growth was being lost.
     *
     * A sidecar whose local copy already carries the card's current stamp is
     * NOT refetched. The close pass runs on the same folder every burst until
     * the ledger retires it, so without that test it re-pulls every CSL and
     * EVE of the night, forever, for files the card has finished writing.
     *
     * @return true when every sidecar that needed refetching was refetched.
     */
    bool refetchSidecars(const std::vector<const SessionFileSet*>& sets,
                         const std::string& local_base_dir);

    /**
     * SDD-008: is this night short of its STR?
     *
     * DERIVED, never stored. The folder is the local calendar date the session
     * started; its ledger row says whether the transfer settled and whether the
     * machine's own daily record ever arrived. A stored flag would be a second
     * source of truth that goes stale every time a night recovers.
     *
     * Returns false when there is no ledger row at all, which is the honest
     * answer for the local-directory and Prisma sources: their files are on a
     * filesystem, so there is no transfer that can stall.
     */
    bool isNightPartial(const std::chrono::system_clock::time_point& session_start) const;

    /**
     * SDD-008: publish a finished night's outcome.
     *
     * Full metrics plus the LLM summary when the transfer actually finished;
     * ONLY the partial fact when it did not. Suppression is the point: a
     * truncated night's AHI and usage hours are WRONG rather than uncertain,
     * MQTT values are retained so Home Assistant keeps them in history, and a
     * stored LLM summary narrates a night that did not happen that way. Both
     * are hard to retract, which is why the decision lives in one place instead
     * of being repeated at each publish site.
     *
     * @return true when the full metrics were published, false when the night
     *         was partial and only the fact was. Callers use this to gate
     *         follow-on aggregates, which must not be recomputed off a night
     *         whose usage hours are known to be short.
     */
    bool publishNightOutcome(const std::chrono::system_clock::time_point& session_start,
                             bool with_summary = true);

    /**
     * SDD-048: what requestRepublish() asks for. The STR first (its daily
     * sensors, the machine family, the mode), then the newest announced night
     * through publishNightOutcome, with no LLM call (D1). A history from
     * before SDD-046 has no announced night, so it falls back to the newest
     * stored session.
     */
    void republishNewestNight();

    /// Runs republishNewestNight() once if requestRepublish() was called.
    void runRequestedRepublish();

    /**
     * SDD-008: clear the STR debt for every folder whose day now has a parsed
     * STR record. Called after processSTRFile, so the debt clears ON RECOVERY
     * and never on a timer: a dead card is not hammered, and "not here yet"
     * stays distinguishable from "never coming".
     */
    void clearStrDebtForParsedDays(const std::vector<std::string>& record_dates);

    /**
     * Process manufacturer-specific summary data on session completion.
     * ResMed: download + parse STR.edf, save to DB, publish to MQTT.
     * Lowenstein: parse statistics_year.bin (future).
     * Non-fatal: failure does not affect the session cycle.
     *
     * [stored]: the starts of the sessions the caller stored or changed and
     * whose nights were not re-derived where they were saved. Where there is
     * no STR to read, only those nights' daily rows are re-derived: never
     * the whole history, which Settings asks for.
     */
    void processSessionSummary(const std::vector<std::chrono::system_clock::time_point>& stored = {});

    /**
     * @return true only if STR.edf was found, parsed, and its daily records were
     *         written to cpap_daily_summary. False on every other path (card
     *         unreachable, no STR on the card, unparseable, zero therapy days).
     *         The caller uses this to decide whether the dashboard still needs a
     *         summary derived from the sessions themselves — see issue #16.
     */
    /// pulled: an STR.edf already pulled from a network card (SDD-093 D3),
    /// read instead of downloading it again; empty: fetched as always.
    bool processSTRFile(const std::string& pulled = std::string());

    /**
     * Generate LLM summary of session metrics and publish to MQTT.
     * Non-fatal: failure does not affect the session cycle.
     *
     * @param metrics Aggregated session metrics
     * @param str_record Optional STR daily record for additional context
     * @param sleep_day  The night this summary is FOR, "YYYY-MM-DD". Empty
     *        means "the night that just ended", which is the automatic
     *        end-of-night case and keeps the now()-12h fallback.
     *
     * The parameter exists because the row used to be stamped with now()-12h
     * unconditionally, so generating a summary for 2026-08-12 on the 13th
     * wrote range_start=range_end=2026-08-13 and the night's own summary was
     * filed under the wrong day. Issue 24.
     */
    void generateAndPublishSummary(const SessionMetrics& metrics,
                                   const STRDailyRecord* str_record = nullptr,
                                   const std::string& sleep_day = "");

    /**
     * Build metrics string from session data for LLM prompt substitution.
     * sleep_day ("YYYY-MM-DD") is the night it describes, for the O2 Ring
     * lookup; empty means the night that just ended (now - 12 h).
     */
    std::string buildMetricsString(const SessionMetrics& metrics,
                                   const STRDailyRecord* str_record = nullptr,
                                   const std::string& sleep_day = "") const;

    /**
     * Generate and publish a weekly or monthly LLM summary.
     *
     * Queries the DB for per-night metrics over the date range, formats them
     * into a multi-night report, sends to the LLM, and publishes to MQTT.
     * Called automatically on Sundays (weekly) and 1st of month (monthly),
     * or on-demand via MQTT command.
     *
     * @param period WEEKLY (7 days) or MONTHLY (30 days)
     * @param days_override Override the default range (0 = use default for period)
     */
    void generateRangeSummary(SummaryPeriod period, int days_override = 0);

    /**
     * Build a multi-night metrics string for the LLM (weekly/monthly).
     * Lists each night with key metrics, then appends period averages.
     */
    std::string buildRangeMetricsString(const std::vector<SessionMetrics>& nights,
                                        SummaryPeriod period,
                                        std::vector<NightFacts> str_only = {}) const;   // SDD-106 D4

    /**
     * Load prompt template from file.
     *
     * @param filepath Path to prompt template file
     * @return Prompt template string, or empty on failure
     */
    static std::string loadPromptFile(const std::string& filepath);

    // ── Hot-reload ──────────────────────────────────────────────────────
    AppConfig* app_config_ = nullptr;
    std::string config_path_;   // #108; empty: <data dir>/config.json
    std::atomic<bool> config_dirty_{false};
    /// steady_clock ticks of the last cycle that stored session data; 0 = none yet.
    std::atomic<std::chrono::steady_clock::rep> last_data_at_{0};

    struct ConfigSnapshot {
        std::string source, ezshare_url, flashair_url, local_dir, archive_dir;
        std::string db_type, db_host, db_name, db_user, db_password, sqlite_path;
        int db_port = 0;
        bool mqtt_enabled = false;
        std::string mqtt_broker, mqtt_user, mqtt_password, mqtt_client_id;
        int mqtt_port = 1883;
        bool llm_enabled = false;
        std::string llm_provider, llm_endpoint, llm_model, llm_api_key;
        std::string device_id, device_name;
        int burst_interval = 0;
        std::string o2ring_source{"auto"};
        bool o2ring_enabled = false;
        std::string o2ring_mode, o2ring_mule_url;
        bool o2ring_set_clock = true;
        bool airsense11_enabled = false;
        std::string airsense11_mule_url;
        int airsense11_pull_hours = 6;
        bool airsense11_ble_enabled = false;
        std::string airsense11_ble_address;
        bool airsense11_ble_capture = false;   // SDD-071, applied live
        bool airsense11_strict_stream_gaps = false;   // PR #106, applied live
        bool airsense11_ble_live_stats = false;   // applied live
        bool ds2_ble_enabled = false;
        std::string ds2_ble_address;
        bool prisma_ble_enabled = false;   // SDD-085
        std::string prisma_ble_address;
    };
    ConfigSnapshot last_config_;

    /// Check dirty flag and reinitialize changed clients
    void reloadConfig();
    /// Copy live AppConfig into snapshot
    void snapshotConfig(ConfigSnapshot& snap);
    /// (Re)create MQTT subscriptions for commands
    void setupMqttSubscriptions();

    /// Subsystem init helpers — called from initialize()
    void initDataSource();
    void initDatabase();
    void initMqtt();
    void initDataPublisher();
    void initLlm();
    void initO2Ring();
    /// SDD-107: the O2 ring settings as applied, and the source they resolve
    /// to, rebuilt when the source changes (or when `force`, for a changed
    /// setting such as the clock). Burst thread.
    void applyO2Ring(const O2Settings& cfg, bool force);
    void refreshO2Ring(bool force);                       // resolves, rebuilds on a change
    O2RingSource resolveO2Ring(const std::vector<MuleUnitFacts>& mules) const;
    void buildO2Ring(const O2RingSource& src);
    std::vector<MuleUnitFacts> muleUnits() const;
    /// SDD-107 D5: a ring file was stored: the night a Mule & Miner streamed
    /// takes the recording in its SA2.
    void onRingStored(const std::string& night);
    void initAirSense11();
    /// SDD-071: the capture setting onto the running Bluetooth client.
    void applyAirSense11Capture(bool on);
    /// The live-figures option switched: the sensors are announced to Home
    /// Assistant (so they exist before a night streams), or taken away.
    void applyAs11LiveStats(bool on);
    /// Announces the sensors once (a broker that is away: tried again at
    /// most once a minute); true when they are announced.
    bool announceAs11LiveStats();
    /// Home Assistant came online: the live sensors are said again when the
    /// option is on, as DataPublisherService says its own.
    void as11LiveStatsHomeAssistantOnline();

    /// SDD-050: hand the publisher what the card's identification file says
    /// the machine is. The card root is the local folder when the card is
    /// read in place, else the archive, where the residue sweep lands the
    /// file. Called at start, after a residue sweep, and after the publisher
    /// is rebuilt.
    void refreshCardIdentity();

    /// #94 follow-up: the Home Assistant device name the supply and cleaning
    /// publishers announce, the same as the data publisher's.
    std::string haDeviceName() const;
};

} // namespace hms_cpap
