#ifdef WITH_POSTGRESQL
#include "utils/TimeCompat.h"
#include "database/DatabaseService.h"
#include "database/NightWrite.h"
#include "health/Health.h"
#include "database/SqlDialect.h"
#include "database/StrSettings.h"
#include "utils/MachineClocks.h"
#include "utils/Desaturation.h"
#include "utils/OximetryDevice.h"
#include <libpq-fe.h>
#include <algorithm>
#include <iostream>
#include <iomanip>
#include <map>
#include <sstream>

namespace hms_cpap {

namespace {

// SDD-074 D4: a CPAP time point is the machine's wall clock held as a label
// (counted as UTC), so its fields come back with gmtime, never the host's
// localtime: no host daylight saving change can move or fold it.
std::tm* cpapWall(const std::time_t* t) {
    thread_local std::tm out;
    out = wall::fieldsOf(static_cast<long long>(*t));
    return &out;
}

std::string cpapWallText(const std::chrono::system_clock::time_point& tp) {
    auto t = std::chrono::system_clock::to_time_t(tp);
    std::ostringstream oss;
    oss << std::put_time(cpapWall(&t), "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

// Rows per multi-row INSERT. A night's rows used to go one statement each, one
// network round trip per breath: 7200 breaths took 22 s at a 2 ms round trip,
// longer than docker stop waits. 1000 rows keep a statement well under any
// size limit.
constexpr std::size_t kRowsPerInsert = 1000;

/// [rows] as multi-row INSERTs of kRowsPerInsert: [head] "INSERT ... VALUES ",
/// [row](i) one "(...)" tuple, [tail] the ON CONFLICT clause.
template <class Row>
void insertInBatches(pqxx::work& work, std::size_t n, const std::string& head,
                     const std::string& tail, Row row) {
    for (std::size_t from = 0; from < n; from += kRowsPerInsert) {
        std::string query = head;
        const std::size_t to = std::min(n, from + kRowsPerInsert);
        for (std::size_t i = from; i < to; ++i) {
            if (i > from) query += ", ";
            query += row(i);
        }
        query += tail;
        work.exec(query);
    }
}

}  // namespace

DatabaseService::DatabaseService(const std::string& connection_string)
    : connection_string_(connection_string) {
}

DatabaseService::~DatabaseService() {
    disconnect();
    std::lock_guard<std::mutex> lock(query_mutex_);
    if (query_conn_) { PQfinish(query_conn_); query_conn_ = nullptr; }
}

bool DatabaseService::ensureQueryConn() {
    if (query_conn_ && PQstatus(query_conn_) == CONNECTION_OK) return true;
    if (query_conn_) PQfinish(query_conn_);
    query_conn_ = PQconnectdb(connection_string_.c_str());
    if (PQstatus(query_conn_) != CONNECTION_OK) {
        std::cerr << "executeQuery: PQ connect failed: "
                  << PQerrorMessage(query_conn_) << std::endl;
        PQfinish(query_conn_);
        query_conn_ = nullptr;
        return false;
    }
    return true;
}

// SDD-039 D1: the checked door. Same query, and whether it ran, so a read path
// can answer "the database refused this" instead of an empty list that reads as
// lost data. query_mutex_ is NOT recursive, so the error is read after the call
// rather than around it.
IDatabase::QueryOutcome DatabaseService::executeQueryChecked(
    const std::string& sql, const std::vector<std::string>& params) {
    {
        std::lock_guard<std::mutex> lock(query_mutex_);
        last_query_error_.clear();
    }
    QueryOutcome out;
    out.rows = executeQuery(sql, params);
    {
        std::lock_guard<std::mutex> lock(query_mutex_);
        if (!last_query_error_.empty()) {
            out.ok = false;
            out.error = last_query_error_;
        }
    }
    return out;
}

Json::Value DatabaseService::executeQuery(const std::string& sql,
                                          const std::vector<std::string>& params) {
    Json::Value arr(Json::arrayValue);
    std::lock_guard<std::mutex> lock(query_mutex_);
    if (!ensureQueryConn()) {
        last_query_error_ = "no database connection";
        health::model().databaseFailed();   // SDD-084: not answering
        return arr;
    }

    std::vector<const char*> pvals;
    pvals.reserve(params.size());
    for (const auto& p : params) pvals.push_back(p.c_str());

    PGresult* res = PQexecParams(query_conn_, sql.c_str(),
                                 static_cast<int>(params.size()),
                                 nullptr, pvals.data(), nullptr, nullptr, 0);

    if (!res || (PQresultStatus(res) != PGRES_TUPLES_OK &&
                 PQresultStatus(res) != PGRES_COMMAND_OK)) {
        last_query_error_ = PQerrorMessage(query_conn_) ? PQerrorMessage(query_conn_)
                                                        : "query failed";
        std::cerr << "executeQuery error: " << last_query_error_ << std::endl;
        // SDD-084: a lost connection is the database not answering; a
        // statement the server refused is the server answering.
        if (PQstatus(query_conn_) != CONNECTION_OK) health::model().databaseFailed();
        else health::model().databaseAnswered();
        if (res) PQclear(res);
        return arr;
    }

    int nrows = PQntuples(res);
    int ncols = PQnfields(res);
    for (int r = 0; r < nrows; ++r) {
        Json::Value obj;
        for (int c = 0; c < ncols; ++c) {
            const char* col = PQfname(res, c);
            if (PQgetisnull(res, r, c)) obj[col] = Json::nullValue;
            else                        obj[col] = PQgetvalue(res, r, c);
        }
        arr.append(obj);
    }
    PQclear(res);
    health::model().databaseAnswered();
    return arr;
}

int DatabaseService::insertReturningId(const std::string& sql,
                                       const std::vector<std::string>& params) {
    Json::Value rows = executeQuery(sql + " RETURNING id", params);
    if (!rows.isArray() || rows.empty()) return -1;
    const Json::Value& id = rows[0]["id"];
    if (id.isNull()) return -1;
    try { return std::stoi(id.asString()); } catch (...) { return -1; }
}

bool DatabaseService::connect() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    try {
        conn_ = std::make_unique<pqxx::connection>(connection_string_);

        if (conn_->is_open()) {
            std::cout << "✅ DB: Connected to PostgreSQL (" << conn_->dbname() << ")" << std::endl;

            // ---------------------------------------------------------------
            // Core schema.
            //
            // SQLite and MySQL both build their whole schema in connect(). This
            // backend did not: it only ran the incremental migrations below, and
            // the core tables lived in scripts/schema.sql, which nothing ships
            // and nothing applies. Pointing at a FRESH PostgreSQL database
            // therefore produced an install that connected happily and then had
            // no cpap_sessions to write to.
            //
            // That was invisible for as long as every PostgreSQL user had run
            // scripts/schema.sql by hand. SDD-006's "create it for me" removes
            // that step, so the gap becomes the default experience.
            //
            // Idempotent (CREATE TABLE IF NOT EXISTS) and ordered so foreign keys
            // resolve, so an existing install re-runs this as a no-op. Keep in
            // lockstep with scripts/schema.sql.
            // ---------------------------------------------------------------
            try {
                pqxx::work txn(*conn_);
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_devices (
                    device_id       TEXT PRIMARY KEY,
                    device_name     TEXT,
                    serial_number   TEXT,
                    model_id        INT DEFAULT 0,
                    version_id      INT DEFAULT 0,
                    last_seen       TIMESTAMP DEFAULT NOW(),
                    created_at      TIMESTAMP DEFAULT NOW()
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_sessions (
                    id                SERIAL PRIMARY KEY,
                    device_id         TEXT NOT NULL,
                    session_start     TIMESTAMP NOT NULL,
                    session_end       TIMESTAMP,
                    duration_seconds  INT DEFAULT 0,
                    data_records      INT DEFAULT 0,
                    brp_file_path     TEXT,
                    eve_file_path     TEXT,
                    sad_file_path     TEXT,
                    pld_file_path     TEXT,
                    csl_file_path     TEXT,
                    checkpoint_files  JSONB DEFAULT '{}'::jsonb,
                    force_completed   BOOLEAN DEFAULT FALSE,
                    session_status    VARCHAR(50) DEFAULT 'in_progress',
                    created_at        TIMESTAMP DEFAULT NOW(),
                    updated_at        TIMESTAMP DEFAULT NOW(),
                    UNIQUE (device_id, session_start)
                    )
                )");
                // cpap_session_files (SDD-014): which files actually make up a
                // session. The cpap_sessions.*_file_path columns hold one path
                // per kind and cannot describe a night of several blocks.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_session_files (
                    id          SERIAL PRIMARY KEY,
                    session_id  INT NOT NULL,
                    kind        VARCHAR(8) NOT NULL,
                    rel_path    TEXT NOT NULL,
                    source      VARCHAR(16),
                    UNIQUE (session_id, rel_path)
                    )
                )");
                txn.exec("CREATE INDEX IF NOT EXISTS idx_session_files_session "
                         "ON cpap_session_files(session_id)");
                // One-shot backfill from the older columns, so nights parsed
                // before this table existed keep the provenance they had.
                txn.exec(R"(
                    INSERT INTO cpap_session_files (session_id, kind, rel_path)
                    SELECT s.id, k.kind, k.path FROM cpap_sessions s
                    CROSS JOIN LATERAL (VALUES
                        ('brp', s.brp_file_path), ('eve', s.eve_file_path),
                        ('sad', s.sad_file_path), ('pld', s.pld_file_path),
                        ('csl', s.csl_file_path)) AS k(kind, path)
                    WHERE k.path IS NOT NULL AND k.path <> ''
                      AND NOT EXISTS (SELECT 1 FROM cpap_session_files)
                    ON CONFLICT (session_id, rel_path) DO NOTHING
                )");

                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_session_metrics (
                    id                     SERIAL PRIMARY KEY,
                    session_id             INT NOT NULL UNIQUE,
                    total_events           INT DEFAULT 0,
                    ahi                    FLOAT DEFAULT 0,
                    obstructive_apneas     INT DEFAULT 0,
                    central_apneas         INT DEFAULT 0,
                    hypopneas              INT DEFAULT 0,
                    reras                  INT DEFAULT 0,
                    clear_airway_apneas    INT DEFAULT 0,
                    unclassified_apneas    INT,
                    avg_event_duration     FLOAT,
                    max_event_duration     FLOAT,
                    time_in_apnea_percent  FLOAT,
                    avg_spo2               FLOAT,
                    min_spo2               FLOAT,
                    spo2_drops             INT,
                    odi                    FLOAT,
                    avg_heart_rate         INT,
                    max_heart_rate         INT,
                    min_heart_rate         INT,
                    avg_mask_pressure      FLOAT,
                    avg_epr_pressure       FLOAT,
                    avg_snore              FLOAT,
                    leak_p50               FLOAT,
                    leak_p95               FLOAT,
                    avg_leak_rate          FLOAT,
                    max_leak_rate          FLOAT,
                    avg_target_ventilation FLOAT,
                    therapy_mode           INT,
                    created_at             TIMESTAMP DEFAULT NOW(),
                    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_breathing_summary (
                    id              SERIAL PRIMARY KEY,
                    session_id      INT NOT NULL,
                    timestamp       TIMESTAMP NOT NULL,
                    avg_flow_rate   FLOAT,
                    max_flow_rate   FLOAT,
                    min_flow_rate   FLOAT,
                    avg_pressure    FLOAT,
                    max_pressure    FLOAT,
                    min_pressure    FLOAT,
                    UNIQUE (session_id, timestamp),
                    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_breaths (
                    id                SERIAL PRIMARY KEY,
                    session_id        INTEGER NOT NULL REFERENCES cpap_sessions(id) ON DELETE CASCADE,
                    onset             TIMESTAMP NOT NULL,
                    tidal_volume      REAL,
                    inspiratory_time  REAL,
                    expiratory_time   REAL,
                    flow_limitation   REAL,
                    UNIQUE (session_id, onset)
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_events (
                    id                SERIAL PRIMARY KEY,
                    session_id        INT NOT NULL,
                    event_type        TEXT,
                    event_timestamp   TIMESTAMP NOT NULL,
                    duration_seconds  FLOAT DEFAULT 0,
                    details           TEXT,
                    UNIQUE (session_id, event_timestamp),
                    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_vitals (
                    id          SERIAL PRIMARY KEY,
                    session_id  INT NOT NULL,
                    timestamp   TIMESTAMP NOT NULL,
                    spo2        FLOAT,
                    heart_rate  INT,
                    UNIQUE (session_id, timestamp),
                    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_calculated_metrics (
                    id                   SERIAL PRIMARY KEY,
                    session_id           INT NOT NULL,
                    timestamp            TIMESTAMP NOT NULL,
                    respiratory_rate     FLOAT,
                    tidal_volume         FLOAT,
                    minute_ventilation   FLOAT,
                    inspiratory_time     FLOAT,
                    expiratory_time      FLOAT,
                    ie_ratio             FLOAT,
                    flow_limitation      FLOAT,
                    leak_rate            FLOAT,
                    flow_p95             FLOAT,
                    flow_p90             FLOAT,
                    pressure_p95         FLOAT,
                    pressure_p90         FLOAT,
                    mask_pressure        FLOAT,
                    epr_pressure         FLOAT,
                    snore_index          FLOAT,
                    target_ventilation   FLOAT,
                    therapy_pressure     FLOAT,
                    UNIQUE (session_id, timestamp),
                    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_daily_summary (
                    id                SERIAL PRIMARY KEY,
                    device_id         TEXT NOT NULL,
                    record_date       DATE NOT NULL,
                    mask_pairs        JSONB DEFAULT '[]',
                    mask_events       INT DEFAULT 0,
                    duration_minutes  FLOAT DEFAULT 0,
                    -- Hours of therapy ON THIS DAY. Both writers agree on that.
                    patient_hours     FLOAT DEFAULT 0,
                    -- ResMed's lifetime PatientHours counter as of this day, in
                    -- hours. STR-only, so NULL on a session-derived row. It used
                    -- to be written into patient_hours above, which put two
                    -- different quantities in one column depending on which
                    -- writer got there first.
                    machine_hours     FLOAT,
                    ahi               FLOAT, hi FLOAT, ai FLOAT, oai FLOAT, cai FLOAT, uai FLOAT,
                    rin               FLOAT, csr FLOAT,
                    mask_press_50     FLOAT, mask_press_95 FLOAT, mask_press_max FLOAT,
                    therapy_press_50  FLOAT, therapy_press_95 FLOAT, therapy_press_max FLOAT,
                    leak_50           FLOAT, leak_95 FLOAT, leak_max FLOAT,
                    spo2_50           FLOAT, spo2_95 FLOAT,
                    resp_rate_50      FLOAT, tid_vol_50 FLOAT, min_vent_50 FLOAT,
                    mode              INT, epr_level FLOAT, pressure_setting FLOAT,
                    fault_device      INT DEFAULT 0,
                    fault_alarm       INT DEFAULT 0,
                    created_at        TIMESTAMP DEFAULT NOW(),
                    updated_at        TIMESTAMP DEFAULT NOW(),
                    UNIQUE (device_id, record_date)
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_sleep_stages (
                    id              SERIAL PRIMARY KEY,
                    session_id      INTEGER NOT NULL REFERENCES cpap_sessions(id) ON DELETE CASCADE,
                    epoch_start_ts  TIMESTAMPTZ NOT NULL,
                    epoch_duration_sec INTEGER NOT NULL DEFAULT 30,
                    stage           SMALLINT NOT NULL,         -- 0=Wake 1=Light 2=Deep 3=REM
                    confidence      REAL NOT NULL,
                    provisional     BOOLEAN NOT NULL DEFAULT FALSE,
                    model_version   TEXT NOT NULL,
                    UNIQUE (session_id, epoch_start_ts)
                    )
                )");
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "  DB: core schema creation failed: " << e.what() << std::endl;
            }

            // SDD-077 D1: where each session file came from ('card',
            // 'ble-as11', 'ble-ds2'). No default: NULL is "not filled yet",
            // and a row that predates the column is filled from its path,
            // once; that is the last time the path decides anything. Every
            // write after this records its source. As on SQLite and MySQL.
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_session_files ADD COLUMN IF NOT EXISTS source VARCHAR(16)");
                txn.exec(R"(
                    UPDATE cpap_session_files
                       SET source = CASE WHEN rel_path LIKE 'as11/%' THEN 'ble-as11'
                                         WHEN rel_path LIKE 'ds2/%'  THEN 'ble-ds2'
                                         ELSE 'card' END
                     WHERE source IS NULL
                )");
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "  DB: cpap_session_files source migration failed: " << e.what()
                          << std::endl;
            }

            // Auto-migrate: add force_completed column if missing
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_sessions ADD COLUMN IF NOT EXISTS force_completed BOOLEAN DEFAULT FALSE");
                // SDD-074: the machine's offset each session was read with
                // (NULL: read before the column existed).
                txn.exec("ALTER TABLE cpap_sessions ADD COLUMN IF NOT EXISTS machine_offset_s INTEGER");
                txn.commit();
            } catch (...) {
                // Column may already exist or table not yet created — ignore
            }

            // SDD-058 D4: the events computed from the flow, apart from the
            // machine's, and which set a session's index was counted from.
            try {
                pqxx::work txn(*conn_);
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_computed_events (
                    id                SERIAL PRIMARY KEY,
                    session_id        INT NOT NULL,
                    event_type        TEXT,
                    event_timestamp   TIMESTAMP NOT NULL,
                    duration_seconds  FLOAT DEFAULT 0,
                    details           TEXT,
                    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
                    )
                )");
                txn.exec("CREATE INDEX IF NOT EXISTS idx_computed_events_session ON cpap_computed_events(session_id)");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS index_events TEXT DEFAULT 'machine'");
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "PostgreSQL: SDD-058 computed events table: " << e.what() << std::endl;
            }

            // Auto-migrate v2.0.0: PLD and ASV support
            try {
                pqxx::work txn(*conn_);
                // PLD-derived columns on cpap_session_metrics
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS avg_mask_pressure FLOAT");
                // SDD-024: is `ahi` an apnea-HYPOPNEA index, or apneas only?
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS index_kind TEXT DEFAULT 'ahi'");
                txn.exec("ALTER TABLE cpap_daily_summary ADD COLUMN IF NOT EXISTS index_kind TEXT DEFAULT 'ahi'");
                // SDD-026: the STR's own copy beside the shared, computed columns.
                // SDD-033 D1: the STR's copy of the percentiles ours also fill.
                for (const char* col : {"ahi_str FLOAT", "hi_str FLOAT", "ai_str FLOAT", "oai_str FLOAT",
                                        "cai_str FLOAT", "uai_str FLOAT", "rin_str FLOAT",
                                        "duration_minutes_str FLOAT", "index_source TEXT",
                                        "leak_50_str FLOAT", "leak_95_str FLOAT",
                                        "mask_press_50_str FLOAT", "spo2_50_str FLOAT",
                                        // Issue #56: the night's therapy pressure (PLD Press).
                                        "therapy_press_50 FLOAT", "therapy_press_95 FLOAT",
                                        "therapy_press_max FLOAT",
                                        // SDD-085: a machine's own leak figure whose unit is
                                        // not confirmed (a prisma over Bluetooth), never in
                                        // the L/min leak columns.
                                        "leak_raw_50 FLOAT", "leak_raw_95 FLOAT", "leak_raw_max FLOAT",
                                        // SDD-082 B10: the STR's settings.
                                        "family INT DEFAULT 0", "apap_min_pressure FLOAT",
                                        "apap_max_pressure FLOAT", "bl_min_epap FLOAT",
                                        "bl_max_ipap FLOAT", "bl_ps FLOAT", "bl_ipap FLOAT",
                                        "bl_epap FLOAT"}) {
                    txn.exec(std::string("ALTER TABLE cpap_daily_summary ADD COLUMN IF NOT EXISTS ") + col);
                }
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS avg_epr_pressure FLOAT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS avg_snore FLOAT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS leak_p50 FLOAT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS leak_p95 FLOAT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS avg_leak_rate FLOAT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS max_leak_rate FLOAT");
                // ASV-specific
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS avg_target_ventilation FLOAT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS therapy_mode INT");
                // PLD columns on cpap_calculated_metrics (per-minute)
                txn.exec("ALTER TABLE cpap_calculated_metrics ADD COLUMN IF NOT EXISTS mask_pressure FLOAT");
                txn.exec("ALTER TABLE cpap_calculated_metrics ADD COLUMN IF NOT EXISTS epr_pressure FLOAT");
                txn.exec("ALTER TABLE cpap_calculated_metrics ADD COLUMN IF NOT EXISTS snore_index FLOAT");
                txn.exec("ALTER TABLE cpap_calculated_metrics ADD COLUMN IF NOT EXISTS target_ventilation FLOAT");
                // SDD-030: PLD Press, the delivered pressure (IPAP on a bi-level)
                txn.exec("ALTER TABLE cpap_calculated_metrics ADD COLUMN IF NOT EXISTS therapy_pressure FLOAT");
                txn.commit();
                std::cout << "  DB: v2.0.0 migration (PLD/ASV columns) applied" << std::endl;
            } catch (...) {
                // Tables may not exist yet — ignore
            }

            // Auto-migrate v2.2.0: advanced signal analysis (desat + breaths)
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS spo2_drops INT");
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS odi FLOAT");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_breaths (
                        id                SERIAL PRIMARY KEY,
                        session_id        INTEGER NOT NULL REFERENCES cpap_sessions(id) ON DELETE CASCADE,
                        onset             TIMESTAMP NOT NULL,
                        tidal_volume      REAL,
                        inspiratory_time  REAL,
                        expiratory_time   REAL,
                        flow_limitation   REAL,
                        UNIQUE (session_id, onset)
                    )
                )");
                txn.commit();
                std::cout << "  DB: v2.2.0 migration (desat + breaths) applied" << std::endl;
            } catch (...) {
                // Tables may not exist yet — ignore
            }

            // SDD-047 D2: the unclassified apnea (ResMed's bare "Apnea") counts
            // toward the AHI and was never stored, so a night's index could
            // not be built from its typed counts. No default: NULL is "not
            // counted yet", and a row that predates the column is counted from
            // its own stored events, once. Every save after this writes the
            // parser's count. As on SQLite and MySQL.
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_session_metrics ADD COLUMN IF NOT EXISTS unclassified_apneas INT");
                txn.exec(R"(
                    UPDATE cpap_session_metrics m
                       SET unclassified_apneas = (SELECT COUNT(*) FROM cpap_events e
                                                   WHERE e.session_id = m.session_id
                                                     AND e.event_type = 'Apnea')
                     WHERE m.unclassified_apneas IS NULL
                )");
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "  DB: unclassified_apneas migration failed: " << e.what() << std::endl;
            }

            // Auto-migrate v2.1.0: AI summaries table
            try {
                pqxx::work txn(*conn_);
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_summaries (
                        id              SERIAL PRIMARY KEY,
                        device_id       TEXT NOT NULL,
                        period          TEXT NOT NULL CHECK (period IN ('daily', 'weekly', 'monthly')),
                        range_start     DATE NOT NULL,
                        range_end       DATE NOT NULL,
                        nights_count    INT NOT NULL DEFAULT 1,
                        avg_ahi         DOUBLE PRECISION,
                        avg_usage_hours DOUBLE PRECISION,
                        compliance_pct  DOUBLE PRECISION,
                        summary_text    TEXT NOT NULL,
                        created_at      TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                    )
                )");
                txn.exec(R"(
                    CREATE INDEX IF NOT EXISTS idx_cpap_summaries_device_period
                    ON cpap_summaries (device_id, period, range_end DESC)
                )");
                txn.commit();
                std::cout << "  DB: v2.1.0 migration (cpap_summaries table) applied" << std::endl;
            } catch (...) {}

