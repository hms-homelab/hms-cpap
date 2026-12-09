#ifdef WITH_POSTGRESQL

#include "database/PostgresDatabase.h"
#include "services/LiveHub.h"
#include <iostream>

namespace hms_cpap {

PostgresDatabase::PostgresDatabase(const std::string& connection_string)
    : db_(std::make_unique<DatabaseService>(connection_string)), conn_str_(connection_string) {}

PostgresDatabase::~PostgresDatabase() {
    std::lock_guard<std::mutex> lock(query_mutex_);
    if (query_conn_) { PQfinish(query_conn_); query_conn_ = nullptr; }
}

// -- Connection management ----------------------------------------------------

bool PostgresDatabase::connect() { return db_->connect(); }
void PostgresDatabase::disconnect() {
    if (query_conn_) { PQfinish(query_conn_); query_conn_ = nullptr; }
    db_->disconnect();
}
bool PostgresDatabase::isConnected() const { return db_->isConnected(); }

// -- Session CRUD -------------------------------------------------------------

// SDD-092: the writes the web UI shows send one LiveHub frame once committed.
// DatabaseService's replaceNight writes its steps internally, so its own
// saveSession calls never pass through here: replaceNight sends the frame.
bool PostgresDatabase::saveSession(const CPAPSession& session) {
    const bool ok = db_->saveSession(session);
    if (ok) liveChanged("night", {{"device_id", session.device_id}});
    return ok;
}

bool PostgresDatabase::sessionExists(const std::string& device_id,
                                     const std::chrono::system_clock::time_point& session_start) {
    return db_->sessionExists(device_id, session_start);
}

std::optional<std::chrono::system_clock::time_point>
PostgresDatabase::getLastSessionStart(const std::string& device_id) {
    return db_->getLastSessionStart(device_id);
}

std::optional<std::chrono::system_clock::time_point>
PostgresDatabase::getSessionStartForSleepDay(const std::string& device_id,
                                              const std::string& sleep_day,
                                              bool open_only) {
    return db_->getSessionStartForSleepDay(device_id, sleep_day, open_only);
}

std::optional<SessionMetrics> PostgresDatabase::getSessionMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {
    return db_->getSessionMetrics(device_id, session_start);
}

bool PostgresDatabase::markSessionCompleted(const std::string& device_id,
                                            const std::chrono::system_clock::time_point& session_start) {
    const bool ok = db_->markSessionCompleted(device_id, session_start);
    if (ok) liveChanged("night", {{"device_id", device_id}});
    return ok;
}

IDatabase::QueryOutcome PostgresDatabase::executeQueryChecked(
    const std::string& sql, const std::vector<std::string>& params) {
    return db_->executeQueryChecked(sql, params);
}

bool PostgresDatabase::markSessionCompletedAt(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::chrono::system_clock::time_point& session_end) {
    const bool ok = db_->markSessionCompletedAt(device_id, session_start, session_end);
    if (ok) liveChanged("night", {{"device_id", device_id}});
    return ok;
}

bool PostgresDatabase::reopenSession(const std::string& device_id,
                                     const std::chrono::system_clock::time_point& session_start) {
    return db_->reopenSession(device_id, session_start);
}

int PostgresDatabase::deleteSessionsByDateFolder(const std::string& device_id,
                                                 const std::string& date_folder) {
    return db_->deleteSessionsByDateFolder(device_id, date_folder);
}

IDatabase::NightReplaceResult PostgresDatabase::replaceNight(
    const std::string& device_id, const std::string& date_folder,
    const std::vector<NightSessionWrite>& sessions) {
    auto r = db_->replaceNight(device_id, date_folder, sessions);
    if (r.ok) liveChanged("night", {{"device_id", device_id}, {"date", date_folder}});
    return r;
}

IDatabase::RemoveNightResult PostgresDatabase::removeNight(const std::string& device_id,
                                                           const std::string& night) {
    auto r = db_->removeNight(device_id, night);
    if (r.ok) liveChanged("night", {{"device_id", device_id}, {"date", night}});
    return r;
}

std::vector<std::string> PostgresDatabase::removedNights(const std::string& device_id) {
    return db_->removedNights(device_id);
}

bool PostgresDatabase::restoreNight(const std::string& device_id, const std::string& night) {
    const bool ok = db_->restoreNight(device_id, night);
    if (ok) liveChanged("night", {{"device_id", device_id}, {"date", night}});
    return ok;
}

IDatabase::SessionKeyReport PostgresDatabase::inspectSessionKey() {   // SDD-034
    return db_->inspectSessionKey();
}

IDatabase::SessionKeyRepair PostgresDatabase::repairSessionKey() {   // SDD-034
    return db_->repairSessionKey();
}

int PostgresDatabase::moveDeviceId(const std::string& from, const std::string& to) {   // SDD-051
    return db_->moveDeviceId(from, to);
}

bool PostgresDatabase::replaceSessionFiles(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<SessionFileRef>& files) {
    return db_->replaceSessionFiles(device_id, session_start, files);
}

std::vector<SessionFileRef> PostgresDatabase::getSessionFilesForDateFolder(
    const std::string& device_id, const std::string& date_folder) {
    return db_->getSessionFilesForDateFolder(device_id, date_folder);
}

// -- Force-complete -----------------------------------------------------------

bool PostgresDatabase::isForceCompleted(const std::string& device_id,
                                        const std::chrono::system_clock::time_point& session_start) {
    return db_->isForceCompleted(device_id, session_start);
}

bool PostgresDatabase::setForceCompleted(const std::string& device_id,
                                         const std::chrono::system_clock::time_point& session_start) {
    return db_->setForceCompleted(device_id, session_start);
}

// -- Checkpoint file sizes ----------------------------------------------------

std::map<std::string, int> PostgresDatabase::getCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {
    return db_->getCheckpointFileSizes(device_id, session_start);
}

std::map<std::string, int> PostgresDatabase::getCheckpointFilesByFolder(
    const std::string& device_id,
    const std::string& date_folder) {
    return db_->getCheckpointFilesByFolder(device_id, date_folder);
}

bool PostgresDatabase::updateCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::map<std::string, int>& file_sizes) {
    return db_->updateCheckpointFileSizes(device_id, session_start, file_sizes);
}

