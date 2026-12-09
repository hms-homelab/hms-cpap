#pragma once
#ifdef WITH_POSTGRESQL

#include "database/IDatabase.h"
#include "database/DatabaseService.h"
#include <libpq-fe.h>
#include <memory>
#include <mutex>
#include <string>

namespace hms_cpap {

/**
 * PostgresDatabase - IDatabase implementation that delegates to DatabaseService.
 *
 * Thin wrapper: every method forwards to the existing DatabaseService,
 * which already handles PostgreSQL via pqxx.  No SQL translation needed.
 */
class PostgresDatabase : public IDatabase {
public:
    explicit PostgresDatabase(const std::string& connection_string);

    // Closes the separate libpq connection executeQuery opens. Without this
    // every instance left one server connection open until the process
    // exited, which in the test suite (one instance per Postgres test) ran
    // the server out of connections and failed the later Postgres tests.
    ~PostgresDatabase() override;

    DbType dbType() const override { return DbType::POSTGRESQL; }

    // -- Connection management ------------------------------------------------

    bool connect() override;
    void disconnect() override;
    bool isConnected() const override;

    // -- Session CRUD ---------------------------------------------------------

    bool saveSession(const CPAPSession& session) override;

    bool sessionExists(const std::string& device_id,
                       const std::chrono::system_clock::time_point& session_start) override;

    std::optional<std::chrono::system_clock::time_point>
        getLastSessionStart(const std::string& device_id) override;

    std::optional<std::chrono::system_clock::time_point>
        getSessionStartForSleepDay(const std::string& device_id,
                                   const std::string& sleep_day,
                                   bool open_only = false) override;

    std::optional<SessionMetrics> getSessionMetrics(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) override;

    bool markSessionCompleted(const std::string& device_id,
                              const std::chrono::system_clock::time_point& session_start) override;

    /// SDD-039 D1: executeQuery(), plus whether the statement actually ran.
    QueryOutcome executeQueryChecked(const std::string& sql,
                                     const std::vector<std::string>& params = {}) override;

    bool markSessionCompletedAt(const std::string& device_id,
                                const std::chrono::system_clock::time_point& session_start,
                                const std::chrono::system_clock::time_point& session_end) override;

    bool reopenSession(const std::string& device_id,
                       const std::chrono::system_clock::time_point& session_start) override;

    int deleteSessionsByDateFolder(const std::string& device_id,
                                   const std::string& date_folder) override;

    NightReplaceResult replaceNight(const std::string& device_id,
                                    const std::string& date_folder,
                                    const std::vector<NightSessionWrite>& sessions) override;

    // SDD-029
    RemoveNightResult removeNight(const std::string& device_id,
                                  const std::string& night) override;
    std::vector<std::string> removedNights(const std::string& device_id) override;
    bool restoreNight(const std::string& device_id, const std::string& night) override;
    SessionKeyReport inspectSessionKey() override;   // SDD-034
    SessionKeyRepair repairSessionKey() override;    // SDD-034
    int moveDeviceId(const std::string& from, const std::string& to) override;   // SDD-051

    bool replaceSessionFiles(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start,
        const std::vector<SessionFileRef>& files) override;

    std::vector<SessionFileRef> getSessionFilesForDateFolder(
        const std::string& device_id,
        const std::string& date_folder) override;

    // -- Force-complete -------------------------------------------------------

    bool isForceCompleted(const std::string& device_id,
                          const std::chrono::system_clock::time_point& session_start) override;

    bool setForceCompleted(const std::string& device_id,
                           const std::chrono::system_clock::time_point& session_start) override;

    // -- Checkpoint file sizes ------------------------------------------------

    std::map<std::string, int> getCheckpointFileSizes(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) override;

    std::map<std::string, int> getCheckpointFilesByFolder(
        const std::string& device_id,
        const std::string& date_folder) override;

    bool updateCheckpointFileSizes(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start,
        const std::map<std::string, int>& file_sizes) override;

    // -- Device ---------------------------------------------------------------

    bool updateDeviceLastSeen(const std::string& device_id) override;

    // -- STR daily records ----------------------------------------------------

    bool saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) override;

    std::optional<std::string> getLastSTRDate(const std::string& device_id) override;

    bool aggregateDailySummaryFromSessions(const std::string& device_id) override;
    bool aggregateDailySummaryForNight(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) override;

    // -- Nightly / range metrics ----------------------------------------------

    std::optional<SessionMetrics> getNightlyMetrics(
        const std::string& device_id,
        const std::chrono::system_clock::time_point& session_start) override;

    std::vector<SessionMetrics> getMetricsForDateRange(
        const std::string& device_id, int days_back) override;

    // -- Summaries ------------------------------------------------------------

    bool saveSummary(const std::string& device_id,
                     const std::string& period,
                     const std::string& range_start,
                     const std::string& range_end,
                     int nights_count,
                     double avg_ahi,
                     double avg_usage_hours,
                     double compliance_pct,
                     const std::string& summary_text,
                     const std::string& source = "llm") override;