            // SDD-013: what wrote the summary ('llm' or 'local'). A row stored
            // before the column existed came from the configured LLM.
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_summaries ADD COLUMN IF NOT EXISTS source TEXT NOT NULL DEFAULT 'llm'");
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "  DB: SDD-013 summary source migration failed: " << e.what() << std::endl;
            }
            // SDD-013 D-701-3: the fact block a local summary was written
            // from, so a night announced again with the same facts is not
            // summarized twice. NULL for every other row.
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_summaries ADD COLUMN IF NOT EXISTS facts TEXT");
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "  DB: SDD-013 summary facts migration failed: " << e.what() << std::endl;
            }

            // Auto-migrate v2.2.0: Oximetry tables (O2 Ring)
            try {
                pqxx::work txn(*conn_);
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS oximetry_sessions (
                        id                  SERIAL PRIMARY KEY,
                        device_id           TEXT NOT NULL,
                        filename            TEXT UNIQUE NOT NULL,
                        start_time          TIMESTAMP NOT NULL,
                        end_time            TIMESTAMP NOT NULL,
                        duration_seconds    INT,
                        sample_interval     DOUBLE PRECISION,
                        avg_spo2            DOUBLE PRECISION,
                        min_spo2            DOUBLE PRECISION,
                        spo2_baseline       DOUBLE PRECISION,
                        time_below_90       DOUBLE PRECISION,
                        time_below_88       DOUBLE PRECISION,
                        odi_3pct            DOUBLE PRECISION,
                        desat_count         INT,
                        avg_hr              DOUBLE PRECISION,
                        min_hr              INT,
                        max_hr              INT,
                        valid_samples       INT,
                        total_samples       INT,
                        cpap_session_date   TEXT,
                        source              TEXT,
                        device_name         TEXT,
                        created_at          TIMESTAMP DEFAULT CURRENT_TIMESTAMP
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS oximetry_samples (
                        id                      SERIAL PRIMARY KEY,
                        oximetry_session_id     INT REFERENCES oximetry_sessions(id) ON DELETE CASCADE,
                        timestamp               TIMESTAMP NOT NULL,
                        spo2                    INT,
                        heart_rate              INT,
                        motion                  INT,
                        vibration               INT,
                        valid                   BOOLEAN,
                        source                  TEXT DEFAULT 'vld'
                    )
                )");
                txn.exec("CREATE INDEX IF NOT EXISTS idx_oximetry_samples_session ON oximetry_samples(oximetry_session_id)");
                txn.commit();
                std::cout << "  DB: v2.2.0 migration (oximetry tables) applied" << std::endl;
            } catch (...) {}

            // SDD-078 D3: where each recording came from. A recording stored
            // before it had a source reads as the ring's, or as an upload
            // where the upload page stored it.
            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE oximetry_sessions ADD COLUMN IF NOT EXISTS source TEXT");
                txn.exec("ALTER TABLE oximetry_sessions ADD COLUMN IF NOT EXISTS device_name TEXT");
                txn.exec(sql::oxiSourceBackfill());
                txn.commit();
            } catch (const std::exception& e) {
                std::cerr << "  DB: SDD-078 oximetry source migration failed: " << e.what() << std::endl;
            }

            // Auto-migrate: split ResMed's lifetime PatientHours counter out of
            // patient_hours, which two writers had been filling with two
            // different quantities.
            //
            // The repair is guarded on patient_hours > 24, which no day's usage
            // can reach, so it can only ever touch a row the STR path wrote the
            // counter into. That also makes it idempotent: after it runs the
            // rows no longer match. duration_minutes is the honest per-day
            // source and is what the session writer already used.
            // SDD-020: what ResMed's own servers say about the same nights.
            // Kept strictly apart from cpap_daily_summary, which is what OUR
            // parser read off the card. Joining them for display is the point;
            // mixing them in one table would destroy the provenance that makes
            // the comparison mean anything.
            try {
                pqxx::work txn(*conn_);
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_myair_records (
                        record_date      DATE PRIMARY KEY,
                        total_usage_min  FLOAT DEFAULT 0,
                        sleep_score      INT DEFAULT 0,
                        usage_score      INT DEFAULT 0,
                        ahi_score        INT DEFAULT 0,
                        mask_score       INT DEFAULT 0,
                        leak_score       INT DEFAULT 0,
                        ahi              FLOAT DEFAULT 0,
                        mask_pair_count  INT DEFAULT 0,
                        leak_percentile  FLOAT DEFAULT 0,
                        -- 0 when ResMed returned an all-zero night, which means
                        -- THEY HAVE NO DATA for that date rather than that the
                        -- patient did not sleep. Averaging the two together
                        -- would report a wall of zeroes as bad therapy.
                        has_data         INT DEFAULT 0,
                        fetched_at       TIMESTAMP DEFAULT NOW()
                    )
                )");
                txn.commit();
            } catch (...) {}

            try {
                pqxx::work txn(*conn_);
                txn.exec("ALTER TABLE cpap_daily_summary ADD COLUMN IF NOT EXISTS machine_hours FLOAT");
                const auto res = txn.exec(
                    "UPDATE cpap_daily_summary"
                    "   SET machine_hours = patient_hours,"
                    "       patient_hours = duration_minutes / 60.0"
                    " WHERE patient_hours > 24");
                txn.commit();
                if (res.affected_rows() > 0) {
                    std::cout << "  DB: repaired " << res.affected_rows()
                              << " daily row(s) holding the machine counter in patient_hours"
                              << std::endl;
                }
            } catch (const std::exception& e) {
                std::cerr << "  DB: machine_hours migration skipped: " << e.what() << std::endl;
            }

            // Auto-migrate SDD-004: equipment profiles, items and supply types.
            // Keep in lockstep with scripts/schema.sql — drift here is what forced v4.4.10.
            try {
                pqxx::work txn(*conn_);
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_equipment_types (
                        id                          SERIAL PRIMARY KEY,
                        type_key                    TEXT NOT NULL UNIQUE,
                        label                       TEXT NOT NULL,
                        category                    TEXT NOT NULL CHECK (category IN ('machine','accessory')),
                        default_replace_after_days  INT,
                        is_system                   BOOLEAN NOT NULL DEFAULT FALSE,
                        active                      BOOLEAN NOT NULL DEFAULT TRUE,
                        created_at                  TIMESTAMPTZ NOT NULL DEFAULT NOW(),
                        updated_at                  TIMESTAMPTZ NOT NULL DEFAULT NOW()
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_equipment_profiles (
                        id          SERIAL PRIMARY KEY,
                        client_uuid TEXT,
                        name        TEXT NOT NULL,
                        active      BOOLEAN NOT NULL DEFAULT TRUE,
                        deleted     BOOLEAN NOT NULL DEFAULT FALSE,
                        created_at  TIMESTAMPTZ NOT NULL DEFAULT NOW(),
                        updated_at  TIMESTAMPTZ NOT NULL DEFAULT NOW()
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_equipment_items (
                        id                 SERIAL PRIMARY KEY,
                        profile_id         INTEGER NOT NULL
                                           REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
                        client_uuid        TEXT,
                        type_key           TEXT NOT NULL,
                        category           TEXT NOT NULL DEFAULT 'accessory',
                        brand              TEXT,
                        model              TEXT,
                        variant            TEXT,
                        started_using_at   TIMESTAMPTZ,
                        replace_after_days INT,
                        notes              TEXT,
                        active             BOOLEAN NOT NULL DEFAULT TRUE,
                        deleted            BOOLEAN NOT NULL DEFAULT FALSE,
                        created_at         TIMESTAMPTZ NOT NULL DEFAULT NOW(),
                        updated_at         TIMESTAMPTZ NOT NULL DEFAULT NOW()
                    )
                )");
                // client_uuid is only for optional cloud sync; NULL offline, unique when set
                txn.exec(R"(
                    CREATE UNIQUE INDEX IF NOT EXISTS uq_cpap_equipment_profiles_uuid
                    ON cpap_equipment_profiles(client_uuid) WHERE client_uuid IS NOT NULL
                )");
                // Same for items: without this a replayed sync double-inserts
                txn.exec(R"(
                    CREATE UNIQUE INDEX IF NOT EXISTS uq_cpap_equipment_items_uuid
                    ON cpap_equipment_items(client_uuid) WHERE client_uuid IS NOT NULL
                )");
                // HARD RULE: at most one live machine per profile
                txn.exec(R"(
                    CREATE UNIQUE INDEX IF NOT EXISTS uq_cpap_equipment_one_machine
                    ON cpap_equipment_items(profile_id)
                    WHERE category = 'machine' AND active AND NOT deleted
                )");
                txn.exec(R"(
                    CREATE INDEX IF NOT EXISTS idx_cpap_equipment_items_profile
                    ON cpap_equipment_items(profile_id)
                )");
                // Seed system types verbatim from the app's supply_defaults.dart so
                // local, cloud and app all compute identical due dates.
                txn.exec(R"(
                    INSERT INTO cpap_equipment_types
                        (type_key, label, category, default_replace_after_days, is_system, active)
                    VALUES
                        ('machine',    'Machine',    'machine',   NULL, TRUE, TRUE),
                        ('mask',       'Mask',       'accessory',   90, TRUE, TRUE),
                        ('tubing',     'Tubing',     'accessory',   90, TRUE, TRUE),
                        ('filter',     'Filter',     'accessory',   30, TRUE, TRUE),
                        ('humidifier', 'Humidifier', 'accessory',  180, TRUE, TRUE),
                        ('headgear',   'Headgear',   'accessory',  180, TRUE, TRUE)
                    ON CONFLICT (type_key) DO NOTHING
                )");

                // ── SDD-007: cleaning schedules ─────────────────────────────
                // The WASH half of upkeep, deliberately separate from supplies:
                // a mask is REPLACED every 90 days and WIPED every day, and one
                // interval cannot mean both. Mirrors the cloud's SDD-043 tables
                // minus user_id, since this repo is single-household.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cleaning_task_types (
                        id                    SERIAL PRIMARY KEY,
                        task_key              VARCHAR(32) NOT NULL UNIQUE,
                        label                 VARCHAR(64) NOT NULL,
                        applies_to_type_key   VARCHAR(32),
                        default_interval_days INTEGER NOT NULL,
                        is_system             BOOLEAN NOT NULL DEFAULT FALSE,
                        active                BOOLEAN NOT NULL DEFAULT TRUE,
                        created_at            TIMESTAMP DEFAULT CURRENT_TIMESTAMP
                    )
                )");
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cleaning_tasks (
                        id             SERIAL PRIMARY KEY,
                        profile_id     INTEGER NOT NULL
                            REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
                        item_id        INTEGER
                            REFERENCES cpap_equipment_items(id) ON DELETE SET NULL,
                        client_uuid    VARCHAR(64),
                        task_key       VARCHAR(32) NOT NULL,
                        label          VARCHAR(64) NOT NULL,
                        interval_days  INTEGER NOT NULL CHECK (interval_days > 0),
                        time_minutes   INTEGER NOT NULL DEFAULT 510
                            CHECK (time_minutes BETWEEN 0 AND 1439),
                        start_date     VARCHAR(10) NOT NULL,
                        enabled        BOOLEAN NOT NULL DEFAULT FALSE,
                        last_done_at   TIMESTAMP,
                        deleted        BOOLEAN NOT NULL DEFAULT FALSE,
                        created_at     TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
                        updated_at     TIMESTAMP DEFAULT CURRENT_TIMESTAMP
                    )
                )");
                txn.exec(R"(
                    CREATE INDEX IF NOT EXISTS idx_cleaning_tasks_profile
                    ON cleaning_tasks(profile_id) WHERE NOT deleted
                )");
                txn.exec(R"(
                    CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_uuid
                    ON cleaning_tasks(client_uuid) WHERE client_uuid IS NOT NULL
                )");
                // /suggest is idempotent on this pair, and the UNIQUE index is
                // what makes that true under a concurrent caller rather than
                // only under a well-behaved one.
                txn.exec(R"(
                    CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_profile_key
                    ON cleaning_tasks(profile_id, task_key) WHERE NOT deleted
                )");
                // SDD-008: one row per date folder on the card, recording
                // whether the night's FILES all arrived. Derived state about a
                // transfer, not user data: rebuildable from the card, never
                // synced, safe to wipe. date_folder is the natural key, so a
                // re-scan updates in place instead of duplicating a night.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_sync_folders (
                        date_folder     VARCHAR(8) PRIMARY KEY,
                        files_listed    BOOLEAN NOT NULL DEFAULT FALSE,
                        complete        BOOLEAN NOT NULL DEFAULT FALSE,
                        stable          BOOLEAN NOT NULL DEFAULT FALSE,
                        last_total_size BIGINT  NOT NULL DEFAULT -1,
                        last_file_count INTEGER NOT NULL DEFAULT -1,
                        str_due         BOOLEAN NOT NULL DEFAULT FALSE,
                        str_day         VARCHAR(8),
                        sidecars_due    BOOLEAN NOT NULL DEFAULT FALSE,
                        resync_size     BIGINT  NOT NULL DEFAULT -1,
                        resync_count    INTEGER NOT NULL DEFAULT 0,
                        updated_at      TIMESTAMP DEFAULT CURRENT_TIMESTAMP
                    )
                )");
                // The sweep asks for outstanding debt every burst.
                txn.exec(R"(
                    CREATE INDEX IF NOT EXISTS idx_sync_folders_debt
                    ON cpap_sync_folders(str_due, sidecars_due)
                )");
                // platform SDD-059 D5: what CpapDash has acknowledged, per
                // card file. A row moves only on a file_ack with ok; a fresh
                // connection resumes from it.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpapdash_sent (
                        root        VARCHAR(255) NOT NULL,
                        path        VARCHAR(255) NOT NULL,
                        machine     VARCHAR(64)  NOT NULL,
                        acked_to    BIGINT       NOT NULL,
                        acked_md5   CHAR(32)     NOT NULL,
                        updated_at  VARCHAR(32)  NOT NULL,
                        PRIMARY KEY (root, path)
                    )
                )");
                // SDD-079 D3: the source CpapDash was told for each file. No
                // default: NULL is a row from before 7.0.0, which gets one
                // source note.
                txn.exec("ALTER TABLE cpapdash_sent ADD COLUMN IF NOT EXISTS source VARCHAR(16) NULL");
                // SDD-029: nights an operator removed; every re-ingest path
                // consults it. night is YYYYMMDD (strDayForSessionStart).
                // Reparse clears the row.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_removed_nights (
                        device_id   VARCHAR(64) NOT NULL,
                        night       VARCHAR(8)  NOT NULL,
                        removed_at  TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
                        PRIMARY KEY (device_id, night)
                    )
                )");
                // SDD-086 D4: where the read of a growing prisma run stopped,
                // per run file. removeNight drops a night's rows with it.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_prisma_cursors (
                        device_id      VARCHAR(64)  NOT NULL,
                        run            VARCHAR(128) NOT NULL,
                        file           VARCHAR(16)  NOT NULL,
                        night          VARCHAR(8)   NOT NULL,
                        session_start  VARCHAR(19)  NOT NULL DEFAULT '',
                        position       BIGINT       NOT NULL DEFAULT 0,
                        done           BIGINT       NOT NULL DEFAULT 0,
                        file_size      BIGINT       NOT NULL DEFAULT 0,
                        file_mtime_ns  BIGINT       NOT NULL DEFAULT 0,
                        closed         INT          NOT NULL DEFAULT 0,
                        updated_at     TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
                        PRIMARY KEY (device_id, run, file)
                    )
                )");
                txn.exec("CREATE INDEX IF NOT EXISTS idx_prisma_cursors_night"
                         " ON cpap_prisma_cursors(device_id, night)");
                // Report jobs. ReportGeneratorService and BaseReportGenerator have
                // always read and written this table, but nothing ever created it,
                // so every PDF request died on
                //   ERROR: relation "cpap_reports" does not exist
                // and the failure only surfaced in the database log. Reported by
                // todd3835 alongside hms-cpap issue #21.
                //
                // status is pending -> ready | error; completed_at is set when it
                // reaches either of the latter two.
                txn.exec(R"(
                    CREATE TABLE IF NOT EXISTS cpap_reports (
                        id            SERIAL PRIMARY KEY,
                        device_id     TEXT NOT NULL,
                        range_start   DATE,
                        range_end     DATE,
                        nights_count  INTEGER,
                        filename      TEXT,
                        filepath      TEXT,
                        status        TEXT NOT NULL DEFAULT 'pending',
                        error_msg     TEXT,
                        created_at    TIMESTAMP DEFAULT NOW(),
                        completed_at  TIMESTAMP
                    )
                )");
                // listReports() is per device, newest first.
                txn.exec(R"(
                    CREATE INDEX IF NOT EXISTS idx_cpap_reports_device_created
                    ON cpap_reports(device_id, created_at DESC)
                )");
                // SDD-082: the rule a compliance report was judged against.
                txn.exec("ALTER TABLE cpap_reports ADD COLUMN IF NOT EXISTS rule TEXT");
                // The seven presets from SDD-043, verbatim, so a user running
                // both stacks sees one vocabulary.
                txn.exec(R"(
                    INSERT INTO cleaning_task_types
                        (task_key, label, applies_to_type_key, default_interval_days, is_system)
                    VALUES
                        ('mask_wipe',        'Wipe the mask cushion',         'mask',        1, TRUE),
                        ('mask_wash',        'Wash the mask and cushion',     'mask',        7, TRUE),
                        ('headgear_wash',    'Wash the headgear',             'headgear',    7, TRUE),
                        ('tubing_wash',      'Wash the tubing',               'tubing',      7, TRUE),
                        ('humidifier_empty', 'Empty and rinse the water tub', 'humidifier',  1, TRUE),
                        ('humidifier_wash',  'Wash the water tub',            'humidifier',  7, TRUE),
                        ('filter_check',     'Check the filter',              'filter',     30, TRUE)
                    ON CONFLICT (task_key) DO NOTHING
                )");

                txn.commit();
                std::cout << "  DB: SDD-004 migration (equipment tables) applied" << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "DB: SDD-004 equipment migration failed: " << e.what() << std::endl;
            }

            health::model().databaseAnswered();   // SDD-084: a connect, or a reconnect
            return true;
        }
    } catch (const std::exception& e) {
        std::cerr << "❌ DB: Connection failed: " << e.what() << std::endl;
    }

    health::model().databaseFailed();
    return false;
}

void DatabaseService::disconnect() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (conn_ && conn_->is_open()) {
        conn_.reset();
        std::cout << "🔌 DB: Disconnected" << std::endl;
    }
}

bool DatabaseService::isConnected() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return conn_ && conn_->is_open();
}

bool DatabaseService::ensureConnection() {
    if (isConnected()) {
        return true;
    }
    // Never under replaceNight()'s open transaction: a new connection would
    // destroy the one it lives on. The night fails and rolls back instead.
    if (night_txn_) return false;

    std::cout << "⚠️  DB: Connection lost, reconnecting..." << std::endl;
    return connect();
}

void DatabaseService::upsertDevice(pqxx::work& work, const CPAPSession& session) {
    std::string query = R"(
        INSERT INTO cpap_devices (device_id, device_name, serial_number, model_id, version_id, last_seen)
        VALUES ($1, $2, $3, $4, $5, CURRENT_TIMESTAMP)
        ON CONFLICT (device_id) DO UPDATE
        SET device_name = EXCLUDED.device_name,
            serial_number = EXCLUDED.serial_number,
            model_id = EXCLUDED.model_id,
            version_id = EXCLUDED.version_id,
            last_seen = CURRENT_TIMESTAMP
    )";

    work.exec_params(query,
        session.device_id,
        session.device_name,
        session.serial_number,
        session.model_id.value_or(0),
        session.version_id.value_or(0)
    );
}

int DatabaseService::insertSession(pqxx::work& work, const CPAPSession& session) {
    // Convert time_point to string
    auto start_time_t = std::chrono::system_clock::to_time_t(session.session_start.value());
    std::tm* start_tm = cpapWall(&start_time_t);
    std::ostringstream start_oss;
    start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

    // session_end is intentionally never written here — markSessionCompleted() owns it.
    // Writing it from EDF data would pre-empt the IS NULL guard in markSessionCompleted
    // and prevent the LLM summary from firing.
    std::string query = R"(
        INSERT INTO cpap_sessions (device_id, session_start, session_end, duration_seconds, data_records,
                                   brp_file_path, eve_file_path, sad_file_path, pld_file_path, csl_file_path,
                                   machine_offset_s)
        VALUES ($1, $2, NULL, $3, $4, $5, $6, $7, $8, $9, $10)
        ON CONFLICT (device_id, session_start) DO UPDATE
        SET machine_offset_s = EXCLUDED.machine_offset_s,
            duration_seconds = GREATEST(cpap_sessions.duration_seconds, EXCLUDED.duration_seconds),
            data_records = GREATEST(cpap_sessions.data_records, EXCLUDED.data_records),
            brp_file_path = EXCLUDED.brp_file_path,
            eve_file_path = EXCLUDED.eve_file_path,
            sad_file_path = EXCLUDED.sad_file_path,
            pld_file_path = EXCLUDED.pld_file_path,
            csl_file_path = EXCLUDED.csl_file_path
        RETURNING id
    )";

    auto result = work.exec_params(query,
        session.device_id,
        start_oss.str(),
        session.duration_seconds.value_or(0),
        session.data_records,
        session.brp_file_path.value_or(""),
        session.eve_file_path.value_or(""),
        session.sad_file_path.value_or(""),
        session.pld_file_path.value_or(""),
        session.csl_file_path.value_or(""),
        static_cast<long long>(machine_clocks::offsetAtWall(
            session.device_id, wall::seconds(session.session_start.value())))
    );

    return result[0][0].as<int>();
}

void DatabaseService::insertBreathingSummaries(pqxx::work& work, int session_id,
                                                const std::vector<BreathingSummary>& summaries) {
    if (summaries.empty()) return;

    // Batch insert for performance
    std::ostringstream query;
    query << "INSERT INTO cpap_breathing_summary "
          << "(session_id, timestamp, avg_flow_rate, max_flow_rate, min_flow_rate, "
          << "avg_pressure, max_pressure, min_pressure) VALUES ";

    // One row per minute in the statement, the last one given: ON CONFLICT DO
    // UPDATE refuses a statement that names the same row twice.
    std::map<std::string, std::size_t> last_of_minute;
    for (size_t i = 0; i < summaries.size(); ++i) {
        auto t = std::chrono::system_clock::to_time_t(summaries[i].timestamp);
        std::ostringstream oss;
        oss << std::put_time(cpapWall(&t), "%Y-%m-%d %H:%M:%S");
        last_of_minute[oss.str()] = i;
    }

    bool first_row = true;
    for (const auto& [stamp, i] : last_of_minute) {
        const auto& s = summaries[i];
        if (!first_row) query << ", ";
        first_row = false;

        // A minute the parser marks unmeasured carries 0 placeholders, not
        // readings: it is stored as NULL, so no chart or average reads a 0.
        auto measured = [](bool m, double v) {
            if (!m) return std::string("NULL");
            std::ostringstream o;   // the stream's default format, as before
            o << v;
            return o.str();
        };
        query << "(" << session_id << ", '" << stamp << "', "
              << measured(s.flow_measured, s.avg_flow_rate) << ", "
              << measured(s.flow_measured, s.max_flow_rate) << ", "
              << measured(s.flow_measured, s.min_flow_rate) << ", "
              << measured(s.pressure_measured, s.avg_pressure) << ", "
              << measured(s.pressure_measured, s.max_pressure) << ", "
              << measured(s.pressure_measured, s.min_pressure) << ")";
    }

    // The newest write of a minute wins. A session saved again as it grows
    // (a Luna's .000 handed on mid-minute) brings the minute it cut short,
    // now whole; keeping the first write left that minute partial for good.
    query << " ON CONFLICT (session_id, timestamp) DO UPDATE SET"
          << " avg_flow_rate = EXCLUDED.avg_flow_rate,"
          << " max_flow_rate = EXCLUDED.max_flow_rate,"
          << " min_flow_rate = EXCLUDED.min_flow_rate,"
          << " avg_pressure = EXCLUDED.avg_pressure,"
          << " max_pressure = EXCLUDED.max_pressure,"
          << " min_pressure = EXCLUDED.min_pressure";
    work.exec(query.str());
}

void DatabaseService::insertEvents(pqxx::work& work, int session_id,
                                    const std::vector<CPAPEvent>& events) {
    if (events.empty()) return;

    // Batched; every value quoted as the text a bound parameter would carry.
    insertInBatches(work, events.size(),
        "INSERT INTO cpap_events (session_id, event_type, event_timestamp, duration_seconds, details) VALUES ",
        " ON CONFLICT (session_id, event_timestamp) DO NOTHING",
        [&](std::size_t i) {
            const auto& event = events[i];
            return "(" + work.quote(session_id) + ", " +
                   work.quote(eventTypeToString(event.event_type)) + ", " +
                   work.quote(cpapWallText(event.timestamp)) + ", " +
                   work.quote(event.duration_seconds) + ", " +
                   work.quote(event.details.value_or("")) + ")";
        });
}

void DatabaseService::insertDesaturations(pqxx::work& work, int session_id,
                                          const std::vector<DesatEvent>& desats) {
    if (desats.empty()) return;
    insertInBatches(work, desats.size(),
        "INSERT INTO cpap_events (session_id, event_type, event_timestamp, duration_seconds, details) VALUES ",
        " ON CONFLICT (session_id, event_timestamp) DO NOTHING",
        [&](std::size_t i) {
            const auto& d = desats[i];
            char details[96];
            std::snprintf(details, sizeof(details), "{\"nadir\":%.1f,\"depth\":%.1f}", d.nadir, d.depth);
            return "(" + work.quote(session_id) + ", 'Desaturation', " +
                   work.quote(cpapWallText(d.onset)) + ", " +
                   work.quote(d.duration_seconds) + ", " +
                   work.quote(std::string(details)) + ")";
        });
}