// -- Device -------------------------------------------------------------------

bool PostgresDatabase::updateDeviceLastSeen(const std::string& device_id) {
    return db_->updateDeviceLastSeen(device_id);
}

// -- STR daily records --------------------------------------------------------

bool PostgresDatabase::saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) {
    const bool ok = db_->saveSTRDailyRecords(records);
    if (ok && !records.empty()) liveChanged("night", {{"device_id", records.front().device_id}});
    return ok;
}

std::optional<std::string> PostgresDatabase::getLastSTRDate(const std::string& device_id) {
    return db_->getLastSTRDate(device_id);
}

bool PostgresDatabase::aggregateDailySummaryFromSessions(const std::string& device_id) {
    return db_->aggregateDailySummaryFromSessions(device_id);
}

bool PostgresDatabase::aggregateDailySummaryForNight(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
    return db_->aggregateDailySummaryForNight(device_id, session_start);
}

// -- Nightly / range metrics --------------------------------------------------

std::optional<SessionMetrics> PostgresDatabase::getNightlyMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {
    return db_->getNightlyMetrics(device_id, session_start);
}

std::vector<SessionMetrics> PostgresDatabase::getMetricsForDateRange(
    const std::string& device_id, int days_back) {
    return db_->getMetricsForDateRange(device_id, days_back);
}

// -- Summaries ----------------------------------------------------------------

bool PostgresDatabase::saveSummary(const std::string& device_id,
                                   const std::string& period,
                                   const std::string& range_start,
                                   const std::string& range_end,
                                   int nights_count,
                                   double avg_ahi,
                                   double avg_usage_hours,
                                   double compliance_pct,
                                   const std::string& summary_text,
                                   const std::string& source) {
    return db_->saveSummary(device_id, period, range_start, range_end,
                            nights_count, avg_ahi, avg_usage_hours,
                            compliance_pct, summary_text, source);
}

// -- Equipment profiles + supplies (SDD-004) ----------------------------------

std::vector<IDatabase::EquipmentType> PostgresDatabase::listEquipmentTypes() {
    return db_->listEquipmentTypes();
}

std::optional<IDatabase::EquipmentType>
PostgresDatabase::resolveEquipmentType(const std::string& type_key) {
    return db_->resolveEquipmentType(type_key);
}

int PostgresDatabase::addEquipmentType(const EquipmentType& t) {
    return db_->addEquipmentType(t);
}

bool PostgresDatabase::updateEquipmentType(int id, const EquipmentType& t) {
    return db_->updateEquipmentType(id, t);
}

