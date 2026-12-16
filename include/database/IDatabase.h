#pragma once

#include "parsers/CpapdashBridge.h"
#include "services/SyncFolderState.h"
#include <json/json.h>
#include <chrono>
#include <map>
#include <memory>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap {

/// Database backend type
enum class DbType { SQLITE, MYSQL, POSTGRESQL };

/**
 * IDatabase - Pure virtual interface for CPAP database operations.
 *
 * Extracted from DatabaseService's public API so that alternative backends
 * (SQLite, MySQL) can be swapped in without touching business logic.
 * All types are standard C++ -- no pqxx headers required.
 */
class IDatabase {
public:
    virtual ~IDatabase() = default;

    /// Which backend is behind this interface
    virtual DbType dbType() const = 0;

    // -- Connection management ------------------------------------------------

    virtual bool connect() = 0;
    virtual void disconnect() = 0;
    virtual bool isConnected() const = 0;

    // -- Session CRUD ---------------------------------------------------------

    virtual bool saveSession(const CPAPSession& session) = 0;

    virtual bool sessionExists(const std::string& device_id,
                               const std::chrono::system_clock::time_point& session_start) = 0;

    virtual std::optional<std::chrono::system_clock::time_point>
        getLastSessionStart(const std::string& device_id) = 0;

    /// The start of the Nth most recent stored session (n=1 is the latest, and
    /// is equivalent to getLastSessionStart). Empty when fewer than n exist.
    ///
    /// WHY THIS EXISTS. Re-observation used to be anchored entirely on the wall
    /// clock: a session was re-checked only if it was today's, or started within
    /// the last 48 hours. On a card that stops being written to, or an archive
    /// copied once from an old SD card, nothing satisfies either test, so no
    /// folder is ever observed a SECOND time. Settling needs two observations of
    /// the same signature, so those nights sit at Live forever and never resolve
    /// to Complete or Partial.
    ///
    /// Anchoring on what is PERSISTED rather than on the current date is how
    /// hms-cpapdash keeps its dashboard populated no matter how stale the data
    /// is (QueryService.cc: `ORDER BY s.date DESC LIMIT 1`, no time window
    /// anywhere). Same idea here: the two most recent stored sessions are always
    /// re-checked, so a night can always take its second observation.
    ///
    /// Not pure: a backend that has no need for it inherits an empty answer,
    /// which simply means "no retention anchor" and restores the old behaviour.
    virtual std::optional<std::chrono::system_clock::time_point>
        getNthLatestSessionStart(const std::string& /*device_id*/, int /*n*/) {
        return std::nullopt;
    }

    virtual std::optional<std::chrono::system_clock::time_point>
        getSessionStartForSleepDay(const std::string& device_id,
                                   const std::string& sleep_day,
                                   bool open_only = false) = 0;

    virtual std::optional<SessionMetrics> getSessionMetrics(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) = 0;

    virtual bool markSessionCompleted(const std::string& device_id,
                                      const std::chrono::system_clock::time_point& session_start) = 0;

    /// SDD-037 D2: close a session with the end the DATA knows, not the clock.
    /// markSessionCompleted() stamps now(), which is the right answer for a live
    /// night (the moment its files stopped growing IS the estimate of mask-off)
    /// and a meaningless one for an import, where every night closed in one pass
    /// gets the timestamp of the pass (ticket 129). Every path that parses a
    /// FINISHED night passes `session_start + duration` here instead.
    ///
    /// Not a defaulted argument on the above: the mocks in the suite override
    /// the two-argument form, and a backend that has not overridden this still
    /// behaves as it did.
    virtual bool markSessionCompletedAt(const std::string& device_id,
                                        const std::chrono::system_clock::time_point& session_start,
                                        const std::chrono::system_clock::time_point& session_end) {
        (void)session_end;
        return markSessionCompleted(device_id, session_start);
    }

    virtual bool reopenSession(const std::string& device_id,
                               const std::chrono::system_clock::time_point& session_start) = 0;

    /// The card sessions stored from DATALOG/[date_folder] whose night (start
    /// minus 12 h) is the folder's (issue #126: never the night before, whose
    /// row a pre-7.3.1 collector filed under this folder's path).
    virtual int deleteSessionsByDateFolder(const std::string& device_id,
                                           const std::string& date_folder) = 0;