// SDD-001: the session's stored desaturations, before a save writes them again.
void DatabaseService::deleteDesaturations(pqxx::work& work, int session_id) {
    work.exec_params(
        "DELETE FROM cpap_events WHERE session_id = $1 AND event_type = 'Desaturation'",
        session_id);
}

void DatabaseService::insertBreaths(pqxx::work& work, int session_id,
                                    const std::vector<Breath>& breaths) {
    if (breaths.empty()) return;
    // Batched: a night's thousands of breaths were one round trip each.
    insertInBatches(work, breaths.size(),
        "INSERT INTO cpap_breaths"
        " (session_id, onset, tidal_volume, inspiratory_time, expiratory_time, flow_limitation) VALUES ",
        " ON CONFLICT (session_id, onset) DO NOTHING",
        [&](std::size_t i) {
            const auto& b = breaths[i];
            return "(" + work.quote(session_id) + ", " + work.quote(cpapWallText(b.onset)) + ", " +
                   work.quote(b.tidal_volume) + ", " + work.quote(b.inspiratory_time) + ", " +
                   work.quote(b.expiratory_time) + ", " + work.quote(b.flow_limitation) + ")";
        });
}

void DatabaseService::insertVitals(pqxx::work& work, int session_id,
                                    const std::vector<CPAPVitals>& vitals) {
    if (vitals.empty()) return;

    // Batch insert for performance (vitals can be large - 1 per second)
    // Use ON CONFLICT DO NOTHING to avoid duplicates when re-parsing growing files
    std::ostringstream query;
    query << "INSERT INTO cpap_vitals (session_id, timestamp, spo2, heart_rate) VALUES ";

    for (size_t i = 0; i < vitals.size(); ++i) {
        const auto& v = vitals[i];

        auto time_t = std::chrono::system_clock::to_time_t(v.timestamp);
        std::tm* tm = cpapWall(&time_t);
        std::ostringstream oss;
        oss << std::put_time(tm, "%Y-%m-%d %H:%M:%S");

        query << "(" << session_id << ", '" << oss.str() << "', ";

        if (v.spo2.has_value()) {
            query << v.spo2.value();
        } else {
            query << "NULL";
        }

        query << ", ";

        if (v.heart_rate.has_value()) {
            query << v.heart_rate.value();
        } else {
            query << "NULL";
        }

        query << ")";

        if (i < vitals.size() - 1) {
            query << ", ";
        }
    }

    query << " ON CONFLICT (session_id, timestamp) DO NOTHING";
    work.exec(query.str());
}

void DatabaseService::insertSessionMetrics(pqxx::work& work, int session_id,
                                            const SessionMetrics& metrics) {
    std::string query = R"(
        INSERT INTO cpap_session_metrics
        (session_id, total_events, ahi, obstructive_apneas, central_apneas, hypopneas, reras, clear_airway_apneas,
         avg_spo2, min_spo2, avg_heart_rate, max_heart_rate, min_heart_rate,
         avg_mask_pressure, avg_epr_pressure, avg_snore, leak_p50, leak_p95, avg_leak_rate, max_leak_rate,
         avg_target_ventilation, therapy_mode, spo2_drops, odi, index_kind, unclassified_apneas)
        VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13,
                $14, $15, $16, $17, $18, $19, $20, $21, $22, $23, $24, $25, $26)
        ON CONFLICT (session_id) DO UPDATE
        SET total_events = EXCLUDED.total_events,
            ahi = EXCLUDED.ahi,
            index_kind = EXCLUDED.index_kind,
            obstructive_apneas = EXCLUDED.obstructive_apneas,
            central_apneas = EXCLUDED.central_apneas,
            hypopneas = EXCLUDED.hypopneas,
            reras = EXCLUDED.reras,
            clear_airway_apneas = EXCLUDED.clear_airway_apneas,
            unclassified_apneas = EXCLUDED.unclassified_apneas,
            avg_spo2 = EXCLUDED.avg_spo2,
            min_spo2 = EXCLUDED.min_spo2,
            avg_heart_rate = EXCLUDED.avg_heart_rate,
            max_heart_rate = EXCLUDED.max_heart_rate,
            min_heart_rate = EXCLUDED.min_heart_rate,
            avg_mask_pressure = EXCLUDED.avg_mask_pressure,
            avg_epr_pressure = EXCLUDED.avg_epr_pressure,
            avg_snore = EXCLUDED.avg_snore,
            leak_p50 = EXCLUDED.leak_p50,
            leak_p95 = EXCLUDED.leak_p95,
            avg_leak_rate = EXCLUDED.avg_leak_rate,
            max_leak_rate = EXCLUDED.max_leak_rate,
            avg_target_ventilation = EXCLUDED.avg_target_ventilation,
            therapy_mode = EXCLUDED.therapy_mode,
            spo2_drops = EXCLUDED.spo2_drops,
            odi = EXCLUDED.odi
    )";

    work.exec_params(query,
        session_id,
        metrics.total_events,
        metrics.ahi,
        metrics.obstructive_apneas,
        metrics.central_apneas,
        metrics.hypopneas,
        metrics.reras,
        metrics.clear_airway_apneas,
        metrics.avg_spo2.value_or(0),
        metrics.min_spo2.value_or(0),
        metrics.avg_heart_rate.value_or(0),
        metrics.max_heart_rate.value_or(0),
        metrics.min_heart_rate.value_or(0),
        metrics.avg_mask_pressure.value_or(0),
        metrics.avg_epr_pressure.value_or(0),
        metrics.avg_snore.value_or(0),
        metrics.leak_p50.value_or(0),
        metrics.leak_p95.value_or(0),
        metrics.avg_leak_rate.value_or(0),
        metrics.max_leak_rate.value_or(0),
        metrics.avg_target_ventilation.value_or(0),
        metrics.therapy_mode.value_or(0),
        metrics.spo2_drops.value_or(0),
        metrics.odi.value_or(0),
        // SDD-024. Text, matching the other two backends, so the column reads
        // the same wherever you look at it.
        std::string(metrics.index_kind == SessionMetrics::IndexKind::AHI
                        ? "ahi" : "ungraded"),
        metrics.unclassified_apneas   // SDD-047 D2
    );
}

void DatabaseService::insertCalculatedMetrics(pqxx::work& work, int session_id,
                                                const std::vector<BreathingSummary>& summaries) {
    if (summaries.empty()) return;

    // Only insert summaries that have calculated metrics (BRP or PLD derived)
    std::vector<const BreathingSummary*> with_metrics;
    for (const auto& s : summaries) {
        // leak_rate, ie_ratio, epr_pressure and therapy_pressure belong here
        // too: a Löwenstein reports no respiratory rate and no tidal volume, so
        // without them every one of its minutes was dropped (issue 15).
        if (s.respiratory_rate.has_value() || s.tidal_volume.has_value() ||
            s.minute_ventilation.has_value() || s.flow_limitation.has_value() ||
            s.mask_pressure.has_value() || s.snore_index.has_value() ||
            s.target_ventilation.has_value() || s.leak_rate.has_value() ||
            s.ie_ratio.has_value() || s.epr_pressure.has_value() ||
            s.therapy_pressure.has_value()) {
            with_metrics.push_back(&s);
        }
    }

    if (with_metrics.empty()) return;

    // One row per minute in the statement, the last one given: ON CONFLICT DO
    // UPDATE refuses a statement that names the same row twice, and the whole
    // session's save failed with it.
    {
        std::map<std::string, const BreathingSummary*> last_of_minute;
        for (const auto* s : with_metrics) {
            auto t = std::chrono::system_clock::to_time_t(s->timestamp);
            std::ostringstream oss;
            oss << std::put_time(cpapWall(&t), "%Y-%m-%d %H:%M:%S");
            last_of_minute[oss.str()] = s;
        }
        with_metrics.clear();
        for (const auto& [stamp, s] : last_of_minute) with_metrics.push_back(s);
    }

    // Batch insert for performance
    std::ostringstream query;
    query << "INSERT INTO cpap_calculated_metrics "
          << "(session_id, timestamp, respiratory_rate, tidal_volume, minute_ventilation, "
          << "inspiratory_time, expiratory_time, ie_ratio, flow_limitation, leak_rate, "
          << "flow_p95, flow_p90, pressure_p95, pressure_p90, "
          << "mask_pressure, epr_pressure, snore_index, target_ventilation, "
          << "therapy_pressure) VALUES ";

    for (size_t i = 0; i < with_metrics.size(); ++i) {
        const auto& s = *with_metrics[i];

        auto time_t = std::chrono::system_clock::to_time_t(s.timestamp);
        std::tm* tm = cpapWall(&time_t);
        std::ostringstream oss;
        oss << std::put_time(tm, "%Y-%m-%d %H:%M:%S");

        query << "(" << session_id << ", '" << oss.str() << "', ";

        // Respiratory rate
        if (s.respiratory_rate.has_value()) {
            query << s.respiratory_rate.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Tidal volume
        if (s.tidal_volume.has_value()) {
            query << s.tidal_volume.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Minute ventilation
        if (s.minute_ventilation.has_value()) {
            query << s.minute_ventilation.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Inspiratory time
        if (s.inspiratory_time.has_value()) {
            query << s.inspiratory_time.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Expiratory time
        if (s.expiratory_time.has_value()) {
            query << s.expiratory_time.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // I:E ratio
        if (s.ie_ratio.has_value()) {
            query << s.ie_ratio.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Flow limitation
        if (s.flow_limitation.has_value()) {
            query << s.flow_limitation.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Leak rate
        if (s.leak_rate.has_value()) {
            query << s.leak_rate.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Flow P95
        if (s.flow_p95.has_value()) {
            query << s.flow_p95.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Flow P90 (not currently calculated, placeholder)
        query << "NULL, ";

        // Pressure P95
        if (s.pressure_p95.has_value()) {
            query << s.pressure_p95.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // Pressure P90 (not currently calculated, placeholder)
        query << "NULL, ";

        // PLD-derived: mask_pressure
        if (s.mask_pressure.has_value()) {
            query << s.mask_pressure.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // PLD-derived: epr_pressure
        if (s.epr_pressure.has_value()) {
            query << s.epr_pressure.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // PLD-derived: snore_index
        if (s.snore_index.has_value()) {
            query << s.snore_index.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // PLD-derived: target_ventilation (ASV only)
        if (s.target_ventilation.has_value()) {
            query << s.target_ventilation.value();
        } else {
            query << "NULL";
        }
        query << ", ";

        // SDD-030: PLD Press, the delivered pressure (IPAP on a bi-level)
        if (s.therapy_pressure.has_value()) {
            query << s.therapy_pressure.value();
        } else {
            query << "NULL";
        }

        query << ")";

        if (i < with_metrics.size() - 1) {
            query << ", ";
        }
    }

    // Fills in, never erases. A session is saved after every checkpoint file
    // it downloads, so the first save of a minute can come from a BRP alone,
    // before the PLD with its mask pressure, EPR and snore has landed. DO
    // NOTHING kept that half-empty row forever; COALESCE lets the later parse
    // complete it and keeps whatever an earlier parse knew that this one does
    // not. Same shape as the SQLite and MySQL upserts.
    query << " ON CONFLICT (session_id, timestamp) DO UPDATE SET";
    const char* cols[] = {"respiratory_rate", "tidal_volume", "minute_ventilation",
                          "inspiratory_time", "expiratory_time", "ie_ratio",
                          "flow_limitation", "leak_rate", "flow_p95", "flow_p90",
                          "pressure_p95", "pressure_p90", "mask_pressure",
                          "epr_pressure", "snore_index", "target_ventilation",
                          "therapy_pressure"};
    bool first = true;
    for (const char* c : cols) {
        query << (first ? " " : ", ") << c << " = COALESCE(EXCLUDED." << c
              << ", cpap_calculated_metrics." << c << ")";
        first = false;
    }
    work.exec(query.str());
}

bool DatabaseService::saveSession(const CPAPSession& session) {
    if (!ensureConnection()) {
        std::cerr << "❌ DB: Not connected, cannot save session" << std::endl;
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& txn = *t;

        std::cout << "💾 DB: Saving session..." << std::endl;

        // 1. Upsert device
        upsertDevice(txn, session);

        // 2. Insert session record
        int session_id = insertSession(txn, session);
        std::cout << "   Session ID: " << session_id << std::endl;

        // 3. Insert breathing summaries
        if (!session.breathing_summary.empty()) {
            insertBreathingSummaries(txn, session_id, session.breathing_summary);
            std::cout << "   Breathing summaries: " << session.breathing_summary.size() << std::endl;

            // 3a. Insert calculated respiratory metrics
            insertCalculatedMetrics(txn, session_id, session.breathing_summary);
            std::cout << "   Calculated metrics saved (RR, TV, MV, Ti/Te, I:E, FL, P95)" << std::endl;
        }

        // 4. Insert events
        if (!session.events.empty()) {
            insertEvents(txn, session_id, session.events);
            std::cout << "   Events: " << session.events.size() << std::endl;
        }

        // 4a. Insert SpO2 desaturations (as Desaturation events). SDD-001: at
        // the threshold set in Settings, from this save's SpO2, replacing the
        // session's stored ones.
        const SessionDesaturations desat = desaturationsAt(session, desatDropPct());
        if (desat.from_vitals) deleteDesaturations(txn, session_id);
        if (!desat.events.empty()) {
            insertDesaturations(txn, session_id, desat.events);
            std::cout << "   Desaturations: " << desat.events.size() << std::endl;
        }

        // 4b. Insert breath-by-breath detail
        if (!session.breaths.empty()) {
            insertBreaths(txn, session_id, session.breaths);
            std::cout << "   Breaths: " << session.breaths.size() << std::endl;
        }

        // 5. Insert vitals
        if (!session.vitals.empty()) {
            insertVitals(txn, session_id, session.vitals);
            std::cout << "   Vitals: " << session.vitals.size() << std::endl;
        }

        // 6. Insert session metrics
        if (session.metrics.has_value()) {
            insertSessionMetrics(txn, session_id, withDesaturations(session.metrics.value(), desat));
            std::cout << "   Metrics saved (AHI: " << session.metrics->ahi << ")" << std::endl;
        }

        t.commit();

        std::cout << "✅ DB: Session saved successfully" << std::endl;
        return true;

    } catch (const std::exception& e) {
        std::cerr << "❌ DB: Failed to save session: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::updateDeviceLastSeen(const std::string& device_id) {
    if (!ensureConnection()) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    try {
        pqxx::work txn(*conn_);

        std::string query = "UPDATE cpap_devices SET last_seen = CURRENT_TIMESTAMP WHERE device_id = $1";
        txn.exec_params(query, device_id);

        txn.commit();
        return true;

    } catch (const std::exception& e) {
        std::cerr << "❌ DB: Failed to update device: " << e.what() << std::endl;
        return false;
    }
}

std::optional<std::chrono::system_clock::time_point>
DatabaseService::getLastSessionStart(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: getLastSessionStart failed - no connection" << std::endl;
        return std::nullopt;
    }

    try {
        pqxx::work txn(*conn_);

        std::string query = R"(
            SELECT session_start
            FROM cpap_sessions
            WHERE device_id = $1
            ORDER BY session_start DESC
            LIMIT 1
        )";

        pqxx::result result = txn.exec_params(query, device_id);

        if (result.empty()) {
            std::cout << "DB: No previous sessions for device " << device_id << std::endl;
            return std::nullopt;
        }

        // Parse PostgreSQL timestamp (format: "YYYY-MM-DD HH:MM:SS")
        std::string timestamp_str = result[0][0].as<std::string>();
        std::tm tm = {};
        std::istringstream ss(timestamp_str);
        ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");

        if (ss.fail()) {
            std::cerr << "DB: Failed to parse timestamp: " << timestamp_str << std::endl;
            return std::nullopt;
        }

        auto tp = wall::point(wall::labelOf(tm));   // SDD-074 D4

        std::cout << "DB: Last session for " << device_id
                  << " at " << timestamp_str << std::endl;

        return tp;

    } catch (const std::exception& e) {
        std::cerr << "DB: getLastSessionStart error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

std::optional<std::chrono::system_clock::time_point>
DatabaseService::getSessionStartForSleepDay(const std::string& device_id,
                                             const std::string& sleep_day,
                                             bool open_only) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;
    try {
        pqxx::work txn(*conn_);
        std::string query = R"(
            SELECT session_start
            FROM cpap_sessions
            WHERE device_id = $1
              AND DATE(session_start - INTERVAL '12 hours') = $2::date
        )";
        if (open_only) query += " AND session_end IS NULL";
        query += " ORDER BY session_start LIMIT 1";

        auto result = txn.exec_params(query, device_id, sleep_day);
        if (result.empty()) return std::nullopt;

        std::string ts = result[0][0].as<std::string>();
        std::tm tm = {};
        std::istringstream ss(ts);
        ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
        if (ss.fail()) return std::nullopt;
        return wall::point(wall::labelOf(tm));   // SDD-074 D4
    } catch (const std::exception& e) {
        std::cerr << "DB: getSessionStartForSleepDay error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

bool DatabaseService::sessionExists(const std::string& device_id,
                                    const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: sessionExists failed - no connection" << std::endl;
        return false;  // Assume doesn't exist if can't check
    }

    try {
        pqxx::work txn(*conn_);

        // Format session_start as PostgreSQL timestamp
        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        // 5-second tolerance for minor timestamp parsing variations only
        std::string query = R"(
            SELECT EXISTS(
                SELECT 1
                FROM cpap_sessions
                WHERE device_id = $1
                  AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                        AND $2::timestamp + INTERVAL '5 seconds'
            )
        )";

        pqxx::result result = txn.exec_params(query, device_id, start_oss.str());

        bool exists = result[0][0].as<bool>();

        if (exists) {
            std::cout << "DB: Session " << start_oss.str() << " already exists in DB" << std::endl;
        }

        return exists;

    } catch (const std::exception& e) {
        std::cerr << "DB: sessionExists error: " << e.what() << std::endl;
        return false;  // Assume doesn't exist if error
    }
}

std::map<std::string, int> DatabaseService::getCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: getCheckpointFileSizes failed - no connection" << std::endl;
        return {};
    }

    try {
        pqxx::work txn(*conn_);

        // Format session_start as PostgreSQL timestamp
        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        // 5-second tolerance for minor timestamp parsing variations only
        std::string query = R"(
            SELECT checkpoint_files
            FROM cpap_sessions
            WHERE device_id = $1
              AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                    AND $2::timestamp + INTERVAL '5 seconds'
            LIMIT 1
        )";

        pqxx::result result = txn.exec_params(query, device_id, start_oss.str());

        if (result.empty() || result[0][0].is_null()) {
            return {};  // Not found or NULL
        }

        // Parse JSONB to map
        std::string json_str = result[0][0].as<std::string>();
        std::map<std::string, int> file_sizes;

        // Simple JSON parsing for {"file1": 123, "file2": 456}
        size_t pos = 0;
        while ((pos = json_str.find("\"", pos)) != std::string::npos) {
            size_t name_start = pos + 1;
            size_t name_end = json_str.find("\"", name_start);
            if (name_end == std::string::npos) break;

            std::string filename = json_str.substr(name_start, name_end - name_start);

            size_t colon_pos = json_str.find(":", name_end);
            if (colon_pos == std::string::npos) break;

            size_t value_start = colon_pos + 1;
            size_t value_end = json_str.find_first_of(",}", value_start);
            if (value_end == std::string::npos) break;

            std::string value_str = json_str.substr(value_start, value_end - value_start);
            // Trim whitespace
            value_str.erase(0, value_str.find_first_not_of(" \t"));
            value_str.erase(value_str.find_last_not_of(" \t") + 1);

            file_sizes[filename] = std::stoi(value_str);
            pos = value_end;
        }

        return file_sizes;

    } catch (const std::exception& e) {
        std::cerr << "DB: getCheckpointFileSizes error: " << e.what() << std::endl;
        return {};
    }
}

std::map<std::string, int> DatabaseService::getCheckpointFilesByFolder(
    const std::string& device_id,
    const std::string& date_folder) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: getCheckpointFilesByFolder failed - no connection" << std::endl;
        return {};
    }

    try {
        pqxx::work txn(*conn_);

        // Search checkpoint_files for any filename matching the date folder
        // OR the next day (cross-midnight sessions stored in previous day's folder)
        // e.g., folder 20260418 may contain files named 20260419_...
        int year, month, day;
        if (sscanf(date_folder.c_str(), "%4d%2d%2d", &year, &month, &day) != 3) return {};

        // Build next day string
        std::tm tm = {};
        tm.tm_year = year - 1900; tm.tm_mon = month - 1; tm.tm_mday = day + 1;
        tm.tm_isdst = -1;
        std::mktime(&tm);
        char next_day[9];
        std::strftime(next_day, sizeof(next_day), "%Y%m%d", &tm);

        std::string like1 = "%" + date_folder + "%";
        std::string like2 = "%" + std::string(next_day) + "%";

        std::string query = R"(
            SELECT checkpoint_files
            FROM cpap_sessions
            WHERE device_id = $1
              AND checkpoint_files IS NOT NULL
              AND (checkpoint_files::text LIKE $2 OR checkpoint_files::text LIKE $3)
        )";

        pqxx::result result = txn.exec_params(query, device_id, like1, like2);

        std::map<std::string, int> all_files;

        for (const auto& row : result) {
            if (row[0].is_null()) continue;

            std::string json_str = row[0].as<std::string>();

            // Parse JSONB: {"file1": 123, "file2": 456}
            size_t pos = 0;
            while ((pos = json_str.find("\"", pos)) != std::string::npos) {
                size_t name_start = pos + 1;
                size_t name_end = json_str.find("\"", name_start);
                if (name_end == std::string::npos) break;

                std::string filename = json_str.substr(name_start, name_end - name_start);

                size_t colon_pos = json_str.find(":", name_end);
                if (colon_pos == std::string::npos) break;

                size_t value_start = colon_pos + 1;
                size_t value_end = json_str.find_first_of(",}", value_start);
                if (value_end == std::string::npos) break;

                std::string value_str = json_str.substr(value_start, value_end - value_start);
                value_str.erase(0, value_str.find_first_not_of(" \t"));
                value_str.erase(value_str.find_last_not_of(" \t") + 1);

                all_files[filename] = std::stoi(value_str);
                pos = value_end;
            }
        }

        return all_files;

    } catch (const std::exception& e) {
        std::cerr << "DB: getCheckpointFilesByFolder error: " << e.what() << std::endl;
        return {};
    }
}

bool DatabaseService::updateCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::map<std::string, int>& file_sizes) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: updateCheckpointFileSizes failed - no connection" << std::endl;
        return false;
    }

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& txn = *t;

        // Format session_start as PostgreSQL timestamp
        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        // Build JSON string
        std::ostringstream json_oss;
        json_oss << "{";
        bool first = true;
        for (const auto& [filename, size_kb] : file_sizes) {
            if (!first) json_oss << ",";
            json_oss << "\"" << filename << "\":" << size_kb;
            first = false;
        }
        json_oss << "}";

        // 5-second tolerance for minor timestamp parsing variations only
        std::string query = R"(
            UPDATE cpap_sessions
            SET checkpoint_files = $3::jsonb, updated_at = CURRENT_TIMESTAMP
            WHERE device_id = $1
              AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                    AND $2::timestamp + INTERVAL '5 seconds'
        )";

        txn.exec_params(query, device_id, start_oss.str(), json_oss.str());
        t.commit();

        std::cout << "DB: Updated checkpoint_files (" << file_sizes.size() << " files)" << std::endl;
        return true;

    } catch (const std::exception& e) {
        std::cerr << "DB: updateCheckpointFileSizes error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::markSessionCompleted(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: markSessionCompleted failed - no connection" << std::endl;
        return false;
    }

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& txn = *t;

        // Format session_start as PostgreSQL timestamp
        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        // Set session_end to now (session stopped growing). SDD-074 D5: the
        // machine's clock now, never the server's CURRENT_TIMESTAMP.
        const auto end_tp = machineEndNow(device_id, session_start);
        const auto end_t = std::chrono::system_clock::to_time_t(end_tp);
        std::ostringstream end_oss;
        end_oss << std::put_time(cpapWall(&end_t), "%Y-%m-%d %H:%M:%S");
        std::string query = R"(
            UPDATE cpap_sessions
            SET session_end = $3::timestamp, updated_at = CURRENT_TIMESTAMP
            WHERE device_id = $1
              AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                    AND $2::timestamp + INTERVAL '5 seconds'
              AND session_end IS NULL
        )";

        auto result = txn.exec_params(query, device_id, start_oss.str(), end_oss.str());
        t.commit();

        if (result.affected_rows() > 0) {
            std::cout << "✅ DB: Marked session " << start_oss.str() << " as COMPLETED" << std::endl;
            return true;
        } else {
            std::cout << "ℹ️  DB: Session already has session_end set" << std::endl;
            return false;
        }

    } catch (const std::exception& e) {
        std::cerr << "DB: markSessionCompleted error: " << e.what() << std::endl;
        return false;
    }
}