bool PostgresDatabase::deleteEquipmentType(int id) {
    return db_->deleteEquipmentType(id);
}

std::vector<IDatabase::EquipmentProfile>
PostgresDatabase::listEquipmentProfiles(bool include_deleted) {
    return db_->listEquipmentProfiles(include_deleted);
}

std::optional<IDatabase::EquipmentProfile> PostgresDatabase::getEquipmentProfile(int id) {
    return db_->getEquipmentProfile(id);
}

int PostgresDatabase::upsertEquipmentProfile(const EquipmentProfile& p,
                                             const std::string& updated_at_override) {
    return db_->upsertEquipmentProfile(p, updated_at_override);
}

bool PostgresDatabase::tombstoneEquipmentProfile(int id,
                                                 const std::string& updated_at_override) {
    return db_->tombstoneEquipmentProfile(id, updated_at_override);
}

int PostgresDatabase::ensureDefaultEquipmentProfile() {
    return db_->ensureDefaultEquipmentProfile();
}

std::vector<IDatabase::EquipmentItem>
PostgresDatabase::listEquipmentItems(bool include_history) {
    return db_->listEquipmentItems(include_history);
}

std::optional<IDatabase::EquipmentItem> PostgresDatabase::getEquipmentItem(int id) {
    return db_->getEquipmentItem(id);
}

bool PostgresDatabase::profileHasMachine(int profile_id, int exclude_item_id) {
    return db_->profileHasMachine(profile_id, exclude_item_id);
}

int PostgresDatabase::upsertEquipmentItem(const EquipmentItem& item,
                                          const std::string& updated_at_override) {
    return db_->upsertEquipmentItem(item, updated_at_override);
}

bool PostgresDatabase::tombstoneEquipmentItem(int id,
                                              const std::string& updated_at_override) {
    return db_->tombstoneEquipmentItem(id, updated_at_override);
}

// -- Raw connection -----------------------------------------------------------

void* PostgresDatabase::rawConnection() {
    return static_cast<void*>(db_->rawConnection());
}

// -- Generic query (pure libpq — avoids pqxx cross-compile SEGV) -------------

bool PostgresDatabase::ensureQueryConn() {
    if (query_conn_ && PQstatus(query_conn_) == CONNECTION_OK) return true;
    if (query_conn_) PQfinish(query_conn_);
    query_conn_ = PQconnectdb(conn_str_.c_str());
    if (PQstatus(query_conn_) != CONNECTION_OK) {
        std::cerr << "executeQuery: PQ connect failed: " << PQerrorMessage(query_conn_) << std::endl;
        PQfinish(query_conn_);
        query_conn_ = nullptr;
        return false;
    }
    return true;
}

int PostgresDatabase::insertReturningId(const std::string& sql,
                                       const std::vector<std::string>& params) {
    // PostgreSQL is the one backend that can hand the id back in the same
    // statement, so it appends its own RETURNING rather than trusting callers to
    // write one that the other two cannot run.
    Json::Value rows = executeQuery(sql + " RETURNING id", params);
    if (!rows.isArray() || rows.empty()) return -1;
    const Json::Value& id = rows[0]["id"];
    if (id.isNull()) return -1;
    if (id.isInt()) return id.asInt();
    try { return std::stoi(id.asString()); } catch (...) { return -1; }
}