    // -- Re-importing a night --------------------------------------------------
    //
    // A reparse, a backfill and the --reparse CLI delete the sessions stored
    // from a date folder and save the folder parsed again. Done as separate
    // transactions, a process killed between the delete and the last save
    // (docker stop sends SIGKILL after 10 s) left neither the old night nor
    // the new one until the card was read again. replaceNight() is the
    // delete and every save of the night in ONE transaction: a kill or a
    // failure at any point leaves the old night, a commit the new one.

    /// One session of the night being written: the parse, the start the
    /// caller keys it by, and what every import path records after the save.
    struct NightSessionWrite {
        CPAPSession session;
        std::chrono::system_clock::time_point start;
        std::vector<SessionFileRef> files;             ///< SDD-014
        std::map<std::string, int> checkpoint_sizes;   ///< SDD-077 D3
    };

    struct NightReplaceResult {
        bool ok = false;   ///< committed; false leaves the old night as it was
        int deleted = 0;   ///< sessions of the old night
        int saved = 0;     ///< sessions of the new one
    };

    /// Delete the sessions stored from [date_folder] (deleteSessionsByDateFolder)
    /// and, for each of [sessions] in order: saveSession, close it at the end
    /// its data carries (closeWithDataEnd, SDD-037 D2), replaceSessionFiles and
    /// updateCheckpointFileSizes. All of it commits together or not at all; a
    /// save that fails rolls the whole night back.
    ///
    /// The engines override it with one transaction. This default runs the
    /// same steps one call at a time, NOT atomically, so a test double that
    /// mocks the steps still sees them.
    virtual NightReplaceResult replaceNight(const std::string& device_id,
                                            const std::string& date_folder,
                                            const std::vector<NightSessionWrite>& sessions);

    // -- SDD-029: removing a night -------------------------------------------
    //
    // A night is `strDayForSessionStart(session_start)` (YYYYMMDD, the start
    // shifted back 12 h), the rule the sessions list and the folder ledger use.
    // Removing one deletes every row of it AND records it in
    // cpap_removed_nights, which every path that re-reads the card consults:
    // without the record the STR history the local burst re-writes every cycle
    // would put the day back within one burst (#31).
    //
    // Not pure: a backend or a test double without them removes nothing and
    // reports no removed nights, i.e. the behaviour before SDD-029.

    /// What one removal deleted, per table.
    struct RemoveNightResult {
        bool ok = false;
        int  sessions = 0;     ///< cpap_sessions (their children cascade)
        int  daily = 0;        ///< cpap_daily_summary
        int  oximetry = 0;     ///< oximetry_sessions (their samples cascade)
        int  ledger = 0;       ///< cpap_sync_folders
        int  summaries = 0;    ///< single-day cpap_summaries
        int  prisma_cursors = 0;   ///< cpap_prisma_cursors (SDD-086 D4)
    };

    /// Remove [night] (YYYYMMDD) for [device_id], one transaction.
    virtual RemoveNightResult removeNight(const std::string& /*device_id*/,
                                          const std::string& /*night*/) {
        return {};
    }

    /// Every removed night of [device_id], YYYYMMDD.
    virtual std::vector<std::string> removedNights(const std::string& /*device_id*/) {
        return {};
    }

    /// Clear the record, so re-ingest may bring the night back (Reparse, D3).
    virtual bool restoreNight(const std::string& /*device_id*/,
                              const std::string& /*night*/) {
        return false;
    }

    // -- The session key on an old database (SDD-034) --------------------------
    //
    // Every backend declares UNIQUE (device_id, session_start) on cpap_sessions
    // today, and saveSession's upsert needs it: without it a growing night is
    // INSERTED again every burst instead of being updated. A table created
    // before the declaration has no such key and nothing adds one. This release
    // only reports it; the repair follows.

    /// What one look at cpap_sessions found.
    struct SessionKeyReport {
        bool key_present = true;   ///< a unique index over (device_id, session_start)
        int  duplicate_groups = 0; ///< starts stored more than once
        int  duplicate_rows = 0;   ///< rows in those groups
    };

    /// Read-only. The default says the key is there, so a backend or a test
    /// double without the check reports nothing to repair.
    virtual SessionKeyReport inspectSessionKey() { return {}; }