// SDD-037 D2: the same close, with the end the parse computed. Both timestamps
// are formatted on the local clock, as markSessionCompleted formats its start.
bool DatabaseService::markSessionCompletedAt(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::chrono::system_clock::time_point& session_end) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: markSessionCompletedAt failed - no connection" << std::endl;
        return false;
    }

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& txn = *t;

        auto fmt = [](const std::chrono::system_clock::time_point& tp) {
            auto t = std::chrono::system_clock::to_time_t(tp);
            std::tm* tm = cpapWall(&t);
            std::ostringstream oss;
            oss << std::put_time(tm, "%Y-%m-%d %H:%M:%S");
            return oss.str();
        };
        const std::string start_s = fmt(session_start);
        const std::string end_s   = fmt(session_end);

        std::string query = R"(
            UPDATE cpap_sessions
            SET session_end = $3::timestamp, updated_at = CURRENT_TIMESTAMP
            WHERE device_id = $1
              AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                    AND $2::timestamp + INTERVAL '5 seconds'
              AND session_end IS NULL
        )";

        auto result = txn.exec_params(query, device_id, start_s, end_s);
        t.commit();

        if (result.affected_rows() > 0) {
            std::cout << "✅ DB: Marked session " << start_s << " as COMPLETED at "
                      << end_s << std::endl;
            return true;
        }
        std::cout << "ℹ️  DB: Session already has session_end set" << std::endl;
        return false;

    } catch (const std::exception& e) {
        std::cerr << "DB: markSessionCompletedAt error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::reopenSession(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: reopenSession failed - no connection" << std::endl;
        return false;
    }

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& txn = *t;

        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        std::string query = R"(
            UPDATE cpap_sessions
            SET session_end = NULL, updated_at = CURRENT_TIMESTAMP
            WHERE device_id = $1
              AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                    AND $2::timestamp + INTERVAL '5 seconds'
              AND session_end IS NOT NULL
        )";

        auto result = txn.exec_params(query, device_id, start_oss.str());
        t.commit();

        if (result.affected_rows() > 0) {
            std::cout << "DB: Reopened session " << start_oss.str()
                      << " (session_end cleared, session resumed)" << std::endl;
            return true;
        }
        return false;

    } catch (const std::exception& e) {
        std::cerr << "DB: reopenSession error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::isForceCompleted(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream oss;
        oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        auto result = txn.exec_params(
            "SELECT COALESCE(force_completed, FALSE) FROM cpap_sessions "
            "WHERE device_id = $1 "
            "AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds' "
            "AND $2::timestamp + INTERVAL '5 seconds' "
            "LIMIT 1",
            device_id, oss.str());
        txn.commit();

        return !result.empty() && result[0][0].as<bool>(false);
    } catch (const std::exception& e) {
        std::cerr << "DB: isForceCompleted error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::setForceCompleted(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream oss;
        oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        auto result = txn.exec_params(
            "UPDATE cpap_sessions SET force_completed = TRUE, updated_at = CURRENT_TIMESTAMP "
            "WHERE device_id = $1 "
            "AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds' "
            "AND $2::timestamp + INTERVAL '5 seconds'",
            device_id, oss.str());
        txn.commit();

        if (result.affected_rows() > 0) {
            std::cout << "DB: Session " << oss.str() << " marked force_completed" << std::endl;
            return true;
        }
        return false;
    } catch (const std::exception& e) {
        std::cerr << "DB: setForceCompleted error: " << e.what() << std::endl;
        return false;
    }
}

std::optional<SessionMetrics> DatabaseService::getSessionMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: getSessionMetrics failed - no connection" << std::endl;
        return std::nullopt;
    }

    try {
        pqxx::work txn(*conn_);

        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        std::string query = R"(
            SELECT sm.total_events, sm.ahi,
                   COALESCE(sm.index_kind, 'ahi') AS index_kind,   -- SDD-024
                   sm.obstructive_apneas, sm.central_apneas,
                   sm.hypopneas, sm.reras, sm.clear_airway_apneas,
                   sm.avg_event_duration, sm.max_event_duration, sm.time_in_apnea_percent,
                   sm.avg_spo2, sm.min_spo2, sm.avg_heart_rate, sm.max_heart_rate, sm.min_heart_rate,
                   round(s.duration_seconds / 3600.0, 4) AS usage_hours,
                   round(s.duration_seconds / 3600.0 * 100.0 / 8.0, 4) AS usage_percent,
                   c.avg_leak, c.max_leak, c.avg_rr, c.avg_tv, c.avg_mv,
                   c.avg_it, c.avg_et, c.avg_ie, c.avg_fl, c.fp95, c.pp95
            FROM cpap_session_metrics sm
            JOIN cpap_sessions s ON s.id = sm.session_id
            LEFT JOIN (
                SELECT session_id,
                       AVG(leak_rate) AS avg_leak, MAX(leak_rate) AS max_leak,
                       AVG(respiratory_rate) AS avg_rr, AVG(tidal_volume) AS avg_tv,
                       AVG(minute_ventilation) AS avg_mv, AVG(inspiratory_time) AS avg_it,
                       AVG(expiratory_time) AS avg_et, AVG(ie_ratio) AS avg_ie,
                       AVG(flow_limitation) AS avg_fl, AVG(flow_p95) AS fp95,
                       AVG(pressure_p95) AS pp95
                FROM cpap_calculated_metrics GROUP BY session_id
            ) c ON c.session_id = sm.session_id
            WHERE s.device_id = $1
              AND s.session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                      AND $2::timestamp + INTERVAL '5 seconds'
        )";

        auto result = txn.exec_params(query, device_id, start_oss.str());
        txn.commit();

        if (result.empty()) return std::nullopt;

        const auto& row = result[0];
        SessionMetrics m;
        m.total_events        = row["total_events"].as<int>(0);
        m.ahi                 = row["ahi"].as<double>(0.0);
        // SDD-024: without this the Postgres backend hands back the struct
        // default and an apnea-only index claims to be an AHI.
        m.index_kind          = (row["index_kind"].as<std::string>("ahi") == "ungraded")
                                    ? SessionMetrics::IndexKind::Ungraded
                                    : SessionMetrics::IndexKind::AHI;
        m.obstructive_apneas  = row["obstructive_apneas"].as<int>(0);
        m.central_apneas      = row["central_apneas"].as<int>(0);
        m.hypopneas           = row["hypopneas"].as<int>(0);
        m.reras               = row["reras"].as<int>(0);
        m.clear_airway_apneas = row["clear_airway_apneas"].as<int>(0);

        if (!row["avg_event_duration"].is_null())
            m.avg_event_duration = row["avg_event_duration"].as<double>();
        if (!row["max_event_duration"].is_null())
            m.max_event_duration = row["max_event_duration"].as<double>();
        if (!row["time_in_apnea_percent"].is_null())
            m.time_in_apnea_percent = row["time_in_apnea_percent"].as<double>();
        if (!row["usage_hours"].is_null())
            m.usage_hours = row["usage_hours"].as<double>();
        if (!row["usage_percent"].is_null())
            m.usage_percent = row["usage_percent"].as<double>();
        if (!row["avg_leak"].is_null())
            m.avg_leak_rate = row["avg_leak"].as<double>();
        if (!row["max_leak"].is_null())
            m.max_leak_rate = row["max_leak"].as<double>();
        if (!row["avg_rr"].is_null())
            m.avg_respiratory_rate = row["avg_rr"].as<double>();
        if (!row["avg_tv"].is_null())
            m.avg_tidal_volume = row["avg_tv"].as<double>();
        if (!row["avg_mv"].is_null())
            m.avg_minute_ventilation = row["avg_mv"].as<double>();
        if (!row["avg_it"].is_null())
            m.avg_inspiratory_time = row["avg_it"].as<double>();
        if (!row["avg_et"].is_null())
            m.avg_expiratory_time = row["avg_et"].as<double>();
        if (!row["avg_ie"].is_null())
            m.avg_ie_ratio = row["avg_ie"].as<double>();
        if (!row["avg_fl"].is_null())
            m.avg_flow_limitation = row["avg_fl"].as<double>();
        if (!row["fp95"].is_null())
            m.flow_p95 = row["fp95"].as<double>();
        if (!row["pp95"].is_null())
            m.pressure_p95 = row["pp95"].as<double>();
        if (!row["avg_spo2"].is_null() && row["avg_spo2"].as<double>(0.0) > 0)
            m.avg_spo2 = row["avg_spo2"].as<double>();
        if (!row["avg_heart_rate"].is_null() && row["avg_heart_rate"].as<int>(0) > 0)
            m.avg_heart_rate = row["avg_heart_rate"].as<int>();

        return m;

    } catch (const std::exception& e) {
        std::cerr << "DB: getSessionMetrics error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

std::optional<SessionMetrics> DatabaseService::getNightlyMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: getNightlyMetrics failed - no connection" << std::endl;
        return std::nullopt;
    }

    try {
        pqxx::work txn(*conn_);

        auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
        std::tm* start_tm = cpapWall(&start_time_t);
        std::ostringstream start_oss;
        start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

        // Sleep day = DATE(session_start - 12h), groups evening→morning of one night.
        // Duration is summed across all therapy periods in the night.
        // SDD-033: events are SUMMED. They used MAX when every BRP checkpoint
        // was its own session sharing one nightly EVE; since SDD-047 each
        // event belongs to exactly one session, the one it happened in, and
        // MAX counted only the busiest one. Minute figures are the mean over
        // the night's minutes (each session hands up a sum and a count), and a
        // multi-session night's leak percentiles are the STR's copy (D1). The
        // AHI is the daily summary's formula (SDD-047 D2). As on SQLite.
        std::string query = R"(
            WITH night AS (
                SELECT DATE(session_start - INTERVAL '12 hours') AS sleep_day
                FROM cpap_sessions
                WHERE device_id = $1
                  AND session_start BETWEEN $2::timestamp - INTERVAL '5 seconds'
                                        AND $2::timestamp + INTERVAL '5 seconds'
                LIMIT 1
            )
            SELECT
                SUM(s.duration_seconds)                         AS total_seconds,
                SUM(sm.total_events)                            AS total_events,
                SUM(sm.obstructive_apneas)                      AS obstructive_apneas,
                SUM(sm.central_apneas)                          AS central_apneas,
                SUM(sm.hypopneas)                               AS hypopneas,
                SUM(sm.reras)                                   AS reras,
                SUM(sm.clear_airway_apneas)                     AS clear_airway_apneas,
                SUM(sm.avg_event_duration * sm.total_events)
                    / NULLIF(SUM(CASE WHEN sm.avg_event_duration IS NOT NULL
                                      THEN sm.total_events END), 0)
                                                                AS avg_event_duration,
                MAX(sm.max_event_duration)                      AS max_event_duration,
                CASE WHEN SUM(s.duration_seconds) > 0
                     THEN round((SUM(s.duration_seconds) / 3600.0)::numeric, 4)
                     ELSE 0 END                                 AS usage_hours,
                CASE WHEN SUM(s.duration_seconds) > 0
                     THEN round((SUM(s.duration_seconds) / 3600.0 * 100.0 / 8.0)::numeric, 4)
                     ELSE 0 END                                 AS usage_percent,
                COALESCE()" + sql::round(sql::nightAhi("sm", "s"), 4, DbType::POSTGRESQL) + R"(, 0) AS ahi,
                SUM(sm.unclassified_apneas)                     AS unclassified_apneas,
                -- SDD-001: the night's desaturations and ODI (sql::nightOdi).
                )" + sql::nightSpo2Drops("sm") + R"(             AS spo2_drops,
                )" + sql::nightOdi("sm", "s") + R"(              AS odi,
                CASE WHEN SUM(s.duration_seconds) > 0
                          AND SUM(sm.avg_event_duration * sm.total_events) IS NOT NULL
                     THEN round((SUM(sm.avg_event_duration * sm.total_events)
                              / SUM(s.duration_seconds) * 100.0)::numeric, 4)
                     ELSE 0 END                                 AS time_in_apnea_pct,
                SUM(c.s_leak) / NULLIF(SUM(c.n_leak), 0)   AS avg_leak,  MAX(c.max_leak) AS max_leak,
                SUM(c.s_rr)   / NULLIF(SUM(c.n_rr), 0)     AS avg_rr,
                SUM(c.s_tv)   / NULLIF(SUM(c.n_tv), 0)     AS avg_tv,
                SUM(c.s_mv)   / NULLIF(SUM(c.n_mv), 0)     AS avg_mv,
                SUM(c.s_it)   / NULLIF(SUM(c.n_it), 0)     AS avg_it,
                SUM(c.s_et)   / NULLIF(SUM(c.n_et), 0)     AS avg_et,
                SUM(c.s_ie)   / NULLIF(SUM(c.n_ie), 0)     AS avg_ie,
                SUM(c.s_fl)   / NULLIF(SUM(c.n_fl), 0)     AS avg_fl,
                SUM(c.s_fp95) / NULLIF(SUM(c.n_fp95), 0)   AS fp95,
                SUM(c.s_pp95) / NULLIF(SUM(c.n_pp95), 0)   AS pp95,
                SUM(c.s_mask) / NULLIF(SUM(c.n_mask), 0)   AS avg_mask_pressure,
                SUM(c.s_epr)  / NULLIF(SUM(c.n_epr), 0)    AS avg_epr_pressure,
                SUM(c.s_snore) / NULLIF(SUM(c.n_snore), 0) AS avg_snore,
                SUM(c.s_tgt)  / NULLIF(SUM(c.n_tgt), 0)    AS avg_target_ventilation,
                SUM(b.s_press) / NULLIF(SUM(b.n_press), 0) AS avg_pressure,
                MAX(b.max_press) AS max_pressure,
                MIN(b.min_press) AS min_pressure,
                CASE WHEN COUNT(*) > 1 AND MAX(d.leak_50_str) IS NOT NULL
                     THEN MAX(d.leak_50_str) ELSE MAX(sm.leak_p50) END AS leak_p50,
                CASE WHEN COUNT(*) > 1 AND MAX(d.leak_95_str) IS NOT NULL
                     THEN MAX(d.leak_95_str) ELSE MAX(sm.leak_p95) END AS leak_p95_sess,
                MAX(sm.therapy_mode) AS therapy_mode,
                -- SDD-024: 'ungraded' sorts after 'ahi', so a night holding ANY
                -- ungraded session reads as ungraded. Mirrors SQLiteDatabase.
                MAX(COALESCE(sm.index_kind, 'ahi')) AS index_kind,
                -- SDD-030: PLD Press, averaged like the EPR pressure beside it.
                SUM(c.s_therapy) / NULLIF(SUM(c.n_therapy), 0) AS avg_therapy_pressure
            FROM cpap_sessions s
            JOIN cpap_session_metrics sm ON sm.session_id = s.id
            LEFT JOIN (
                SELECT session_id,
                       SUM(leak_rate) AS s_leak, COUNT(leak_rate) AS n_leak, MAX(leak_rate) AS max_leak,
                       SUM(respiratory_rate) AS s_rr, COUNT(respiratory_rate) AS n_rr,
                       SUM(tidal_volume) AS s_tv, COUNT(tidal_volume) AS n_tv,
                       SUM(minute_ventilation) AS s_mv, COUNT(minute_ventilation) AS n_mv,
                       SUM(inspiratory_time) AS s_it, COUNT(inspiratory_time) AS n_it,
                       SUM(expiratory_time) AS s_et, COUNT(expiratory_time) AS n_et,
                       SUM(ie_ratio) AS s_ie, COUNT(ie_ratio) AS n_ie,
                       SUM(flow_limitation) AS s_fl, COUNT(flow_limitation) AS n_fl,
                       SUM(flow_p95) AS s_fp95, COUNT(flow_p95) AS n_fp95,
                       SUM(pressure_p95) AS s_pp95, COUNT(pressure_p95) AS n_pp95,
                       SUM(mask_pressure) AS s_mask, COUNT(mask_pressure) AS n_mask,
                       SUM(epr_pressure) AS s_epr, COUNT(epr_pressure) AS n_epr,
                       SUM(snore_index) AS s_snore, COUNT(snore_index) AS n_snore,
                       SUM(target_ventilation) AS s_tgt, COUNT(target_ventilation) AS n_tgt,
                       SUM(therapy_pressure) AS s_therapy, COUNT(therapy_pressure) AS n_therapy
                FROM cpap_calculated_metrics GROUP BY session_id
            ) c ON c.session_id = sm.session_id
            LEFT JOIN (
                SELECT session_id,
                       SUM(avg_pressure) AS s_press, COUNT(avg_pressure) AS n_press,
                       MAX(max_pressure) AS max_press,
                       MIN(min_pressure) AS min_press
                FROM cpap_breathing_summary GROUP BY session_id
            ) b ON b.session_id = sm.session_id
            LEFT JOIN cpap_daily_summary d
                   ON d.device_id = s.device_id
                  AND d.record_date = (SELECT sleep_day FROM night)
            WHERE s.device_id = $1
              AND DATE(s.session_start - INTERVAL '12 hours') = (SELECT sleep_day FROM night)
        )";

        auto result = txn.exec_params(query, device_id, start_oss.str());
        txn.commit();

        if (result.empty()) return std::nullopt;

        const auto& row = result[0];
        if (row["total_seconds"].is_null()) return std::nullopt;

        SessionMetrics m;
        m.total_events        = row["total_events"].as<int>(0);
        m.ahi                 = row["ahi"].as<double>(0.0);
        if (!row["avg_therapy_pressure"].is_null())   // SDD-030
            m.avg_therapy_pressure = row["avg_therapy_pressure"].as<double>();
        // SDD-024: without this the Postgres backend hands back the struct
        // default and an apnea-only index claims to be an AHI.
        m.index_kind          = (row["index_kind"].as<std::string>("ahi") == "ungraded")
                                    ? SessionMetrics::IndexKind::Ungraded
                                    : SessionMetrics::IndexKind::AHI;
        m.obstructive_apneas  = row["obstructive_apneas"].as<int>(0);
        m.central_apneas      = row["central_apneas"].as<int>(0);
        m.hypopneas           = row["hypopneas"].as<int>(0);
        m.reras               = row["reras"].as<int>(0);
        m.clear_airway_apneas = row["clear_airway_apneas"].as<int>(0);
        m.unclassified_apneas = row["unclassified_apneas"].as<int>(0);   // SDD-047 D2
        if (!row["spo2_drops"].is_null())   // SDD-001
            m.spo2_drops = row["spo2_drops"].as<int>();
        if (!row["odi"].is_null())
            m.odi = row["odi"].as<double>();

        if (!row["avg_event_duration"].is_null())
            m.avg_event_duration = row["avg_event_duration"].as<double>();
        if (!row["max_event_duration"].is_null())
            m.max_event_duration = row["max_event_duration"].as<double>();
        if (!row["time_in_apnea_pct"].is_null())
            m.time_in_apnea_percent = row["time_in_apnea_pct"].as<double>();
        if (!row["usage_hours"].is_null())
            m.usage_hours = row["usage_hours"].as<double>();
        if (!row["usage_percent"].is_null())
            m.usage_percent = row["usage_percent"].as<double>();
        if (!row["avg_leak"].is_null())
            m.avg_leak_rate = row["avg_leak"].as<double>();
        if (!row["max_leak"].is_null())
            m.max_leak_rate = row["max_leak"].as<double>();
        if (!row["avg_rr"].is_null())
            m.avg_respiratory_rate = row["avg_rr"].as<double>();
        if (!row["avg_tv"].is_null())
            m.avg_tidal_volume = row["avg_tv"].as<double>();
        if (!row["avg_mv"].is_null())
            m.avg_minute_ventilation = row["avg_mv"].as<double>();
        if (!row["avg_it"].is_null())
            m.avg_inspiratory_time = row["avg_it"].as<double>();
        if (!row["avg_et"].is_null())
            m.avg_expiratory_time = row["avg_et"].as<double>();
        if (!row["avg_ie"].is_null())
            m.avg_ie_ratio = row["avg_ie"].as<double>();
        if (!row["avg_fl"].is_null())
            m.avg_flow_limitation = row["avg_fl"].as<double>();
        if (!row["fp95"].is_null())
            m.flow_p95 = row["fp95"].as<double>();
        if (!row["pp95"].is_null())
            m.pressure_p95 = row["pp95"].as<double>();
        if (!row["avg_pressure"].is_null())
            m.avg_pressure = row["avg_pressure"].as<double>();
        if (!row["max_pressure"].is_null())
            m.max_pressure = row["max_pressure"].as<double>();
        if (!row["min_pressure"].is_null())
            m.min_pressure = row["min_pressure"].as<double>();
        // PLD-derived
        if (!row["avg_mask_pressure"].is_null())
            m.avg_mask_pressure = row["avg_mask_pressure"].as<double>();
        if (!row["avg_epr_pressure"].is_null())
            m.avg_epr_pressure = row["avg_epr_pressure"].as<double>();
        if (!row["avg_snore"].is_null())
            m.avg_snore = row["avg_snore"].as<double>();
        if (!row["avg_target_ventilation"].is_null() && row["avg_target_ventilation"].as<double>(0) > 0)
            m.avg_target_ventilation = row["avg_target_ventilation"].as<double>();
        if (!row["leak_p50"].is_null())
            m.leak_p50 = row["leak_p50"].as<double>();
        if (!row["leak_p95_sess"].is_null())
            m.leak_p95 = row["leak_p95_sess"].as<double>();
        if (!row["therapy_mode"].is_null())
            m.therapy_mode = row["therapy_mode"].as<int>();

        return m;

    } catch (const std::exception& e) {
        std::cerr << "DB: getNightlyMetrics error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

std::vector<SessionMetrics> DatabaseService::getMetricsForDateRange(
    const std::string& device_id, int days_back) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) {
        std::cerr << "DB: getMetricsForDateRange failed - no connection" << std::endl;
        return {};
    }

    try {
        // Never before 1970: on Windows localtime() returns null for a time
        // before the epoch, and put_time below would dereference it. 64-bit
        // hours, so a large days_back cannot overflow either.
        const auto cutoff = (std::max)(
            machine_clocks::nowWall(device_id, std::chrono::system_clock::now()) -
                std::chrono::hours(static_cast<long long>(days_back) * 24),
            std::chrono::system_clock::from_time_t(86400));
        auto cutoff_t = std::chrono::system_clock::to_time_t(cutoff);
        std::tm* cutoff_tm = cpapWall(&cutoff_t);
        std::ostringstream cutoff_oss;
        cutoff_oss << std::put_time(cutoff_tm, "%Y-%m-%d %H:%M:%S");



        // One row per sleep-night, same aggregation as getNightlyMetrics.
        // Oldest-first so the LLM sees the trend chronologically.
        std::string query = R"(
            SELECT
                DATE(s.session_start - INTERVAL '12 hours')     AS sleep_day,
                SUM(s.duration_seconds)                         AS total_seconds,
                -- SDD-033: the same rules as getNightlyMetrics.
                SUM(sm.total_events)                            AS total_events,
                SUM(sm.obstructive_apneas)                      AS obstructive_apneas,
                SUM(sm.central_apneas)                          AS central_apneas,
                SUM(sm.hypopneas)                               AS hypopneas,
                SUM(sm.reras)                                   AS reras,
                SUM(sm.clear_airway_apneas)                     AS clear_airway_apneas,
                SUM(sm.avg_event_duration * sm.total_events)
                    / NULLIF(SUM(CASE WHEN sm.avg_event_duration IS NOT NULL
                                      THEN sm.total_events END), 0)
                                                                AS avg_event_duration,
                MAX(sm.max_event_duration)                      AS max_event_duration,
                CASE WHEN SUM(s.duration_seconds) > 0
                     THEN round((SUM(s.duration_seconds) / 3600.0)::numeric, 4)
                     ELSE 0 END                                 AS usage_hours,
                CASE WHEN SUM(s.duration_seconds) > 0
                     THEN round((SUM(s.duration_seconds) / 3600.0 * 100.0 / 8.0)::numeric, 4)
                     ELSE 0 END                                 AS usage_percent,
                COALESCE()" + sql::round(sql::nightAhi("sm", "s"), 4, DbType::POSTGRESQL) + R"(, 0) AS ahi,
                SUM(c.s_leak) / NULLIF(SUM(c.n_leak), 0)   AS avg_leak, MAX(c.max_leak) AS max_leak,
                SUM(c.s_rr)   / NULLIF(SUM(c.n_rr), 0)     AS avg_rr,
                SUM(c.s_tv)   / NULLIF(SUM(c.n_tv), 0)     AS avg_tv,
                SUM(c.s_mv)   / NULLIF(SUM(c.n_mv), 0)     AS avg_mv,
                SUM(c.s_fl)   / NULLIF(SUM(c.n_fl), 0)     AS avg_fl,
                SUM(c.s_pp95) / NULLIF(SUM(c.n_pp95), 0)   AS pp95,
                SUM(c.s_mask) / NULLIF(SUM(c.n_mask), 0)   AS avg_mask_pressure,
                SUM(c.s_epr)  / NULLIF(SUM(c.n_epr), 0)    AS avg_epr_pressure,
                SUM(c.s_snore) / NULLIF(SUM(c.n_snore), 0) AS avg_snore,
                SUM(c.s_tgt)  / NULLIF(SUM(c.n_tgt), 0)    AS avg_target_ventilation,
                SUM(b.s_press) / NULLIF(SUM(b.n_press), 0) AS avg_pressure,
                MAX(b.max_press) AS max_pressure,
                MIN(b.min_press) AS min_pressure,
                CASE WHEN COUNT(*) > 1 AND MAX(d.leak_50_str) IS NOT NULL
                     THEN MAX(d.leak_50_str) ELSE MAX(sm.leak_p50) END AS leak_p50,
                CASE WHEN COUNT(*) > 1 AND MAX(d.leak_95_str) IS NOT NULL
                     THEN MAX(d.leak_95_str) ELSE MAX(sm.leak_p95) END AS leak_p95_sess,
                MAX(sm.therapy_mode) AS therapy_mode,
                -- Issue #78: the unclassified apnea is in the AHI, so a weekly
                -- summary without it lists types that do not add up to it.
                SUM(sm.unclassified_apneas)                     AS unclassified_apneas,
                -- SDD-072 D1: what getNightlyMetrics gives the same night, its
                -- index kind (SDD-024) and its therapy pressure (SDD-030).
                MAX(COALESCE(sm.index_kind, 'ahi'))             AS index_kind,
                SUM(c.s_therapy) / NULLIF(SUM(c.n_therapy), 0)  AS avg_therapy_pressure
            FROM cpap_sessions s
            JOIN cpap_session_metrics sm ON sm.session_id = s.id
            LEFT JOIN (
                SELECT session_id,
                       SUM(leak_rate) AS s_leak, COUNT(leak_rate) AS n_leak, MAX(leak_rate) AS max_leak,
                       SUM(respiratory_rate) AS s_rr, COUNT(respiratory_rate) AS n_rr,
                       SUM(tidal_volume) AS s_tv, COUNT(tidal_volume) AS n_tv,
                       SUM(minute_ventilation) AS s_mv, COUNT(minute_ventilation) AS n_mv,
                       SUM(flow_limitation) AS s_fl, COUNT(flow_limitation) AS n_fl,
                       SUM(pressure_p95) AS s_pp95, COUNT(pressure_p95) AS n_pp95,
                       SUM(mask_pressure) AS s_mask, COUNT(mask_pressure) AS n_mask,
                       SUM(epr_pressure) AS s_epr, COUNT(epr_pressure) AS n_epr,
                       SUM(snore_index) AS s_snore, COUNT(snore_index) AS n_snore,
                       SUM(target_ventilation) AS s_tgt, COUNT(target_ventilation) AS n_tgt,
                       SUM(therapy_pressure) AS s_therapy, COUNT(therapy_pressure) AS n_therapy
                FROM cpap_calculated_metrics GROUP BY session_id
            ) c ON c.session_id = sm.session_id
            LEFT JOIN (
                SELECT session_id,
                       SUM(avg_pressure) AS s_press, COUNT(avg_pressure) AS n_press,
                       MAX(max_pressure) AS max_press,
                       MIN(min_pressure) AS min_press
                FROM cpap_breathing_summary GROUP BY session_id
            ) b ON b.session_id = sm.session_id
            LEFT JOIN cpap_daily_summary d
                   ON d.device_id = s.device_id
                  AND d.record_date = DATE(s.session_start - INTERVAL '12 hours')
            WHERE s.device_id = ')" + device_id + R"('
              AND s.session_start >= ')" + cutoff_oss.str() + R"('::timestamp
              AND s.session_end IS NOT NULL
            GROUP BY DATE(s.session_start - INTERVAL '12 hours')
            ORDER BY sleep_day ASC
        )";
        // Use libpq C API directly to avoid pqxx cross-compiler ABI issues
        // with field::as<T>() template instantiations (SEGV on ARM).
        PGconn* pgconn = PQconnectdb(connection_string_.c_str());
        if (PQstatus(pgconn) != CONNECTION_OK) {
            std::cerr << "DB: libpq connect failed: " << PQerrorMessage(pgconn) << std::endl;
            PQfinish(pgconn);
            return {};
        }
        PGresult* pgr = PQexec(pgconn, query.c_str());

        if (PQresultStatus(pgr) != PGRES_TUPLES_OK) {
            std::cerr << "DB: getMetricsForDateRange query failed: "
                      << PQresultErrorMessage(pgr) << std::endl;
            PQclear(pgr);
            return {};
        }

        int nrows = PQntuples(pgr);


        auto pgStr = [&](int row, int col) -> std::string {
            return PQgetisnull(pgr, row, col) ? "" : PQgetvalue(pgr, row, col);
        };
        auto pgInt = [&](int row, int col, int def = 0) -> int {
            return PQgetisnull(pgr, row, col) ? def : std::stoi(PQgetvalue(pgr, row, col));
        };
        auto pgDbl = [&](int row, int col, double def = 0.0) -> double {
            return PQgetisnull(pgr, row, col) ? def : std::stod(PQgetvalue(pgr, row, col));
        };
        auto pgNull = [&](int row, int col) -> bool {
            return PQgetisnull(pgr, row, col) != 0;
        };

        std::vector<SessionMetrics> nights;
        for (int r = 0; r < nrows; r++) {
            if (pgNull(r, 1)) continue;

            SessionMetrics m;
            m.sleep_day           = pgStr(r, 0);
            m.total_events        = pgInt(r, 2);
            m.ahi                 = pgDbl(r, 12);
            m.obstructive_apneas  = pgInt(r, 3);
            m.central_apneas      = pgInt(r, 4);
            m.hypopneas           = pgInt(r, 5);
            m.reras               = pgInt(r, 6);
            m.clear_airway_apneas = pgInt(r, 7);

            if (!pgNull(r, 8))  m.avg_event_duration     = pgDbl(r, 8);
            if (!pgNull(r, 9))  m.max_event_duration     = pgDbl(r, 9);
            if (!pgNull(r, 10)) m.usage_hours            = pgDbl(r, 10);
            if (!pgNull(r, 11)) m.usage_percent          = pgDbl(r, 11);
            if (!pgNull(r, 13)) m.avg_leak_rate          = pgDbl(r, 13);
            if (!pgNull(r, 14)) m.max_leak_rate          = pgDbl(r, 14);
            if (!pgNull(r, 15)) m.avg_respiratory_rate   = pgDbl(r, 15);
            if (!pgNull(r, 16)) m.avg_tidal_volume       = pgDbl(r, 16);
            if (!pgNull(r, 17)) m.avg_minute_ventilation = pgDbl(r, 17);
            if (!pgNull(r, 18)) m.avg_flow_limitation    = pgDbl(r, 18);
            if (!pgNull(r, 19)) m.pressure_p95           = pgDbl(r, 19);
            if (!pgNull(r, 24)) m.avg_pressure           = pgDbl(r, 24);
            if (!pgNull(r, 25)) m.max_pressure           = pgDbl(r, 25);
            if (!pgNull(r, 26)) m.min_pressure           = pgDbl(r, 26);
            if (!pgNull(r, 20)) m.avg_mask_pressure      = pgDbl(r, 20);
            if (!pgNull(r, 21)) m.avg_epr_pressure       = pgDbl(r, 21);
            if (!pgNull(r, 22)) m.avg_snore              = pgDbl(r, 22);
            if (!pgNull(r, 23) && pgDbl(r, 23) > 0)
                m.avg_target_ventilation = pgDbl(r, 23);
            if (!pgNull(r, 27)) m.leak_p50               = pgDbl(r, 27);
            if (!pgNull(r, 28)) m.leak_p95               = pgDbl(r, 28);
            if (!pgNull(r, 29)) m.therapy_mode           = pgInt(r, 29);
            m.unclassified_apneas = pgInt(r, 30);   // issue #78
            m.index_kind = (pgStr(r, 31) == "ungraded")   // SDD-072 D1
                               ? SessionMetrics::IndexKind::Ungraded
                               : SessionMetrics::IndexKind::AHI;
            if (!pgNull(r, 32)) m.avg_therapy_pressure = pgDbl(r, 32);

            nights.push_back(std::move(m));
        }
        PQclear(pgr);
        PQfinish(pgconn);

        std::cout << "DB: getMetricsForDateRange(" << days_back << " days) returned "
                  << nights.size() << " nights" << std::endl;
        return nights;

    } catch (const std::exception& e) {
        std::cerr << "DB: getMetricsForDateRange error: " << e.what() << std::endl;
        return {};
    }
}