    // -- Oximetry (O2 Ring) ---------------------------------------------------

    bool saveOximetrySession(const std::string& device_id,
                              const cpapdash::parser::OximetrySession& session) override {
        return saveOximetrySessionFrom(device_id, session, OximetryOrigin{});
    }
    // SDD-092: defined in the .cpp, where it tells the web UI.
    bool saveOximetrySessionFrom(const std::string& device_id,
                                 const cpapdash::parser::OximetrySession& session,
                                 const OximetryOrigin& origin) override;
    bool oximetrySessionExists(const std::string& device_id,
                                const std::string& filename) override {
        if (db_) return db_->oximetrySessionExists(device_id, filename);
        return false;
    }

    bool saveLiveOximetrySample(const std::string& d,
                                 std::chrono::system_clock::time_point at,
                                 int spo2, int hr, int m) override {
        if (db_) return db_->saveLiveOximetrySample(d, at, spo2, hr, m);
        return false;
    }

    OxiSummary getOximetrySummary(const std::string& dev, const std::string& d,
                                   const std::string& nd) override {
        if (db_) return db_->getOximetrySummary(dev, d, nd);
        return {};
    }
    OxiRangeSummary getOximetryRangeSummary(const std::string& dev, const std::string& s,
                                              const std::string& e) override {
        if (db_) return db_->getOximetryRangeSummary(dev, s, e);
        return {};
    }
    std::vector<OxiNightlyPoint> getOximetryNightlySpo2(const std::string& dev,
                                                         const std::string& s,
                                                         const std::string& e) override {
        if (db_) return db_->getOximetryNightlySpo2(dev, s, e);
        return {};
    }

    // -- Equipment profiles + supplies (SDD-004) ------------------------------

    std::vector<EquipmentType> listEquipmentTypes() override;
    std::optional<EquipmentType> resolveEquipmentType(const std::string& type_key) override;
    int  addEquipmentType(const EquipmentType& t) override;
    bool updateEquipmentType(int id, const EquipmentType& t) override;
    bool deleteEquipmentType(int id) override;

    std::vector<EquipmentProfile> listEquipmentProfiles(bool include_deleted) override;
    std::optional<EquipmentProfile> getEquipmentProfile(int id) override;
    int  upsertEquipmentProfile(const EquipmentProfile& p,
                                const std::string& updated_at_override) override;
    bool tombstoneEquipmentProfile(int id,
                                   const std::string& updated_at_override) override;
    int  ensureDefaultEquipmentProfile() override;

    std::vector<EquipmentItem> listEquipmentItems(bool include_history) override;
    std::optional<EquipmentItem> getEquipmentItem(int id) override;
    bool profileHasMachine(int profile_id, int exclude_item_id) override;
    int  upsertEquipmentItem(const EquipmentItem& item,
                             const std::string& updated_at_override) override;
    bool tombstoneEquipmentItem(int id,
                                const std::string& updated_at_override) override;

    // -- SDD-007: cleaning schedules ------------------------------------------
    std::vector<CleaningTaskType> listCleaningTaskTypes() override;
    std::vector<CleaningTask> listCleaningTasks(int profile_id) override;
    std::optional<CleaningTask> getCleaningTask(int id) override;
    int  upsertCleaningTask(const CleaningTask& t,
                            const std::string& updated_at_override) override;
    bool tombstoneCleaningTask(int id,
                               const std::string& updated_at_override) override;
    bool markCleaningTaskDone(int id, const std::string& done_at_override) override;

    // Sync folder ledger (SDD-008)
    std::vector<FolderLedger> listSyncFolders() override;
    std::optional<FolderLedger> getSyncFolder(const std::string& date_folder) override;
    bool upsertSyncFolder(const FolderLedger& f) override;

    // platform SDD-059 D5: what CpapDash has acknowledged
    std::optional<CpapDashSent> getCpapDashSent(const std::string& root,
                                                const std::string& path) override;
    std::vector<CpapDashSent> listCpapDashSent(const std::string& root) override;
    bool upsertCpapDashSent(const CpapDashSent& row) override;
    bool clearCpapDashSent(const std::string& root) override;

    // SDD-086 D4
    std::vector<PrismaCursor> prismaCursors(const std::string& device_id) override;
    bool upsertPrismaCursor(const std::string& device_id, const PrismaCursor& c) override;
    int deletePrismaCursors(const std::string& device_id, const std::string& night) override;


    // -- Raw connection -------------------------------------------------------

    void* rawConnection() override;

    // -- Generic query --------------------------------------------------------

    Json::Value executeQuery(const std::string& sql,
                             const std::vector<std::string>& params = {}) override;

    int insertReturningId(const std::string& sql,
                          const std::vector<std::string>& params = {}) override;

private:
    std::unique_ptr<DatabaseService> db_;
    std::string conn_str_;
    PGconn* query_conn_ = nullptr;  // Separate libpq connection for web queries
    mutable std::mutex query_mutex_;

    bool ensureQueryConn();
};

} // namespace hms_cpap

#endif // WITH_POSTGRESQL