    /// What the repair did.
    struct SessionKeyRepair {
        bool ok = false;           ///< it ran and finished
        bool key_added = false;    ///< the unique index is there now
        int  groups = 0;           ///< starts that held more than one row
        int  rows_deleted = 0;     ///< the shorter copies, and their own rows
    };

    /// Collapse duplicate sessions and add the key (SDD-034). The row kept per
    /// (device_id, session_start) is the longest `duration_seconds`, ties
    /// broken by the largest id: a session row only ever grows, so that is the
    /// most complete copy of the night. The rows hanging off the others go
    /// with them; every one is derived from card files still on disk, so a
    /// Reparse rebuilds any of it. A no-op when the key is already there.
    virtual SessionKeyRepair repairSessionKey() { return {}; }

    /// SDD-051: every table that files rows under a device id. Child tables
    /// (session files, events, breaths, vitals, metrics) follow by session id
    /// and are not in it. The agent's tables, on PostgreSQL only, are moved by
    /// that backend when they exist.
    static constexpr const char* kDeviceIdTables[] = {
        "cpap_sessions", "cpap_daily_summary", "cpap_summaries", "cpap_reports",
        "cpap_devices", "cpap_removed_nights", "oximetry_sessions",
    };

    /// SDD-051: re-file every row under [from] as [to], all tables in one
    /// transaction, so a failure leaves nothing half moved. Returns the
    /// cpap_sessions rows moved (0 when there were none, as on a second run),
    /// or -1 when it failed and nothing moved. The default refuses, so a test
    /// double or a backend without it never pretends to have moved anything.
    virtual int moveDeviceId(const std::string& /*from*/, const std::string& /*to*/) { return -1; }

    // -- Session file set (SDD-014) -------------------------------------------

    /// Replace the recorded file set for one session. Delete-then-insert, so a
    /// reparse does not double the rows. An empty vector clears the set.
    ///
    /// This is the record of which files make up a night. The
    /// `cpap_sessions.*_file_path` columns hold only the first of each kind and
    /// cannot describe the several mask-on blocks a real night is made of.
    virtual bool replaceSessionFiles(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start,
        const std::vector<SessionFileRef>& files) = 0;

    /// Every recorded file for a date folder, across all of its sessions.
    /// Keyed by the same `%DATALOG/<folder>/%` convention
    /// deleteSessionsByDateFolder uses, because that is how a night is addressed
    /// everywhere else in this interface.
    virtual std::vector<SessionFileRef> getSessionFilesForDateFolder(
        const std::string& device_id,
        const std::string& date_folder) = 0;

    // -- Force-complete -------------------------------------------------------

    virtual bool isForceCompleted(const std::string& device_id,
                                  const std::chrono::system_clock::time_point& session_start) = 0;

    virtual bool setForceCompleted(const std::string& device_id,
                                   const std::chrono::system_clock::time_point& session_start) = 0;

    // -- Checkpoint file sizes ------------------------------------------------

    virtual std::map<std::string, int> getCheckpointFileSizes(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) = 0;

    virtual bool updateCheckpointFileSizes(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start,
        const std::map<std::string, int>& file_sizes) = 0;

    // -- Checkpoint files by date folder (flat map across sessions in folder) -

    virtual std::map<std::string, int> getCheckpointFilesByFolder(
        const std::string& device_id,
        const std::string& date_folder) = 0;

    // -- Device ---------------------------------------------------------------

    virtual bool updateDeviceLastSeen(const std::string& device_id) = 0;

    // -- STR daily records ----------------------------------------------------