bool DatabaseService::saveSummary(
    const std::string& device_id,
    const std::string& period,
    const std::string& range_start,
    const std::string& range_end,
    int nights_count,
    double avg_ahi,
    double avg_usage_hours,
    double compliance_pct,
    const std::string& summary_text,
    const std::string& source) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        std::string query =
            "INSERT INTO cpap_summaries"
            " (device_id, period, range_start, range_end, nights_count,"
            "  avg_ahi, avg_usage_hours, compliance_pct, summary_text, source)"
            " VALUES (" + txn.quote(device_id) + ", " + txn.quote(period) + ", "
            + txn.quote(range_start) + "::date, " + txn.quote(range_end) + "::date, "
            + std::to_string(nights_count) + ", "
            + std::to_string(avg_ahi) + ", "
            + std::to_string(avg_usage_hours) + ", "
            + std::to_string(compliance_pct) + ", "
            + txn.quote(summary_text) + ", " + txn.quote(source) + ")";
        txn.exec(query);
        txn.commit();
        std::cout << "DB: Saved " << period << " summary (" << range_start
                  << " to " << range_end << ", " << nights_count << " nights)" << std::endl;
        return true;
    } catch (const std::exception& e) {
        std::cerr << "DB: saveSummary error: " << e.what() << std::endl;
        return false;
    }
}

int DatabaseService::deleteSessionsByDateFolder(const std::string& device_id,
                                                 const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& work = *t;

        // Match sessions whose brp_file_path contains the date folder
        std::string pattern = "%DATALOG/" + date_folder + "/%";
        // Issue #126: and on the folder's night, as on SQLite and MySQL.
        const std::string night = sql::nightOfFolder(date_folder);
        const std::string on_night =
            sql::onNight("session_start", night, 3, DbType::POSTGRESQL);

        // Child rows first, explicitly, so this does not depend on the FK having
        // been declared ON DELETE CASCADE on an already-created table.
        const std::string child_sql =
            "DELETE FROM cpap_session_files WHERE session_id IN ("
            "  SELECT id FROM cpap_sessions "
            "  WHERE device_id = $1 AND brp_file_path::text LIKE $2" + on_night + ")";
        const std::string sessions_sql =
            "DELETE FROM cpap_sessions "
            "WHERE device_id = $1 AND brp_file_path::text LIKE $2" + on_night;
        pqxx::result result;
        if (night.empty()) {
            work.exec_params(child_sql, device_id, pattern);
            result = work.exec_params(sessions_sql, device_id, pattern);
        } else {
            work.exec_params(child_sql, device_id, pattern, night);
            result = work.exec_params(sessions_sql, device_id, pattern, night);
        }

        int deleted = static_cast<int>(result.affected_rows());
        t.commit();
        return deleted;

    } catch (const std::exception& e) {
        std::cerr << "DB: Failed to delete sessions for " << date_folder
                  << ": " << e.what() << std::endl;
        return -1;
    }
}

// The delete and every save of the night in one pqxx::work: the writes it is
// made of join it through WriteTxn. A failure, a throw or a process killed
// before the commit leaves the old night; the server rolls an unfinished
// transaction back when its connection goes.
IDatabase::NightReplaceResult DatabaseService::replaceNight(
    const std::string& device_id, const std::string& date_folder,
    const std::vector<NightSessionWrite>& sessions) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (night_txn_ || !ensureConnection()) return {};

    try {
        pqxx::work work(*conn_);
        struct Joined {
            pqxx::work*& slot;
            ~Joined() { slot = nullptr; }
        } joined{night_txn_};
        night_txn_ = &work;

        NightReplaceResult r = writeNightSteps(*this, device_id, date_folder, sessions);
        if (!r.ok) {
            std::cerr << "DB: night " << date_folder << " not replaced, kept as it was" << std::endl;
            return {};   // work's destructor rolls the night back
        }
        work.commit();
        return r;
    } catch (const std::exception& e) {
        std::cerr << "DB: night " << date_folder << " not replaced, kept as it was: "
                  << e.what() << std::endl;
        return {};
    }
}

// ---------------------------------------------------------------------------
// SDD-029: removing a night
// ---------------------------------------------------------------------------

IDatabase::RemoveNightResult DatabaseService::removeNight(const std::string& device_id,
                                                          const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    RemoveNightResult r;
    if (night.size() != 8 || !ensureConnection()) return r;
    const std::string day = night.substr(0, 4) + "-" + night.substr(4, 2) + "-" + night.substr(6, 2);

    try {
        // One transaction: a throw rolls every step back (pqxx::work's destructor).
        pqxx::work work(*conn_);
        work.exec_params(
            "INSERT INTO cpap_removed_nights (device_id, night) VALUES ($1, $2)"
            " ON CONFLICT (device_id, night) DO NOTHING",
            device_id, night);
        // The night rule is getSessionStartForSleepDay's.
        work.exec_params(
            "DELETE FROM cpap_session_files WHERE session_id IN ("
            "  SELECT id FROM cpap_sessions WHERE device_id = $1"
            "    AND DATE(session_start - INTERVAL '12 hours') = $2::date)",
            device_id, day);
        r.sessions = static_cast<int>(work.exec_params(
            "DELETE FROM cpap_sessions WHERE device_id = $1"
            "  AND DATE(session_start - INTERVAL '12 hours') = $2::date",
            device_id, day).affected_rows());
        r.daily = static_cast<int>(work.exec_params(
            "DELETE FROM cpap_daily_summary WHERE device_id = $1 AND record_date = $2::date",
            device_id, day).affected_rows());
        // The ring's nights are under its own device (o2ring): by date only.
        r.oximetry = static_cast<int>(work.exec_params(
            "DELETE FROM oximetry_sessions WHERE DATE(start_time - INTERVAL '12 hours') = $1::date",
            day).affected_rows());
        r.ledger = static_cast<int>(work.exec_params(
            "DELETE FROM cpap_sync_folders WHERE date_folder = $1", night).affected_rows());
        r.summaries = static_cast<int>(work.exec_params(
            "DELETE FROM cpap_summaries WHERE device_id = $1 AND period = 'daily'"
            "  AND range_start = $2::date AND range_end = $2::date",
            device_id, day).affected_rows());
        // SDD-086 D4: the night's prisma run cursors go with it.
        r.prisma_cursors = static_cast<int>(work.exec_params(
            "DELETE FROM cpap_prisma_cursors WHERE device_id = $1 AND night = $2",
            device_id, night).affected_rows());
        work.commit();
        r.ok = true;
    } catch (const std::exception& e) {
        std::cerr << "DB: removeNight " << night << " rolled back: " << e.what() << std::endl;
        return RemoveNightResult{};
    }
    return r;
}

std::vector<std::string> DatabaseService::removedNights(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::string> out;
    if (!ensureConnection()) return out;
    try {
        pqxx::work work(*conn_);
        auto rows = work.exec_params(
            "SELECT night FROM cpap_removed_nights WHERE device_id = $1 ORDER BY night", device_id);
        for (const auto& row : rows) out.push_back(row[0].as<std::string>());
        work.commit();
    } catch (const std::exception& e) {
        std::cerr << "DB: removedNights: " << e.what() << std::endl;
    }
    return out;
}

bool DatabaseService::restoreNight(const std::string& device_id, const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;
    try {
        pqxx::work work(*conn_);
        work.exec_params("DELETE FROM cpap_removed_nights WHERE device_id = $1 AND night = $2",
                         device_id, night);
        work.commit();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "DB: restoreNight: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// SDD-034: the session key on an old database. Read-only.
// ---------------------------------------------------------------------------

IDatabase::SessionKeyReport DatabaseService::inspectSessionKey() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    SessionKeyReport report;
    if (!ensureConnection()) return report;
    try {
        pqxx::work txn(*conn_);
        // A unique index over exactly (device_id, session_start), whether it
        // came from the table's UNIQUE clause or a CREATE UNIQUE INDEX.
        const auto key = txn.exec_params(R"(
            SELECT COUNT(*) FROM pg_index i
              JOIN pg_class t ON t.oid = i.indrelid
             WHERE t.relname = 'cpap_sessions'
               AND i.indisunique
               AND i.indnatts = 2
               AND (SELECT array_agg(a.attname::text ORDER BY k.ord)
                      FROM unnest(i.indkey) WITH ORDINALITY AS k(attnum, ord)
                      JOIN pg_attribute a ON a.attrelid = t.oid AND a.attnum = k.attnum)
                   = ARRAY['device_id', 'session_start']
        )");
        report.key_present = !key.empty() && key[0][0].as<long>() > 0;
        if (report.key_present) {
            txn.commit();
            return report;
        }
        const auto dup = txn.exec_params(R"(
            SELECT COUNT(*), COALESCE(SUM(n), 0) FROM (
              SELECT COUNT(*) AS n FROM cpap_sessions
               GROUP BY device_id, session_start HAVING COUNT(*) > 1) d
        )");
        txn.commit();
        if (!dup.empty()) {
            report.duplicate_groups = dup[0][0].as<int>();
            report.duplicate_rows = static_cast<int>(dup[0][1].as<long>());
        }
    } catch (const std::exception& e) {
        std::cerr << "DB: inspectSessionKey: " << e.what() << std::endl;
    }
    return report;
}

// The tables that hang off a session row. Deleted explicitly rather than left
// to ON DELETE CASCADE: cpap_session_files declares no cascade, and the others
// only cascade where the install actually kept the foreign keys.
//
// Not every one is on every install, so each is skipped when it is not there.
// An install missing one table is not a reason to leave the duplicates in place.
static const char* const kSessionChildTables[] = {
    "cpap_session_files",  "cpap_session_metrics",   "cpap_breathing_summary",
    "cpap_breaths",        "cpap_events",            "cpap_vitals",
    "cpap_calculated_metrics", "cpap_sleep_stages",   "cpap_computed_events",
};

IDatabase::SessionKeyRepair DatabaseService::repairSessionKey() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    SessionKeyRepair out;
    if (!ensureConnection()) return out;

    const auto before = inspectSessionKey();
    if (before.key_present) {           // nothing to do, and nothing to delete
        out.ok = true;
        out.key_added = true;
        return out;
    }
    out.groups = before.duplicate_groups;

    try {
        // PostgreSQL rolls DDL back with everything else, so the deletes and
        // the index go in one transaction: either the key is there and the
        // duplicates are gone, or nothing moved.
        pqxx::work txn(*conn_);

        // Longer duration wins; on a tie the larger id does, so exactly one row
        // per start survives.
        txn.exec_params(R"(
            CREATE TEMP TABLE sdd034_losers ON COMMIT DROP AS
            SELECT s.id FROM cpap_sessions s
             WHERE EXISTS (SELECT 1 FROM cpap_sessions o
                            WHERE o.device_id = s.device_id
                              AND o.session_start = s.session_start
                              AND (COALESCE(o.duration_seconds, 0) > COALESCE(s.duration_seconds, 0)
                                OR (COALESCE(o.duration_seconds, 0) = COALESCE(s.duration_seconds, 0)
                                    AND o.id > s.id)))
        )");

        for (const char* table : kSessionChildTables) {
            const auto here = txn.exec_params(
                "SELECT to_regclass($1) IS NOT NULL", std::string(table));
            if (here.empty() || !here[0][0].as<bool>()) continue;
            txn.exec_params(std::string("DELETE FROM ") + table +
                            " WHERE session_id IN (SELECT id FROM sdd034_losers)");
        }
        const auto del = txn.exec_params(
            "DELETE FROM cpap_sessions WHERE id IN (SELECT id FROM sdd034_losers)");
        const int deleted = static_cast<int>(del.affected_rows());

        txn.exec_params("CREATE UNIQUE INDEX IF NOT EXISTS uq_device_session "
                        "ON cpap_sessions(device_id, session_start)");
        txn.commit();

        out.rows_deleted = deleted;
        out.ok = true;
        out.key_added = inspectSessionKey().key_present;
    } catch (const std::exception& e) {
        std::cerr << "DB: repairSessionKey: " << e.what() << std::endl;
        return {};
    }
    return out;
}

// ---------------------------------------------------------------------------
// SDD-051: re-file every row under a new device id, in one transaction.
// ---------------------------------------------------------------------------

int DatabaseService::moveDeviceId(const std::string& from, const std::string& to) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (from.empty() || to.empty() || from == to) return -1;
    if (!ensureConnection()) return -1;
    try {
        pqxx::work txn(*conn_);
        int sessions_moved = 0;
        for (const char* table : kDeviceIdTables) {
            const auto r = txn.exec_params(
                std::string("UPDATE ") + table + " SET device_id = $1 WHERE device_id = $2",
                to, from);
            if (std::string(table) == "cpap_sessions")
                sessions_moved = static_cast<int>(r.affected_rows());
        }
        // The agent's memory lives here too, when the agent has ever run.
        for (const char* table : {"agent_conversations", "agent_memory"}) {
            const auto exists = txn.exec_params("SELECT to_regclass($1) IS NOT NULL",
                                                std::string(table));
            if (!exists.empty() && exists[0][0].as<bool>())
                txn.exec_params(std::string("UPDATE ") + table +
                                    " SET device_id = $1 WHERE device_id = $2",
                                to, from);
        }
        txn.commit();
        return sessions_moved;
    } catch (const std::exception& e) {
        std::cerr << "DB: moveDeviceId: " << e.what() << std::endl;
        return -1;
    }
}

// ---------------------------------------------------------------------------
// cpap_session_files (SDD-014)
// ---------------------------------------------------------------------------

bool DatabaseService::replaceSessionFiles(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<SessionFileRef>& files) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
    std::tm* start_tm = cpapWall(&start_time_t);
    std::ostringstream start_oss;
    start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");

    try {
        WriteTxn t(*this);   // the night's transaction, inside replaceNight()
        pqxx::work& work = *t;

        // +/-5s, matching sessionExists: the stored start can differ from the
        // in-memory one by a rounding, and an exact match would record nothing.
        // The nearest row wins (SDD-077 D2): a card session saved a few
        // seconds off a Bluetooth row must get its own files.
        auto found = work.exec_params(
            "SELECT id FROM cpap_sessions WHERE device_id = $1 "
            "AND session_start BETWEEN $2::timestamp - interval '5 seconds' "
            "                      AND $2::timestamp + interval '5 seconds' "
            "ORDER BY ABS(EXTRACT(EPOCH FROM (session_start - $2::timestamp))) LIMIT 1",
            device_id, start_oss.str());
        if (found.empty()) return false;
        int session_id = found[0][0].as<int>();

        // Delete-then-insert, so a reparse replaces the set instead of doubling it.
        work.exec_params("DELETE FROM cpap_session_files WHERE session_id = $1", session_id);
        for (const auto& f : files) {
            work.exec_params(
                "INSERT INTO cpap_session_files (session_id, kind, rel_path, source) "
                "VALUES ($1, $2, $3, $4) ON CONFLICT (session_id, rel_path) DO NOTHING",
                session_id, f.kind, f.rel_path, f.source);
        }
        t.commit();
        return true;

    } catch (const std::exception& e) {
        std::cerr << "DB: replaceSessionFiles failed: " << e.what() << std::endl;
        return false;
    }
}

std::vector<SessionFileRef> DatabaseService::getSessionFilesForDateFolder(
    const std::string& device_id, const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<SessionFileRef> out;
    if (!ensureConnection()) return out;

    try {
        pqxx::work work(*conn_);
        std::string pattern = "%DATALOG/" + date_folder + "/%";
        auto rows = work.exec_params(
            "SELECT f.kind, f.rel_path, COALESCE(f.source, 'card') FROM cpap_session_files f "
            "JOIN cpap_sessions s ON s.id = f.session_id "
            "WHERE s.device_id = $1 AND f.rel_path::text LIKE $2 "
            "ORDER BY f.rel_path",
            device_id, pattern);
        for (const auto& r : rows) {
            out.push_back({r[0].as<std::string>(), r[1].as<std::string>(), r[2].as<std::string>()});
        }
    } catch (const std::exception& e) {
        std::cerr << "DB: getSessionFilesForDateFolder failed: " << e.what() << std::endl;
    }
    return out;
}