Json::Value PostgresDatabase::executeQuery(const std::string& sql,
                                           const std::vector<std::string>& params) {
    Json::Value arr(Json::arrayValue);
    std::lock_guard<std::mutex> lock(query_mutex_);
    if (!ensureQueryConn()) return arr;

    // Build C arrays for PQexecParams
    std::vector<const char*> pvals;
    pvals.reserve(params.size());
    for (auto& p : params) pvals.push_back(p.c_str());

    // Debug: log query with params substituted
    if (sql.find("oximetry") != std::string::npos) {
        std::string debug_sql = sql;
        for (size_t i = 0; i < params.size(); i++) {
            std::string placeholder = "$" + std::to_string(i + 1);
            auto pos = debug_sql.find(placeholder);
            if (pos != std::string::npos)
                debug_sql.replace(pos, placeholder.size(), "'" + params[i] + "'");
        }
        std::cout << "PG executeQuery [oximetry]: " << debug_sql << std::endl;
    }

    PGresult* res = PQexecParams(query_conn_, sql.c_str(),
                                 static_cast<int>(params.size()),
                                 nullptr, pvals.data(), nullptr, nullptr, 0);

    // Debug: log result for oximetry queries
    if (sql.find("oximetry") != std::string::npos) {
        std::cout << "PG result: status=" << PQresStatus(PQresultStatus(res))
                  << " rows=" << PQntuples(res) << std::endl;
    }

    if (!res || (PQresultStatus(res) != PGRES_TUPLES_OK &&
                 PQresultStatus(res) != PGRES_COMMAND_OK)) {
        std::cerr << "executeQuery error: " << PQerrorMessage(query_conn_) << std::endl;
        if (res) PQclear(res);
        return arr;
    }

    int nrows = PQntuples(res);
    int ncols = PQnfields(res);
    for (int r = 0; r < nrows; ++r) {
        Json::Value obj;
        for (int c = 0; c < ncols; ++c) {
            const char* col = PQfname(res, c);
            if (PQgetisnull(res, r, c))
                obj[col] = Json::nullValue;
            else
                obj[col] = PQgetvalue(res, r, c);
        }
        arr.append(obj);
    }
    PQclear(res);
    return arr;
}

// -- SDD-007: cleaning schedules ---------------------------------------------
// Thin forwarders, like everything else in this class: DatabaseService is the
// implementation and this wrapper only exists to satisfy IDatabase.

std::vector<IDatabase::CleaningTaskType> PostgresDatabase::listCleaningTaskTypes() {
    return db_->listCleaningTaskTypes();
}

std::vector<IDatabase::CleaningTask> PostgresDatabase::listCleaningTasks(int profile_id) {
    return db_->listCleaningTasks(profile_id);
}

std::optional<IDatabase::CleaningTask> PostgresDatabase::getCleaningTask(int id) {
    return db_->getCleaningTask(id);
}

int PostgresDatabase::upsertCleaningTask(const CleaningTask& t,
                                         const std::string& updated_at_override) {
    return db_->upsertCleaningTask(t, updated_at_override);
}

bool PostgresDatabase::tombstoneCleaningTask(int id,
                                             const std::string& updated_at_override) {
    return db_->tombstoneCleaningTask(id, updated_at_override);
}

bool PostgresDatabase::markCleaningTaskDone(int id, const std::string& done_at_override) {
    return db_->markCleaningTaskDone(id, done_at_override);
}

// -- SDD-008: sync folder ledger ---------------------------------------------

std::vector<FolderLedger> PostgresDatabase::listSyncFolders() {
    return db_->listSyncFolders();
}

std::optional<FolderLedger> PostgresDatabase::getSyncFolder(const std::string& date_folder) {
    return db_->getSyncFolder(date_folder);
}

bool PostgresDatabase::upsertSyncFolder(const FolderLedger& f) {
    return db_->upsertSyncFolder(f);
}

std::optional<IDatabase::CpapDashSent> PostgresDatabase::getCpapDashSent(const std::string& root,
                                                                         const std::string& path) {
    return db_->getCpapDashSent(root, path);
}

std::vector<IDatabase::CpapDashSent> PostgresDatabase::listCpapDashSent(const std::string& root) {
    return db_->listCpapDashSent(root);
}

bool PostgresDatabase::upsertCpapDashSent(const CpapDashSent& row) {
    return db_->upsertCpapDashSent(row);
}

bool PostgresDatabase::clearCpapDashSent(const std::string& root) {
    return db_->clearCpapDashSent(root);
}

std::vector<IDatabase::PrismaCursor> PostgresDatabase::prismaCursors(const std::string& device_id) {
    return db_->prismaCursors(device_id);
}

bool PostgresDatabase::upsertPrismaCursor(const std::string& device_id, const PrismaCursor& c) {
    return db_->upsertPrismaCursor(device_id, c);
}

int PostgresDatabase::deletePrismaCursors(const std::string& device_id, const std::string& night) {
    return db_->deletePrismaCursors(device_id, night);
}


bool PostgresDatabase::saveOximetrySessionFrom(const std::string& device_id,
                                               const cpapdash::parser::OximetrySession& session,
                                               const OximetryOrigin& origin) {
    if (!db_) return false;
    const bool ok = db_->saveOximetrySessionFrom(device_id, session, origin);
    if (ok) liveChanged("oximetry", {{"device_id", device_id}});   // SDD-092
    return ok;
}

} // namespace hms_cpap

#endif // WITH_POSTGRESQL