    virtual bool saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) = 0;

    virtual std::optional<std::string> getLastSTRDate(const std::string& device_id) = 0;

    /// Lowenstein has no STR.edf, so cpap_daily_summary is otherwise never populated
    /// for that source. Re-aggregates cpap_sessions + cpap_session_metrics into
    /// cpap_daily_summary for this device, grouped by sleep day (session_start - 12h).
    /// Idempotent upsert over the full history — cheap and self-healing, same
    /// philosophy as saveSTRDailyRecords.
    virtual bool aggregateDailySummaryFromSessions(const std::string& device_id) = 0;

    /// The same, for the one night (session_start - 12h) that session_start is
    /// in. A session is saved after every file a burst downloads, so that save
    /// must not cost the whole history. SQLite, MySQL and PostgreSQL each
    /// narrow it to that night; this default is only what a database that
    /// does not override it gets.
    virtual bool aggregateDailySummaryForNight(
        const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
        (void)session_start;
        return aggregateDailySummaryFromSessions(device_id);
    }

    /// The nights the given session starts are in, each once. What a path
    /// that stored or changed sessions calls with exactly those sessions:
    /// nothing automatic re-derives the whole history, a person asks for that.
    bool aggregateDailySummaryForNights(
        const std::string& device_id,
        const std::vector<std::chrono::system_clock::time_point>& session_starts) {
        std::set<long long> done;
        bool ok = true;
        for (const auto& start : session_starts) {
            // A start is the machine's wall clock held as a label, so its
            // night (start - 12 h) is plain arithmetic on its seconds.
            const long long s =
                std::chrono::duration_cast<std::chrono::seconds>(start.time_since_epoch()).count() - 43200;
            const long long night = s >= 0 ? s / 86400 : -((-s + 86399) / 86400);
            if (!done.insert(night).second) continue;
            ok = aggregateDailySummaryForNight(device_id, start) && ok;
        }
        return ok;
    }

    // -- Nightly / range metrics ----------------------------------------------

    virtual std::optional<SessionMetrics> getNightlyMetrics(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) = 0;

    virtual std::vector<SessionMetrics> getMetricsForDateRange(
        const std::string& device_id, int days_back) = 0;

    // -- Summaries ------------------------------------------------------------

    /// SDD-013: [source] says what wrote the text. "llm" is the configured
    /// LLM endpoint (and every row stored before the column existed); "local"
    /// is the built-in local sleep model's nightly job.
    virtual bool saveSummary(const std::string& device_id,
                             const std::string& period,
                             const std::string& range_start,
                             const std::string& range_end,
                             int nights_count,
                             double avg_ahi,
                             double avg_usage_hours,
                             double compliance_pct,
                             const std::string& summary_text,
                             const std::string& source = "llm") = 0;

    // -- Oximetry (O2 Ring) ---------------------------------------------------

    /**
     * Save a parsed oximetry session (header + samples) to the database.
     * @param device_id  e.g. "o2ring"
     * @param session    Parsed OximetrySession from VLDParser
     *
     * Saving a real ring file (any filename but live_*) also removes the live
     * session(s) of the same device and sleep day, in the same transaction:
     * the file is the night from then on, so the live stand-in must not be
     * charted or exported beside it.
     */
    virtual bool saveOximetrySession(const std::string& device_id,
                                     const cpapdash::parser::OximetrySession& session) = 0;

    /// SDD-078 D3: where a recording came from. `source` is "o2ring",
    /// "garmin", "upload" (and room for more); `device_name` names the device
    /// ("Garmin Fenix 7X"), empty when not known.
    struct OximetryOrigin {
        std::string source{"o2ring"};
        std::string device_name;
    };

    /// saveOximetrySession, with the recording's origin stored beside it. The
    /// two-argument save stores {"o2ring", ""}. Only a ring's own recording
    /// (source "o2ring" or "upload") supersedes the night's live ring session:
    /// a Garmin night is not the ring's file. The default here ignores the
    /// origin, for the suite's fakes; every backend overrides it.
    virtual bool saveOximetrySessionFrom(const std::string& device_id,
                                         const cpapdash::parser::OximetrySession& session,
                                         const OximetryOrigin& origin) {
        (void)origin;
        return saveOximetrySession(device_id, session);
    }

    /**
     * Check if an oximetry session (by filename) already exists.
     */
    virtual bool oximetrySessionExists(const std::string& device_id,
                                       const std::string& filename) = 0;

    /**
     * Append a live oximetry sample (from burst poll). Source='live'.
     *
     * [wall_clock] is when it was read, on the ring's clock as every other
     * intake stores it (machine_clocks::nowWall in utils/MachineClocks.h),
     * never the database's NOW(). The sample collects in live_<date>.vld, dated
     * from the same clock, created on its first sample.
     *
     * Superseded when the ring's own file for that night is saved:
     * saveOximetrySession removes the night's live session, and the readers
     * skip one that remains (sql::oxiNotSuperseded).
     */
    virtual bool saveLiveOximetrySample(const std::string& device_id,
                                         std::chrono::system_clock::time_point wall_clock,
                                         int spo2, int hr, int motion) = 0;

    struct OxiSummary {
        double avg_spo2 = 0, min_spo2 = 0, spo2_baseline = 0;
        double odi_3pct = 0, time_below_90 = 0, time_below_88 = 0;
        double avg_hr = 0;
        int min_hr = 0, max_hr = 0;
        int valid_samples = 0, duration_seconds = 0;
        int desat_count = 0;   // the stored 3 % desaturation count (oximetry_sessions.desat_count)
        bool found = false;
        /// SDD-098: the night's row is a watch's spot readings, not an
        /// oximeter recording. Its desaturation figures (odi_3pct,
        /// desat_count, time_below_90/88, spo2_baseline) do not exist: they
        /// read 0 here and no reader may show or send them. A night that has
        /// any recording is summarised from the recording, never the watch.
        bool spot_readings = false;
    };

    /**
     * The longest recording of the night of a date: started from noon on it to
     * noon the next day, so one started after midnight is in it and the
     * following evening's is not.
     */
    virtual OxiSummary getOximetrySummary(const std::string& device_id,
                                           const std::string& date_yyyymmdd,
                                           const std::string& next_day_yyyymmdd) = 0;

    struct OxiRangeSummary {
        int nights = 0;
        double avg_spo2 = 0, min_spo2 = 0;
        double avg_odi = 0, avg_below_90 = 0;
        double avg_hr = 0;
        bool found = false;
    };

    /// SDD-098: this and getOximetryNightlySpo2 are of oximeter recordings.
    /// A watch's spot readings (source apple_watch) are in neither.
    virtual OxiRangeSummary getOximetryRangeSummary(const std::string& device_id,
                                                      const std::string& start_yyyymmdd,
                                                      const std::string& end_yyyymmdd) = 0;

    struct OxiNightlyPoint {
        std::string date;   // YYYYMMDD
        double avg_spo2 = 0;
        double min_spo2 = 0;
    };
    // Per-night SpO2 for charting: one row per cpap_session_date covering every
    // recording of that night (SDD-047), the mean weighted by duration and the
    // low the night's lowest.
    virtual std::vector<OxiNightlyPoint> getOximetryNightlySpo2(const std::string& device_id,
                                                                  const std::string& start_yyyymmdd,
                                                                  const std::string& end_yyyymmdd) = 0;

    // -- Raw connection -------------------------------------------------------

    /**
     * Access the underlying native connection handle.
     * Returns void*; callers cast to the backend-specific type
     * (e.g., pqxx::connection* for PostgreSQL).
     */
    // -- Equipment profiles + supplies (SDD-004) ------------------------------
    // Local-first mirror of the cloud model (hms-cpapdash-api SDD-035) WITHOUT
    // user_id: hms-cpap is single-household. A profile ("setup") owns exactly one
    // machine plus its accessories. Supply wear is COMPUTED by SupplyStatus on
    // read and is never stored here — this layer holds only the facts.
    //
    // Conventions shared by all three backends:
    //   * replace_after_days == -1 means "NULL / use the type default"
    //   * started_using_at / timestamps are ISO-8601 strings; "" means unset
    //   * client_uuid == "" means NULL (it exists only for optional cloud sync)
    //   * deleted rows are tombstones: hidden from lists, visible to sync

    struct EquipmentType {
        int         id{0};
        std::string type_key;
        std::string label;
        std::string category;                       // "machine" | "accessory"
        int         default_replace_after_days{-1}; // -1 == NULL (never tracked)
        bool        is_system{false};
        bool        active{true};
    };

    struct EquipmentProfile {
        int         id{0};
        std::string client_uuid;
        std::string name;
        bool        active{true};
        bool        deleted{false};
        std::string created_at;
        std::string updated_at;
    };

    struct EquipmentItem {
        int         id{0};
        int         profile_id{0};
        std::string client_uuid;
        std::string type_key;
        std::string category;                  // denormalized from the type
        std::string brand;
        std::string model;
        std::string variant;
        std::string started_using_at;          // ISO, "" when unset
        long long   started_epoch{0};          // 0 when unset; for SupplyStatus
        int         replace_after_days{-1};    // -1 == NULL (use type default)
        std::string notes;
        bool        active{true};
        bool        deleted{false};
        std::string created_at;
        std::string updated_at;
    };

    // Catalog. listEquipmentTypes returns active types (system + custom).
    virtual std::vector<EquipmentType> listEquipmentTypes() = 0;
    virtual std::optional<EquipmentType> resolveEquipmentType(const std::string& type_key) = 0;
    virtual int  addEquipmentType(const EquipmentType& t) = 0;      // -1 on failure/duplicate
    virtual bool updateEquipmentType(int id, const EquipmentType& t) = 0;
    virtual bool deleteEquipmentType(int id) = 0;                   // soft; never a system row

    // Profiles. listEquipmentProfiles hides tombstones unless include_deleted.
    virtual std::vector<EquipmentProfile> listEquipmentProfiles(bool include_deleted) = 0;
    virtual std::optional<EquipmentProfile> getEquipmentProfile(int id) = 0;
    /// Canonicalise an `updated_at_override` before it reaches any engine: returns
    /// "YYYY-MM-DDTHH:MM:SSZ", or "" for empty/malformed input, which every engine
    /// treats as "stamp now()".
    ///
    /// EVERY backend must apply this, because the raw string meets three SQL
    /// dialects that disagree about garbage. Given "not-a-timestamp": SQLite's
    /// NULLIF(?,'') only catches the EMPTY string and stores it verbatim, Postgres
    /// throws on the ::timestamptz cast and fails the entire write, and MySQL
    /// silently falls back. One shared gate makes all three behave identically,
    /// which is what the backend parity suite pins.
    static std::string sanitizeUpdatedAtOverride(const std::string& ts) {
        if (ts.size() < 19) return "";
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
        char sep = 0;
        if (std::sscanf(ts.c_str(), "%4d-%2d-%2d%c%2d:%2d:%2d",
                        &y, &mo, &d, &sep, &h, &mi, &sec) != 7) return "";
        if (sep != 'T' && sep != ' ') return "";
        if (y < 1970 || y > 9999) return "";
        if (mo < 1 || mo > 12 || d < 1 || d > 31) return "";
        if (h > 23 || mi > 59 || sec > 60) return "";
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", y, mo, d, h, mi, sec);
        return buf;
    }

    // `updated_at_override`: pass "" for a normal local write, which stamps now().
    // Pass the ORIGIN row's timestamp when mirroring a row from the cloud, so the
    // stamp records when the user CHANGED it, not when we COPIED it. Restamping a
    // mirror makes the copy outrank the original under last-write-wins, which
    // silently discards genuine edits, and makes the row look locally-modified so
    // it is pushed straight back. Deliberately has NO default: every call site
    // must state which one it is.
    virtual int  upsertEquipmentProfile(const EquipmentProfile& p,
                                        const std::string& updated_at_override) = 0;  // id<=0 inserts
    virtual bool tombstoneEquipmentProfile(int id,
                                           const std::string& updated_at_override) = 0;  // cascades to items
    /// Returns an existing profile id, else creates "My CPAP" and returns it.
    virtual int  ensureDefaultEquipmentProfile() = 0;

    // Items. include_history adds retired (active=false) rows; tombstones stay hidden.
    virtual std::vector<EquipmentItem> listEquipmentItems(bool include_history) = 0;
    virtual std::optional<EquipmentItem> getEquipmentItem(int id) = 0;
    /// True when the profile already holds a live machine, ignoring exclude_item_id.
    virtual bool profileHasMachine(int profile_id, int exclude_item_id) = 0;
    virtual int  upsertEquipmentItem(const EquipmentItem& item,
                                     const std::string& updated_at_override) = 0;     // id<=0 inserts
    virtual bool tombstoneEquipmentItem(int id,
                                        const std::string& updated_at_override) = 0;

    // -- SDD-007: cleaning schedules ------------------------------------------
    //
    // The WASH half of upkeep, deliberately separate from the supply/replacement
    // model above: a mask is REPLACED every 90 days and WIPED every day, and one
    // interval cannot mean both.
    //
    // `status` is never stored. It is computed on read by computeCleaningStatus,
    // exactly like supply wear, so there is no cached state to go stale.

    struct CleaningTaskType {
        int         id{0};
        std::string task_key;
        std::string label;
        std::string applies_to_type_key;   // "" == setup-wide
        int         default_interval_days{0};
        bool        is_system{false};
        bool        active{true};
    };

    struct CleaningTask {
        int         id{0};
        int         profile_id{0};
        int         item_id{0};            // 0 == NULL, task is setup-wide
        std::string client_uuid;
        std::string task_key;
        /// Snapshotted at creation on purpose: renaming a catalog entry later
        /// must not silently rewrite what the user actually scheduled.
        std::string label;
        int         interval_days{0};
        int         time_minutes{510};     // local wall clock, 0..1439
        std::string start_date;            // YYYY-MM-DD
        bool        enabled{false};
        std::string last_done_at;          // ISO, "" == never
        long long   last_done_epoch{0};    // 0 == never; feeds computeCleaningStatus
        long long   start_date_epoch{0};   // derived on read
        bool        deleted{false};
        std::string created_at;
        std::string updated_at;
    };

    virtual std::vector<CleaningTaskType> listCleaningTaskTypes() = 0;
    virtual std::vector<CleaningTask> listCleaningTasks(int profile_id) = 0;  // 0 == all profiles
    virtual std::optional<CleaningTask> getCleaningTask(int id) = 0;
    virtual int  upsertCleaningTask(const CleaningTask& t,
                                    const std::string& updated_at_override) = 0;  // id<=0 inserts
    virtual bool tombstoneCleaningTask(int id,
                                       const std::string& updated_at_override) = 0;
    /// Stamps last_done_at. `done_at_override` is for tests; "" means now.
    virtual bool markCleaningTaskDone(int id, const std::string& done_at_override) = 0;

    // -- Sync folder ledger (SDD-008) -----------------------------------------
    //
    // One row per date folder on the card, tracking whether the night's FILES
    // all arrived, which is a different question from whether the therapy ended.
    // The transition logic lives in SyncFolderState (pure, no DB); this is only
    // load and store.
    //
    // The ledger is derived state about a transfer, not user data: it is
    // rebuildable from the card, never synced to the cloud, and safe to wipe.

    virtual std::vector<FolderLedger> listSyncFolders() = 0;
    virtual std::optional<FolderLedger> getSyncFolder(const std::string& date_folder) = 0;
    /// Insert or update by date_folder, which is the natural key.
    virtual bool upsertSyncFolder(const FolderLedger& f) = 0;

    // -- platform SDD-059 D5: what CpapDash has acknowledged -------------------
    //
    // One row per card file sent to CpapDash, keyed by the card root it lives
    // under and its card-relative path. A row moves only when CpapDash answers
    // a file_ack with ok, so a fresh connection resumes from here: the bytes
    // past acked_to, or the whole file when acked_md5 no longer matches what
    // is on disk. The switch going off and on clears it (SDD-059 D5).

    struct CpapDashSent {
        std::string root;        ///< the card root: the archive, a bridge's folder, as11/<serial>
        std::string path;        ///< card-relative, forward slashes: DATALOG/20261116/x_BRP.edf
        std::string machine;     ///< the machine serial the file belongs to
        long long   acked_to{0}; ///< bytes CpapDash acknowledged
        std::string acked_md5;   ///< md5 of the acked bytes after an EDF header, else of [0, acked_to)
        std::string updated_at;  ///< ISO-8601 UTC, written by the caller
        /// SDD-079 D3: the source the last ok ack delivered (card, ble-as11,
        /// oximetry); "" is NULL, a row from before 7.0.0 that never said.
        std::string source;
    };

    virtual std::optional<CpapDashSent> getCpapDashSent(const std::string& root,
                                                        const std::string& path) = 0;
    /// Every row under [root], or every row when [root] is empty.
    virtual std::vector<CpapDashSent> listCpapDashSent(const std::string& root) = 0;
    /// Insert or update by (root, path).
    virtual bool upsertCpapDashSent(const CpapDashSent& row) = 0;
    /// Delete the rows under [root], or every row when [root] is empty.
    virtual bool clearCpapDashSent(const std::string& root) = 0;

    // -- SDD-086 D4: where the read of a growing prisma run stopped -----------
    //
    // A Löwenstein prisma appends whole records to the open run's
    // signal_NNN.wmedf and whole elements to its event_NNN.xml. Each run file
    // has a row: how far it was read, what it held then, and whether its
    // session was closed by the machine's stop write (services/PrismaRuns.h).
    // A night removed (SDD-029) takes its runs' rows with it, in the same
    // transaction, so a run read again after a removal is a first sight.
    //
    // Not pure: a backend or a test double without them keeps no cursor, and
    // every look at a run is then a first sight.

    struct PrismaCursor {
        std::string run;             ///< the run on the card: "<YYYYMMDD>/<run folder>/<NNN>"
        std::string file;            ///< "signal" or "event"
        std::string night;           ///< YYYYMMDD, the night of the run's start (strDayForSessionStart)
        std::string session_start;   ///< the run's session start, "YYYY-MM-DD HH:MM:SS" (a label)
        long long position{0};       ///< signal: whole records read; events: bytes consumed
        long long done{0};           ///< signal: complete minutes; events: RespEvents kept
        long long file_size{0};      ///< the file when it was read: with the mtime, whether it moved
        long long file_mtime_ns{0};  ///< the file clock's own ticks (ns on Linux and macOS, 100 ns on Windows)
        bool closed{false};          ///< the run's session was closed on the machine's stop write
    };

    /// Every cursor row of [device_id].
    virtual std::vector<PrismaCursor> prismaCursors(const std::string& /*device_id*/) { return {}; }
    /// Insert or update by (device_id, run, file).
    virtual bool upsertPrismaCursor(const std::string& /*device_id*/, const PrismaCursor& /*c*/) {
        return false;
    }
    /// Delete the rows of [night] (YYYYMMDD) for [device_id]; how many went.
    virtual int deletePrismaCursors(const std::string& /*device_id*/, const std::string& /*night*/) {
        return 0;
    }

    virtual void* rawConnection() = 0;

    // -- Generic query --------------------------------------------------------

    /**
     * Execute a SELECT query and return results as a JSON array of objects.
     * Each row becomes a JSON object with column names as keys, values as strings
     * (or null for SQL NULLs). Parameters use positional placeholders: $1,$2,...
     * for PostgreSQL, ? for SQLite/MySQL.
     *
     * Default implementation returns an empty array (backends override).
     */
    virtual Json::Value executeQuery(const std::string& sql,
                                     const std::vector<std::string>& params = {}) {
        (void)sql; (void)params;
        return Json::Value(Json::arrayValue);
    }

    /// SDD-039 D1: the same query, with the difference between "no rows" and
    /// "this query did not run" preserved.
    struct QueryOutcome {
        Json::Value rows{Json::Value(Json::arrayValue)};
        bool ok = true;
        std::string error;   ///< the engine's message when ok is false
    };

    /**
     * Run [sql] and say whether it ran. executeQuery() returns an empty array
     * for a statement that failed to prepare, so a broken query and an empty
     * history reach the UI as the same 200 with []: a user reads it as lost
     * data and we get a ticket with no error in it (CpapDash support 129).
     * The read paths use this and turn a failure into a 500 carrying the
     * engine's own message.
     *
     * A backend that has not overridden this reports success, which is what
     * executeQuery() already implied.
     */
    virtual QueryOutcome executeQueryChecked(const std::string& sql,
                                             const std::vector<std::string>& params = {}) {
        QueryOutcome out;
        out.rows = executeQuery(sql, params);
        return out;
    }

    /**
     * Run an INSERT and return the new row's id, or -1 on failure.
     *
     * `sql` must NOT carry a RETURNING clause. PostgreSQL appends its own;
     * MySQL has no RETURNING at all and SQLite only gained it in 3.35, so a
     * caller that writes one is a caller that only works on one backend. That
     * is exactly how the report stack ended up PostgreSQL-only.
     *
     * Placeholders follow the backend, so build them with sql::param().
     *
     * Default returns -1 so a backend that has not implemented it fails loudly
     * rather than silently reporting success with a bogus id.
     */
    virtual int insertReturningId(const std::string& sql,
                                  const std::vector<std::string>& params = {}) {
        (void)sql; (void)params;
        return -1;
    }
};

} // namespace hms_cpap