bool DatabaseService::saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) {
    if (records.empty()) return true;

    if (!ensureConnection()) {
        std::cerr << "DB: saveSTRDailyRecords failed - no connection" << std::endl;
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);

    try {
        pqxx::work txn(*conn_);

        // Ensure table exists
        txn.exec(R"(
            CREATE TABLE IF NOT EXISTS cpap_daily_summary (
                id SERIAL PRIMARY KEY,
                device_id TEXT NOT NULL,
                record_date DATE NOT NULL,
                mask_pairs JSONB DEFAULT '[]',
                mask_events INT DEFAULT 0,
                duration_minutes FLOAT DEFAULT 0,
                patient_hours FLOAT DEFAULT 0,
                machine_hours FLOAT,
                ahi FLOAT, hi FLOAT, ai FLOAT, oai FLOAT, cai FLOAT, uai FLOAT,
                rin FLOAT, csr FLOAT,
                mask_press_50 FLOAT, mask_press_95 FLOAT, mask_press_max FLOAT,
                therapy_press_50 FLOAT, therapy_press_95 FLOAT, therapy_press_max FLOAT,
                leak_50 FLOAT, leak_95 FLOAT, leak_max FLOAT,
                spo2_50 FLOAT, spo2_95 FLOAT,
                resp_rate_50 FLOAT, tid_vol_50 FLOAT, min_vent_50 FLOAT,
                mode INT, epr_level FLOAT, pressure_setting FLOAT,
                fault_device INT DEFAULT 0, fault_alarm INT DEFAULT 0,
                ahi_str FLOAT, hi_str FLOAT, ai_str FLOAT, oai_str FLOAT, cai_str FLOAT, uai_str FLOAT,
                rin_str FLOAT, duration_minutes_str FLOAT, index_source TEXT,
                leak_50_str FLOAT, leak_95_str FLOAT, mask_press_50_str FLOAT, spo2_50_str FLOAT,
                created_at TIMESTAMP DEFAULT NOW(),
                updated_at TIMESTAMP DEFAULT NOW(),
                UNIQUE (device_id, record_date)
            )
        )");

        for (const auto& r : records) {
            auto date_t = std::chrono::system_clock::to_time_t(r.record_date);
            std::tm* tm = cpapWall(&date_t);
            std::ostringstream date_oss;
            date_oss << std::put_time(tm, "%Y-%m-%d");

            // Build mask_pairs JSON
            std::ostringstream pairs_json;
            pairs_json << "[";
            for (size_t i = 0; i < r.mask_pairs.size(); ++i) {
                if (i > 0) pairs_json << ",";
                auto on_t = std::chrono::system_clock::to_time_t(r.mask_pairs[i].first);
                auto off_t = std::chrono::system_clock::to_time_t(r.mask_pairs[i].second);
                std::tm on_tm = *cpapWall(&on_t);
                std::tm off_tm = *cpapWall(&off_t);
                std::ostringstream on_oss, off_oss;
                on_oss << std::put_time(&on_tm, "%Y-%m-%dT%H:%M:%S");
                off_oss << std::put_time(&off_tm, "%Y-%m-%dT%H:%M:%S");
                pairs_json << "{\"on\":\"" << on_oss.str() << "\",\"off\":\"" << off_oss.str() << "\"}";
            }
            pairs_json << "]";

            std::string query = R"(
                INSERT INTO cpap_daily_summary
                    (device_id, record_date, mask_pairs, mask_events, duration_minutes, patient_hours,
                     ahi, hi, ai, oai, cai, uai, rin, csr,
                     mask_press_50, mask_press_95, mask_press_max,
                     leak_50, leak_95, leak_max,
                     spo2_50, spo2_95,
                     resp_rate_50, tid_vol_50, min_vent_50,
                     mode, epr_level, pressure_setting,
                     fault_device, fault_alarm,
                     -- Appended, not slotted next to patient_hours: the VALUES
                     -- list below is explicitly numbered $1..$N, so a column
                     -- inserted mid-list silently shifts every placeholder
                     -- after it.
                     machine_hours,
                     -- SDD-026: the machine's own copy, in its own columns.
                     ahi_str, hi_str, ai_str, oai_str, cai_str, uai_str, rin_str,
                     duration_minutes_str, index_source, updated_at,
                     -- SDD-033 D1: appended, for the same reason.
                     leak_50_str, leak_95_str, mask_press_50_str, spo2_50_str,
                     -- SDD-082 B10: the settings, appended for the same reason.
                     family, apap_min_pressure, apap_max_pressure,
                     bl_min_epap, bl_max_ipap, bl_ps, bl_ipap, bl_epap)
                VALUES ($1, $2, $3::jsonb, $4, $5, $6,
                        $7, $8, $9, $10, $11, $12, $13, $14,
                        $15, $16, $17,
                        $18, $19, $20,
                        $21, $22,
                        $23, $24, $25,
                        $26, $27, $28,
                        $29, $30,
                        $31,
                        $7, $8, $9, $10, $11, $12, $13,
                        $5, 'str', NOW(),
                        -- NULL where the STR has none (StrPercentile.h's rule:
                        -- a leak of 0 is a reading, a pressure or SpO2 of 0 is not).
                        CASE WHEN $18::float >= 0 THEN $18::float END,
                        CASE WHEN $19::float >= 0 THEN $19::float END,
                        CASE WHEN $15::float > 0 THEN $15::float END,
                        CASE WHEN $21::float > 0 THEN $21::float END,
                        -- SDD-082 B10: -1 is "the STR has none" (StrSettings.h).
                        $32,
                        CASE WHEN $33::float >= 0 THEN $33::float END,
                        CASE WHEN $34::float >= 0 THEN $34::float END,
                        CASE WHEN $35::float >= 0 THEN $35::float END,
                        CASE WHEN $36::float >= 0 THEN $36::float END,
                        CASE WHEN $37::float >= 0 THEN $37::float END,
                        CASE WHEN $38::float >= 0 THEN $38::float END,
                        CASE WHEN $39::float >= 0 THEN $39::float END)
                ON CONFLICT (device_id, record_date) DO UPDATE SET
                    -- SDD-082 B10: the STR is the only writer of the settings.
                    family = EXCLUDED.family,
                    apap_min_pressure = EXCLUDED.apap_min_pressure,
                    apap_max_pressure = EXCLUDED.apap_max_pressure,
                    bl_min_epap = EXCLUDED.bl_min_epap, bl_max_ipap = EXCLUDED.bl_max_ipap,
                    bl_ps = EXCLUDED.bl_ps, bl_ipap = EXCLUDED.bl_ipap, bl_epap = EXCLUDED.bl_epap,
                    mask_pairs = EXCLUDED.mask_pairs,
                    mask_events = EXCLUDED.mask_events,
                    machine_hours = EXCLUDED.machine_hours,
                    -- SDD-026: the STR's copy always lands in its own columns.
                    ahi_str = EXCLUDED.ahi_str, hi_str = EXCLUDED.hi_str, ai_str = EXCLUDED.ai_str,
                    oai_str = EXCLUDED.oai_str, cai_str = EXCLUDED.cai_str, uai_str = EXCLUDED.uai_str,
                    rin_str = EXCLUDED.rin_str,
                    duration_minutes_str = EXCLUDED.duration_minutes_str,
                    leak_50_str = EXCLUDED.leak_50_str, leak_95_str = EXCLUDED.leak_95_str,
                    mask_press_50_str = EXCLUDED.mask_press_50_str,
                    spo2_50_str = EXCLUDED.spo2_50_str,
                    -- The shared columns are OURS once the night has sessions.
                    -- The STR only fills them for a night we have no sessions
                    -- for, and index_source says so.
                    duration_minutes = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                            THEN cpap_daily_summary.duration_minutes ELSE EXCLUDED.duration_minutes END,
                    patient_hours    = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                            THEN cpap_daily_summary.patient_hours ELSE EXCLUDED.patient_hours END,
                    ahi = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.ahi ELSE EXCLUDED.ahi END,
                    hi  = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.hi  ELSE EXCLUDED.hi  END,
                    ai  = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.ai  ELSE EXCLUDED.ai  END,
                    oai = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.oai ELSE EXCLUDED.oai END,
                    cai = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.cai ELSE EXCLUDED.cai END,
                    uai = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.uai ELSE EXCLUDED.uai END,
                    rin = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN cpap_daily_summary.rin ELSE EXCLUDED.rin END,
                    index_source = CASE WHEN cpap_daily_summary.index_source = 'computed' THEN 'computed' ELSE 'str' END,
                    csr = EXCLUDED.csr,
                    -- Measured by our sessions too, so on a night we have
                    -- sessions for the STR fills these only where ours is
                    -- NULL (calculated metrics supersede the STR, 2026-09-13).
                    mask_press_50 = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.mask_press_50, EXCLUDED.mask_press_50) ELSE EXCLUDED.mask_press_50 END,
                    leak_50       = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.leak_50, EXCLUDED.leak_50) ELSE EXCLUDED.leak_50 END,
                    leak_95       = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.leak_95, EXCLUDED.leak_95) ELSE EXCLUDED.leak_95 END,
                    spo2_50       = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.spo2_50, EXCLUDED.spo2_50) ELSE EXCLUDED.spo2_50 END,
                    leak_max = EXCLUDED.leak_max,
                    spo2_95 = EXCLUDED.spo2_95,
                    -- Issue #38: ours as well (the session aggregate's
                    -- percentiles), so the same rule as leak and pressure.
                    mask_press_95  = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                          THEN COALESCE(cpap_daily_summary.mask_press_95, EXCLUDED.mask_press_95) ELSE EXCLUDED.mask_press_95 END,
                    mask_press_max = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                          THEN COALESCE(cpap_daily_summary.mask_press_max, EXCLUDED.mask_press_max) ELSE EXCLUDED.mask_press_max END,
                    resp_rate_50  = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.resp_rate_50, EXCLUDED.resp_rate_50) ELSE EXCLUDED.resp_rate_50 END,
                    tid_vol_50    = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.tid_vol_50, EXCLUDED.tid_vol_50) ELSE EXCLUDED.tid_vol_50 END,
                    min_vent_50   = CASE WHEN cpap_daily_summary.index_source = 'computed'
                                         THEN COALESCE(cpap_daily_summary.min_vent_50, EXCLUDED.min_vent_50) ELSE EXCLUDED.min_vent_50 END,
                    mode = EXCLUDED.mode, epr_level = EXCLUDED.epr_level,
                    pressure_setting = EXCLUDED.pressure_setting,
                    fault_device = EXCLUDED.fault_device,
                    fault_alarm = EXCLUDED.fault_alarm,
                    updated_at = NOW()
            )";

            // STRDailyRecord::patient_hours is the RAW ResMed PatientHours
            // signal, which is a lifetime counter, not this day's usage. The
            // parser is right to name its field after the signal; the column it
            // used to land in was the thing that was wrong. So the day's hours
            // are derived from Duration here, and the counter goes to its own
            // column. See SDD-019's note on why duration_minutes is the honest
            // source for anything per-day.
            const StrSettings st = strSettingsOf(r);
            const auto orNone = [](const std::optional<double>& v) { return v ? *v : -1.0; };
            txn.exec_params(query,
                r.device_id, date_oss.str(), pairs_json.str(),
                r.mask_events, r.duration_minutes, r.duration_minutes / 60.0,
                r.ahi, r.hi, r.ai, r.oai, r.cai, r.uai, r.rin, r.csr,
                r.mask_press_50, r.mask_press_95, r.mask_press_max,
                r.leak_50, r.leak_95, r.leak_max,
                r.spo2_50, r.spo2_95,
                r.resp_rate_50, r.tid_vol_50, r.min_vent_50,
                r.mode, r.epr_level, r.pressure_setting,
                r.fault_device, r.fault_alarm,
                r.patient_hours,  // $31, the lifetime counter
                // $32..$39, SDD-082 B10
                st.family, orNone(st.apap_min), orNone(st.apap_max),
                orNone(st.bl_min_epap), orNone(st.bl_max_ipap), orNone(st.bl_ps),
                orNone(st.bl_ipap), orNone(st.bl_epap)
            );
        }

        txn.commit();
        std::cout << "DB: Saved " << records.size() << " STR daily records" << std::endl;
        return true;

    } catch (const std::exception& e) {
        std::cerr << "DB: saveSTRDailyRecords error: " << e.what() << std::endl;
        return false;
    }
}

std::optional<std::string> DatabaseService::getLastSTRDate(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (!ensureConnection()) return std::nullopt;

    try {
        pqxx::work txn(*conn_);
        auto result = txn.exec_params(
            "SELECT MAX(record_date)::text FROM cpap_daily_summary WHERE device_id = $1",
            device_id
        );
        txn.commit();

        if (result.empty() || result[0][0].is_null()) return std::nullopt;
        return result[0][0].as<std::string>();

    } catch (const std::exception& e) {
        std::cerr << "DB: getLastSTRDate error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

bool DatabaseService::aggregateDailySummaryFromSessions(const std::string& device_id) {
    return aggregateDailySummary(device_id, "");
}

bool DatabaseService::aggregateDailySummaryForNight(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
    // The label session_start is stored under, as getNightlyMetrics writes it.
    auto start_time_t = std::chrono::system_clock::to_time_t(session_start);
    std::tm* start_tm = cpapWall(&start_time_t);
    std::ostringstream start_oss;
    start_oss << std::put_time(start_tm, "%Y-%m-%d %H:%M:%S");
    return aggregateDailySummary(device_id, start_oss.str());
}

bool DatabaseService::aggregateDailySummary(const std::string& device_id,
                                            const std::string& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    // One night, as on SQLite: a session is saved after every file a burst
    // downloads, and that save must not re-derive the whole history. $2 is any
    // time in the night wanted; no statement names it for every night, so it
    // is only passed for one (Postgres refuses a parameter nothing uses).
    const bool one_night = !session_start.empty();
    const std::string the_night = "DATE($2::timestamp - INTERVAL '12 hours')";
    const std::string of_sessions =
        one_night ? " AND DATE(s.session_start - INTERVAL '12 hours') = " + the_night + " " : " ";
    const std::string of_summary = one_night ? " AND d.record_date = " + the_night + " " : " ";
    const auto run = [&](pqxx::work& txn, const std::string& statement) {
        if (one_night) txn.exec_params(statement, device_id, session_start);
        else txn.exec_params(statement, device_id);
    };

    // NULLIF(...,0) on pressure/spo2/epr: PrismaParser doesn't aggregate WMEDF
    // signal samples yet (issue #15), so those columns are always 0 in
    // cpap_session_metrics -- store NULL rather than a misleading zero.
    //
    // SDD-047 D2: the indexes are the night's typed events over its summed
    // hours, the one formula getNightlyMetrics uses too (sql::nightIndexColumns).
    try {
        pqxx::work txn(*conn_);
        run(txn, R"(
            INSERT INTO cpap_daily_summary
                (device_id, record_date, duration_minutes, patient_hours,
                 ahi, hi, ai, oai, cai, uai, rin, mask_events, mask_pairs,
                 mask_press_50, leak_50, leak_95, spo2_50, epr_level, mode,
                 index_kind, index_source, updated_at)
            SELECT
                s.device_id,
                DATE(s.session_start - INTERVAL '12 hours') AS record_date,
                -- SDD-026 as amended 2026-09-13: the night's hours are the
                -- sum of OUR session spans and every index divides by them.
                -- Never the STR's Duration, which counts a mask-on only once
                -- it ends and so froze a live night at its first mask-off.
                ROUND((SUM(s.duration_seconds) / 60.0)::numeric, 1),
                ROUND((SUM(s.duration_seconds) / 3600.0)::numeric, 2),
)" + sql::nightIndexColumns("m", "s", DbType::POSTGRESQL) + R"(,
                SUM(COALESCE(m.total_events,0))::int AS mask_events,
                '[]'::jsonb AS mask_pairs,
                -- SDD-033: session means by duration. The percentiles are ours
                -- here; D1 (the STR's on a multi-session night) is applied by
                -- the statement after this one, so that no engine's re-derive
                -- reads the table it writes (MySQL leaves that undefined).
                ROUND(COALESCE(
                    SUM(CASE WHEN m.avg_mask_pressure > 0 THEN m.avg_mask_pressure * s.duration_seconds END)
                        / NULLIF(SUM(CASE WHEN m.avg_mask_pressure > 0 THEN s.duration_seconds END), 0),
                    AVG(NULLIF(m.avg_mask_pressure, 0)))::numeric, 1),
                -- Issue #38: a leak of 0 is a reading when the session has
                -- leak minutes (an AirSense 11 mostly reads 0). Only a
                -- session without any is "none"; this engine stores its
                -- missing percentile as 0, so the 0 alone cannot say which.
                ROUND(AVG(CASE WHEN m.leak_p50 > 0 OR EXISTS (
                        SELECT 1 FROM cpap_calculated_metrics c
                         WHERE c.session_id = s.id AND c.leak_rate IS NOT NULL)
                    THEN m.leak_p50 END)::numeric, 2),
                ROUND(AVG(CASE WHEN m.leak_p95 > 0 OR EXISTS (
                        SELECT 1 FROM cpap_calculated_metrics c
                         WHERE c.session_id = s.id AND c.leak_rate IS NOT NULL)
                    THEN m.leak_p95 END)::numeric, 2),
                ROUND(COALESCE(
                    SUM(CASE WHEN m.avg_spo2 > 0 THEN m.avg_spo2 * s.duration_seconds END)
                        / NULLIF(SUM(CASE WHEN m.avg_spo2 > 0 THEN s.duration_seconds END), 0),
                    AVG(NULLIF(m.avg_spo2, 0)))::numeric, 1),
                ROUND(COALESCE(
                    SUM(CASE WHEN m.avg_epr_pressure > 0 THEN m.avg_epr_pressure * s.duration_seconds END)
                        / NULLIF(SUM(CASE WHEN m.avg_epr_pressure > 0 THEN s.duration_seconds END), 0),
                    AVG(NULLIF(m.avg_epr_pressure, 0)))::numeric, 2),
                MAX(COALESCE(m.therapy_mode, 0)),
                -- SDD-024 / SDD-072 D1: the night's kind, as on SQLite (MAX
                -- over text: any ungraded session makes the night ungraded).
                MAX(COALESCE(m.index_kind, 'ahi')),
                'computed',
                NOW()
            FROM cpap_sessions s
            JOIN cpap_session_metrics m ON m.session_id = s.id
            WHERE s.device_id = $1)" + of_sessions + R"(
            GROUP BY s.device_id, DATE(s.session_start - INTERVAL '12 hours')
            ON CONFLICT (device_id, record_date) DO UPDATE SET
                -- SDD-026: ours wins for the index family and the night's
                -- duration, and says so. The STR's copy sits in the _str
                -- columns untouched.
                duration_minutes = EXCLUDED.duration_minutes,
                patient_hours    = EXCLUDED.patient_hours,
                ahi = EXCLUDED.ahi, hi = EXCLUDED.hi, ai = EXCLUDED.ai,
                oai = EXCLUDED.oai, cai = EXCLUDED.cai, uai = EXCLUDED.uai, rin = EXCLUDED.rin,
                index_source     = 'computed',
                mask_events      = EXCLUDED.mask_events,
                -- Leak, pressure and SpO2 are measured by our sessions, so
                -- ours win wherever we have them (2026-09-13) and every
                -- re-parse updates them. Where ours is NULL the row keeps
                -- what it has, which is the STR's when one was read.
                mask_press_50    = COALESCE(EXCLUDED.mask_press_50, cpap_daily_summary.mask_press_50),
                leak_50          = COALESCE(EXCLUDED.leak_50, cpap_daily_summary.leak_50),
                leak_95          = COALESCE(EXCLUDED.leak_95, cpap_daily_summary.leak_95),
                spo2_50          = COALESCE(EXCLUDED.spo2_50, cpap_daily_summary.spo2_50),
                -- We do not compute these: mask pairs and mode are
                -- placeholders here and our EPR figure is a pressure, not the
                -- machine's level. Once an STR has written the row they stay.
                mask_pairs       = CASE WHEN cpap_daily_summary.ahi_str IS NOT NULL THEN cpap_daily_summary.mask_pairs    ELSE EXCLUDED.mask_pairs    END,
                epr_level        = CASE WHEN cpap_daily_summary.ahi_str IS NOT NULL THEN cpap_daily_summary.epr_level     ELSE EXCLUDED.epr_level     END,
                mode             = CASE WHEN cpap_daily_summary.ahi_str IS NOT NULL THEN cpap_daily_summary.mode          ELSE EXCLUDED.mode          END,
                updated_at       = NOW()
        )");

        // SDD-033 D1: on a night of more than one session the percentiles are
        // the STR's. Its own statement, counting sessions in cpap_sessions.
        run(txn, R"(
            UPDATE cpap_daily_summary d
               SET leak_50       = COALESCE(d.leak_50_str, d.leak_50),
                   leak_95       = COALESCE(d.leak_95_str, d.leak_95),
                   mask_press_50 = COALESCE(d.mask_press_50_str, d.mask_press_50),
                   spo2_50       = COALESCE(d.spo2_50_str, d.spo2_50)
             WHERE d.device_id = $1)" + of_summary + R"(
               AND (SELECT COUNT(*) FROM cpap_sessions s
                     WHERE s.device_id = d.device_id
                       AND DATE(s.session_start - INTERVAL '12 hours') = d.record_date) > 1
        )");

        // Issue #38: respiratory rate, tidal volume and minute ventilation
        // (the night's median), and mask pressure's 95th percentile and
        // maximum, are ours too, from the per-minute calculated metrics.
        // Without this only an STR ever wrote them, so every night newer
        // than the STR charted as zero. tidal_volume is mL, the column is
        // litres like the STR's. The STR fills a night we have no
        // calculated metrics for.
        run(txn, R"(
            UPDATE cpap_daily_summary d
               SET resp_rate_50   = COALESCE(ROUND(x.rr::numeric, 1), d.resp_rate_50),
                   tid_vol_50     = COALESCE(ROUND((x.tv / 1000.0)::numeric, 3), d.tid_vol_50),
                   min_vent_50    = COALESCE(ROUND(x.mv::numeric, 2), d.min_vent_50),
                   mask_press_95  = COALESCE(ROUND(x.mp95::numeric, 2), d.mask_press_95),
                   mask_press_max = COALESCE(ROUND(x.mpmax::numeric, 2), d.mask_press_max),
                   -- Issue #56: the delivered therapy pressure. No STR copy
                   -- exists, so a night without calculated metrics keeps NULL.
                   therapy_press_50  = COALESCE(ROUND(x.tp50::numeric, 2), d.therapy_press_50),
                   therapy_press_95  = COALESCE(ROUND(x.tp95::numeric, 2), d.therapy_press_95),
                   therapy_press_max = COALESCE(ROUND(x.tpmax::numeric, 2), d.therapy_press_max)
              FROM (SELECT DATE(s.session_start - INTERVAL '12 hours') AS night,
                           percentile_cont(0.5) WITHIN GROUP (ORDER BY NULLIF(c.respiratory_rate, 0))   AS rr,
                           percentile_cont(0.5) WITHIN GROUP (ORDER BY NULLIF(c.tidal_volume, 0))       AS tv,
                           percentile_cont(0.5) WITHIN GROUP (ORDER BY NULLIF(c.minute_ventilation, 0)) AS mv,
                           percentile_cont(0.95) WITHIN GROUP (ORDER BY NULLIF(c.mask_pressure, 0))     AS mp95,
                           MAX(NULLIF(c.mask_pressure, 0))                                              AS mpmax,
                           percentile_cont(0.5) WITHIN GROUP (ORDER BY NULLIF(c.therapy_pressure, 0))   AS tp50,
                           percentile_cont(0.95) WITHIN GROUP (ORDER BY NULLIF(c.therapy_pressure, 0))  AS tp95,
                           MAX(NULLIF(c.therapy_pressure, 0))                                           AS tpmax
                      FROM cpap_calculated_metrics c
                      JOIN cpap_sessions s ON s.id = c.session_id
                     WHERE s.device_id = $1)" + of_sessions + R"(
                     GROUP BY 1) x
             WHERE d.device_id = $1
               AND d.record_date = x.night
        )");

        txn.commit();
        return true;

    } catch (const std::exception& e) {
        std::cerr << "DB: aggregateDailySummaryFromSessions error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::executeRaw(const std::string& sql) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        txn.exec(sql);
        txn.commit();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "DB: executeRaw error: " << e.what() << std::endl;
        return false;
    }
}

// ── Oximetry (O2 Ring) ──────────────────────────────────────────────────

static std::string fmtTs(std::chrono::system_clock::time_point tp) {
    auto tt = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{}; gmtime_r(&tt, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

bool DatabaseService::saveOximetrySession(const std::string& device_id,
                                           const cpapdash::parser::OximetrySession& session) {
    return saveOximetrySessionFrom(device_id, session, OximetryOrigin{});
}

bool DatabaseService::saveOximetrySessionFrom(const std::string& device_id,
                                               const cpapdash::parser::OximetrySession& session,
                                               const OximetryOrigin& origin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);

        // Upsert session
        auto r = txn.exec_params(R"(
            INSERT INTO oximetry_sessions
                (device_id, filename, start_time, end_time, duration_seconds,
                 sample_interval, avg_spo2, min_spo2, spo2_baseline,
                 time_below_90, time_below_88, odi_3pct, desat_count,
                 avg_hr, min_hr, max_hr, valid_samples, total_samples,
                 cpap_session_date, source, device_name)
            VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21)
            ON CONFLICT (filename) DO UPDATE SET
                source = EXCLUDED.source,
                device_name = EXCLUDED.device_name,
                start_time = EXCLUDED.start_time,
                end_time = EXCLUDED.end_time,
                sample_interval = EXCLUDED.sample_interval,
                cpap_session_date = EXCLUDED.cpap_session_date,
                duration_seconds = EXCLUDED.duration_seconds,
                avg_spo2 = EXCLUDED.avg_spo2,
                min_spo2 = EXCLUDED.min_spo2,
                spo2_baseline = EXCLUDED.spo2_baseline,
                time_below_90 = EXCLUDED.time_below_90,
                time_below_88 = EXCLUDED.time_below_88,
                odi_3pct = EXCLUDED.odi_3pct,
                desat_count = EXCLUDED.desat_count,
                avg_hr = EXCLUDED.avg_hr,
                min_hr = EXCLUDED.min_hr,
                max_hr = EXCLUDED.max_hr,
                valid_samples = EXCLUDED.valid_samples,
                total_samples = EXCLUDED.total_samples
            RETURNING id
        )",
            device_id, session.filename,
            fmtTs(session.start_time),
            fmtTs(session.end_time),
            session.duration_seconds, session.sample_interval,
            session.metrics.avg_spo2, session.metrics.min_spo2,
            session.metrics.spo2_baseline,
            session.metrics.time_below_90_pct, session.metrics.time_below_88_pct,
            session.metrics.odi_3pct, session.metrics.desat_count_3pct,
            session.metrics.avg_hr, session.metrics.min_hr, session.metrics.max_hr,
            session.metrics.valid_samples, session.metrics.total_samples,
            session.date_str(), origin.source, origin.device_name
        );

        int session_id = r[0][0].as<int>();

        // Delete old samples, reinsert
        txn.exec_params("DELETE FROM oximetry_samples WHERE oximetry_session_id = $1", session_id);

        if (!session.samples.empty()) {
            std::ostringstream q;
            q << "INSERT INTO oximetry_samples (oximetry_session_id, timestamp, spo2, heart_rate, motion, vibration, valid, source) VALUES ";

            for (size_t i = 0; i < session.samples.size(); i++) {
                const auto& s = session.samples[i];
                // fmtTs (gmtime), matching the session header above. This loop
                // used std::localtime, so on any non-UTC host the samples landed
                // hours away from their own session's start_time in the same
                // table. The oximetry parsers read the ring's printed time as if
                // it were UTC, so gmtime is what gives that wall clock back.
                q << "(" << session_id << ", '" << fmtTs(s.timestamp) << "', "
                  << (int)s.spo2 << ", " << (int)s.heart_rate << ", "
                  << (int)s.motion << ", " << (int)s.vibration << ", "
                  << (s.valid() ? "true" : "false") << ", 'vld')";

                if (i < session.samples.size() - 1) q << ", ";
            }

            txn.exec(q.str());
        }

        // The ring's own file for this night has landed: it supersedes the
        // live stand-in the bridge polled into, so that one goes, on this
        // event and in this transaction. SDD-078: a Garmin night is not the
        // ring's file and leaves it.
        if (!isLiveOximetryFilename(session.filename) && oximetryOriginSupersedesLive(origin.source)) {
            const std::string live_of_night =
                "SELECT id FROM oximetry_sessions WHERE device_id = $1 AND " +
                sql::isLiveOxiFilename("filename") + " AND " +
                sql::sleepDay("start_time", DbType::POSTGRESQL) + " = $2::date";
            const std::string night = oximetrySleepDay(session.start_time);
            txn.exec_params("DELETE FROM oximetry_samples WHERE oximetry_session_id IN (" +
                                live_of_night + ")",
                            device_id, night);
            txn.exec_params("DELETE FROM oximetry_sessions WHERE id IN (" + live_of_night + ")",
                            device_id, night);
        }

        txn.commit();
        std::cout << "O2Ring: Saved to PostgreSQL (" << session.filename
                  << ", " << session.samples.size() << " samples)" << std::endl;
        return true;

    } catch (const std::exception& e) {
        std::cerr << "O2Ring: PostgreSQL save failed: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::oximetrySessionExists(const std::string& device_id,
                                             const std::string& filename) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(
            "SELECT 1 FROM oximetry_sessions WHERE device_id = $1 AND filename = $2",
            device_id, filename);
        txn.commit();
        return !r.empty();
    } catch (...) {
        return false;
    }
}

bool DatabaseService::saveLiveOximetrySample(const std::string& device_id,
                                              std::chrono::system_clock::time_point wall_clock,
                                              int spo2, int hr, int motion) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);

        // Stamped with the caller's ring wall clock, never NOW(): NOW() cast
        // into these TIMESTAMP columns is the server's TimeZone (UTC in most
        // containers), while every other ring row holds the ring's own clock.
        const std::string live_filename = liveOximetryFilename(wall_clock);
        const std::string ts = fmtTs(wall_clock);

        // Get or create live session
        auto r = txn.exec_params(
            "SELECT id FROM oximetry_sessions WHERE device_id = $1 AND filename = $2",
            device_id, live_filename);

        int session_id;
        if (r.empty()) {
            auto ins = txn.exec_params(R"(
                INSERT INTO oximetry_sessions
                    (device_id, filename, start_time, end_time, duration_seconds,
                     sample_interval, valid_samples, total_samples)
                VALUES ($1, $2, $3::timestamp, $3::timestamp, 0, 0, 0, 0)
                RETURNING id
            )", device_id, live_filename, ts);
            session_id = ins[0][0].as<int>();
        } else {
            session_id = r[0][0].as<int>();
        }

        // Insert sample
        txn.exec_params(R"(
            INSERT INTO oximetry_samples
                (oximetry_session_id, timestamp, spo2, heart_rate, motion, vibration, valid, source)
            VALUES ($1, $2::timestamp, $3, $4, $5, 0, true, 'live')
        )", session_id, ts, spo2, hr, motion);

        // Update session counts
        txn.exec_params(R"(
            UPDATE oximetry_sessions SET
                end_time = $2::timestamp,
                duration_seconds = EXTRACT(EPOCH FROM ($2::timestamp - start_time))::INT,
                total_samples = (SELECT COUNT(*) FROM oximetry_samples WHERE oximetry_session_id = $1),
                valid_samples = (SELECT COUNT(*) FROM oximetry_samples WHERE oximetry_session_id = $1 AND valid = true)
            WHERE id = $1
        )", session_id, ts);

        txn.commit();
        return true;

    } catch (const std::exception& e) {
        std::cerr << "O2Ring: PostgreSQL live sample failed: " << e.what() << std::endl;
        return false;
    }
}

IDatabase::OxiSummary DatabaseService::getOximetrySummary(
    const std::string& device_id, const std::string& date,
    const std::string& next_day) {
    OxiSummary s;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return s;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(
            "SELECT avg_spo2, min_spo2, spo2_baseline, odi_3pct, "
            "time_below_90, time_below_88, avg_hr, min_hr, max_hr, "
            "valid_samples, duration_seconds, desat_count, "
            "CASE WHEN COALESCE(source, '') = 'apple_watch' THEN 1 ELSE 0 END AS spot "
            "FROM oximetry_sessions WHERE device_id = $1 "
            // Filed under the date it started on, which is the next one after
            // midnight; sleepDay then keeps the night's own, not the
            // following evening's.
            "AND (cpap_session_date = $2 OR cpap_session_date = $3) "
            "AND " + sql::sleepDay("start_time", DbType::POSTGRESQL) + " = " +
            sql::castDate(4, DbType::POSTGRESQL) + " "
            "AND duration_seconds > 60 "
            "ORDER BY spot ASC, duration_seconds DESC LIMIT 1",
            device_id, date, next_day, sql::nightOfFolder(date));
        txn.commit();

        if (!r.empty()) {
            s.found = true;
            s.avg_spo2 = r[0]["avg_spo2"].as<double>(0);
            s.min_spo2 = r[0]["min_spo2"].as<double>(0);
            s.spo2_baseline = r[0]["spo2_baseline"].as<double>(0);
            s.odi_3pct = r[0]["odi_3pct"].as<double>(0);
            s.time_below_90 = r[0]["time_below_90"].as<double>(0);
            s.time_below_88 = r[0]["time_below_88"].as<double>(0);
            s.avg_hr = r[0]["avg_hr"].as<double>(0);
            s.min_hr = r[0]["min_hr"].as<int>(0);
            s.max_hr = r[0]["max_hr"].as<int>(0);
            s.valid_samples = r[0]["valid_samples"].as<int>(0);
            s.duration_seconds = r[0]["duration_seconds"].as<int>(0);
            s.desat_count = r[0]["desat_count"].as<int>(0);
            s.spot_readings = r[0]["spot"].as<int>(0) == 1;   // SDD-098
        }
    } catch (const std::exception& e) {
        std::cerr << "getOximetrySummary error: " << e.what() << std::endl;
    }

    return s;
}

IDatabase::OxiRangeSummary DatabaseService::getOximetryRangeSummary(
    const std::string& device_id, const std::string& start,
    const std::string& end) {
    OxiRangeSummary s;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return s;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(
            "SELECT COUNT(*) as nights, "
            "ROUND(AVG(avg_spo2)::numeric, 1) as avg_spo2, "
            "MIN(min_spo2) as min_spo2, "
            "ROUND(AVG(odi_3pct)::numeric, 1) as avg_odi, "
            "ROUND(AVG(time_below_90)::numeric, 1) as avg_below_90, "
            "ROUND(AVG(avg_hr)::numeric, 0) as avg_hr "
            "FROM oximetry_sessions WHERE device_id = $1 "
            "AND cpap_session_date >= $2 AND cpap_session_date <= $3 "
            "AND duration_seconds > 60 "
            "AND COALESCE(source, '') <> 'apple_watch'",
            device_id, start, end);
        txn.commit();

        if (!r.empty()) {
            s.nights = r[0]["nights"].as<int>(0);
            if (s.nights > 0) {
                s.found = true;
                s.avg_spo2 = r[0]["avg_spo2"].as<double>(0);
                s.min_spo2 = r[0]["min_spo2"].as<double>(0);
                s.avg_odi = r[0]["avg_odi"].as<double>(0);
                s.avg_below_90 = r[0]["avg_below_90"].as<double>(0);
                s.avg_hr = r[0]["avg_hr"].as<double>(0);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "getOximetryRangeSummary error: " << e.what() << std::endl;
    }

    return s;
}

std::vector<IDatabase::OxiNightlyPoint> DatabaseService::getOximetryNightlySpo2(
    const std::string& device_id, const std::string& start, const std::string& end) {
    std::vector<IDatabase::OxiNightlyPoint> pts;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return pts;
    try {
        pqxx::work txn(*conn_);
        // SDD-047: one row per night covering every recording of it, the mean
        // weighted by duration and the low the night's lowest. As on SQLite.
        auto rows = txn.exec_params(
            "SELECT cpap_session_date, "
            "SUM(avg_spo2 * duration_seconds) / SUM(duration_seconds) AS avg_spo2, "
            "MIN(min_spo2) AS min_spo2 "
            "FROM oximetry_sessions "
            "WHERE device_id = $1 "
            "AND cpap_session_date >= $2 AND cpap_session_date <= $3 "
            "AND avg_spo2 IS NOT NULL AND duration_seconds > 60 "
            "AND COALESCE(source, '') <> 'apple_watch' "
            "GROUP BY cpap_session_date "
            "ORDER BY cpap_session_date ASC",
            device_id, start, end);
        txn.commit();
        for (const auto& r : rows) {
            IDatabase::OxiNightlyPoint p;
            p.date     = r["cpap_session_date"].as<std::string>("");
            p.avg_spo2 = r["avg_spo2"].is_null() ? 0 : r["avg_spo2"].as<double>(0);
            p.min_spo2 = r["min_spo2"].is_null() ? 0 : r["min_spo2"].as<double>(0);
            pts.push_back(p);
        }
    } catch (const std::exception& e) {
        std::cerr << "getOximetryNightlySpo2 error: " << e.what() << std::endl;
    }
    return pts;
}

// ── Equipment profiles + supplies (SDD-004) ─────────────────────────────
//
// Conventions (shared with the SQLite/MySQL backends):
//   replace_after_days == -1  -> SQL NULL ("use the type default")
//   client_uuid == ""         -> SQL NULL
//   started_using_at == ""    -> SQL NULL; started_epoch == 0 when unset
//   deleted rows are tombstones: hidden from list*/get*, kept for sync,
//                               and tombstoning also clears active.
//   all instants are UTC: naive timestamp strings are read AS UTC on write and
//                         emitted as "YYYY-MM-DDTHH:MM:SSZ" on read, never in
//                         the server's local zone.

namespace {

// ISO-8601 UTC, matching what the app and the cloud API exchange.
constexpr const char* kIsoCols = R"(
    to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS"Z"') AS created_at,
    to_char(updated_at AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS"Z"') AS updated_at
)";

std::string typeCols() {
    return " id, type_key, label, category,"
           " COALESCE(default_replace_after_days, -1) AS default_replace_after_days,"
           " is_system, active ";
}

std::string profileCols() {
    return std::string(" id, COALESCE(client_uuid, '') AS client_uuid, name, active, deleted,")
           + kIsoCols;
}

std::string itemCols() {
    return std::string(
        " id, profile_id, COALESCE(client_uuid, '') AS client_uuid, type_key, category,"
        " COALESCE(brand, '') AS brand, COALESCE(model, '') AS model,"
        " COALESCE(variant, '') AS variant,"
        " COALESCE(to_char(started_using_at AT TIME ZONE 'UTC',"
        "                  'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"'), '') AS started_using_at,"
        // Extracted through UTC explicitly so started_epoch is identical on every
        // backend (SQLite/MySQL derive it in C++ with timegm_utc); a bare EXTRACT
        // would follow the server's TimeZone and shift due dates by a day.
        " COALESCE(EXTRACT(EPOCH FROM (started_using_at AT TIME ZONE 'UTC'))::bigint, 0)"
        "     AS started_epoch,"
        " COALESCE(replace_after_days, -1) AS replace_after_days,"
        " COALESCE(notes, '') AS notes, active, deleted,") + kIsoCols;
}

// Templated on the row type: libpqxx 7.10+ yields pqxx::row_ref when iterating a
// result, older versions yield pqxx::row. Naming either one concretely breaks the
// other, and the Windows CI runner (vcpkg) ships the newer one while Linux does
// not — so this only failed on Windows.
template <typename Row>
IDatabase::EquipmentType rowToType(const Row& r) {
    IDatabase::EquipmentType t;
    t.id                         = r["id"].template as<int>(0);
    t.type_key                   = r["type_key"].template as<std::string>("");
    t.label                      = r["label"].template as<std::string>("");
    t.category                   = r["category"].template as<std::string>("");
    t.default_replace_after_days = r["default_replace_after_days"].template as<int>(-1);
    t.is_system                  = r["is_system"].template as<bool>(false);
    t.active                     = r["active"].template as<bool>(true);
    return t;
}

template <typename Row>
IDatabase::EquipmentProfile rowToProfile(const Row& r) {
    IDatabase::EquipmentProfile p;
    p.id          = r["id"].template as<int>(0);
    p.client_uuid = r["client_uuid"].template as<std::string>("");
    p.name        = r["name"].template as<std::string>("");
    p.active      = r["active"].template as<bool>(true);
    p.deleted     = r["deleted"].template as<bool>(false);
    p.created_at  = r["created_at"].template as<std::string>("");
    p.updated_at  = r["updated_at"].template as<std::string>("");
    return p;
}

template <typename Row>
IDatabase::EquipmentItem rowToItem(const Row& r) {
    IDatabase::EquipmentItem it;
    it.id                 = r["id"].template as<int>(0);
    it.profile_id         = r["profile_id"].template as<int>(0);
    it.client_uuid        = r["client_uuid"].template as<std::string>("");
    it.type_key           = r["type_key"].template as<std::string>("");
    it.category           = r["category"].template as<std::string>("");
    it.brand              = r["brand"].template as<std::string>("");
    it.model              = r["model"].template as<std::string>("");
    it.variant            = r["variant"].template as<std::string>("");
    it.started_using_at   = r["started_using_at"].template as<std::string>("");
    it.started_epoch      = r["started_epoch"].template as<long long>(0);
    it.replace_after_days = r["replace_after_days"].template as<int>(-1);
    it.notes              = r["notes"].template as<std::string>("");
    it.active             = r["active"].template as<bool>(true);
    it.deleted            = r["deleted"].template as<bool>(false);
    it.created_at         = r["created_at"].template as<std::string>("");
    it.updated_at         = r["updated_at"].template as<std::string>("");
    return it;
}

} // namespace

std::vector<IDatabase::EquipmentType> DatabaseService::listEquipmentTypes() {
    std::vector<IDatabase::EquipmentType> types;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return types;

    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec("SELECT" + typeCols() +
                             "FROM cpap_equipment_types WHERE active = TRUE "
                             "ORDER BY is_system DESC, id");
        txn.commit();
        for (const auto& r : rows) types.push_back(rowToType(r));
    } catch (const std::exception& e) {
        std::cerr << "DB: listEquipmentTypes error: " << e.what() << std::endl;
    }
    return types;
}

std::optional<IDatabase::EquipmentType>
DatabaseService::resolveEquipmentType(const std::string& type_key) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;

    try {
        pqxx::work txn(*conn_);
        // Deliberately not filtered on active: existing items must still resolve
        // their interval after the user retires a type from the picker.
        auto rows = txn.exec_params("SELECT" + typeCols() +
                                    "FROM cpap_equipment_types WHERE type_key = $1",
                                    type_key);
        txn.commit();
        if (rows.empty()) return std::nullopt;
        return rowToType(rows[0]);
    } catch (const std::exception& e) {
        std::cerr << "DB: resolveEquipmentType error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

int DatabaseService::addEquipmentType(const IDatabase::EquipmentType& t) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(R"(
            INSERT INTO cpap_equipment_types
                (type_key, label, category, default_replace_after_days, is_system, active)
            VALUES ($1, $2, $3, NULLIF($4::int, -1), $5, $6)
            ON CONFLICT (type_key) DO NOTHING
            RETURNING id
        )",
            t.type_key, t.label, t.category,
            t.default_replace_after_days, t.is_system, t.active);
        txn.commit();

        if (r.empty()) {
            std::cerr << "DB: addEquipmentType duplicate type_key '" << t.type_key << "'" << std::endl;
            return -1;
        }
        return r[0]["id"].as<int>(-1);
    } catch (const std::exception& e) {
        std::cerr << "DB: addEquipmentType error: " << e.what() << std::endl;
        return -1;
    }
}

bool DatabaseService::updateEquipmentType(int id, const IDatabase::EquipmentType& t) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        // Seeded rows keep their key/category (items reference them); the interval
        // and label stay editable so a user can retune the resupply cadence.
        auto r = txn.exec_params(R"(
            UPDATE cpap_equipment_types SET
                type_key                   = CASE WHEN is_system THEN type_key ELSE $2 END,
                label                      = $3,
                category                   = CASE WHEN is_system THEN category ELSE $4 END,
                default_replace_after_days = NULLIF($5::int, -1),
                active                     = $6,
                updated_at                 = NOW()
            WHERE id = $1
        )",
            id, t.type_key, t.label, t.category, t.default_replace_after_days, t.active);
        txn.commit();
        return r.affected_rows() > 0;
    } catch (const std::exception& e) {
        std::cerr << "DB: updateEquipmentType error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::deleteEquipmentType(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(
            "UPDATE cpap_equipment_types SET active = FALSE, updated_at = NOW() "
            "WHERE id = $1 AND is_system = FALSE",
            id);
        txn.commit();
        return r.affected_rows() > 0;
    } catch (const std::exception& e) {
        std::cerr << "DB: deleteEquipmentType error: " << e.what() << std::endl;
        return false;
    }
}

std::vector<IDatabase::EquipmentProfile>
DatabaseService::listEquipmentProfiles(bool include_deleted) {
    std::vector<IDatabase::EquipmentProfile> profiles;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return profiles;

    try {
        pqxx::work txn(*conn_);
        std::string q = "SELECT" + profileCols() + "FROM cpap_equipment_profiles";
        if (!include_deleted) q += " WHERE deleted = FALSE";
        q += " ORDER BY id";
        auto rows = txn.exec(q);
        txn.commit();
        for (const auto& r : rows) profiles.push_back(rowToProfile(r));
    } catch (const std::exception& e) {
        std::cerr << "DB: listEquipmentProfiles error: " << e.what() << std::endl;
    }
    return profiles;
}

std::optional<IDatabase::EquipmentProfile> DatabaseService::getEquipmentProfile(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;

    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params("SELECT" + profileCols() +
                                    "FROM cpap_equipment_profiles "
                                    "WHERE id = $1 AND deleted = FALSE",
                                    id);
        txn.commit();
        if (rows.empty()) return std::nullopt;
        return rowToProfile(rows[0]);
    } catch (const std::exception& e) {
        std::cerr << "DB: getEquipmentProfile error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

int DatabaseService::upsertEquipmentProfile(const IDatabase::EquipmentProfile& p,
                                            const std::string& updated_at_override) {
    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;

    try {
        pqxx::work txn(*conn_);

        if (p.id <= 0) {
            auto r = txn.exec_params(R"(
                INSERT INTO cpap_equipment_profiles
                    (client_uuid, name, active, deleted, updated_at)
                VALUES (NULLIF($1::text, ''), $2, $3, $4,
                        COALESCE(NULLIF($5::text, '')::timestamptz, NOW()))
                RETURNING id
            )", p.client_uuid, p.name, p.active, p.deleted, ts);
            txn.commit();
            if (r.empty()) return -1;
            return r[0]["id"].as<int>(-1);
        }

        auto r = txn.exec_params(R"(
            UPDATE cpap_equipment_profiles SET
                client_uuid = NULLIF($2::text, ''),
                name        = $3,
                active      = $4,
                deleted     = $5,
                updated_at  = COALESCE(NULLIF($6::text, '')::timestamptz, NOW())
            WHERE id = $1
        )", p.id, p.client_uuid, p.name, p.active, p.deleted, ts);
        txn.commit();
        return r.affected_rows() > 0 ? p.id : -1;

    } catch (const std::exception& e) {
        std::cerr << "DB: upsertEquipmentProfile error: " << e.what() << std::endl;
        return -1;
    }
}

bool DatabaseService::tombstoneEquipmentProfile(int id,
                                                const std::string& updated_at_override) {
    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(
            "UPDATE cpap_equipment_profiles "
            "SET deleted = TRUE, active = FALSE, "
            "    updated_at = COALESCE(NULLIF($2::text, '')::timestamptz, NOW()) "
            "WHERE id = $1 AND deleted = FALSE",
            id, ts);
        // Soft cascade: the FK cascade only fires on a hard DELETE, and the items
        // must disappear from the supply view with their profile. Clearing active
        // as well frees the one-live-machine slot for the profile.
        txn.exec_params(
            "UPDATE cpap_equipment_items "
            "SET deleted = TRUE, active = FALSE, "
            "    updated_at = COALESCE(NULLIF($2::text, '')::timestamptz, NOW()) "
            "WHERE profile_id = $1 AND deleted = FALSE",
            id, ts);
        txn.commit();
        return r.affected_rows() > 0;
    } catch (const std::exception& e) {
        std::cerr << "DB: tombstoneEquipmentProfile error: " << e.what() << std::endl;
        return false;
    }
}

int DatabaseService::ensureDefaultEquipmentProfile() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;

    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec(
            "SELECT id FROM cpap_equipment_profiles WHERE deleted = FALSE "
            "ORDER BY active DESC, id LIMIT 1");
        if (!rows.empty()) {
            int id = rows[0]["id"].as<int>(-1);
            txn.commit();
            return id;
        }

        auto ins = txn.exec(
            "INSERT INTO cpap_equipment_profiles (name) VALUES ('My CPAP') RETURNING id");
        txn.commit();
        if (ins.empty()) return -1;
        int id = ins[0]["id"].as<int>(-1);
        std::cout << "DB: Created default equipment profile 'My CPAP' (id " << id << ")" << std::endl;
        return id;

    } catch (const std::exception& e) {
        std::cerr << "DB: ensureDefaultEquipmentProfile error: " << e.what() << std::endl;
        return -1;
    }
}

std::vector<IDatabase::EquipmentItem> DatabaseService::listEquipmentItems(bool include_history) {
    std::vector<IDatabase::EquipmentItem> items;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return items;

    try {
        pqxx::work txn(*conn_);
        std::string q = "SELECT" + itemCols() +
                        "FROM cpap_equipment_items WHERE deleted = FALSE";
        if (!include_history) q += " AND active = TRUE";
        // Machines first, then id -- same sequence as the SQLite/MySQL backends.
        q += " ORDER BY CASE WHEN category = 'machine' THEN 0 ELSE 1 END, id";
        auto rows = txn.exec(q);
        txn.commit();
        for (const auto& r : rows) items.push_back(rowToItem(r));
    } catch (const std::exception& e) {
        std::cerr << "DB: listEquipmentItems error: " << e.what() << std::endl;
    }
    return items;
}

std::optional<IDatabase::EquipmentItem> DatabaseService::getEquipmentItem(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;

    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params("SELECT" + itemCols() +
                                    "FROM cpap_equipment_items "
                                    "WHERE id = $1 AND deleted = FALSE",
                                    id);
        txn.commit();
        if (rows.empty()) return std::nullopt;
        return rowToItem(rows[0]);
    } catch (const std::exception& e) {
        std::cerr << "DB: getEquipmentItem error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

bool DatabaseService::profileHasMachine(int profile_id, int exclude_item_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params(
            "SELECT 1 FROM cpap_equipment_items "
            "WHERE profile_id = $1 AND category = 'machine' "
            "AND active = TRUE AND deleted = FALSE AND id <> $2 LIMIT 1",
            profile_id, exclude_item_id);
        txn.commit();
        return !rows.empty();
    } catch (const std::exception& e) {
        std::cerr << "DB: profileHasMachine error: " << e.what() << std::endl;
        return false;
    }
}

int DatabaseService::upsertEquipmentItem(const IDatabase::EquipmentItem& item,
                                         const std::string& updated_at_override) {
    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);
    // Resolve the category from the type before opening our own transaction
    // (resolveEquipmentType runs its own txn; nesting one inside another throws).
    std::string category = item.category;
    if (category.empty()) {
        if (auto t = resolveEquipmentType(item.type_key)) category = t->category;
        if (category.empty()) category = "accessory";
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;

    try {
        pqxx::work txn(*conn_);

        if (item.id <= 0) {
            auto r = txn.exec_params(R"(
                INSERT INTO cpap_equipment_items
                    (profile_id, client_uuid, type_key, category, brand, model, variant,
                     started_using_at, replace_after_days, notes, active, deleted,
                     updated_at)
                VALUES ($1, NULLIF($2::text, ''), $3, $4, $5, $6, $7,
                        NULLIF($8::text, '')::timestamp AT TIME ZONE 'UTC',
                        NULLIF($9::int, -1), $10, $11, $12,
                        COALESCE(NULLIF($13::text, '')::timestamptz, NOW()))
                RETURNING id
            )",
                item.profile_id, item.client_uuid, item.type_key, category,
                item.brand, item.model, item.variant,
                item.started_using_at, item.replace_after_days, item.notes,
                item.active, item.deleted, ts);
            txn.commit();
            if (r.empty()) return -1;
            return r[0]["id"].as<int>(-1);
        }

        auto r = txn.exec_params(R"(
            UPDATE cpap_equipment_items SET
                profile_id         = $2,
                client_uuid        = NULLIF($3::text, ''),
                type_key           = $4,
                category           = $5,
                brand              = $6,
                model              = $7,
                variant            = $8,
                started_using_at   = NULLIF($9::text, '')::timestamp AT TIME ZONE 'UTC',
                replace_after_days = NULLIF($10::int, -1),
                notes              = $11,
                active             = $12,
                deleted            = $13,
                updated_at         = COALESCE(NULLIF($14::text, '')::timestamptz, NOW())
            WHERE id = $1
        )",
            item.id, item.profile_id, item.client_uuid, item.type_key, category,
            item.brand, item.model, item.variant,
            item.started_using_at, item.replace_after_days, item.notes,
            item.active, item.deleted, ts);
        txn.commit();
        return r.affected_rows() > 0 ? item.id : -1;

    } catch (const std::exception& e) {
        // A unique_violation here is the one-machine-per-profile index doing its job.
        std::cerr << "DB: upsertEquipmentItem error: " << e.what() << std::endl;
        return -1;
    }
}

bool DatabaseService::tombstoneEquipmentItem(int id,
                                             const std::string& updated_at_override) {
    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;

    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(
            "UPDATE cpap_equipment_items "
            "SET deleted = TRUE, active = FALSE, "
            "    updated_at = COALESCE(NULLIF($2::text, '')::timestamptz, NOW()) "
            "WHERE id = $1 AND deleted = FALSE",
            id, ts);
        txn.commit();
        return r.affected_rows() > 0;
    } catch (const std::exception& e) {
        std::cerr << "DB: tombstoneEquipmentItem error: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// SDD-007: cleaning schedules
//
// Storage only. Due state is computed on read by computeCleaningStatus, never
// persisted, so there is no cached column to go stale.
// ---------------------------------------------------------------------------

namespace {
// Postgres renders TIMESTAMP as "YYYY-MM-DD HH:MM:SS[.ffffff]"; the pure
// function only needs whole seconds.
long long cleaningEpoch(const std::string& ts) {
    if (ts.size() < 10) return 0;
    std::tm tm{};
    tm.tm_year = std::atoi(ts.substr(0, 4).c_str()) - 1900;
    tm.tm_mon  = std::atoi(ts.substr(5, 2).c_str()) - 1;
    tm.tm_mday = std::atoi(ts.substr(8, 2).c_str());
    if (ts.size() >= 19) {
        tm.tm_hour = std::atoi(ts.substr(11, 2).c_str());
        tm.tm_min  = std::atoi(ts.substr(14, 2).c_str());
        tm.tm_sec  = std::atoi(ts.substr(17, 2).c_str());
    }
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31) return 0;
    const time_t t = timegm_utc(&tm);
    return t < 0 ? 0 : static_cast<long long>(t);
}

constexpr const char* kCleaningCols =
    "id, profile_id, item_id, client_uuid, task_key, label, interval_days, "
    "time_minutes, start_date, enabled, last_done_at, deleted, created_at, updated_at";

// Templated on the row type: this pqxx hands back row_ref from a range-for and
// row from operator[], and pinning either one breaks on the other version.
template <typename Row>
IDatabase::CleaningTask rowToCleaningTask(const Row& r) {
    IDatabase::CleaningTask t;
    t.id            = r["id"].template as<int>(0);
    t.profile_id    = r["profile_id"].template as<int>(0);
    t.item_id       = r["item_id"].is_null() ? 0 : r["item_id"].template as<int>(0);
    t.client_uuid   = r["client_uuid"].is_null() ? "" : r["client_uuid"].template as<std::string>("");
    t.task_key      = r["task_key"].template as<std::string>("");
    t.label         = r["label"].template as<std::string>("");
    t.interval_days = r["interval_days"].template as<int>(0);
    t.time_minutes  = r["time_minutes"].template as<int>(510);
    t.start_date    = r["start_date"].template as<std::string>("");
    t.enabled       = r["enabled"].template as<bool>(false);
    t.last_done_at  = r["last_done_at"].is_null() ? "" : r["last_done_at"].template as<std::string>("");
    t.deleted       = r["deleted"].template as<bool>(false);
    t.created_at    = r["created_at"].is_null() ? "" : r["created_at"].template as<std::string>("");
    t.updated_at    = r["updated_at"].is_null() ? "" : r["updated_at"].template as<std::string>("");
    t.start_date_epoch = cleaningEpoch(t.start_date);
    t.last_done_epoch  = t.last_done_at.empty() ? 0 : cleaningEpoch(t.last_done_at);
    return t;
}
}  // namespace

std::vector<IDatabase::CleaningTaskType> DatabaseService::listCleaningTaskTypes() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CleaningTaskType> out;
    if (!ensureConnection()) return out;
    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec(
            "SELECT id, task_key, label, applies_to_type_key, default_interval_days, "
            "is_system, active FROM cleaning_task_types WHERE active ORDER BY id");
        txn.commit();
        for (const auto& r : rows) {
            CleaningTaskType t;
            t.id                    = r["id"].as<int>(0);
            t.task_key              = r["task_key"].as<std::string>("");
            t.label                 = r["label"].as<std::string>("");
            t.applies_to_type_key   = r["applies_to_type_key"].is_null()
                                          ? "" : r["applies_to_type_key"].as<std::string>("");
            t.default_interval_days = r["default_interval_days"].as<int>(0);
            t.is_system             = r["is_system"].as<bool>(false);
            t.active                = r["active"].as<bool>(true);
            out.push_back(t);
        }
    } catch (const std::exception& e) {
        std::cerr << "listCleaningTaskTypes error: " << e.what() << std::endl;
    }
    return out;
}

std::vector<IDatabase::CleaningTask> DatabaseService::listCleaningTasks(int profile_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CleaningTask> out;
    if (!ensureConnection()) return out;
    try {
        pqxx::work txn(*conn_);
        // profile_id 0 means every profile; tombstones never surface.
        pqxx::result rows =
            (profile_id > 0)
                ? txn.exec_params(std::string("SELECT ") + kCleaningCols +
                                  " FROM cleaning_tasks WHERE NOT deleted AND profile_id = $1"
                                  " ORDER BY id", profile_id)
                : txn.exec(std::string("SELECT ") + kCleaningCols +
                           " FROM cleaning_tasks WHERE NOT deleted ORDER BY id");
        txn.commit();
        for (const auto& r : rows) out.push_back(rowToCleaningTask(r));
    } catch (const std::exception& e) {
        std::cerr << "listCleaningTasks error: " << e.what() << std::endl;
    }
    return out;
}

std::optional<IDatabase::CleaningTask> DatabaseService::getCleaningTask(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;
    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params(std::string("SELECT ") + kCleaningCols +
                                    " FROM cleaning_tasks WHERE id = $1", id);
        txn.commit();
        if (rows.empty()) return std::nullopt;
        return rowToCleaningTask(rows[0]);
    } catch (const std::exception& e) {
        std::cerr << "getCleaningTask error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

int DatabaseService::upsertCleaningTask(const CleaningTask& t,
                                        const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;
    try {
        pqxx::work txn(*conn_);
        const std::string ts = updated_at_override;

        if (t.id > 0) {
            auto r = txn.exec_params(R"(
                UPDATE cleaning_tasks
                   SET profile_id = $1, item_id = $2, client_uuid = NULLIF($3, ''),
                       task_key = $4, label = $5, interval_days = $6,
                       time_minutes = $7, start_date = $8, enabled = $9,
                       updated_at = COALESCE(NULLIF($10, '')::timestamp, CURRENT_TIMESTAMP)
                 WHERE id = $11 AND NOT deleted
             RETURNING id
            )", t.profile_id,
                (t.item_id > 0 ? std::optional<int>(t.item_id) : std::nullopt),
                t.client_uuid, t.task_key, t.label, t.interval_days,
                t.time_minutes, t.start_date, t.enabled, ts, t.id);
            txn.commit();
            return r.empty() ? -1 : r[0][0].as<int>();
        }

        auto r = txn.exec_params(R"(
            INSERT INTO cleaning_tasks
                (profile_id, item_id, client_uuid, task_key, label, interval_days,
                 time_minutes, start_date, enabled, created_at, updated_at)
            VALUES ($1, $2, NULLIF($3, ''), $4, $5, $6, $7, $8, $9,
                    COALESCE(NULLIF($10, '')::timestamp, CURRENT_TIMESTAMP),
                    COALESCE(NULLIF($10, '')::timestamp, CURRENT_TIMESTAMP))
            ON CONFLICT DO NOTHING
            RETURNING id
        )", t.profile_id,
            (t.item_id > 0 ? std::optional<int>(t.item_id) : std::nullopt),
            t.client_uuid, t.task_key, t.label, t.interval_days,
            t.time_minutes, t.start_date, t.enabled, ts);
        txn.commit();
        // Empty means the unique (profile_id, task_key) index rejected it, which
        // is exactly what makes /suggest idempotent.
        return r.empty() ? -1 : r[0][0].as<int>();
    } catch (const std::exception& e) {
        std::cerr << "upsertCleaningTask error: " << e.what() << std::endl;
        return -1;
    }
}

bool DatabaseService::tombstoneCleaningTask(int id,
                                            const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;
    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(R"(
            UPDATE cleaning_tasks
               SET deleted = TRUE, enabled = FALSE,
                   updated_at = COALESCE(NULLIF($1, '')::timestamp, CURRENT_TIMESTAMP)
             WHERE id = $2 AND NOT deleted
        )", updated_at_override, id);
        txn.commit();
        return r.affected_rows() > 0;
    } catch (const std::exception& e) {
        std::cerr << "tombstoneCleaningTask error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::markCleaningTaskDone(int id, const std::string& done_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;
    try {
        pqxx::work txn(*conn_);
        auto r = txn.exec_params(R"(
            UPDATE cleaning_tasks
               SET last_done_at = COALESCE(NULLIF($1, '')::timestamp, CURRENT_TIMESTAMP),
                   updated_at   = COALESCE(NULLIF($1, '')::timestamp, CURRENT_TIMESTAMP)
             WHERE id = $2 AND NOT deleted
        )", done_at_override, id);
        txn.commit();
        return r.affected_rows() > 0;
    } catch (const std::exception& e) {
        std::cerr << "markCleaningTaskDone error: " << e.what() << std::endl;
        return false;
    }
}

// -- SDD-008: sync folder ledger ---------------------------------------------

namespace {
constexpr const char* kSyncFolderCols =
    "date_folder, files_listed, complete, stable, last_total_size, "
    "last_file_count, str_due, str_day, sidecars_due, resync_size, resync_count";

// Templated on the row type for the same reason as rowToCleaningTask above:
// this pqxx hands back row_ref from a range-for and row from operator[].
template <typename Row>
FolderLedger rowToSyncFolder(const Row& r) {
    FolderLedger f;
    f.date_folder     = r["date_folder"].template as<std::string>("");
    f.files_listed    = r["files_listed"].template as<bool>(false);
    f.complete        = r["complete"].template as<bool>(false);
    f.stable          = r["stable"].template as<bool>(false);
    f.last_total_size = r["last_total_size"].template as<long long>(-1);
    f.last_file_count = r["last_file_count"].template as<int>(-1);
    f.str_due         = r["str_due"].template as<bool>(false);
    f.str_day         = r["str_day"].is_null() ? "" : r["str_day"].template as<std::string>("");
    f.sidecars_due    = r["sidecars_due"].template as<bool>(false);
    f.resync_size     = r["resync_size"].template as<long long>(-1);
    f.resync_count    = r["resync_count"].template as<int>(0);
    return f;
}
} // namespace

std::vector<FolderLedger> DatabaseService::listSyncFolders() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FolderLedger> out;
    if (!ensureConnection()) return out;
    try {
        pqxx::work txn(*conn_);
        pqxx::result rows = txn.exec(std::string("SELECT ") + kSyncFolderCols +
                                     " FROM cpap_sync_folders ORDER BY date_folder");
        txn.commit();
        for (const auto& r : rows) out.push_back(rowToSyncFolder(r));
    } catch (const std::exception& e) {
        std::cerr << "listSyncFolders error: " << e.what() << std::endl;
    }
    return out;
}

std::optional<FolderLedger> DatabaseService::getSyncFolder(const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;
    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params(std::string("SELECT ") + kSyncFolderCols +
                                    " FROM cpap_sync_folders WHERE date_folder = $1",
                                    date_folder);
        txn.commit();
        if (rows.empty()) return std::nullopt;
        return rowToSyncFolder(rows[0]);
    } catch (const std::exception& e) {
        std::cerr << "getSyncFolder error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

bool DatabaseService::upsertSyncFolder(const FolderLedger& f) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (f.date_folder.empty()) return false;
    if (!ensureConnection()) return false;
    try {
        pqxx::work txn(*conn_);
        txn.exec_params(R"(
            INSERT INTO cpap_sync_folders
                (date_folder, files_listed, complete, stable, last_total_size,
                 last_file_count, str_due, str_day, sidecars_due, resync_size,
                 resync_count, updated_at)
            VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, CURRENT_TIMESTAMP)
            ON CONFLICT (date_folder) DO UPDATE SET
                files_listed    = EXCLUDED.files_listed,
                complete        = EXCLUDED.complete,
                stable          = EXCLUDED.stable,
                last_total_size = EXCLUDED.last_total_size,
                last_file_count = EXCLUDED.last_file_count,
                str_due         = EXCLUDED.str_due,
                str_day         = EXCLUDED.str_day,
                sidecars_due    = EXCLUDED.sidecars_due,
                resync_size     = EXCLUDED.resync_size,
                resync_count    = EXCLUDED.resync_count,
                updated_at      = CURRENT_TIMESTAMP
        )", f.date_folder, f.files_listed, f.complete, f.stable, f.last_total_size,
            f.last_file_count, f.str_due, f.str_day.empty() ? std::optional<std::string>{}
                                                           : std::optional<std::string>{f.str_day},
            f.sidecars_due, f.resync_size, f.resync_count);
        txn.commit();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "upsertSyncFolder error: " << e.what() << std::endl;
        return false;
    }
}

// ── platform SDD-059 D5: what CpapDash has acknowledged ──────────────────────

namespace {
constexpr const char* kCpapDashSentCols =
    "root, path, machine, acked_to, acked_md5, updated_at, source";

// Templated on the row type as rowToSyncFolder is: row_ref from a range-for,
// row from operator[].
template <typename Row>
IDatabase::CpapDashSent rowToCpapDashSent(const Row& r) {
    IDatabase::CpapDashSent s;
    s.root       = r["root"].c_str();
    s.path       = r["path"].c_str();
    s.machine    = r["machine"].c_str();
    s.acked_to   = r["acked_to"].template as<long long>(0);
    s.acked_md5  = r["acked_md5"].c_str();
    s.updated_at = r["updated_at"].c_str();
    s.source     = r["source"].is_null() ? "" : r["source"].c_str();   // SDD-079 D3
    return s;
}
} // namespace

std::optional<IDatabase::CpapDashSent> DatabaseService::getCpapDashSent(const std::string& root,
                                                                        const std::string& path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return std::nullopt;
    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params(std::string("SELECT ") + kCpapDashSentCols +
                                        " FROM cpapdash_sent WHERE root = $1 AND path = $2",
                                    root, path);
        txn.commit();
        if (rows.empty()) return std::nullopt;
        return rowToCpapDashSent(rows[0]);
    } catch (const std::exception& e) {
        std::cerr << "getCpapDashSent error: " << e.what() << std::endl;
        return std::nullopt;
    }
}

std::vector<IDatabase::CpapDashSent> DatabaseService::listCpapDashSent(const std::string& root) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CpapDashSent> out;
    if (!ensureConnection()) return out;
    try {
        pqxx::work txn(*conn_);
        pqxx::result rows =
            root.empty()
                ? txn.exec(std::string("SELECT ") + kCpapDashSentCols +
                           " FROM cpapdash_sent ORDER BY root, path")
                : txn.exec_params(std::string("SELECT ") + kCpapDashSentCols +
                                      " FROM cpapdash_sent WHERE root = $1 ORDER BY root, path",
                                  root);
        txn.commit();
        for (const auto& r : rows) out.push_back(rowToCpapDashSent(r));
    } catch (const std::exception& e) {
        std::cerr << "listCpapDashSent error: " << e.what() << std::endl;
    }
    return out;
}

bool DatabaseService::upsertCpapDashSent(const CpapDashSent& row) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (row.root.empty() || row.path.empty()) return false;
    if (!ensureConnection()) return false;
    try {
        pqxx::work txn(*conn_);
        txn.exec_params(R"(
            INSERT INTO cpapdash_sent (root, path, machine, acked_to, acked_md5, updated_at, source)
            VALUES ($1, $2, $3, $4, $5, $6, $7)
            ON CONFLICT (root, path) DO UPDATE SET
                machine    = EXCLUDED.machine,
                acked_to   = EXCLUDED.acked_to,
                acked_md5  = EXCLUDED.acked_md5,
                updated_at = EXCLUDED.updated_at,
                source     = EXCLUDED.source
        )", row.root, row.path, row.machine, row.acked_to, row.acked_md5, row.updated_at,
            // SDD-079 D3: "" is NULL, a row that never said its source.
            row.source.empty() ? std::optional<std::string>{} : std::optional<std::string>{row.source});
        txn.commit();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "upsertCpapDashSent error: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseService::clearCpapDashSent(const std::string& root) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return false;
    try {
        pqxx::work txn(*conn_);
        if (root.empty()) txn.exec("DELETE FROM cpapdash_sent");
        else txn.exec_params("DELETE FROM cpapdash_sent WHERE root = $1", root);
        txn.commit();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "clearCpapDashSent error: " << e.what() << std::endl;
        return false;
    }
}

// ── SDD-086 D4: prisma run cursors ──────────────────────────────────────────

std::vector<IDatabase::PrismaCursor> DatabaseService::prismaCursors(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<PrismaCursor> out;
    if (!ensureConnection()) return out;
    try {
        pqxx::work txn(*conn_);
        auto rows = txn.exec_params(
            "SELECT run, file, night, session_start, position, done, file_size, file_mtime_ns, closed"
            " FROM cpap_prisma_cursors WHERE device_id = $1 ORDER BY run, file",
            device_id);
        txn.commit();
        for (const auto& r : rows) {
            PrismaCursor c;
            c.run           = r[0].as<std::string>("");
            c.file          = r[1].as<std::string>("");
            c.night         = r[2].as<std::string>("");
            c.session_start = r[3].as<std::string>("");
            c.position      = r[4].as<long long>(0);
            c.done          = r[5].as<long long>(0);
            c.file_size     = r[6].as<long long>(0);
            c.file_mtime_ns = r[7].as<long long>(0);
            c.closed        = r[8].as<int>(0) != 0;
            out.push_back(std::move(c));
        }
    } catch (const std::exception& e) {
        std::cerr << "prismaCursors error: " << e.what() << std::endl;
    }
    return out;
}

bool DatabaseService::upsertPrismaCursor(const std::string& device_id, const PrismaCursor& c) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (device_id.empty() || c.run.empty() || c.file.empty()) return false;
    if (!ensureConnection()) return false;
    try {
        pqxx::work txn(*conn_);
        txn.exec_params(R"(
            INSERT INTO cpap_prisma_cursors
                (device_id, run, file, night, session_start, position, done, file_size,
                 file_mtime_ns, closed, updated_at)
            VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, CURRENT_TIMESTAMP)
            ON CONFLICT (device_id, run, file) DO UPDATE SET
                night         = EXCLUDED.night,
                session_start = EXCLUDED.session_start,
                position      = EXCLUDED.position,
                done          = EXCLUDED.done,
                file_size     = EXCLUDED.file_size,
                file_mtime_ns = EXCLUDED.file_mtime_ns,
                closed        = EXCLUDED.closed,
                updated_at    = CURRENT_TIMESTAMP
        )", device_id, c.run, c.file, c.night, c.session_start, c.position, c.done, c.file_size,
            c.file_mtime_ns, c.closed ? 1 : 0);
        txn.commit();
        return true;
    } catch (const std::exception& e) {
        std::cerr << "upsertPrismaCursor error: " << e.what() << std::endl;
        return false;
    }
}

int DatabaseService::deletePrismaCursors(const std::string& device_id, const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!ensureConnection()) return -1;
    try {
        pqxx::work txn(*conn_);
        const auto r = txn.exec_params("DELETE FROM cpap_prisma_cursors WHERE device_id = $1 AND night = $2",
                                       device_id, night);
        txn.commit();
        return static_cast<int>(r.affected_rows());
    } catch (const std::exception& e) {
        std::cerr << "deletePrismaCursors error: " << e.what() << std::endl;
        return -1;
    }
}


} // namespace hms_cpap

#endif // WITH_POSTGRESQL
