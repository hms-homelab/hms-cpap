#include "database/SQLiteDatabase.h"
#include "database/NightWrite.h"
#include "database/SqlDialect.h"
#include "services/LiveHub.h"
#include "database/StrPercentile.h"
#include "database/StrSettings.h"
#include "health/Health.h"
#include "utils/MachineClocks.h"
#include "utils/Desaturation.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"  // timegm_utc() for started_epoch
#include <algorithm>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>

namespace hms_cpap {

// ---------------------------------------------------------------------------
// RAII wrapper for sqlite3_stmt
// ---------------------------------------------------------------------------
struct StmtGuard {
    sqlite3_stmt* stmt = nullptr;
    ~StmtGuard() { if (stmt) sqlite3_finalize(stmt); }
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static double col_double(sqlite3_stmt* s, int i) {
    return sqlite3_column_type(s, i) == SQLITE_NULL ? 0.0 : sqlite3_column_double(s, i);
}

static int col_int(sqlite3_stmt* s, int i) {
    return sqlite3_column_type(s, i) == SQLITE_NULL ? 0 : sqlite3_column_int(s, i);
}

static std::string col_text(sqlite3_stmt* s, int i) {
    const unsigned char* t = sqlite3_column_text(s, i);
    return t ? reinterpret_cast<const char*>(t) : "";
}

static bool col_is_null(sqlite3_stmt* s, int i) {
    return sqlite3_column_type(s, i) == SQLITE_NULL;
}

static std::optional<double> col_opt_double(sqlite3_stmt* s, int i) {
    if (col_is_null(s, i)) return std::nullopt;
    return sqlite3_column_double(s, i);
}

static std::optional<int> col_opt_int(sqlite3_stmt* s, int i) {
    if (col_is_null(s, i)) return std::nullopt;
    return sqlite3_column_int(s, i);
}

// Bind helpers -- index is 1-based for sqlite3_bind_*
static void bind_text(sqlite3_stmt* s, int i, const std::string& v) {
    sqlite3_bind_text(s, i, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
}
static void bind_int(sqlite3_stmt* s, int i, int v) { sqlite3_bind_int(s, i, v); }
static void bind_int64(sqlite3_stmt* s, int i, int64_t v) { sqlite3_bind_int64(s, i, v); }
static void bind_double(sqlite3_stmt* s, int i, double v) { sqlite3_bind_double(s, i, v); }
static void bind_null(sqlite3_stmt* s, int i) { sqlite3_bind_null(s, i); }

static void bind_opt_double(sqlite3_stmt* s, int i, const std::optional<double>& v, double fallback = 0.0) {
    bind_double(s, i, v.value_or(fallback));
}
static void bind_opt_int(sqlite3_stmt* s, int i, const std::optional<int>& v, int fallback = 0) {
    bind_int(s, i, v.value_or(fallback));
}

// checkpoint_files is stored as a flat {"name":size,...} object. Merges into out
// so callers can accumulate across several rows.
static void parseCheckpointJson(const std::string& json_str,
                                std::map<std::string, int>& out) {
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

        try {
            out[filename] = std::stoi(value_str);
        } catch (const std::exception&) {
            // Non-numeric value: not a size entry, skip it rather than abort the
            // whole object.
        }
        pos = value_end;
    }
}

// ---------------------------------------------------------------------------
// Ctor / Dtor
// ---------------------------------------------------------------------------

SQLiteDatabase::SQLiteDatabase(const std::string& db_path)
    : db_path_(db_path) {}

SQLiteDatabase::~SQLiteDatabase() {
    disconnect();
}

// ---------------------------------------------------------------------------
// Format timestamp
// ---------------------------------------------------------------------------

// SDD-074 D4: a CPAP time point is the machine's wall clock held as a label
// (counted as UTC), so it is written back with gmtime and no host zone, and no
// host daylight saving change can move or fold it.
std::string SQLiteDatabase::fmtTimestamp(const std::chrono::system_clock::time_point& tp) {
    return wall::text(tp);
}

// Renders an oximetry time_point back to the wall clock the ring displayed.
//
// gmtime, not localtime, and that is not a typo. Every timestamp column in this
// schema holds bare wall clock with no zone attached, which each source
// reaches by a matched parse/render pair, both as labels since SDD-074:
//
//   CPAP      EDF wall clock -> timegm (label) -> gmtime -> same wall clock
//   Oximetry  ring wall clock -> timegm (UTC)  -> gmtime     -> same wall clock
//
// The oximetry parsers (VLDParser, O2RingCsvParser) deliberately read the ring's
// printed time AS IF it were UTC, so gmtime is the only render that gives it back.
// Pairing their timegm parse with localtime silently shifted every oximetry
// timestamp by the host's UTC offset, putting the SpO2 charts hours away from the
// CPAP charts for the same night. cpap_session_date never had this problem because
// OximetrySession::date_str() already renders with gmtime.
std::string SQLiteDatabase::fmtOximetryTimestamp(
    const std::chrono::system_clock::time_point& tp) {
    auto t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

// ---------------------------------------------------------------------------
// Connection management
// ---------------------------------------------------------------------------

bool SQLiteDatabase::connect() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (db_) return true;  // already open

    // Create parent directory if it doesn't exist
    auto parent = std::filesystem::path(db_path_).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent);

    int rc = sqlite3_open(db_path_.c_str(), &db_);
    if (rc != SQLITE_OK) {
        std::cerr << "SQLite: Failed to open " << db_path_ << ": "
                  << sqlite3_errmsg(db_) << std::endl;
        db_ = nullptr;
        health::model().databaseFailed();   // SDD-084
        return false;
    }

    // WAL mode for better concurrent-read performance
    exec("PRAGMA journal_mode=WAL");
    exec("PRAGMA foreign_keys=ON");
    // A writer waits this long for another connection's write to end. The
    // service has several connections (the collector, the stream, the local
    // model, the web); at 5 s a night's summary written after a minute of work
    // was thrown away because the collector was mid-write on a slow disk.
    exec("PRAGMA busy_timeout=60000");

    createSchema();

    std::cout << "SQLite: Connected to " << db_path_ << std::endl;
    health::model().databaseAnswered();
    return true;
}

void SQLiteDatabase::disconnect() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
        std::cout << "SQLite: Disconnected" << std::endl;
    }
}

bool SQLiteDatabase::isConnected() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return db_ != nullptr;
}

bool SQLiteDatabase::exec(const std::string& sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::cerr << "SQLite exec error: " << (err ? err : "unknown") << std::endl;
        sqlite3_free(err);
        return false;
    }
    return true;
}

void* SQLiteDatabase::rawConnection() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return static_cast<void*>(db_);
}

// ---------------------------------------------------------------------------
// Schema
// ---------------------------------------------------------------------------

void SQLiteDatabase::createSchema() {
    // cpap_devices
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_devices (
            device_id       TEXT PRIMARY KEY,
            device_name     TEXT,
            serial_number   TEXT,
            model_id        INTEGER DEFAULT 0,
            version_id      INTEGER DEFAULT 0,
            last_seen       TEXT DEFAULT (datetime('now')),
            created_at      TEXT DEFAULT (datetime('now'))
        )
    )");

    // cpap_sessions
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_sessions (
            id                INTEGER PRIMARY KEY AUTOINCREMENT,
            device_id         TEXT NOT NULL,
            session_start     TEXT NOT NULL,
            session_end       TEXT,
            duration_seconds  INTEGER DEFAULT 0,
            data_records      INTEGER DEFAULT 0,
            brp_file_path     TEXT,
            eve_file_path     TEXT,
            sad_file_path     TEXT,
            pld_file_path     TEXT,
            csl_file_path     TEXT,
            checkpoint_files  TEXT,
            force_completed   INTEGER DEFAULT 0,
            created_at        TEXT DEFAULT (datetime('now')),
            updated_at        TEXT DEFAULT (datetime('now')),
            UNIQUE (device_id, session_start)
        )
    )");

    // cpap_session_files (SDD-014): which files actually make up a session.
    // The cpap_sessions.*_file_path columns hold one path per kind and cannot
    // describe a night of several mask-on blocks.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_session_files (
            id          INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id  INTEGER NOT NULL,
            kind        TEXT NOT NULL,
            rel_path    TEXT NOT NULL,
            source      TEXT,
            UNIQUE (session_id, rel_path)
        )
    )");
    exec("CREATE INDEX IF NOT EXISTS idx_session_files_session "
         "ON cpap_session_files(session_id)");
    exec("CREATE INDEX IF NOT EXISTS idx_session_files_path "
         "ON cpap_session_files(rel_path)");
    backfillSessionFiles();

    // SDD-077 D1: where each file came from ('card', 'ble-as11', 'ble-ds2').
    // Added without a default: NULL is "not filled yet". A row that predates
    // the column is filled from its path, once; that is the last time the
    // path decides anything. Every write after this records its source.
    sqlite3_exec(db_, "ALTER TABLE cpap_session_files ADD COLUMN source TEXT",
                 nullptr, nullptr, nullptr);
    // SDD-074: the machine's offset from UTC each session was read with, so a
    // later change of the clock setting can be applied without guessing.
    // NULL: read before the column existed.
    sqlite3_exec(db_, "ALTER TABLE cpap_sessions ADD COLUMN machine_offset_s INTEGER",
                 nullptr, nullptr, nullptr);
    exec(R"(
        UPDATE cpap_session_files
           SET source = CASE WHEN rel_path LIKE 'as11/%' THEN 'ble-as11'
                             WHEN rel_path LIKE 'ds2/%'  THEN 'ble-ds2'
                             ELSE 'card' END
         WHERE source IS NULL
    )");

    // cpap_session_metrics
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_session_metrics (
            id                     INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id             INTEGER NOT NULL UNIQUE,
            total_events           INTEGER DEFAULT 0,
            ahi                    REAL DEFAULT 0,
            obstructive_apneas     INTEGER DEFAULT 0,
            central_apneas         INTEGER DEFAULT 0,
            hypopneas              INTEGER DEFAULT 0,
            reras                  INTEGER DEFAULT 0,
            clear_airway_apneas    INTEGER DEFAULT 0,
            unclassified_apneas    INTEGER,
            avg_event_duration     REAL,
            max_event_duration     REAL,
            time_in_apnea_percent  REAL,
            avg_spo2               REAL,
            min_spo2               REAL,
            avg_heart_rate         INTEGER,
            max_heart_rate         INTEGER,
            min_heart_rate         INTEGER,
            avg_mask_pressure      REAL,
            avg_epr_pressure       REAL,
            avg_snore              REAL,
            leak_p50               REAL,
            leak_p95               REAL,
            avg_leak_rate          REAL,
            max_leak_rate          REAL,
            avg_target_ventilation REAL,
            therapy_mode           INTEGER,
            spo2_drops             INTEGER,
            odi                    REAL,
            created_at             TEXT DEFAULT (datetime('now')),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");
    // Migrations for pre-existing DBs (ignore "duplicate column" errors).
    sqlite3_exec(db_, "ALTER TABLE cpap_session_metrics ADD COLUMN spo2_drops INTEGER", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "ALTER TABLE cpap_session_metrics ADD COLUMN odi REAL", nullptr, nullptr, nullptr);
    // SDD-024. Is the `ahi` beside it actually an apnea-HYPOPNEA index? An
    // S.Box scores apneas only, so its number must never be graded against AHI
    // thresholds. DEFAULT 'ahi' means every existing row keeps reading as
    // ResMed with no backfill, which is correct: they all are.
    sqlite3_exec(db_, "ALTER TABLE cpap_session_metrics ADD COLUMN index_kind TEXT DEFAULT 'ahi'",
                 nullptr, nullptr, nullptr);

    // cpap_breathing_summary
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_breathing_summary (
            id              INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id      INTEGER NOT NULL,
            timestamp       TEXT NOT NULL,
            avg_flow_rate   REAL,
            max_flow_rate   REAL,
            min_flow_rate   REAL,
            avg_pressure    REAL,
            max_pressure    REAL,
            min_pressure    REAL,
            UNIQUE (session_id, timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");

    // cpap_events
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_events (
            id                INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id        INTEGER NOT NULL,
            event_type        TEXT,
            event_timestamp   TEXT NOT NULL,
            duration_seconds  REAL DEFAULT 0,
            details           TEXT,
            UNIQUE (session_id, event_timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");

    // SDD-058 D4: the events computed from the flow, apart from the machine's,
    // and which of the two sets a session's index was counted from.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_computed_events (
            id                INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id        INTEGER NOT NULL,
            event_type        TEXT,
            event_timestamp   TEXT NOT NULL,
            duration_seconds  REAL DEFAULT 0,
            details           TEXT,
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");
    sqlite3_exec(db_, "ALTER TABLE cpap_session_metrics ADD COLUMN index_events TEXT DEFAULT 'machine'",
                 nullptr, nullptr, nullptr);

    // SDD-047 D2: the unclassified apnea (ResMed's bare "Apnea") counts toward
    // the AHI and was never stored, so a night's index could not be built from
    // its typed counts. Added without a default: NULL is "not counted yet",
    // and a row that predates the column is counted from its own stored
    // events, once. Every save after this writes the parser's count.
    sqlite3_exec(db_, "ALTER TABLE cpap_session_metrics ADD COLUMN unclassified_apneas INTEGER",
                 nullptr, nullptr, nullptr);
    exec(R"(
        UPDATE cpap_session_metrics
           SET unclassified_apneas = (SELECT COUNT(*) FROM cpap_events e
                                       WHERE e.session_id = cpap_session_metrics.session_id
                                         AND e.event_type = 'Apnea')
         WHERE unclassified_apneas IS NULL
    )");

    // cpap_breaths (breath-by-breath detail from zero-crossing detection)
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_breaths (
            id                INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id        INTEGER NOT NULL,
            onset             TEXT NOT NULL,
            tidal_volume      REAL,
            inspiratory_time  REAL,
            expiratory_time   REAL,
            flow_limitation   REAL,
            UNIQUE (session_id, onset),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");

    // cpap_vitals
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_vitals (
            id          INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id  INTEGER NOT NULL,
            timestamp   TEXT NOT NULL,
            spo2        REAL,
            heart_rate  INTEGER,
            UNIQUE (session_id, timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");

    // cpap_calculated_metrics
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_calculated_metrics (
            id                   INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id           INTEGER NOT NULL,
            timestamp            TEXT NOT NULL,
            respiratory_rate     REAL,
            tidal_volume         REAL,
            minute_ventilation   REAL,
            inspiratory_time     REAL,
            expiratory_time      REAL,
            ie_ratio             REAL,
            flow_limitation      REAL,
            leak_rate            REAL,
            flow_p95             REAL,
            flow_p90             REAL,
            pressure_p95         REAL,
            pressure_p90         REAL,
            mask_pressure        REAL,
            epr_pressure         REAL,
            snore_index          REAL,
            target_ventilation   REAL,
            therapy_pressure     REAL,
            UNIQUE (session_id, timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        )
    )");

    // cpap_daily_summary (STR records)
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_daily_summary (
            id                INTEGER PRIMARY KEY AUTOINCREMENT,
            device_id         TEXT NOT NULL,
            record_date       TEXT NOT NULL,
            mask_pairs        TEXT DEFAULT '[]',
            mask_events       INTEGER DEFAULT 0,
            duration_minutes  REAL DEFAULT 0,
            -- Hours of therapy ON THIS DAY, from either writer.
            patient_hours     REAL DEFAULT 0,
            -- ResMed's lifetime PatientHours counter. STR-only, NULL otherwise.
            machine_hours     REAL,
            ahi               REAL, hi REAL, ai REAL, oai REAL, cai REAL, uai REAL,
            rin               REAL, csr REAL,
            mask_press_50     REAL, mask_press_95 REAL, mask_press_max REAL,
            therapy_press_50  REAL, therapy_press_95 REAL, therapy_press_max REAL,
            leak_50           REAL, leak_95 REAL, leak_max REAL,
            spo2_50           REAL, spo2_95 REAL,
            resp_rate_50      REAL, tid_vol_50 REAL, min_vent_50 REAL,
            mode              INTEGER, epr_level REAL, pressure_setting REAL,
            fault_device      INTEGER DEFAULT 0,
            fault_alarm       INTEGER DEFAULT 0,
            created_at        TEXT DEFAULT (datetime('now')),
            updated_at        TEXT DEFAULT (datetime('now')),
            UNIQUE (device_id, record_date)
        )
    )");

    // SDD-020: what ResMed's own servers say about the same nights. Kept apart
    // from cpap_daily_summary, which is what OUR parser read off the card;
    // joining them for display is the point, mixing them would destroy the
    // provenance that makes the comparison mean anything.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_myair_records (
            record_date      TEXT PRIMARY KEY,
            total_usage_min  REAL DEFAULT 0,
            sleep_score      INTEGER DEFAULT 0,
            usage_score      INTEGER DEFAULT 0,
            ahi_score        INTEGER DEFAULT 0,
            mask_score       INTEGER DEFAULT 0,
            leak_score       INTEGER DEFAULT 0,
            ahi              REAL DEFAULT 0,
            mask_pair_count  INTEGER DEFAULT 0,
            leak_percentile  REAL DEFAULT 0,
            -- 0 when ResMed returned an all-zero night: they have NO DATA for
            -- that date, which is not the same as a night with no therapy.
            has_data         INTEGER DEFAULT 0,
            fetched_at       TEXT DEFAULT (datetime('now'))
        )
    )");

    // Split ResMed's lifetime PatientHours counter out of patient_hours, which
    // two writers had been filling with two different quantities. Placed after
    // the CREATE above on purpose: an ALTER of a table that does not exist yet
    // fails silently here, and on a fresh database there would be nothing to
    // repair anyway.
    //
    // Guarded on patient_hours > 24, which no day's usage can reach, so it can
    // only touch a row the STR path wrote the counter into. That guard also
    // makes it idempotent, since after it runs those rows no longer match.
    sqlite3_exec(db_, "ALTER TABLE cpap_daily_summary ADD COLUMN index_kind TEXT DEFAULT 'ahi'",
                 nullptr, nullptr, nullptr);   // SDD-024, see above
    sqlite3_exec(db_, "ALTER TABLE cpap_daily_summary ADD COLUMN machine_hours REAL",
                 nullptr, nullptr, nullptr);
    // SDD-030: PLD Press per minute, the delivered pressure (IPAP on a bi-level).
    sqlite3_exec(db_, "ALTER TABLE cpap_calculated_metrics ADD COLUMN therapy_pressure REAL",
                 nullptr, nullptr, nullptr);
    // SDD-026: the STR's own copy of the index family and the night's
    // duration, beside the shared columns that are ours once a night has
    // sessions. Existing rows get their _str copy on the next STR read and
    // their computed copy on the next session save.
    // SDD-033 D1: the STR's copy of the four percentile columns our sessions
    // also fill, which on a night of more than one session are the STR's.
    for (const char* col : {"ahi_str REAL", "hi_str REAL", "ai_str REAL", "oai_str REAL",
                            "cai_str REAL", "uai_str REAL", "rin_str REAL",
                            "duration_minutes_str REAL", "index_source TEXT",
                            "leak_50_str REAL", "leak_95_str REAL",
                            "mask_press_50_str REAL", "spo2_50_str REAL"}) {
        sqlite3_exec(db_, (std::string("ALTER TABLE cpap_daily_summary ADD COLUMN ") + col).c_str(),
                     nullptr, nullptr, nullptr);
    }
    // Issue #56: the night's therapy pressure (PLD Press), which mask pressure
    // is not. Filled by the next re-derive, which runs at every start.
    for (const char* col : {"therapy_press_50 REAL", "therapy_press_95 REAL",
                            "therapy_press_max REAL",
                            // SDD-085: a machine's own leak figure whose unit is not
                            // confirmed (a prisma over Bluetooth), never in the L/min
                            // leak columns.
                            "leak_raw_50 REAL", "leak_raw_95 REAL", "leak_raw_max REAL"}) {
        sqlite3_exec(db_, (std::string("ALTER TABLE cpap_daily_summary ADD COLUMN ") + col).c_str(),
                     nullptr, nullptr, nullptr);
    }
    // SDD-082 B10: the STR's settings the clinician report's settings table
    // reads, which the parser always read and this table never kept. Filled
    // by the next STR read; NULL (family 0) until then.
    for (const char* col : {"family INTEGER DEFAULT 0", "apap_min_pressure REAL",
                            "apap_max_pressure REAL", "bl_min_epap REAL", "bl_max_ipap REAL",
                            "bl_ps REAL", "bl_ipap REAL", "bl_epap REAL"}) {
        sqlite3_exec(db_, (std::string("ALTER TABLE cpap_daily_summary ADD COLUMN ") + col).c_str(),
                     nullptr, nullptr, nullptr);
    }
    sqlite3_exec(db_,
                 "UPDATE cpap_daily_summary"
                 "   SET machine_hours = patient_hours,"
                 "       patient_hours = duration_minutes / 60.0"
                 " WHERE patient_hours > 24",
                 nullptr, nullptr, nullptr);

    // cpap_summaries (AI-generated)
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_summaries (
            id              INTEGER PRIMARY KEY AUTOINCREMENT,
            device_id       TEXT NOT NULL,
            period          TEXT NOT NULL CHECK (period IN ('daily', 'weekly', 'monthly')),
            range_start     TEXT NOT NULL,
            range_end       TEXT NOT NULL,
            nights_count    INTEGER NOT NULL DEFAULT 1,
            avg_ahi         REAL,
            avg_usage_hours REAL,
            compliance_pct  REAL,
            summary_text    TEXT NOT NULL,
            source          TEXT NOT NULL DEFAULT 'llm',
            created_at      TEXT NOT NULL DEFAULT (datetime('now'))
        )
    )");
    // SDD-013: what wrote the summary ('llm' or 'local'). A row stored before
    // the column existed came from the configured LLM.
    sqlite3_exec(db_, "ALTER TABLE cpap_summaries ADD COLUMN source TEXT NOT NULL DEFAULT 'llm'",
                 nullptr, nullptr, nullptr);
    // SDD-013 D-701-3: the fact block a local summary was written from, so a
    // night announced again with the same facts is not summarized twice.
    sqlite3_exec(db_, "ALTER TABLE cpap_summaries ADD COLUMN facts TEXT", nullptr, nullptr, nullptr);

    // oximetry_sessions (O2 Ring)
    exec(R"(
        CREATE TABLE IF NOT EXISTS oximetry_sessions (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            device_id TEXT NOT NULL,
            filename TEXT UNIQUE NOT NULL,
            start_time TEXT NOT NULL,
            end_time TEXT NOT NULL,
            duration_seconds INTEGER,
            sample_interval REAL,
            avg_spo2 REAL, min_spo2 REAL, spo2_baseline REAL,
            time_below_90 REAL, time_below_88 REAL,
            odi_3pct REAL, desat_count INTEGER,
            avg_hr REAL, min_hr INTEGER, max_hr INTEGER,
            valid_samples INTEGER, total_samples INTEGER,
            cpap_session_date TEXT,
            source TEXT,
            device_name TEXT,
            created_at TEXT DEFAULT (datetime('now'))
        )
    )");
    // SDD-078 D3: where each recording came from. An install that already has
    // the table gains the columns; its rows read as the ring's, or as an
    // upload where the upload page stored them.
    sqlite3_exec(db_, "ALTER TABLE oximetry_sessions ADD COLUMN source TEXT", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "ALTER TABLE oximetry_sessions ADD COLUMN device_name TEXT", nullptr, nullptr, nullptr);
    exec(sql::oxiSourceBackfill());

    // oximetry_samples
    exec(R"(
        CREATE TABLE IF NOT EXISTS oximetry_samples (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            oximetry_session_id INTEGER REFERENCES oximetry_sessions(id) ON DELETE CASCADE,
            timestamp TEXT NOT NULL,
            spo2 INTEGER, heart_rate INTEGER,
            motion INTEGER, vibration INTEGER, valid INTEGER,
            source TEXT DEFAULT 'vld'
        )
    )");

    // ── SDD-004: equipment profiles + supplies ──────────────────────────────
    // Local-first mirror of the cloud model (hms-cpapdash-api SDD-035), minus
    // user_id: hms-cpap is single-household. A profile ("setup") owns exactly one
    // machine plus its accessories; supply wear is COMPUTED on read, never stored.
    // client_uuid exists only so optional cloud sync is idempotent; it is unused
    // offline. Keep this in lockstep with scripts/schema_sqlite.sql.

    // cpap_equipment_types — catalog: seeded system defaults + user customs
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_equipment_types (
            id                          INTEGER PRIMARY KEY AUTOINCREMENT,
            type_key                    TEXT NOT NULL UNIQUE,
            label                       TEXT NOT NULL,
            category                    TEXT NOT NULL,
            default_replace_after_days  INTEGER,
            is_system                   INTEGER DEFAULT 0,
            active                      INTEGER DEFAULT 1,
            created_at                  TEXT DEFAULT (datetime('now')),
            updated_at                  TEXT DEFAULT (datetime('now'))
        )
    )");

    // cpap_equipment_profiles — named setups
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_equipment_profiles (
            id           INTEGER PRIMARY KEY AUTOINCREMENT,
            client_uuid  TEXT,
            name         TEXT NOT NULL,
            active       INTEGER DEFAULT 1,
            deleted      INTEGER DEFAULT 0,
            created_at   TEXT DEFAULT (datetime('now')),
            updated_at   TEXT DEFAULT (datetime('now'))
        )
    )");

    // cpap_equipment_items — the gear; category denormalized from the type so the
    // one-machine-per-profile index can enforce it at the DB level
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_equipment_items (
            id                  INTEGER PRIMARY KEY AUTOINCREMENT,
            profile_id          INTEGER NOT NULL REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
            client_uuid         TEXT,
            type_key            TEXT NOT NULL,
            category            TEXT NOT NULL DEFAULT 'accessory',
            brand               TEXT DEFAULT '',
            model               TEXT DEFAULT '',
            variant             TEXT,
            started_using_at    TEXT,
            replace_after_days  INTEGER,
            notes               TEXT,
            active              INTEGER DEFAULT 1,
            deleted             INTEGER DEFAULT 0,
            created_at          TEXT DEFAULT (datetime('now')),
            updated_at          TEXT DEFAULT (datetime('now'))
        )
    )");

    // Seed the six system types verbatim from the app's supply_defaults.dart, so
    // local, cloud and the phone app all compute the same due dates.
    exec(R"(
        INSERT OR IGNORE INTO cpap_equipment_types
            (type_key, label, category, default_replace_after_days, is_system)
        VALUES
            ('machine',    'Machine',    'machine',   NULL, 1),
            ('mask',       'Mask',       'accessory',   90, 1),
            ('tubing',     'Tubing',     'accessory',   90, 1),
            ('filter',     'Filter',     'accessory',   30, 1),
            ('humidifier', 'Humidifier', 'accessory',  180, 1),
            ('headgear',   'Headgear',   'accessory',  180, 1)
    )");

    // ── SDD-007: cleaning schedules ─────────────────────────────────────────
    // The WASH half of upkeep, deliberately separate from supplies: a mask is
    // REPLACED every 90 days and WIPED every day, and one interval cannot mean
    // both. Mirrors the cloud's SDD-043 tables minus user_id, since this repo is
    // single-household.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cleaning_task_types (
            id                    INTEGER PRIMARY KEY AUTOINCREMENT,
            task_key              TEXT NOT NULL UNIQUE,
            label                 TEXT NOT NULL,
            applies_to_type_key   TEXT,
            default_interval_days INTEGER NOT NULL,
            is_system             INTEGER DEFAULT 0,
            active                INTEGER DEFAULT 1,
            created_at            TEXT DEFAULT (datetime('now','localtime'))
        )
    )");

    exec(R"(
        CREATE TABLE IF NOT EXISTS cleaning_tasks (
            id             INTEGER PRIMARY KEY AUTOINCREMENT,
            profile_id     INTEGER NOT NULL REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
            item_id        INTEGER REFERENCES cpap_equipment_items(id) ON DELETE SET NULL,
            client_uuid    TEXT,
            task_key       TEXT NOT NULL,
            label          TEXT NOT NULL,
            interval_days  INTEGER NOT NULL,
            time_minutes   INTEGER NOT NULL DEFAULT 510,
            start_date     TEXT NOT NULL,
            enabled        INTEGER DEFAULT 0,
            last_done_at   TEXT,
            deleted        INTEGER DEFAULT 0,
            created_at     TEXT DEFAULT (datetime('now','localtime')),
            updated_at     TEXT DEFAULT (datetime('now','localtime'))
        )
    )");

    // The seven presets from SDD-043, verbatim, so a user running both stacks
    // sees one vocabulary. Idempotent on task_key like the equipment seed.
    exec(R"(
        INSERT OR IGNORE INTO cleaning_task_types
            (task_key, label, applies_to_type_key, default_interval_days, is_system)
        VALUES
            ('mask_wipe',        'Wipe the mask cushion',        'mask',        1, 1),
            ('mask_wash',        'Wash the mask and cushion',    'mask',        7, 1),
            ('headgear_wash',    'Wash the headgear',            'headgear',    7, 1),
            ('tubing_wash',      'Wash the tubing',              'tubing',      7, 1),
            ('humidifier_empty', 'Empty and rinse the water tub','humidifier',  1, 1),
            ('humidifier_wash',  'Wash the water tub',           'humidifier',  7, 1),
            ('filter_check',     'Check the filter',             'filter',     30, 1)
    )");

    // Every read path filters on this pair.
    exec("CREATE INDEX IF NOT EXISTS idx_cleaning_tasks_profile "
         "ON cleaning_tasks(profile_id, deleted)");
    exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_uuid "
         "ON cleaning_tasks(client_uuid) WHERE client_uuid IS NOT NULL");
    // /suggest is idempotent on this pair, and a UNIQUE index is what makes that
    // true under concurrent calls rather than only under a well-behaved caller.
    exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_profile_key "
         "ON cleaning_tasks(profile_id, task_key) WHERE deleted = 0");

    // SDD-008: one row per date folder on the card, recording whether the
    // night's FILES all arrived. Derived state about a transfer, not user data:
    // rebuildable from the card, never synced, safe to wipe.
    //
    // date_folder is the natural key, so the upsert can be idempotent without a
    // surrogate id and a re-scan cannot duplicate a night.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_sync_folders (
            date_folder     TEXT PRIMARY KEY,
            files_listed    INTEGER DEFAULT 0,
            complete        INTEGER DEFAULT 0,
            stable          INTEGER DEFAULT 0,
            last_total_size INTEGER DEFAULT -1,
            last_file_count INTEGER DEFAULT -1,
            str_due         INTEGER DEFAULT 0,
            str_day         TEXT,
            sidecars_due    INTEGER DEFAULT 0,
            resync_size     INTEGER DEFAULT -1,
            resync_count    INTEGER DEFAULT 0,
            updated_at      TEXT DEFAULT (datetime('now','localtime'))
        )
    )");
    // The sweep asks for outstanding debt every burst.
    exec("CREATE INDEX IF NOT EXISTS idx_sync_folders_debt "
         "ON cpap_sync_folders(str_due, sidecars_due)");

    // platform SDD-059 D5: what CpapDash has acknowledged, per card file. A row
    // moves only on a file_ack with ok; a fresh connection resumes from it.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpapdash_sent (
            root        TEXT    NOT NULL,
            path        TEXT    NOT NULL,
            machine     TEXT    NOT NULL,
            acked_to    INTEGER NOT NULL,
            acked_md5   TEXT    NOT NULL,
            updated_at  TEXT    NOT NULL,
            PRIMARY KEY (root, path)
        )
    )");
    // SDD-079 D3: the source CpapDash was told for each file. No default:
    // NULL is a row from before 7.0.0, which gets one source note. Fails
    // harmlessly once the column is there.
    sqlite3_exec(db_, "ALTER TABLE cpapdash_sent ADD COLUMN source TEXT", nullptr, nullptr, nullptr);

    // SDD-029: nights an operator removed. Every path that re-reads the card
    // (the STR the local burst re-writes, discovery, the .vld scan, SleepHQ,
    // backfill) consults this, or the night is back within one burst. night is
    // YYYYMMDD, strDayForSessionStart()'s rule. Reparse clears the row.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_removed_nights (
            device_id   TEXT NOT NULL,
            night       TEXT NOT NULL,
            removed_at  TEXT DEFAULT (datetime('now','localtime')),
            PRIMARY KEY (device_id, night)
        )
    )");

    // SDD-086 D4: where the read of a growing prisma run stopped, per run
    // file. removeNight drops a night's rows with it.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_prisma_cursors (
            device_id      TEXT    NOT NULL,
            run            TEXT    NOT NULL,
            file           TEXT    NOT NULL,
            night          TEXT    NOT NULL,
            session_start  TEXT    NOT NULL DEFAULT '',
            position       INTEGER NOT NULL DEFAULT 0,
            done           INTEGER NOT NULL DEFAULT 0,
            file_size      INTEGER NOT NULL DEFAULT 0,
            file_mtime_ns  INTEGER NOT NULL DEFAULT 0,
            closed         INTEGER NOT NULL DEFAULT 0,
            updated_at     TEXT DEFAULT (datetime('now','localtime')),
            PRIMARY KEY (device_id, run, file)
        )
    )");
    exec("CREATE INDEX IF NOT EXISTS idx_prisma_cursors_night ON cpap_prisma_cursors(device_id, night)");

    // Report jobs. ReportGeneratorService and BaseReportGenerator have always
    // read and written this table and nothing ever declared it, so every PDF
    // request died on a missing relation in the database log and never in front
    // of the user who asked. Reported by todd3835 alongside issue #21.
    //
    // status is pending -> ready | error; completed_at is set on either end state.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_reports (
            id            INTEGER PRIMARY KEY AUTOINCREMENT,
            device_id     TEXT NOT NULL,
            range_start   TEXT,
            range_end     TEXT,
            nights_count  INTEGER,
            filename      TEXT,
            filepath      TEXT,
            status        TEXT NOT NULL DEFAULT 'pending',
            error_msg     TEXT,
            created_at    TEXT DEFAULT (datetime('now','localtime')),
            completed_at  TEXT
        )
    )");
    // listReports() is per device, newest first.
    exec("CREATE INDEX IF NOT EXISTS idx_cpap_reports_device_created "
         "ON cpap_reports(device_id, created_at DESC)");
    // SDD-082: the rule a compliance report was judged against (JSON text).
    sqlite3_exec(db_, "ALTER TABLE cpap_reports ADD COLUMN rule TEXT", nullptr, nullptr, nullptr);

    exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_eq_profile_uuid "
         "ON cpap_equipment_profiles(client_uuid) WHERE client_uuid IS NOT NULL");
    exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_eq_item_uuid "
         "ON cpap_equipment_items(client_uuid) WHERE client_uuid IS NOT NULL");
    exec("CREATE INDEX IF NOT EXISTS idx_eq_item_profile "
         "ON cpap_equipment_items(profile_id, active)");
    // HARD RULE: at most one live machine per profile.
    exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_eq_one_machine_per_profile "
         "ON cpap_equipment_items(profile_id) "
         "WHERE category = 'machine' AND active = 1 AND deleted = 0");

    // Indexes
    exec("CREATE INDEX IF NOT EXISTS idx_cpap_sessions_device ON cpap_sessions(device_id)");
    exec("CREATE INDEX IF NOT EXISTS idx_cpap_sessions_start ON cpap_sessions(device_id, session_start)");
    exec("CREATE INDEX IF NOT EXISTS idx_cpap_summaries_device_period ON cpap_summaries(device_id, period, range_end DESC)");

    std::cout << "SQLite: Schema created/verified" << std::endl;
}

// ---------------------------------------------------------------------------
// saveSession
// ---------------------------------------------------------------------------

bool SQLiteDatabase::saveSessionImpl(const CPAPSession& session) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) { std::cerr << "SQLite: Not connected" << std::endl; return false; }

    // Inside replaceNight() the night's transaction is the one: no BEGIN, no
    // COMMIT, and no ROLLBACK, which would end it and leave the rest of the
    // night to autocommit. A failure is returned and the night rolls back.
    const bool own_txn = !night_txn_;
    if (own_txn) exec("BEGIN TRANSACTION");

    try {
        upsertDevice(session);

        int64_t session_id = insertSession(session);
        std::cout << "SQLite: Session ID: " << session_id << std::endl;

        if (!session.breathing_summary.empty()) {
            insertBreathingSummaries(session_id, session.breathing_summary);
            insertCalculatedMetrics(session_id, session.breathing_summary);
        }

        if (!session.events.empty()) {
            insertEvents(session_id, session.events);
        }

        // SDD-001: at the threshold set in Settings, from this save's SpO2,
        // replacing the session's stored ones.
        const SessionDesaturations desat = desaturationsAt(session, desatDropPct());
        if (desat.from_vitals) deleteDesaturations(session_id);
        if (!desat.events.empty()) {
            insertDesaturations(session_id, desat.events);
        }

        if (!session.breaths.empty()) {
            insertBreaths(session_id, session.breaths);
        }

        if (!session.vitals.empty()) {
            insertVitals(session_id, session.vitals);
        }

        if (session.metrics.has_value()) {
            insertSessionMetrics(session_id, withDesaturations(session.metrics.value(), desat));
        }

        if (own_txn) exec("COMMIT");
        std::cout << "SQLite: Session saved successfully" << std::endl;
        return true;

    } catch (const std::exception& e) {
        if (own_txn) exec("ROLLBACK");
        std::cerr << "SQLite: Failed to save session: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// replaceNight: the delete and every save of the night, one transaction
// ---------------------------------------------------------------------------

IDatabase::NightReplaceResult SQLiteDatabase::replaceNightImpl(
    const std::string& device_id, const std::string& date_folder,
    const std::vector<NightSessionWrite>& sessions) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || night_txn_) return {};

    // IMMEDIATE: the write lock is taken here, not halfway through the night.
    if (!exec("BEGIN IMMEDIATE")) return {};
    night_txn_ = true;
    NightReplaceResult r;
    try {
        r = writeNightSteps(*this, device_id, date_folder, sessions);
    } catch (const std::exception& e) {
        std::cerr << "SQLite: replaceNight " << date_folder << ": " << e.what() << std::endl;
        r = {};
    }
    night_txn_ = false;
    if (!r.ok || !exec("COMMIT")) {
        exec("ROLLBACK");
        std::cerr << "SQLite: night " << date_folder << " not replaced, kept as it was" << std::endl;
        return {};
    }
    return r;
}

// ---------------------------------------------------------------------------
// upsertDevice
// ---------------------------------------------------------------------------

void SQLiteDatabase::upsertDevice(const CPAPSession& session) {
    const char* sql = R"(
        INSERT INTO cpap_devices (device_id, device_name, serial_number, model_id, version_id, last_seen)
        VALUES (?, ?, ?, ?, ?, datetime('now'))
        ON CONFLICT (device_id) DO UPDATE SET
            device_name   = excluded.device_name,
            serial_number = excluded.serial_number,
            model_id      = excluded.model_id,
            version_id    = excluded.version_id,
            last_seen     = datetime('now')
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, session.device_id);
    bind_text(g.stmt, 2, session.device_name);
    bind_text(g.stmt, 3, session.serial_number);
    bind_int(g.stmt, 4, session.model_id.value_or(0));
    bind_int(g.stmt, 5, session.version_id.value_or(0));

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: upsertDevice error: " << sqlite3_errmsg(db_) << std::endl;
    }
}

// ---------------------------------------------------------------------------
// insertSession
// ---------------------------------------------------------------------------

int64_t SQLiteDatabase::insertSession(const CPAPSession& session) {
    std::string start_str = fmtTimestamp(session.session_start.value());

    const char* sql = R"(
        INSERT INTO cpap_sessions
            (device_id, session_start, session_end, duration_seconds, data_records,
             brp_file_path, eve_file_path, sad_file_path, pld_file_path, csl_file_path,
             machine_offset_s)
        VALUES (?, ?, NULL, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT (device_id, session_start) DO UPDATE SET
            machine_offset_s = excluded.machine_offset_s,
            duration_seconds = excluded.duration_seconds,
            data_records     = excluded.data_records,
            brp_file_path    = excluded.brp_file_path,
            eve_file_path    = excluded.eve_file_path,
            sad_file_path    = excluded.sad_file_path,
            pld_file_path    = excluded.pld_file_path,
            csl_file_path    = excluded.csl_file_path
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, session.device_id);
    bind_text(g.stmt, 2, start_str);
    bind_int(g.stmt, 3, session.duration_seconds.value_or(0));
    bind_int(g.stmt, 4, session.data_records);
    bind_text(g.stmt, 5, session.brp_file_path.value_or(""));
    bind_text(g.stmt, 6, session.eve_file_path.value_or(""));
    bind_text(g.stmt, 7, session.sad_file_path.value_or(""));
    bind_text(g.stmt, 8, session.pld_file_path.value_or(""));
    bind_text(g.stmt, 9, session.csl_file_path.value_or(""));
    sqlite3_bind_int64(g.stmt, 10, machine_clocks::offsetAtWall(
                                       session.device_id, wall::seconds(session.session_start.value())));

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: insertSession error: " << sqlite3_errmsg(db_) << std::endl;
    }

    // ON CONFLICT upsert does not change last_insert_rowid, so look up by unique key
    StmtGuard g2;
    sqlite3_prepare_v2(db_, "SELECT id FROM cpap_sessions WHERE device_id = ? AND session_start = ?",
                        -1, &g2.stmt, nullptr);
    bind_text(g2.stmt, 1, session.device_id);
    bind_text(g2.stmt, 2, start_str);

    int64_t id = 0;
    if (sqlite3_step(g2.stmt) == SQLITE_ROW) {
        id = sqlite3_column_int64(g2.stmt, 0);
    }
    return id;
}

// ---------------------------------------------------------------------------
// insertBreathingSummaries
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertBreathingSummaries(int64_t session_id,
                                               const std::vector<BreathingSummary>& summaries) {
    if (summaries.empty()) return;

    // The newest write of a minute wins. A session saved again as it grows
    // (a Luna's .000 handed on mid-minute) brings the minute it cut short,
    // now whole; keeping the first write left that minute partial for good.
    const char* sql = R"(
        INSERT INTO cpap_breathing_summary
            (session_id, timestamp, avg_flow_rate, max_flow_rate, min_flow_rate,
             avg_pressure, max_pressure, min_pressure)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT (session_id, timestamp) DO UPDATE SET
            avg_flow_rate = excluded.avg_flow_rate,
            max_flow_rate = excluded.max_flow_rate,
            min_flow_rate = excluded.min_flow_rate,
            avg_pressure  = excluded.avg_pressure,
            max_pressure  = excluded.max_pressure,
            min_pressure  = excluded.min_pressure
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

    for (const auto& s : summaries) {
        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);

        bind_int64(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, fmtTimestamp(s.timestamp));
        // A minute the parser marks unmeasured carries 0 placeholders, not
        // readings: it is stored as NULL, so no chart or average reads a 0.
        auto bind_measured = [&](int idx, bool measured, double v) {
            if (measured) bind_double(g.stmt, idx, v);
            else bind_null(g.stmt, idx);
        };
        bind_measured(3, s.flow_measured, s.avg_flow_rate);
        bind_measured(4, s.flow_measured, s.max_flow_rate);
        bind_measured(5, s.flow_measured, s.min_flow_rate);
        bind_measured(6, s.pressure_measured, s.avg_pressure);
        bind_measured(7, s.pressure_measured, s.max_pressure);
        bind_measured(8, s.pressure_measured, s.min_pressure);

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: insertBreathingSummaries error: " << sqlite3_errmsg(db_) << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// insertEvents
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertEvents(int64_t session_id, const std::vector<CPAPEvent>& events) {
    if (events.empty()) return;

    const char* sql = R"(
        INSERT OR IGNORE INTO cpap_events
            (session_id, event_type, event_timestamp, duration_seconds, details)
        VALUES (?, ?, ?, ?, ?)
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

    for (const auto& e : events) {
        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);

        bind_int64(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, eventTypeToString(e.event_type));
        bind_text(g.stmt, 3, fmtTimestamp(e.timestamp));
        bind_double(g.stmt, 4, e.duration_seconds);
        bind_text(g.stmt, 5, e.details.value_or(""));

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: insertEvents error: " << sqlite3_errmsg(db_) << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// insertVitals
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertVitals(int64_t session_id, const std::vector<CPAPVitals>& vitals) {
    if (vitals.empty()) return;

    const char* sql = R"(
        INSERT OR IGNORE INTO cpap_vitals (session_id, timestamp, spo2, heart_rate)
        VALUES (?, ?, ?, ?)
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

    for (const auto& v : vitals) {
        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);

        bind_int64(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, fmtTimestamp(v.timestamp));
        if (v.spo2.has_value()) bind_double(g.stmt, 3, v.spo2.value());
        else bind_null(g.stmt, 3);
        if (v.heart_rate.has_value()) bind_int(g.stmt, 4, v.heart_rate.value());
        else bind_null(g.stmt, 4);

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: insertVitals error: " << sqlite3_errmsg(db_) << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// insertDesaturations  (stored in cpap_events as type "Desaturation")
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertDesaturations(int64_t session_id,
                                         const std::vector<DesatEvent>& desats) {
    if (desats.empty()) return;
    const char* sql = R"(
        INSERT OR IGNORE INTO cpap_events
            (session_id, event_type, event_timestamp, duration_seconds, details)
        VALUES (?, 'Desaturation', ?, ?, ?)
    )";
    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    for (const auto& d : desats) {
        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);
        char details[96];
        std::snprintf(details, sizeof(details), "{\"nadir\":%.1f,\"depth\":%.1f}", d.nadir, d.depth);
        bind_int64(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, fmtTimestamp(d.onset));
        bind_double(g.stmt, 3, d.duration_seconds);
        bind_text(g.stmt, 4, details);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: insertDesaturations error: " << sqlite3_errmsg(db_) << std::endl;
        }
    }
}

// SDD-001: the session's stored desaturations, before a save writes them again.
void SQLiteDatabase::deleteDesaturations(int64_t session_id) {
    StmtGuard g;
    sqlite3_prepare_v2(db_,
        "DELETE FROM cpap_events WHERE session_id = ? AND event_type = 'Desaturation'",
        -1, &g.stmt, nullptr);
    bind_int64(g.stmt, 1, session_id);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: deleteDesaturations error: " << sqlite3_errmsg(db_) << std::endl;
    }
}

// ---------------------------------------------------------------------------
// insertBreaths
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertBreaths(int64_t session_id, const std::vector<Breath>& breaths) {
    if (breaths.empty()) return;
    const char* sql = R"(
        INSERT OR IGNORE INTO cpap_breaths
            (session_id, onset, tidal_volume, inspiratory_time, expiratory_time, flow_limitation)
        VALUES (?, ?, ?, ?, ?, ?)
    )";
    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    for (const auto& b : breaths) {
        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);
        bind_int64(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, fmtTimestamp(b.onset));
        bind_double(g.stmt, 3, b.tidal_volume);
        bind_double(g.stmt, 4, b.inspiratory_time);
        bind_double(g.stmt, 5, b.expiratory_time);
        bind_double(g.stmt, 6, b.flow_limitation);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: insertBreaths error: " << sqlite3_errmsg(db_) << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// insertSessionMetrics
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertSessionMetrics(int64_t session_id, const SessionMetrics& m) {
    const char* sql = R"(
        INSERT INTO cpap_session_metrics
            (session_id, total_events, ahi, obstructive_apneas, central_apneas,
             hypopneas, reras, clear_airway_apneas,
             avg_spo2, min_spo2, avg_heart_rate, max_heart_rate, min_heart_rate,
             avg_mask_pressure, avg_epr_pressure, avg_snore,
             leak_p50, leak_p95, avg_leak_rate, max_leak_rate,
             avg_target_ventilation, therapy_mode, spo2_drops, odi, index_kind,
             unclassified_apneas)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT (session_id) DO UPDATE SET
            total_events           = excluded.total_events,
            ahi                    = excluded.ahi,
            index_kind             = excluded.index_kind,
            obstructive_apneas     = excluded.obstructive_apneas,
            central_apneas         = excluded.central_apneas,
            hypopneas              = excluded.hypopneas,
            reras                  = excluded.reras,
            clear_airway_apneas    = excluded.clear_airway_apneas,
            unclassified_apneas    = excluded.unclassified_apneas,
            avg_spo2               = excluded.avg_spo2,
            min_spo2               = excluded.min_spo2,
            avg_heart_rate         = excluded.avg_heart_rate,
            max_heart_rate         = excluded.max_heart_rate,
            min_heart_rate         = excluded.min_heart_rate,
            avg_mask_pressure      = excluded.avg_mask_pressure,
            avg_epr_pressure       = excluded.avg_epr_pressure,
            avg_snore              = excluded.avg_snore,
            leak_p50               = excluded.leak_p50,
            leak_p95               = excluded.leak_p95,
            avg_leak_rate          = excluded.avg_leak_rate,
            max_leak_rate          = excluded.max_leak_rate,
            avg_target_ventilation = excluded.avg_target_ventilation,
            therapy_mode           = excluded.therapy_mode,
            spo2_drops             = excluded.spo2_drops,
            odi                    = excluded.odi
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

    bind_int64(g.stmt, 1, session_id);
    bind_int(g.stmt, 2, m.total_events);
    bind_double(g.stmt, 3, m.ahi);
    bind_int(g.stmt, 4, m.obstructive_apneas);
    bind_int(g.stmt, 5, m.central_apneas);
    bind_int(g.stmt, 6, m.hypopneas);
    bind_int(g.stmt, 7, m.reras);
    bind_int(g.stmt, 8, m.clear_airway_apneas);
    bind_opt_double(g.stmt, 9, m.avg_spo2);
    bind_opt_double(g.stmt, 10, m.min_spo2);
    bind_opt_int(g.stmt, 11, m.avg_heart_rate);
    bind_opt_int(g.stmt, 12, m.max_heart_rate);
    bind_opt_int(g.stmt, 13, m.min_heart_rate);
    bind_opt_double(g.stmt, 14, m.avg_mask_pressure);
    bind_opt_double(g.stmt, 15, m.avg_epr_pressure);
    bind_opt_double(g.stmt, 16, m.avg_snore);
    bind_opt_double(g.stmt, 17, m.leak_p50);
    bind_opt_double(g.stmt, 18, m.leak_p95);
    bind_opt_double(g.stmt, 19, m.avg_leak_rate);
    bind_opt_double(g.stmt, 20, m.max_leak_rate);
    bind_opt_double(g.stmt, 21, m.avg_target_ventilation);
    bind_opt_int(g.stmt, 22, m.therapy_mode);
    bind_opt_int(g.stmt, 23, m.spo2_drops);
    bind_opt_double(g.stmt, 24, m.odi);
    // SDD-024. Written as text so the column reads the same in a sqlite3 shell
    // as it does in Postgres and MySQL, and so a value this build does not know
    // survives a downgrade instead of becoming a meaningless integer.
    const std::string index_kind =
        (m.index_kind == SessionMetrics::IndexKind::AHI) ? "ahi" : "ungraded";
    sqlite3_bind_text(g.stmt, 25, index_kind.c_str(), -1, SQLITE_TRANSIENT);
    bind_int(g.stmt, 26, m.unclassified_apneas);   // SDD-047 D2

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: insertSessionMetrics error: " << sqlite3_errmsg(db_) << std::endl;
    }
}

// ---------------------------------------------------------------------------
// insertCalculatedMetrics
// ---------------------------------------------------------------------------

void SQLiteDatabase::insertCalculatedMetrics(int64_t session_id,
                                              const std::vector<BreathingSummary>& summaries) {
    if (summaries.empty()) return;

    // An upsert that fills in, never erases. A session is saved after every
    // checkpoint file it downloads (SDD-025 era collector), so the first save
    // of a minute can come from a BRP alone, before the PLD that carries its
    // mask pressure, EPR and snore has landed. INSERT OR IGNORE kept that
    // first, half-empty row forever; COALESCE lets the later parse complete it
    // and keeps whatever an earlier parse knew that this one does not.
    const char* sql = R"(
        INSERT INTO cpap_calculated_metrics
            (session_id, timestamp, respiratory_rate, tidal_volume, minute_ventilation,
             inspiratory_time, expiratory_time, ie_ratio, flow_limitation, leak_rate,
             flow_p95, flow_p90, pressure_p95, pressure_p90,
             mask_pressure, epr_pressure, snore_index, target_ventilation,
             therapy_pressure)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT (session_id, timestamp) DO UPDATE SET
            respiratory_rate   = COALESCE(excluded.respiratory_rate,   respiratory_rate),
            tidal_volume       = COALESCE(excluded.tidal_volume,       tidal_volume),
            minute_ventilation = COALESCE(excluded.minute_ventilation, minute_ventilation),
            inspiratory_time   = COALESCE(excluded.inspiratory_time,   inspiratory_time),
            expiratory_time    = COALESCE(excluded.expiratory_time,    expiratory_time),
            ie_ratio           = COALESCE(excluded.ie_ratio,           ie_ratio),
            flow_limitation    = COALESCE(excluded.flow_limitation,    flow_limitation),
            leak_rate          = COALESCE(excluded.leak_rate,          leak_rate),
            flow_p95           = COALESCE(excluded.flow_p95,           flow_p95),
            flow_p90           = COALESCE(excluded.flow_p90,           flow_p90),
            pressure_p95       = COALESCE(excluded.pressure_p95,       pressure_p95),
            pressure_p90       = COALESCE(excluded.pressure_p90,       pressure_p90),
            mask_pressure      = COALESCE(excluded.mask_pressure,      mask_pressure),
            epr_pressure       = COALESCE(excluded.epr_pressure,       epr_pressure),
            snore_index        = COALESCE(excluded.snore_index,        snore_index),
            target_ventilation = COALESCE(excluded.target_ventilation, target_ventilation),
            therapy_pressure   = COALESCE(excluded.therapy_pressure,   therapy_pressure)
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

    for (const auto& s : summaries) {
        // Only insert if the row carries any of the values this table holds.
        // leak_rate, ie_ratio, epr_pressure and therapy_pressure were missing
        // from this list, so a minute that had only those was dropped. That is
        // every minute a Löwenstein records: those machines report no
        // respiratory rate and no tidal volume, so their per-minute leak and
        // EPR were computed and then discarded (issue 15).
        if (!s.respiratory_rate && !s.tidal_volume && !s.minute_ventilation &&
            !s.flow_limitation && !s.mask_pressure && !s.snore_index &&
            !s.target_ventilation && !s.leak_rate && !s.ie_ratio &&
            !s.epr_pressure && !s.therapy_pressure) continue;

        sqlite3_reset(g.stmt);
        sqlite3_clear_bindings(g.stmt);

        bind_int64(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, fmtTimestamp(s.timestamp));

        auto bind_opt = [&](int idx, const std::optional<double>& v) {
            if (v) bind_double(g.stmt, idx, *v);
            else bind_null(g.stmt, idx);
        };

        bind_opt(3, s.respiratory_rate);
        bind_opt(4, s.tidal_volume);
        bind_opt(5, s.minute_ventilation);
        bind_opt(6, s.inspiratory_time);
        bind_opt(7, s.expiratory_time);
        bind_opt(8, s.ie_ratio);
        bind_opt(9, s.flow_limitation);
        bind_opt(10, s.leak_rate);
        bind_opt(11, s.flow_p95);
        bind_null(g.stmt, 12);  // flow_p90 placeholder
        bind_opt(13, s.pressure_p95);
        bind_null(g.stmt, 14);  // pressure_p90 placeholder
        bind_opt(15, s.mask_pressure);
        bind_opt(16, s.epr_pressure);
        bind_opt(17, s.snore_index);
        bind_opt(18, s.target_ventilation);
        bind_opt(19, s.therapy_pressure);   // SDD-030

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: insertCalculatedMetrics error: " << sqlite3_errmsg(db_) << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// sessionExists
// ---------------------------------------------------------------------------

bool SQLiteDatabase::sessionExists(const std::string& device_id,
                                    const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT EXISTS(
            SELECT 1 FROM cpap_sessions
            WHERE device_id = ?
              AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
        )
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);

    bool exists = false;
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        exists = sqlite3_column_int(g.stmt, 0) != 0;
    }

    if (exists) {
        std::cout << "SQLite: Session " << ts << " already exists" << std::endl;
    }
    return exists;
}

// ---------------------------------------------------------------------------
// getLastSessionStart
// ---------------------------------------------------------------------------

std::optional<std::chrono::system_clock::time_point>
SQLiteDatabase::getLastSessionStart(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    const char* sql = R"(
        SELECT session_start FROM cpap_sessions
        WHERE device_id = ?
        ORDER BY session_start DESC
        LIMIT 1
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);

    if (sqlite3_step(g.stmt) != SQLITE_ROW) {
        std::cout << "SQLite: No previous sessions for " << device_id << std::endl;
        return std::nullopt;
    }

    std::string ts_str = col_text(g.stmt, 0);
    std::tm tm = {};
    std::istringstream ss(ts_str);
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) {
        std::cerr << "SQLite: Failed to parse timestamp: " << ts_str << std::endl;
        return std::nullopt;
    }
    auto tp = wall::point(wall::labelOf(tm));   // SDD-074 D4
    std::cout << "SQLite: Last session for " << device_id << " at " << ts_str << std::endl;
    return tp;
}

std::optional<std::chrono::system_clock::time_point>
SQLiteDatabase::getNthLatestSessionStart(const std::string& device_id, int n) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || n < 1) return std::nullopt;

    // OFFSET n-1 rather than a date window: the anchor has to hold on a card
    // that stopped being written to months ago, which is precisely where a
    // wall-clock window returns nothing (SDD-010).
    const char* sql = R"(
        SELECT session_start FROM cpap_sessions
        WHERE device_id = ?
        ORDER BY session_start DESC
        LIMIT 1 OFFSET ?
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    sqlite3_bind_int(g.stmt, 2, n - 1);

    // Fewer than n stored sessions is normal on a fresh install, not an error.
    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;

    std::string ts_str = col_text(g.stmt, 0);
    std::tm tm = {};
    std::istringstream ss(ts_str);
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) {
        std::cerr << "SQLite: Failed to parse timestamp: " << ts_str << std::endl;
        return std::nullopt;
    }
    return wall::point(wall::labelOf(tm));   // SDD-074 D4
}

std::optional<std::chrono::system_clock::time_point>
SQLiteDatabase::getSessionStartForSleepDay(const std::string& device_id,
                                            const std::string& sleep_day,
                                            bool open_only) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    // Noon to noon, the same rule PostgreSQL uses: a night that starts at 22:00
    // and one that starts at 02:00 the next morning are the SAME sleep day.
    //
    // This used to return std::nullopt unconditionally, which made the AI
    // summary endpoint answer "failed" for every date on the DEFAULT backend
    // and left forceCompleteSession unable to find a night to close. It was
    // invisible for as long as it was because PostgreSQL had the real one.
    // Issue 24.
    std::string sql =
        "SELECT session_start FROM cpap_sessions"
        " WHERE device_id = ?"
        "   AND date(session_start, '-12 hours') = date(?)";
    if (open_only) sql += " AND session_end IS NULL";
    sql += " ORDER BY session_start LIMIT 1";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, sleep_day);
    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;

    // Same label parse the other readers here use, so a timestamp written
    // by fmtTimestamp comes back as the label it went in as (SDD-074 D4).
    std::tm tm = {};
    std::istringstream ss(col_text(g.stmt, 0));
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) return std::nullopt;
    return wall::point(wall::labelOf(tm));
}

// ---------------------------------------------------------------------------
// getSessionMetrics
// ---------------------------------------------------------------------------

std::optional<SessionMetrics> SQLiteDatabase::getSessionMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT sm.total_events, sm.ahi, sm.obstructive_apneas, sm.central_apneas,
               sm.hypopneas, sm.reras, sm.clear_airway_apneas,
               sm.avg_event_duration, sm.max_event_duration, sm.time_in_apnea_percent,
               sm.avg_spo2, sm.min_spo2, sm.avg_heart_rate, sm.max_heart_rate, sm.min_heart_rate,
               ROUND(s.duration_seconds / 3600.0, 4) AS usage_hours,
               ROUND(s.duration_seconds / 3600.0 * 100.0 / 8.0, 4) AS usage_percent,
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
        WHERE s.device_id = ?
          AND s.session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);

    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;

    // Column order:
    //  0=total_events  1=ahi  2=OA  3=CA  4=hyp  5=rera  6=CA_clear
    //  7=avg_evt_dur  8=max_evt_dur  9=time_apnea_pct
    // 10=avg_spo2  11=min_spo2  12=avg_hr  13=max_hr  14=min_hr
    // 15=usage_hours  16=usage_pct
    // 17=avg_leak  18=max_leak  19=avg_rr  20=avg_tv  21=avg_mv
    // 22=avg_it  23=avg_et  24=avg_ie  25=avg_fl  26=fp95  27=pp95
    SessionMetrics m;
    m.total_events        = col_int(g.stmt, 0);
    m.ahi                 = col_double(g.stmt, 1);
    m.obstructive_apneas  = col_int(g.stmt, 2);
    m.central_apneas      = col_int(g.stmt, 3);
    m.hypopneas           = col_int(g.stmt, 4);
    m.reras               = col_int(g.stmt, 5);
    m.clear_airway_apneas = col_int(g.stmt, 6);

    m.avg_event_duration   = col_opt_double(g.stmt, 7);
    m.max_event_duration   = col_opt_double(g.stmt, 8);
    m.time_in_apnea_percent = col_opt_double(g.stmt, 9);
    m.usage_hours          = col_opt_double(g.stmt, 15);
    m.usage_percent        = col_opt_double(g.stmt, 16);
    m.avg_leak_rate        = col_opt_double(g.stmt, 17);
    m.max_leak_rate        = col_opt_double(g.stmt, 18);
    m.avg_respiratory_rate = col_opt_double(g.stmt, 19);
    m.avg_tidal_volume     = col_opt_double(g.stmt, 20);
    m.avg_minute_ventilation = col_opt_double(g.stmt, 21);
    m.avg_inspiratory_time = col_opt_double(g.stmt, 22);
    m.avg_expiratory_time  = col_opt_double(g.stmt, 23);
    m.avg_ie_ratio         = col_opt_double(g.stmt, 24);
    m.avg_flow_limitation  = col_opt_double(g.stmt, 25);
    m.flow_p95             = col_opt_double(g.stmt, 26);
    m.pressure_p95         = col_opt_double(g.stmt, 27);

    if (!col_is_null(g.stmt, 10) && col_double(g.stmt, 10) > 0)
        m.avg_spo2 = col_double(g.stmt, 10);
    if (!col_is_null(g.stmt, 12) && col_int(g.stmt, 12) > 0)
        m.avg_heart_rate = col_int(g.stmt, 12);

    return m;
}

// ---------------------------------------------------------------------------
// markSessionCompleted
// ---------------------------------------------------------------------------

bool SQLiteDatabase::markSessionCompletedImpl(const std::string& device_id,
                                           const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts = fmtTimestamp(session_start);
    // SDD-074 D5: the end is the machine's clock now, never the database's.
    const std::string end = fmtTimestamp(machineEndNow(device_id, session_start));

    const char* sql = R"(
        UPDATE cpap_sessions
        SET session_end = ?, updated_at = datetime('now')
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
          AND session_end IS NULL
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, end);
    bind_text(g.stmt, 2, device_id);
    bind_text(g.stmt, 3, ts);
    bind_text(g.stmt, 4, ts);

    sqlite3_step(g.stmt);
    int changes = sqlite3_changes(db_);

    if (changes > 0) {
        std::cout << "SQLite: Marked session " << ts << " as COMPLETED" << std::endl;
        return true;
    }
    std::cout << "SQLite: Session already has session_end set" << std::endl;
    return false;
}

// SDD-037 D2: the same close, with the end the parse computed. Same IS NULL
// guard, so a night that was already closed keeps the end it was given.
bool SQLiteDatabase::markSessionCompletedAtImpl(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::chrono::system_clock::time_point& session_end) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts  = fmtTimestamp(session_start);
    std::string end = fmtTimestamp(session_end);

    const char* sql = R"(
        UPDATE cpap_sessions
        SET session_end = ?, updated_at = datetime('now')
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
          AND session_end IS NULL
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, end);
    bind_text(g.stmt, 2, device_id);
    bind_text(g.stmt, 3, ts);
    bind_text(g.stmt, 4, ts);

    sqlite3_step(g.stmt);
    if (sqlite3_changes(db_) > 0) {
        std::cout << "SQLite: Marked session " << ts << " as COMPLETED at " << end << std::endl;
        return true;
    }
    std::cout << "SQLite: Session already has session_end set" << std::endl;
    return false;
}

// ---------------------------------------------------------------------------
// reopenSession
// ---------------------------------------------------------------------------

bool SQLiteDatabase::reopenSession(const std::string& device_id,
                                    const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        UPDATE cpap_sessions
        SET session_end = NULL, updated_at = datetime('now')
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
          AND session_end IS NOT NULL
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);

    sqlite3_step(g.stmt);
    int changes = sqlite3_changes(db_);

    if (changes > 0) {
        std::cout << "SQLite: Reopened session " << ts << std::endl;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// deleteSessionsByDateFolder
// ---------------------------------------------------------------------------

int SQLiteDatabase::deleteSessionsByDateFolder(const std::string& device_id,
                                                const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;

    std::string pattern = "%DATALOG/" + date_folder + "/%";
    // Issue #126: and on the folder's night. A session stored before 7.3.1
    // under the calendar date it started on carries the next folder's path;
    // the night keeps a reparse of that date off it.
    const std::string night = sql::nightOfFolder(date_folder);

    // Child rows first. The FK is not declared ON DELETE CASCADE because SQLite
    // only enforces foreign keys when the pragma is on, and this must not depend
    // on that being true.
    {
        const std::string child_sql =
            "DELETE FROM cpap_session_files WHERE session_id IN ("
            "  SELECT id FROM cpap_sessions"
            "  WHERE device_id = ? AND brp_file_path LIKE ?" +
            sql::onNight("session_start", night, 3, DbType::SQLITE) + ")";
        StmtGuard cg;
        if (sqlite3_prepare_v2(db_, child_sql.c_str(), -1, &cg.stmt, nullptr) == SQLITE_OK) {
            bind_text(cg.stmt, 1, device_id);
            bind_text(cg.stmt, 2, pattern);
            if (!night.empty()) bind_text(cg.stmt, 3, night);
            sqlite3_step(cg.stmt);
        }
    }

    const std::string sql =
        "DELETE FROM cpap_sessions WHERE device_id = ? AND brp_file_path LIKE ?" +
        sql::onNight("session_start", night, 3, DbType::SQLITE);

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, pattern);
    if (!night.empty()) bind_text(g.stmt, 3, night);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: deleteSessionsByDateFolder error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    return sqlite3_changes(db_);
}

// ---------------------------------------------------------------------------
// SDD-029: removing a night
// ---------------------------------------------------------------------------

namespace {
/// "20260823" -> "2026-08-23", the form record_date and the range columns hold.
std::string isoDateOf(const std::string& night) {
    if (night.size() != 8) return night;
    return night.substr(0, 4) + "-" + night.substr(4, 2) + "-" + night.substr(6, 2);
}
}  // namespace

IDatabase::RemoveNightResult SQLiteDatabase::removeNightImpl(const std::string& device_id,
                                                         const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    RemoveNightResult r;
    if (!db_ || night.size() != 8) return r;
    const std::string day = isoDateOf(night);

    // One statement, its bound values, and the rows it changed (-1 on error).
    auto run = [&](const char* sql, const std::vector<std::string>& args) -> int {
        StmtGuard g;
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return -1;
        for (size_t i = 0; i < args.size(); ++i) bind_text(g.stmt, static_cast<int>(i + 1), args[i]);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) return -1;
        return sqlite3_changes(db_);
    };

    exec("BEGIN TRANSACTION");
    // The record first: every re-ingest path consults it (SDD-029 §3.1).
    const int rec = run("INSERT OR IGNORE INTO cpap_removed_nights (device_id, night) VALUES (?, ?)",
                        {device_id, night});
    // The night's file rows, then its sessions; the seven child tables cascade.
    // The file rows by hand, because cpap_session_files is not ON DELETE CASCADE.
    const int files = run(
        "DELETE FROM cpap_session_files WHERE session_id IN ("
        "  SELECT id FROM cpap_sessions WHERE device_id = ?"
        "    AND date(session_start, '-12 hours') = date(?))",
        {device_id, day});
    r.sessions = run(
        "DELETE FROM cpap_sessions WHERE device_id = ?"
        "  AND date(session_start, '-12 hours') = date(?)",
        {device_id, day});
    r.daily = run("DELETE FROM cpap_daily_summary WHERE device_id = ? AND record_date = ?",
                  {device_id, day});
    // The ring's nights are stored under its own device (o2ring), so the night
    // is matched by date, not by the CPAP's device id. Samples cascade.
    r.oximetry = run("DELETE FROM oximetry_sessions WHERE date(start_time, '-12 hours') = date(?)",
                     {day});
    r.ledger = run("DELETE FROM cpap_sync_folders WHERE date_folder = ?", {night});
    r.summaries = run(
        "DELETE FROM cpap_summaries WHERE device_id = ? AND period = 'daily'"
        "  AND range_start = ? AND range_end = ?",
        {device_id, day, day});
    // SDD-086 D4: the night's prisma run cursors go with it.
    r.prisma_cursors = run("DELETE FROM cpap_prisma_cursors WHERE device_id = ? AND night = ?",
                           {device_id, night});

    if (rec < 0 || files < 0 || r.sessions < 0 || r.daily < 0 || r.oximetry < 0 ||
        r.ledger < 0 || r.summaries < 0 || r.prisma_cursors < 0) {
        std::cerr << "SQLite: removeNight " << night << " failed: " << sqlite3_errmsg(db_)
                  << ", rolled back" << std::endl;
        exec("ROLLBACK");
        return RemoveNightResult{};
    }
    exec("COMMIT");
    r.ok = true;
    return r;
}

std::vector<std::string> SQLiteDatabase::removedNights(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::string> out;
    if (!db_) return out;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "SELECT night FROM cpap_removed_nights WHERE device_id = ? ORDER BY night",
                           -1, &g.stmt, nullptr) != SQLITE_OK)
        return out;
    bind_text(g.stmt, 1, device_id);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        const auto* t = sqlite3_column_text(g.stmt, 0);
        if (t) out.emplace_back(reinterpret_cast<const char*>(t));
    }
    return out;
}

bool SQLiteDatabase::restoreNightImpl(const std::string& device_id, const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "DELETE FROM cpap_removed_nights WHERE device_id = ? AND night = ?",
                           -1, &g.stmt, nullptr) != SQLITE_OK)
        return false;
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, night);
    return sqlite3_step(g.stmt) == SQLITE_DONE;
}

// ---------------------------------------------------------------------------
// SDD-034: the session key on an old database. Read-only.
// ---------------------------------------------------------------------------

IDatabase::SessionKeyReport SQLiteDatabase::inspectSessionKey() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    SessionKeyReport report;
    if (!db_) return report;

    // A unique index over exactly (device_id, session_start), whether it came
    // from the table's UNIQUE clause (sqlite_autoindex_*) or a CREATE UNIQUE
    // INDEX. index_list gives the unique ones; index_info gives their columns.
    report.key_present = false;
    StmtGuard list;
    if (sqlite3_prepare_v2(db_, "PRAGMA index_list(cpap_sessions)", -1, &list.stmt, nullptr) !=
        SQLITE_OK)
        return report;
    std::vector<std::string> unique_indexes;
    while (sqlite3_step(list.stmt) == SQLITE_ROW) {
        if (sqlite3_column_int(list.stmt, 2) == 1)   // "unique"
            unique_indexes.push_back(col_text(list.stmt, 1));
    }
    for (const auto& name : unique_indexes) {
        StmtGuard info;
        const std::string sql = "PRAGMA index_info(" + name + ")";
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &info.stmt, nullptr) != SQLITE_OK) continue;
        std::vector<std::string> cols;
        while (sqlite3_step(info.stmt) == SQLITE_ROW) cols.push_back(col_text(info.stmt, 2));
        if (cols.size() == 2 && cols[0] == "device_id" && cols[1] == "session_start") {
            report.key_present = true;
            break;
        }
    }
    if (report.key_present) return report;

    StmtGuard dup;
    if (sqlite3_prepare_v2(db_,
                           "SELECT COUNT(*), COALESCE(SUM(n), 0) FROM ("
                           "  SELECT COUNT(*) AS n FROM cpap_sessions"
                           "   GROUP BY device_id, session_start HAVING COUNT(*) > 1)",
                           -1, &dup.stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(dup.stmt) == SQLITE_ROW) {
        report.duplicate_groups = sqlite3_column_int(dup.stmt, 0);
        report.duplicate_rows = sqlite3_column_int(dup.stmt, 1);
    }
    return report;
}

// The tables that hang off a session row. They are deleted explicitly rather
// than left to ON DELETE CASCADE: cpap_session_files declares no cascade on any
// engine, and MySQL only honours the rest when the foreign keys actually
// survived the install (an older build created some of these without them).
//
// Not every one is on every engine or every install -- cpap_sleep_stages is
// PostgreSQL's alone -- so each is skipped when it is not there. An install
// missing one table is the normal case here, not a reason to leave the
// duplicates in place.
static const char* const kSessionChildTables[] = {
    "cpap_session_files",  "cpap_session_metrics",   "cpap_breathing_summary",
    "cpap_breaths",        "cpap_events",            "cpap_vitals",
    "cpap_calculated_metrics", "cpap_sleep_stages",   "cpap_computed_events",
};

IDatabase::SessionKeyRepair SQLiteDatabase::repairSessionKey() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    SessionKeyRepair out;
    if (!db_) return out;

    const auto before = inspectSessionKey();
    if (before.key_present) {           // nothing to do, and nothing to delete
        out.ok = true;
        out.key_added = true;
        return out;
    }
    out.groups = before.duplicate_groups;

    if (!exec("BEGIN IMMEDIATE")) return out;

    // The losers: every row that another row with the same (device_id,
    // session_start) beats. Longer duration wins; on a tie the larger id does,
    // which leaves exactly one survivor per start.
    const bool picked =
        exec("CREATE TEMP TABLE IF NOT EXISTS sdd034_losers (id INTEGER PRIMARY KEY)") &&
        exec("DELETE FROM sdd034_losers") &&
        exec("INSERT INTO sdd034_losers (id) SELECT s.id FROM cpap_sessions s "
             "WHERE EXISTS (SELECT 1 FROM cpap_sessions o "
             "  WHERE o.device_id = s.device_id AND o.session_start = s.session_start "
             "    AND (COALESCE(o.duration_seconds, 0) > COALESCE(s.duration_seconds, 0) "
             "      OR (COALESCE(o.duration_seconds, 0) = COALESCE(s.duration_seconds, 0) "
             "          AND o.id > s.id)))");
    if (!picked) {
        exec("ROLLBACK");
        return out;
    }

    for (const char* table : kSessionChildTables) {
        StmtGuard g;
        bool present = false;
        if (sqlite3_prepare_v2(db_,
                               "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?",
                               -1, &g.stmt, nullptr) == SQLITE_OK) {
            bind_text(g.stmt, 1, table);
            present = sqlite3_step(g.stmt) == SQLITE_ROW;
        }
        if (!present) continue;
        if (!exec(std::string("DELETE FROM ") + table +
                  " WHERE session_id IN (SELECT id FROM sdd034_losers)")) {
            exec("ROLLBACK");
            return out;
        }
    }
    if (!exec("DELETE FROM cpap_sessions WHERE id IN (SELECT id FROM sdd034_losers)")) {
        exec("ROLLBACK");
        return out;
    }
    out.rows_deleted = sqlite3_changes(db_);

    if (!exec("CREATE UNIQUE INDEX IF NOT EXISTS uq_device_session "
              "ON cpap_sessions(device_id, session_start)")) {
        exec("ROLLBACK");                // a duplicate we did not account for
        out.rows_deleted = 0;
        return out;
    }
    exec("DROP TABLE IF EXISTS sdd034_losers");
    if (!exec("COMMIT")) {
        exec("ROLLBACK");
        out.rows_deleted = 0;
        return out;
    }

    out.ok = true;
    out.key_added = inspectSessionKey().key_present;
    return out;
}

// ---------------------------------------------------------------------------
// SDD-051: re-file every row under a new device id, in one transaction.
// ---------------------------------------------------------------------------

int SQLiteDatabase::moveDeviceId(const std::string& from, const std::string& to) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || from.empty() || to.empty() || from == to) return -1;
    if (!exec("BEGIN IMMEDIATE")) return -1;

    int sessions_moved = 0;
    for (const char* table : kDeviceIdTables) {
        const std::string sql =
            std::string("UPDATE ") + table + " SET device_id = ? WHERE device_id = ?";
        StmtGuard g;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
            std::cerr << "SQLite: moveDeviceId " << table << ": " << sqlite3_errmsg(db_) << std::endl;
            exec("ROLLBACK");
            return -1;
        }
        bind_text(g.stmt, 1, to);
        bind_text(g.stmt, 2, from);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: moveDeviceId " << table << ": " << sqlite3_errmsg(db_) << std::endl;
            exec("ROLLBACK");
            return -1;
        }
        if (std::string(table) == "cpap_sessions") sessions_moved = sqlite3_changes(db_);
    }

    if (!exec("COMMIT")) {
        exec("ROLLBACK");
        return -1;
    }
    return sessions_moved;
}

// ---------------------------------------------------------------------------
// cpap_session_files (SDD-014)
// ---------------------------------------------------------------------------

bool SQLiteDatabase::replaceSessionFiles(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<SessionFileRef>& files) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const std::string start_str = fmtTimestamp(session_start);

    int session_id = -1;
    {
        // Same +/-5s tolerance sessionExists uses: the stored start can differ
        // from the in-memory one by a rounding, and an exact match would then
        // silently record nothing. The nearest row wins (SDD-077 D2): a card
        // session saved a few seconds off a Bluetooth row of the same stretch
        // must get its own files, not hand them to the Bluetooth row.
        StmtGuard g;
        const char* sql = "SELECT id FROM cpap_sessions WHERE device_id = ? "
                          "AND session_start BETWEEN datetime(?, '-5 seconds') "
                          "AND datetime(?, '+5 seconds') "
                          "ORDER BY ABS(strftime('%s', session_start) - strftime('%s', ?)) LIMIT 1";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
        bind_text(g.stmt, 1, device_id);
        bind_text(g.stmt, 2, start_str);
        bind_text(g.stmt, 3, start_str);
        bind_text(g.stmt, 4, start_str);
        if (sqlite3_step(g.stmt) == SQLITE_ROW) session_id = sqlite3_column_int(g.stmt, 0);
    }
    // No session row yet is not an error: the caller records files right after
    // saving, and a save that failed has already been reported.
    if (session_id < 0) return false;

    // Delete-then-insert, so a reparse replaces the set instead of doubling it.
    {
        StmtGuard g;
        const char* sql = "DELETE FROM cpap_session_files WHERE session_id = ?";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_int(g.stmt, 1, session_id);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) return false;
    }

    for (const auto& f : files) {
        StmtGuard g;
        const char* sql = "INSERT OR IGNORE INTO cpap_session_files "
                          "(session_id, kind, rel_path, source) VALUES (?, ?, ?, ?)";
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_int(g.stmt, 1, session_id);
        bind_text(g.stmt, 2, f.kind);
        bind_text(g.stmt, 3, f.rel_path);
        bind_text(g.stmt, 4, f.source);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: replaceSessionFiles insert error: "
                      << sqlite3_errmsg(db_) << std::endl;
            return false;
        }
    }
    return true;
}

std::vector<SessionFileRef> SQLiteDatabase::getSessionFilesForDateFolder(
    const std::string& device_id, const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<SessionFileRef> out;
    if (!db_) return out;

    const std::string pattern = "%DATALOG/" + date_folder + "/%";
    const char* sql = R"(
        SELECT f.kind, f.rel_path, COALESCE(f.source, 'card')
        FROM cpap_session_files f
        JOIN cpap_sessions s ON s.id = f.session_id
        WHERE s.device_id = ? AND f.rel_path LIKE ?
        ORDER BY f.rel_path
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, pattern);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        out.push_back({col_text(g.stmt, 0), col_text(g.stmt, 1), col_text(g.stmt, 2)});
    }
    return out;
}

// One-shot backfill so nights parsed before this table existed keep the
// provenance they already had in the *_file_path columns. Guarded on the table
// being empty, which is the only state in which it can be wrong to skip.
void SQLiteDatabase::backfillSessionFiles() {
    if (!db_) return;

    bool empty = true;
    {
        StmtGuard g;
        if (sqlite3_prepare_v2(db_, "SELECT 1 FROM cpap_session_files LIMIT 1",
                               -1, &g.stmt, nullptr) != SQLITE_OK) return;
        empty = (sqlite3_step(g.stmt) != SQLITE_ROW);
    }
    if (!empty) return;

    for (const char* kind : {"brp", "eve", "sad", "pld", "csl"}) {
        std::string col = std::string(kind) + "_file_path";
        std::string sql = "INSERT OR IGNORE INTO cpap_session_files (session_id, kind, rel_path) "
                          "SELECT id, '" + std::string(kind) + "', " + col +
                          " FROM cpap_sessions WHERE " + col + " IS NOT NULL AND " + col + " != ''";
        exec(sql.c_str());
    }
}

// ---------------------------------------------------------------------------
// isForceCompleted / setForceCompleted
// ---------------------------------------------------------------------------

bool SQLiteDatabase::isForceCompleted(const std::string& device_id,
                                       const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT COALESCE(force_completed, 0) FROM cpap_sessions
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
        LIMIT 1
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);

    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        return sqlite3_column_int(g.stmt, 0) != 0;
    }
    return false;
}

bool SQLiteDatabase::setForceCompleted(const std::string& device_id,
                                        const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        UPDATE cpap_sessions SET force_completed = 1, updated_at = datetime('now')
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);

    sqlite3_step(g.stmt);
    int changes = sqlite3_changes(db_);

    if (changes > 0) {
        std::cout << "SQLite: Session " << ts << " marked force_completed" << std::endl;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// getCheckpointFileSizes / updateCheckpointFileSizes
// ---------------------------------------------------------------------------

std::map<std::string, int> SQLiteDatabase::getCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return {};

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT checkpoint_files FROM cpap_sessions
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
        LIMIT 1
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);

    if (sqlite3_step(g.stmt) != SQLITE_ROW || col_is_null(g.stmt, 0)) {
        return {};
    }

    // Parse simple JSON {"file1":123,"file2":456}
    std::string json_str = col_text(g.stmt, 0);
    std::map<std::string, int> file_sizes;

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

        file_sizes[filename] = std::stoi(value_str);
        pos = value_end;
    }

    return file_sizes;
}

std::map<std::string, int> SQLiteDatabase::getCheckpointFilesByFolder(
    const std::string& device_id,
    const std::string& date_folder) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return {};

    // A cross-midnight session lands in the previous day's folder, so folder
    // 20260418 can hold files named 20260419_*. Match either stem, same as the
    // PostgreSQL path in DatabaseService::getCheckpointFilesByFolder.
    int year = 0, month = 0, day = 0;
    if (sscanf(date_folder.c_str(), "%4d%2d%2d", &year, &month, &day) != 3) return {};

    std::tm tm = {};
    tm.tm_year = year - 1900;
    tm.tm_mon  = month - 1;
    tm.tm_mday = day + 1;
    tm.tm_isdst = -1;
    std::mktime(&tm);
    char next_day[9];
    std::strftime(next_day, sizeof(next_day), "%Y%m%d", &tm);

    std::string like1 = "%" + date_folder + "%";
    std::string like2 = "%" + std::string(next_day) + "%";

    const char* sql = R"(
        SELECT checkpoint_files FROM cpap_sessions
        WHERE device_id = ?
          AND checkpoint_files IS NOT NULL
          AND (checkpoint_files LIKE ? OR checkpoint_files LIKE ?)
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, like1);
    bind_text(g.stmt, 3, like2);

    std::map<std::string, int> all_files;
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        if (col_is_null(g.stmt, 0)) continue;
        parseCheckpointJson(col_text(g.stmt, 0), all_files);
    }

    return all_files;
}

bool SQLiteDatabase::updateCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::map<std::string, int>& file_sizes) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    std::string ts = fmtTimestamp(session_start);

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

    const char* sql = R"(
        UPDATE cpap_sessions
        SET checkpoint_files = ?, updated_at = datetime('now')
        WHERE device_id = ?
          AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, json_oss.str());
    bind_text(g.stmt, 2, device_id);
    bind_text(g.stmt, 3, ts);
    bind_text(g.stmt, 4, ts);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: updateCheckpointFileSizes error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }

    std::cout << "SQLite: Updated checkpoint_files (" << file_sizes.size() << " files)" << std::endl;
    return true;
}

// ---------------------------------------------------------------------------
// updateDeviceLastSeen
// ---------------------------------------------------------------------------

bool SQLiteDatabase::updateDeviceLastSeen(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const char* sql = "UPDATE cpap_devices SET last_seen = datetime('now') WHERE device_id = ?";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: updateDeviceLastSeen error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// saveSTRDailyRecords
// ---------------------------------------------------------------------------

bool SQLiteDatabase::saveSTRDailyRecordsImpl(const std::vector<STRDailyRecord>& records) {
    if (records.empty()) return true;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    exec("BEGIN TRANSACTION");

    try {
        const char* sql = R"(
            INSERT INTO cpap_daily_summary
                (device_id, record_date, mask_pairs, mask_events, duration_minutes, patient_hours,
                 ahi, hi, ai, oai, cai, uai, rin, csr,
                 mask_press_50, mask_press_95, mask_press_max,
                 leak_50, leak_95, leak_max,
                 spo2_50, spo2_95,
                 resp_rate_50, tid_vol_50, min_vent_50,
                 mode, epr_level, pressure_setting,
                 fault_device, fault_alarm,
                 -- Appended rather than slotted next to patient_hours: the
                 -- binds below are positional with hardcoded indices, so a
                 -- column inserted mid-list would silently shift thirty of them.
                 machine_hours,
                 -- SDD-026: the machine's own copy, in its own columns.
                 ahi_str, hi_str, ai_str, oai_str, cai_str, uai_str, rin_str,
                 duration_minutes_str, index_source, updated_at,
                 -- SDD-033 D1: appended, for the same reason.
                 leak_50_str, leak_95_str, mask_press_50_str, spo2_50_str,
                 -- SDD-082 B10: the settings, appended for the same reason.
                 family, apap_min_pressure, apap_max_pressure,
                 bl_min_epap, bl_max_ipap, bl_ps, bl_ipap, bl_epap)
            VALUES (?, ?, ?, ?, ?, ?,
                    ?, ?, ?, ?, ?, ?, ?, ?,
                    ?, ?, ?,
                    ?, ?, ?,
                    ?, ?,
                    ?, ?, ?,
                    ?, ?, ?,
                    ?, ?,
                    ?,
                    ?, ?, ?, ?, ?, ?, ?,
                    ?, 'str', datetime('now'),
                    ?, ?, ?, ?,
                    ?, ?, ?,
                    ?, ?, ?, ?, ?)
            ON CONFLICT (device_id, record_date) DO UPDATE SET
                -- SDD-082 B10: the STR is the only writer of the settings.
                family = excluded.family,
                apap_min_pressure = excluded.apap_min_pressure,
                apap_max_pressure = excluded.apap_max_pressure,
                bl_min_epap = excluded.bl_min_epap, bl_max_ipap = excluded.bl_max_ipap,
                bl_ps = excluded.bl_ps, bl_ipap = excluded.bl_ipap, bl_epap = excluded.bl_epap,
                mask_pairs       = excluded.mask_pairs,
                mask_events      = excluded.mask_events,
                machine_hours    = excluded.machine_hours,
                -- SDD-026: the STR's copy always lands in its own columns.
                ahi_str = excluded.ahi_str, hi_str = excluded.hi_str, ai_str = excluded.ai_str,
                oai_str = excluded.oai_str, cai_str = excluded.cai_str, uai_str = excluded.uai_str,
                rin_str = excluded.rin_str,
                duration_minutes_str = excluded.duration_minutes_str,
                leak_50_str = excluded.leak_50_str, leak_95_str = excluded.leak_95_str,
                mask_press_50_str = excluded.mask_press_50_str,
                spo2_50_str = excluded.spo2_50_str,
                -- The shared columns are OURS once the night has sessions
                -- (index_source = 'computed'). The STR only fills them for a
                -- night we have no sessions for, and says so. An unqualified
                -- name on the right refers to the row as it is now.
                duration_minutes = CASE WHEN index_source = 'computed' THEN duration_minutes ELSE excluded.duration_minutes END,
                patient_hours    = CASE WHEN index_source = 'computed' THEN patient_hours    ELSE excluded.patient_hours END,
                ahi = CASE WHEN index_source = 'computed' THEN ahi ELSE excluded.ahi END,
                hi  = CASE WHEN index_source = 'computed' THEN hi  ELSE excluded.hi  END,
                ai  = CASE WHEN index_source = 'computed' THEN ai  ELSE excluded.ai  END,
                oai = CASE WHEN index_source = 'computed' THEN oai ELSE excluded.oai END,
                cai = CASE WHEN index_source = 'computed' THEN cai ELSE excluded.cai END,
                uai = CASE WHEN index_source = 'computed' THEN uai ELSE excluded.uai END,
                rin = CASE WHEN index_source = 'computed' THEN rin ELSE excluded.rin END,
                index_kind   = CASE WHEN index_source = 'computed' THEN index_kind ELSE excluded.index_kind END,
                index_source = CASE WHEN index_source = 'computed' THEN 'computed' ELSE 'str' END,
                csr = excluded.csr,
                -- Measured by our sessions too, so on a night we have
                -- sessions for the STR fills these only where ours is NULL
                -- (calculated metrics supersede the STR, 2026-09-13).
                mask_press_50    = CASE WHEN index_source = 'computed' THEN COALESCE(mask_press_50, excluded.mask_press_50) ELSE excluded.mask_press_50 END,
                leak_50          = CASE WHEN index_source = 'computed' THEN COALESCE(leak_50, excluded.leak_50) ELSE excluded.leak_50 END,
                leak_95          = CASE WHEN index_source = 'computed' THEN COALESCE(leak_95, excluded.leak_95) ELSE excluded.leak_95 END,
                spo2_50          = CASE WHEN index_source = 'computed' THEN COALESCE(spo2_50, excluded.spo2_50) ELSE excluded.spo2_50 END,
                leak_max = excluded.leak_max,
                spo2_95 = excluded.spo2_95,
                -- Issue #38: ours as well (the session aggregate's
                -- percentiles), so the same rule as leak and pressure.
                mask_press_95    = CASE WHEN index_source = 'computed' THEN COALESCE(mask_press_95, excluded.mask_press_95) ELSE excluded.mask_press_95 END,
                mask_press_max   = CASE WHEN index_source = 'computed' THEN COALESCE(mask_press_max, excluded.mask_press_max) ELSE excluded.mask_press_max END,
                resp_rate_50     = CASE WHEN index_source = 'computed' THEN COALESCE(resp_rate_50, excluded.resp_rate_50) ELSE excluded.resp_rate_50 END,
                tid_vol_50       = CASE WHEN index_source = 'computed' THEN COALESCE(tid_vol_50, excluded.tid_vol_50) ELSE excluded.tid_vol_50 END,
                min_vent_50      = CASE WHEN index_source = 'computed' THEN COALESCE(min_vent_50, excluded.min_vent_50) ELSE excluded.min_vent_50 END,
                mode = excluded.mode, epr_level = excluded.epr_level,
                pressure_setting = excluded.pressure_setting,
                fault_device     = excluded.fault_device,
                fault_alarm      = excluded.fault_alarm,
                updated_at       = datetime('now')
        )";

        StmtGuard g;
        sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

        for (const auto& r : records) {
            sqlite3_reset(g.stmt);
            sqlite3_clear_bindings(g.stmt);

            // Format date
            // SDD-074 D4: the STR's days and mask times are labels.
            const std::tm day_tm = wall::fieldsOf(wall::seconds(r.record_date));
            std::ostringstream date_oss;
            date_oss << std::put_time(&day_tm, "%Y-%m-%d");

            // Build mask_pairs JSON
            std::ostringstream pairs_json;
            pairs_json << "[";
            for (size_t i = 0; i < r.mask_pairs.size(); ++i) {
                if (i > 0) pairs_json << ",";
                std::tm on_tm = wall::fieldsOf(wall::seconds(r.mask_pairs[i].first));
                std::tm off_tm = wall::fieldsOf(wall::seconds(r.mask_pairs[i].second));
                std::ostringstream on_oss, off_oss;
                on_oss << std::put_time(&on_tm, "%Y-%m-%dT%H:%M:%S");
                off_oss << std::put_time(&off_tm, "%Y-%m-%dT%H:%M:%S");
                pairs_json << "{\"on\":\"" << on_oss.str() << "\",\"off\":\"" << off_oss.str() << "\"}";
            }
            pairs_json << "]";

            bind_text(g.stmt, 1, r.device_id);
            bind_text(g.stmt, 2, date_oss.str());
            bind_text(g.stmt, 3, pairs_json.str());
            bind_int(g.stmt, 4, r.mask_events);
            bind_double(g.stmt, 5, r.duration_minutes);
            // The day's hours, derived from Duration. STRDailyRecord's
            // patient_hours field carries the raw ResMed PatientHours signal,
            // which is a lifetime counter and goes to machine_hours below.
            bind_double(g.stmt, 6, r.duration_minutes / 60.0);
            bind_double(g.stmt, 7, r.ahi);
            bind_double(g.stmt, 8, r.hi);
            bind_double(g.stmt, 9, r.ai);
            bind_double(g.stmt, 10, r.oai);
            bind_double(g.stmt, 11, r.cai);
            bind_double(g.stmt, 12, r.uai);
            bind_double(g.stmt, 13, r.rin);
            bind_double(g.stmt, 14, r.csr);
            bind_double(g.stmt, 15, r.mask_press_50);
            bind_double(g.stmt, 16, r.mask_press_95);
            bind_double(g.stmt, 17, r.mask_press_max);
            bind_double(g.stmt, 18, r.leak_50);
            bind_double(g.stmt, 19, r.leak_95);
            bind_double(g.stmt, 20, r.leak_max);
            bind_double(g.stmt, 21, r.spo2_50);
            bind_double(g.stmt, 22, r.spo2_95);
            bind_double(g.stmt, 23, r.resp_rate_50);
            bind_double(g.stmt, 24, r.tid_vol_50);
            bind_double(g.stmt, 25, r.min_vent_50);
            bind_int(g.stmt, 26, r.mode);
            bind_double(g.stmt, 27, r.epr_level);
            bind_double(g.stmt, 28, r.pressure_setting);
            bind_int(g.stmt, 29, r.fault_device);
            bind_int(g.stmt, 30, r.fault_alarm);
            bind_double(g.stmt, 31, r.patient_hours);  // the lifetime counter
            // SDD-026: the same seven indexes and the duration again, into
            // the columns that are the STR's own.
            bind_double(g.stmt, 32, r.ahi);
            bind_double(g.stmt, 33, r.hi);
            bind_double(g.stmt, 34, r.ai);
            bind_double(g.stmt, 35, r.oai);
            bind_double(g.stmt, 36, r.cai);
            bind_double(g.stmt, 37, r.uai);
            bind_double(g.stmt, 38, r.rin);
            bind_double(g.stmt, 39, r.duration_minutes);
            // SDD-033 D1: the STR's percentiles, NULL where the STR has none
            // (no oximeter reads 0, a day still recording reads negative).
            auto bind_pct = [&](int i, std::optional<double> v) {
                if (v) bind_double(g.stmt, i, *v); else bind_null(g.stmt, i);
            };
            bind_pct(40, strPercentile(r.leak_50, true));
            bind_pct(41, strPercentile(r.leak_95, true));
            bind_pct(42, strPercentile(r.mask_press_50, false));
            bind_pct(43, strPercentile(r.spo2_50, false));
            // SDD-082 B10: the family and the prescribed pressures, NULL where
            // the STR has none (an AutoSet limit of 0 is no limit).
            const StrSettings st = strSettingsOf(r);
            bind_int(g.stmt, 44, st.family);
            bind_pct(45, st.apap_min);
            bind_pct(46, st.apap_max);
            bind_pct(47, st.bl_min_epap);
            bind_pct(48, st.bl_max_ipap);
            bind_pct(49, st.bl_ps);
            bind_pct(50, st.bl_ipap);
            bind_pct(51, st.bl_epap);

            if (sqlite3_step(g.stmt) != SQLITE_DONE) {
                std::cerr << "SQLite: saveSTRDailyRecords error: " << sqlite3_errmsg(db_) << std::endl;
            }
        }

        exec("COMMIT");
        std::cout << "SQLite: Saved " << records.size() << " STR daily records" << std::endl;
        return true;

    } catch (const std::exception& e) {
        exec("ROLLBACK");
        std::cerr << "SQLite: saveSTRDailyRecords error: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// getLastSTRDate
// ---------------------------------------------------------------------------

std::optional<std::string> SQLiteDatabase::getLastSTRDate(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    const char* sql = "SELECT MAX(record_date) FROM cpap_daily_summary WHERE device_id = ?";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);

    if (sqlite3_step(g.stmt) == SQLITE_ROW && !col_is_null(g.stmt, 0)) {
        return col_text(g.stmt, 0);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// aggregateDailySummaryFromSessions
// ---------------------------------------------------------------------------

// Every night the device has sessions in, one night at a time. As one
// statement over all of them it was a single write that read every minute row
// the device has, six times over: 47 s on a Raspberry Pi Zero 2 W with a few
// hundred nights, and more than nine minutes once the sort no longer fitted in
// memory, with every other connection locked out of writing for all of it.
// Night by night each write is one night's rows and ends before the next
// begins, so another connection's write gets its turn in between.
bool SQLiteDatabase::aggregateDailySummaryFromSessions(const std::string& device_id) {
    std::vector<std::string> nights;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!db_) return false;
        StmtGuard g;
        if (sqlite3_prepare_v2(db_,
                               "SELECT DISTINCT date(session_start, '-12 hours') FROM cpap_sessions"
                               " WHERE device_id = ?1 AND session_start IS NOT NULL ORDER BY 1 DESC",
                               -1, &g.stmt, nullptr) != SQLITE_OK) {
            std::cerr << "SQLite: aggregateDailySummaryFromSessions (nights) prepare error: "
                      << sqlite3_errmsg(db_) << std::endl;
            return false;
        }
        bind_text(g.stmt, 1, device_id);
        while (sqlite3_step(g.stmt) == SQLITE_ROW) {
            const unsigned char* night = sqlite3_column_text(g.stmt, 0);
            if (night) nights.emplace_back(reinterpret_cast<const char*>(night));
        }
    }
    bool ok = true;
    // Noon of the night's own date is a time in that night (a night is the
    // twelve hours either side of its midnight, by date(start, '-12 hours')).
    for (const auto& night : nights)
        ok = aggregateDailySummary(device_id, night + " 12:00:00") && ok;
    return ok;
}

bool SQLiteDatabase::aggregateDailySummaryForNight(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
    return aggregateDailySummary(device_id, fmtTimestamp(session_start));
}

bool SQLiteDatabase::aggregateDailySummary(const std::string& device_id,
                                           const std::string& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    // ?2 is any time in the one night wanted; unused for every night.
    const bool one_night = !session_start.empty();
    const std::string of_sessions =
        one_night ? " AND date(s.session_start, '-12 hours') = date(?2, '-12 hours') " : " ";
    const std::string of_summary =
        one_night ? " AND record_date = date(?2, '-12 hours') " : " ";
    const auto bindNight = [&](sqlite3_stmt* stmt) {
        bind_text(stmt, 1, device_id);
        if (one_night) bind_text(stmt, 2, session_start);
    };

    // NULLIF(...,0) on pressure/spo2/epr: PrismaParser doesn't aggregate WMEDF
    // signal samples yet (issue #15), so those columns are always 0 in
    // cpap_session_metrics -- store NULL rather than a misleading zero.
    //
    // SDD-047 D2: the indexes are the night's typed events over its summed
    // hours, the one formula getNightlyMetrics uses too (sql::nightIndexColumns).
    const std::string sql = R"(
        INSERT INTO cpap_daily_summary
            (device_id, record_date, duration_minutes, patient_hours,
             ahi, hi, ai, oai, cai, uai, rin, mask_events, mask_pairs,
             mask_press_50, leak_50, leak_95, spo2_50, epr_level, mode, index_kind,
             index_source, updated_at)
        SELECT
            s.device_id,
            date(s.session_start, '-12 hours') AS record_date,
            -- SDD-026 as amended 2026-09-13: "the parsed sessions and
            -- calculated metrics wins, with the STR fallback". The night's
            -- hours are the sum of OUR session spans and every index divides
            -- by them. Not the STR's Duration: the STR counts a mask-on only
            -- once it ends, so on a live night it froze the hours at the
            -- first mask-off (47 minutes shown, 71 recorded).
            ROUND(SUM(s.duration_seconds) / 60.0, 1),
            ROUND(SUM(s.duration_seconds) / 3600.0, 2),
)" + sql::nightIndexColumns("m", "s", DbType::SQLITE) + R"(,
            SUM(COALESCE(m.total_events,0)) AS mask_events,
            '[]' AS mask_pairs,
            -- SDD-033. A session's mean counts for its duration, not as one
            -- vote (plain mean where no session has a duration yet, live).
            -- The percentiles are ours here; D1's "on a night of more than
            -- one session the STR's copy wins" is applied by the statement
            -- after this one, NOT by joining the row being written: MySQL
            -- leaves an INSERT ... SELECT that reads its own target undefined,
            -- and silently stopped updating the night (its DailyHours cases).
            ROUND(COALESCE(
                SUM(CASE WHEN m.avg_mask_pressure > 0 THEN m.avg_mask_pressure * s.duration_seconds END)
                    / NULLIF(SUM(CASE WHEN m.avg_mask_pressure > 0 THEN s.duration_seconds END), 0),
                AVG(NULLIF(m.avg_mask_pressure, 0))), 1),
            -- Issue #38: a leak of 0 is a reading when the session has leak
            -- minutes (an AirSense 11 mostly reads 0). Only a session without
            -- any is "none", which the other engines store as 0.
            ROUND(AVG(CASE WHEN m.leak_p50 > 0 OR EXISTS (
                    SELECT 1 FROM cpap_calculated_metrics c
                     WHERE c.session_id = s.id AND c.leak_rate IS NOT NULL)
                THEN m.leak_p50 END), 2),
            ROUND(AVG(CASE WHEN m.leak_p95 > 0 OR EXISTS (
                    SELECT 1 FROM cpap_calculated_metrics c
                     WHERE c.session_id = s.id AND c.leak_rate IS NOT NULL)
                THEN m.leak_p95 END), 2),
            ROUND(COALESCE(
                SUM(CASE WHEN m.avg_spo2 > 0 THEN m.avg_spo2 * s.duration_seconds END)
                    / NULLIF(SUM(CASE WHEN m.avg_spo2 > 0 THEN s.duration_seconds END), 0),
                AVG(NULLIF(m.avg_spo2, 0))), 1),
            ROUND(COALESCE(
                SUM(CASE WHEN m.avg_epr_pressure > 0 THEN m.avg_epr_pressure * s.duration_seconds END)
                    / NULLIF(SUM(CASE WHEN m.avg_epr_pressure > 0 THEN s.duration_seconds END), 0),
                AVG(NULLIF(m.avg_epr_pressure, 0))), 2),
            MAX(COALESCE(m.therapy_mode, 0)),
            -- SDD-024: carry the kind into the night, same MAX-over-text rule.
            MAX(COALESCE(m.index_kind, 'ahi')),
            'computed',
            datetime('now')
        FROM cpap_sessions s
        JOIN cpap_session_metrics m ON m.session_id = s.id
        WHERE s.device_id = ?1)" + of_sessions + R"(
        GROUP BY s.device_id, date(s.session_start, '-12 hours')
        ON CONFLICT (device_id, record_date) DO UPDATE SET
            -- SDD-026: ours wins for the index family and the night's
            -- duration, and says so. The STR's copy sits in the _str columns
            -- untouched.
            duration_minutes = excluded.duration_minutes,
            patient_hours    = excluded.patient_hours,
            ahi = excluded.ahi, hi = excluded.hi, ai = excluded.ai,
            oai = excluded.oai, cai = excluded.cai, uai = excluded.uai, rin = excluded.rin,
            index_source     = 'computed',
            mask_events      = excluded.mask_events,
            -- Leak, pressure and SpO2 are measured by our sessions, so ours
            -- win wherever we have them (2026-09-13) and every re-parse
            -- updates them: a session is saved after every checkpoint file,
            -- and freezing the first parse's mean would show the leak of the
            -- first ten minutes all night. Where ours is NULL the row keeps
            -- what it has, which is the STR's when one was read.
            mask_press_50    = COALESCE(excluded.mask_press_50, mask_press_50),
            leak_50          = COALESCE(excluded.leak_50, leak_50),
            leak_95          = COALESCE(excluded.leak_95, leak_95),
            spo2_50          = COALESCE(excluded.spo2_50, spo2_50),
            -- We do not compute these: mask pairs and mode are placeholders
            -- here and our EPR figure is a pressure, not the machine's level.
            -- So once an STR has written the row (ahi_str is set) they stay.
            mask_pairs       = CASE WHEN ahi_str IS NOT NULL THEN mask_pairs    ELSE excluded.mask_pairs    END,
            epr_level        = CASE WHEN ahi_str IS NOT NULL THEN epr_level     ELSE excluded.epr_level     END,
            mode             = CASE WHEN ahi_str IS NOT NULL THEN mode          ELSE excluded.mode          END,
            updated_at       = datetime('now')
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: aggregateDailySummaryFromSessions prepare error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bindNight(g.stmt);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: aggregateDailySummaryFromSessions error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }

    // SDD-033 D1: on a night of more than one session the percentiles are the
    // STR's, because a session's percentile does not combine with another's.
    // Its own statement, reading the session count from cpap_sessions: the
    // re-derive above must never read the table it writes (MySQL).
    const std::string str_wins = R"(
        UPDATE cpap_daily_summary
           SET leak_50       = COALESCE(leak_50_str, leak_50),
               leak_95       = COALESCE(leak_95_str, leak_95),
               mask_press_50 = COALESCE(mask_press_50_str, mask_press_50),
               spo2_50       = COALESCE(spo2_50_str, spo2_50)
         WHERE device_id = ?1)" + of_summary + R"(
           AND (SELECT COUNT(*) FROM cpap_sessions s
                 WHERE s.device_id = cpap_daily_summary.device_id
                   AND date(s.session_start, '-12 hours') = cpap_daily_summary.record_date) > 1
    )";

    StmtGuard u;
    if (sqlite3_prepare_v2(db_, str_wins.c_str(), -1, &u.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: aggregateDailySummaryFromSessions (STR percentiles) prepare error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bindNight(u.stmt);
    if (sqlite3_step(u.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: aggregateDailySummaryFromSessions (STR percentiles) error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }

    // Issue #38: respiratory rate, tidal volume and minute ventilation (the
    // night's median), and mask pressure's 95th percentile and maximum, are
    // ours too, from the per-minute calculated metrics. Without this only an
    // STR ever wrote them, so every night newer than the STR charted as zero.
    // SQLite has no percentile_cont, so this is its formula: position
    // p * (n - 1) in the sorted minutes, interpolated between the rows either
    // side, the same number Postgres returns. tidal_volume is mL, the column
    // is litres like the STR's. The STR fills a night we have no calculated
    // metrics for. Issue #56 adds the therapy pressure's median, 95th
    // percentile and maximum; the STR has no copy of those, so a night without
    // calculated metrics keeps them NULL and the UI falls back to mask pressure.
    const std::string resp = R"(
        WITH v AS (
            SELECT date(s.session_start, '-12 hours') AS night, 'rr' AS k, 0.5 AS p, c.respiratory_rate AS x
              FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
             WHERE s.device_id = ?1 AND c.respiratory_rate > 0)" + of_sessions + R"(
            UNION ALL
            SELECT date(s.session_start, '-12 hours'), 'tv', 0.5, c.tidal_volume
              FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
             WHERE s.device_id = ?1 AND c.tidal_volume > 0)" + of_sessions + R"(
            UNION ALL
            SELECT date(s.session_start, '-12 hours'), 'mv', 0.5, c.minute_ventilation
              FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
             WHERE s.device_id = ?1 AND c.minute_ventilation > 0)" + of_sessions + R"(
            UNION ALL
            SELECT date(s.session_start, '-12 hours'), 'mp95', 0.95, c.mask_pressure
              FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
             WHERE s.device_id = ?1 AND c.mask_pressure > 0)" + of_sessions + R"(
            -- Issue #56: the therapy pressure the machine delivered (PLD Press).
            -- With EPR the mask pressure dips below the set minimum on every
            -- breath out; this one does not.
            UNION ALL
            SELECT date(s.session_start, '-12 hours'), 'tp50', 0.5, c.therapy_pressure
              FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
             WHERE s.device_id = ?1 AND c.therapy_pressure > 0)" + of_sessions + R"(
            UNION ALL
            SELECT date(s.session_start, '-12 hours'), 'tp95', 0.95, c.therapy_pressure
              FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
             WHERE s.device_id = ?1 AND c.therapy_pressure > 0)" + of_sessions + R"(
        ), r AS (
            SELECT night, k, x,
                   ROW_NUMBER() OVER (PARTITION BY night, k ORDER BY x) AS rn,
                   p * (COUNT(*) OVER (PARTITION BY night, k) - 1)      AS pos
              FROM v
        ), q AS (
            SELECT night, k,
                   MAX(CASE WHEN rn = CAST(pos AS INTEGER) + 1 THEN x END) AS lo,
                   MAX(CASE WHEN rn = CAST(pos AS INTEGER) + 2 THEN x END) AS hi,
                   MAX(pos - CAST(pos AS INTEGER))                         AS frac
              FROM r GROUP BY night, k
        ), pct AS (
            SELECT night, k, lo + COALESCE(frac * (hi - lo), 0) AS x FROM q
            UNION ALL
            SELECT night, 'mpmax', MAX(x) FROM v WHERE k = 'mp95' GROUP BY night
            UNION ALL
            SELECT night, 'tpmax', MAX(x) FROM v WHERE k = 'tp95' GROUP BY night
        )
        UPDATE cpap_daily_summary
           SET resp_rate_50   = COALESCE((SELECT ROUND(x, 1) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'rr'), resp_rate_50),
               tid_vol_50     = COALESCE((SELECT ROUND(x / 1000.0, 3) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'tv'), tid_vol_50),
               min_vent_50    = COALESCE((SELECT ROUND(x, 2) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'mv'), min_vent_50),
               mask_press_95  = COALESCE((SELECT ROUND(x, 2) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'mp95'), mask_press_95),
               mask_press_max = COALESCE((SELECT ROUND(x, 2) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'mpmax'), mask_press_max),
               therapy_press_50  = COALESCE((SELECT ROUND(x, 2) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'tp50'), therapy_press_50),
               therapy_press_95  = COALESCE((SELECT ROUND(x, 2) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'tp95'), therapy_press_95),
               therapy_press_max = COALESCE((SELECT ROUND(x, 2) FROM pct
                                           WHERE pct.night = cpap_daily_summary.record_date AND k = 'tpmax'), therapy_press_max)
         WHERE device_id = ?1)" + of_summary + R"(
    )";

    StmtGuard rs;
    if (sqlite3_prepare_v2(db_, resp.c_str(), -1, &rs.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: aggregateDailySummaryFromSessions (respiratory) prepare error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bindNight(rs.stmt);
    if (sqlite3_step(rs.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: aggregateDailySummaryFromSessions (respiratory) error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// getNightlyMetrics
// ---------------------------------------------------------------------------

std::optional<SessionMetrics> SQLiteDatabase::getNightlyMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    std::string ts = fmtTimestamp(session_start);

    // SQLite version of the PG nightly aggregation query.
    // sleep_day = date(session_start, '-12 hours')
    const std::string sql = R"(
        WITH night AS (
            SELECT date(session_start, '-12 hours') AS sleep_day
            FROM cpap_sessions
            WHERE device_id = ?
              AND session_start BETWEEN datetime(?, '-5 seconds') AND datetime(?, '+5 seconds')
            LIMIT 1
        )
        SELECT
            SUM(s.duration_seconds)                          AS total_seconds,
            -- SDD-033 D2: each session holds its own events (SDD-047: the
            -- ones that happened in it, by their time), so the night's are
            -- their sum. The MAX of each type counted only the busiest
            -- session and published a second, lower AHI.
            SUM(sm.total_events)                             AS total_events,
            SUM(sm.obstructive_apneas)                       AS obstructive_apneas,
            SUM(sm.central_apneas)                           AS central_apneas,
            SUM(sm.hypopneas)                                AS hypopneas,
            SUM(sm.reras)                                    AS reras,
            SUM(sm.clear_airway_apneas)                      AS clear_airway_apneas,
            SUM(sm.avg_event_duration * sm.total_events)
                / NULLIF(SUM(CASE WHEN sm.avg_event_duration IS NOT NULL
                                  THEN sm.total_events END), 0)
                                                             AS avg_event_duration,
            MAX(sm.max_event_duration)                       AS max_event_duration,
            CASE WHEN SUM(s.duration_seconds) > 0
                 THEN ROUND(SUM(s.duration_seconds) / 3600.0, 4)
                 ELSE 0 END                                  AS usage_hours,
            CASE WHEN SUM(s.duration_seconds) > 0
                 THEN ROUND(SUM(s.duration_seconds) / 3600.0 * 100.0 / 8.0, 4)
                 ELSE 0 END                                  AS usage_percent,
            -- SDD-047 D2: the daily summary's formula (sql::nightAhi).
            COALESCE(ROUND()" + sql::nightAhi("sm", "s") + R"(, 4), 0) AS ahi,
            CASE WHEN SUM(s.duration_seconds) > 0
                      AND SUM(sm.avg_event_duration * sm.total_events) IS NOT NULL
                 THEN ROUND(SUM(sm.avg_event_duration * sm.total_events)
                          / SUM(s.duration_seconds) * 100.0, 4)
                 ELSE 0 END                                  AS time_in_apnea_pct,
            -- SDD-033: the mean over the night's minutes. Each session hands
            -- up a sum and a count, not its own mean, so a 3-minute session
            -- weighs 3 minutes rather than a whole vote.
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
            -- SDD-033 D1: a percentile does not combine across sessions, so a
            -- night of more than one takes the STR's copy where it has one.
            CASE WHEN COUNT(*) > 1 AND MAX(d.leak_50_str) IS NOT NULL
                 THEN MAX(d.leak_50_str) ELSE MAX(sm.leak_p50) END AS leak_p50,
            CASE WHEN COUNT(*) > 1 AND MAX(d.leak_95_str) IS NOT NULL
                 THEN MAX(d.leak_95_str) ELSE MAX(sm.leak_p95) END AS leak_p95_sess,
            MAX(sm.therapy_mode) AS therapy_mode,
            -- SDD-024. MAX over text, deliberately: 'ungraded' sorts after
            -- 'ahi', so a night containing ANY ungraded session reads as
            -- ungraded. That is the safe direction -- a night is only
            -- gradable if every session in it was.
            MAX(COALESCE(sm.index_kind, 'ahi')) AS index_kind,
            -- SDD-030: PLD Press, averaged like the EPR pressure beside it.
            SUM(c.s_therapy) / NULLIF(SUM(c.n_therapy), 0) AS avg_therapy_pressure,
            SUM(sm.unclassified_apneas)                      AS unclassified_apneas,
            -- SDD-001: the night's desaturations and ODI (sql::nightOdi).
            )" + sql::nightSpo2Drops("sm") + R"(              AS spo2_drops,
            )" + sql::nightOdi("sm", "s") + R"(               AS odi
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
        -- SDD-033 D1: the night's daily row, for the STR's percentile copies.
        LEFT JOIN cpap_daily_summary d
               ON d.device_id = s.device_id
              AND d.record_date = (SELECT sleep_day FROM night)
        WHERE s.device_id = ?
          AND date(s.session_start, '-12 hours') = (SELECT sleep_day FROM night)
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, ts);
    bind_text(g.stmt, 3, ts);
    bind_text(g.stmt, 4, device_id);

    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;
    if (col_is_null(g.stmt, 0)) return std::nullopt;  // total_seconds

    // Column order:
    //  0=total_seconds  1=total_events  2=OA  3=CA  4=hyp  5=rera  6=CA_clear
    //  7=avg_evt_dur  8=max_evt_dur  9=usage_hours  10=usage_pct  11=ahi
    // 12=time_apnea_pct  13=avg_leak  14=max_leak  15=avg_rr  16=avg_tv
    // 17=avg_mv  18=avg_it  19=avg_et  20=avg_ie  21=avg_fl  22=fp95  23=pp95
    // 24=avg_mask_pressure  25=avg_epr_pressure  26=avg_snore  27=avg_target_ventilation
    // 28=avg_pressure  29=max_pressure  30=min_pressure
    // 31=leak_p50  32=leak_p95_sess  33=therapy_mode  34=index_kind
    // 35=avg_therapy_pressure  36=unclassified_apneas  37=spo2_drops  38=odi
    SessionMetrics m;
    m.total_events        = col_int(g.stmt, 1);
    m.ahi                 = col_double(g.stmt, 11);
    m.obstructive_apneas  = col_int(g.stmt, 2);
    m.central_apneas      = col_int(g.stmt, 3);
    m.hypopneas           = col_int(g.stmt, 4);
    m.reras               = col_int(g.stmt, 5);
    m.clear_airway_apneas = col_int(g.stmt, 6);
    m.unclassified_apneas = col_int(g.stmt, 36);   // SDD-047 D2

    m.avg_event_duration    = col_opt_double(g.stmt, 7);
    m.max_event_duration    = col_opt_double(g.stmt, 8);
    m.time_in_apnea_percent = col_opt_double(g.stmt, 12);
    m.usage_hours           = col_opt_double(g.stmt, 9);
    m.usage_percent         = col_opt_double(g.stmt, 10);
    m.avg_leak_rate         = col_opt_double(g.stmt, 13);
    m.max_leak_rate         = col_opt_double(g.stmt, 14);
    m.avg_respiratory_rate  = col_opt_double(g.stmt, 15);
    m.avg_tidal_volume      = col_opt_double(g.stmt, 16);
    m.avg_minute_ventilation = col_opt_double(g.stmt, 17);
    m.avg_inspiratory_time  = col_opt_double(g.stmt, 18);
    m.avg_expiratory_time   = col_opt_double(g.stmt, 19);
    m.avg_ie_ratio          = col_opt_double(g.stmt, 20);
    m.avg_flow_limitation   = col_opt_double(g.stmt, 21);
    m.flow_p95              = col_opt_double(g.stmt, 22);
    m.pressure_p95          = col_opt_double(g.stmt, 23);
    m.avg_pressure          = col_opt_double(g.stmt, 28);
    m.max_pressure          = col_opt_double(g.stmt, 29);
    m.min_pressure          = col_opt_double(g.stmt, 30);
    m.avg_mask_pressure     = col_opt_double(g.stmt, 24);
    m.avg_epr_pressure      = col_opt_double(g.stmt, 25);
    m.avg_snore             = col_opt_double(g.stmt, 26);
    if (!col_is_null(g.stmt, 27) && col_double(g.stmt, 27) > 0)
        m.avg_target_ventilation = col_double(g.stmt, 27);
    m.leak_p50              = col_opt_double(g.stmt, 31);
    m.leak_p95              = col_opt_double(g.stmt, 32);
    m.therapy_mode          = col_opt_int(g.stmt, 33);
    // SDD-024: the whole point of the column. Without this the Sefam path gets
    // the struct default (AHI) back out of the database and every consumer --
    // MQTT, the UI, the reports, the summary -- believes an apnea-only number
    // is an apnea-hypopnea index.
    m.index_kind = (col_text(g.stmt, 34) == "ungraded")
                       ? SessionMetrics::IndexKind::Ungraded
                       : SessionMetrics::IndexKind::AHI;
    m.avg_therapy_pressure = col_opt_double(g.stmt, 35);   // SDD-030
    m.spo2_drops           = col_opt_int(g.stmt, 37);      // SDD-001
    m.odi                  = col_opt_double(g.stmt, 38);

    return m;
}

// ---------------------------------------------------------------------------
// getMetricsForDateRange
// ---------------------------------------------------------------------------

std::vector<SessionMetrics> SQLiteDatabase::getMetricsForDateRange(
    const std::string& device_id, int days_back) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return {};

    // Compute cutoff timestamp string. Never before 1970: days_back arrives from
    // a summary request, and on Windows localtime() returns null for a time
    // before the epoch, which fmtTimestamp's put_time then dereferences (a range
    // of 36500 days came back empty there). 64-bit hours, so a large days_back
    // cannot overflow either.
    const auto cutoff = (std::max)(
        machine_clocks::nowWall(device_id, std::chrono::system_clock::now()) -
            std::chrono::hours(static_cast<long long>(days_back) * 24),
        std::chrono::system_clock::from_time_t(86400));
    std::string cutoff_str = fmtTimestamp(cutoff);

    // One row per sleep-night, same aggregation as getNightlyMetrics
    const std::string sql = R"(
        SELECT
            date(s.session_start, '-12 hours')               AS sleep_day,
            SUM(s.duration_seconds)                          AS total_seconds,
            -- SDD-033: the same rules as getNightlyMetrics (events summed,
            -- minute figures over the night's minutes, D1 percentiles).
            SUM(sm.total_events)                             AS total_events,
            SUM(sm.obstructive_apneas)                       AS obstructive_apneas,
            SUM(sm.central_apneas)                           AS central_apneas,
            SUM(sm.hypopneas)                                AS hypopneas,
            SUM(sm.reras)                                    AS reras,
            SUM(sm.clear_airway_apneas)                      AS clear_airway_apneas,
            SUM(sm.avg_event_duration * sm.total_events)
                / NULLIF(SUM(CASE WHEN sm.avg_event_duration IS NOT NULL
                                  THEN sm.total_events END), 0)
                                                             AS avg_event_duration,
            MAX(sm.max_event_duration)                       AS max_event_duration,
            CASE WHEN SUM(s.duration_seconds) > 0
                 THEN ROUND(SUM(s.duration_seconds) / 3600.0, 4)
                 ELSE 0 END                                  AS usage_hours,
            CASE WHEN SUM(s.duration_seconds) > 0
                 THEN ROUND(SUM(s.duration_seconds) / 3600.0 * 100.0 / 8.0, 4)
                 ELSE 0 END                                  AS usage_percent,
            COALESCE(ROUND()" + sql::nightAhi("sm", "s") + R"(, 4), 0) AS ahi,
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
            SUM(sm.unclassified_apneas)                      AS unclassified_apneas,
            -- SDD-072 D1: a range's night carries what getNightlyMetrics
            -- gives the same night, its index kind (SDD-024) and its therapy
            -- pressure (SDD-030), so the weekly text cannot grade an index
            -- the daily one refuses to.
            MAX(COALESCE(sm.index_kind, 'ahi')) AS index_kind,
            SUM(c.s_therapy) / NULLIF(SUM(c.n_therapy), 0) AS avg_therapy_pressure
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
              AND d.record_date = date(s.session_start, '-12 hours')
        WHERE s.device_id = ?
          AND s.session_start >= datetime(?)
          AND s.session_end IS NOT NULL
        GROUP BY date(s.session_start, '-12 hours')
        ORDER BY sleep_day ASC
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, cutoff_str);

    // Column order matches SELECT:
    //  0=sleep_day  1=total_seconds  2=total_events  3=OA  4=CA  5=hyp  6=rera
    //  7=CA_clear  8=avg_evt_dur  9=max_evt_dur  10=usage_hours  11=usage_pct
    // 12=ahi  13=avg_leak  14=max_leak  15=avg_rr  16=avg_tv  17=avg_mv  18=avg_fl
    // 19=pp95  20=avg_mask_pressure  21=avg_epr_pressure  22=avg_snore
    // 23=avg_target_ventilation  24=avg_pressure  25=max_pressure  26=min_pressure
    // 27=leak_p50  28=leak_p95_sess  29=therapy_mode  30=unclassified_apneas
    // 31=index_kind  32=avg_therapy_pressure

    std::vector<SessionMetrics> nights;
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        if (col_is_null(g.stmt, 1)) continue;  // total_seconds

        SessionMetrics m;
        m.sleep_day           = col_text(g.stmt, 0);
        m.total_events        = col_int(g.stmt, 2);
        m.ahi                 = col_double(g.stmt, 12);
        m.obstructive_apneas  = col_int(g.stmt, 3);
        m.central_apneas      = col_int(g.stmt, 4);
        m.hypopneas           = col_int(g.stmt, 5);
        m.reras               = col_int(g.stmt, 6);
        m.clear_airway_apneas = col_int(g.stmt, 7);

        m.avg_event_duration     = col_opt_double(g.stmt, 8);
        m.max_event_duration     = col_opt_double(g.stmt, 9);
        m.usage_hours            = col_opt_double(g.stmt, 10);
        m.usage_percent          = col_opt_double(g.stmt, 11);
        m.avg_leak_rate          = col_opt_double(g.stmt, 13);
        m.max_leak_rate          = col_opt_double(g.stmt, 14);
        m.avg_respiratory_rate   = col_opt_double(g.stmt, 15);
        m.avg_tidal_volume       = col_opt_double(g.stmt, 16);
        m.avg_minute_ventilation = col_opt_double(g.stmt, 17);
        m.avg_flow_limitation    = col_opt_double(g.stmt, 18);
        m.pressure_p95           = col_opt_double(g.stmt, 19);
        m.avg_pressure           = col_opt_double(g.stmt, 24);
        m.max_pressure           = col_opt_double(g.stmt, 25);
        m.min_pressure           = col_opt_double(g.stmt, 26);
        m.avg_mask_pressure      = col_opt_double(g.stmt, 20);
        m.avg_epr_pressure       = col_opt_double(g.stmt, 21);
        m.avg_snore              = col_opt_double(g.stmt, 22);
        if (!col_is_null(g.stmt, 23) && col_double(g.stmt, 23) > 0)
            m.avg_target_ventilation = col_double(g.stmt, 23);
        m.leak_p50               = col_opt_double(g.stmt, 27);
        m.leak_p95               = col_opt_double(g.stmt, 28);
        m.therapy_mode           = col_opt_int(g.stmt, 29);
        m.unclassified_apneas    = col_int(g.stmt, 30);   // issue #78
        m.index_kind = (col_text(g.stmt, 31) == "ungraded")   // SDD-072 D1
                           ? SessionMetrics::IndexKind::Ungraded
                           : SessionMetrics::IndexKind::AHI;
        m.avg_therapy_pressure   = col_opt_double(g.stmt, 32);

        nights.push_back(std::move(m));
    }

    std::cout << "SQLite: getMetricsForDateRange(" << days_back << " days) returned "
              << nights.size() << " nights" << std::endl;
    return nights;
}

// ---------------------------------------------------------------------------
// saveSummary
// ---------------------------------------------------------------------------

bool SQLiteDatabase::saveSummary(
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
    if (!db_) return false;

    const char* sql = R"(
        INSERT INTO cpap_summaries
            (device_id, period, range_start, range_end, nights_count,
             avg_ahi, avg_usage_hours, compliance_pct, summary_text, source)
        VALUES (?, ?, date(?), date(?), ?, ?, ?, ?, ?, ?)
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, period);
    bind_text(g.stmt, 3, range_start);
    bind_text(g.stmt, 4, range_end);
    bind_int(g.stmt, 5, nights_count);
    bind_double(g.stmt, 6, avg_ahi);
    bind_double(g.stmt, 7, avg_usage_hours);
    bind_double(g.stmt, 8, compliance_pct);
    bind_text(g.stmt, 9, summary_text);
    bind_text(g.stmt, 10, source);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: saveSummary error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }

    std::cout << "SQLite: Saved " << period << " summary (" << range_start
              << " to " << range_end << ", " << nights_count << " nights)" << std::endl;
    return true;
}

// -- Generic query ------------------------------------------------------------

int SQLiteDatabase::insertReturningId(const std::string& sql,
                                     const std::vector<std::string>& params) {
    // SQLite only learned RETURNING in 3.35 and the shipped builds cannot be
    // assumed to have it, so the id comes from the connection afterwards.
    // last_insert_rowid is per-CONNECTION, so the insert and the read have to be
    // one critical section or a concurrent insert lands between them and this
    // returns the other row's id. mutex_ is recursive, so holding it across
    // executeQuery is safe and is what makes the pair atomic.
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;
    executeQuery(sql, params);
    const sqlite3_int64 id = sqlite3_last_insert_rowid(db_);
    return id > 0 ? static_cast<int>(id) : -1;
}

// SDD-039 D1: one implementation, two doors. The checked one carries whether
// the statement ran; executeQuery() keeps its old shape (empty on failure) for
// the 180-odd call sites that only ever ask for rows.
Json::Value SQLiteDatabase::executeQuery(const std::string& sql,
                                         const std::vector<std::string>& params) {
    return executeQueryChecked(sql, params).rows;
}

IDatabase::QueryOutcome SQLiteDatabase::executeQueryChecked(
    const std::string& sql, const std::vector<std::string>& params) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    QueryOutcome out;
    Json::Value& arr = out.rows;
    if (!db_) {
        out.ok = false;
        out.error = "no database connection";
        health::model().databaseFailed();   // SDD-084: not answering
        return out;
    }

    StmtGuard g;
    if (const int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr); rc != SQLITE_OK) {
        out.ok = false;
        out.error = sqlite3_errmsg(db_) ? sqlite3_errmsg(db_) : "prepare failed";
        std::cerr << "SQLite::executeQuery prepare error: " << out.error << std::endl;
        // SDD-084: a statement the engine refused (SQL, a missing table) is
        // the database answering; the file gone, unreadable, locked or full
        // is the database not answering.
        const int primary = rc & 0xff;
        if (primary == SQLITE_ERROR || primary == SQLITE_SCHEMA || primary == SQLITE_CONSTRAINT ||
            primary == SQLITE_MISMATCH || primary == SQLITE_RANGE)
            health::model().databaseAnswered();
        else
            health::model().databaseFailed();
        return out;
    }

    // Bind string params (1-based)
    for (size_t i = 0; i < params.size(); ++i) {
        sqlite3_bind_text(g.stmt, static_cast<int>(i + 1),
                          params[i].c_str(), -1, SQLITE_TRANSIENT);
    }

    int col_count = sqlite3_column_count(g.stmt);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        Json::Value obj;
        for (int c = 0; c < col_count; ++c) {
            const char* name = sqlite3_column_name(g.stmt, c);
            if (sqlite3_column_type(g.stmt, c) == SQLITE_NULL) {
                obj[name] = Json::nullValue;
            } else {
                const unsigned char* text = sqlite3_column_text(g.stmt, c);
                obj[name] = text ? reinterpret_cast<const char*>(text) : "";
            }
        }
        arr.append(obj);
    }

    health::model().databaseAnswered();
    return out;
}

// ---------------------------------------------------------------------------
// saveOximetrySession
// ---------------------------------------------------------------------------

bool SQLiteDatabase::saveOximetrySession(const std::string& device_id,
                                          const cpapdash::parser::OximetrySession& session) {
    return saveOximetrySessionFrom(device_id, session, OximetryOrigin{});
}

bool SQLiteDatabase::saveOximetrySessionFromImpl(const std::string& device_id,
                                              const cpapdash::parser::OximetrySession& session,
                                              const OximetryOrigin& origin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) { std::cerr << "SQLite: Not connected" << std::endl; return false; }

    exec("BEGIN TRANSACTION");

    try {
        // Insert session header
        const char* sql = R"(
            INSERT INTO oximetry_sessions
                (device_id, filename, start_time, end_time, duration_seconds,
                 sample_interval, avg_spo2, min_spo2, spo2_baseline,
                 time_below_90, time_below_88, odi_3pct, desat_count,
                 avg_hr, min_hr, max_hr, valid_samples, total_samples,
                 cpap_session_date, source, device_name)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT (filename) DO UPDATE SET
                source          = excluded.source,
                device_name     = excluded.device_name,
                start_time      = excluded.start_time,
                end_time        = excluded.end_time,
                duration_seconds = excluded.duration_seconds,
                sample_interval = excluded.sample_interval,
                avg_spo2        = excluded.avg_spo2,
                min_spo2        = excluded.min_spo2,
                spo2_baseline   = excluded.spo2_baseline,
                time_below_90   = excluded.time_below_90,
                time_below_88   = excluded.time_below_88,
                odi_3pct        = excluded.odi_3pct,
                desat_count     = excluded.desat_count,
                avg_hr          = excluded.avg_hr,
                min_hr          = excluded.min_hr,
                max_hr          = excluded.max_hr,
                valid_samples   = excluded.valid_samples,
                total_samples   = excluded.total_samples,
                cpap_session_date = excluded.cpap_session_date
        )";

        StmtGuard g;
        sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);

        bind_text(g.stmt, 1, device_id);
        bind_text(g.stmt, 2, session.filename);
        bind_text(g.stmt, 3, fmtOximetryTimestamp(session.start_time));
        bind_text(g.stmt, 4, fmtOximetryTimestamp(session.end_time));
        bind_int(g.stmt, 5, session.duration_seconds);
        bind_double(g.stmt, 6, session.sample_interval);
        bind_double(g.stmt, 7, session.metrics.avg_spo2);
        bind_double(g.stmt, 8, session.metrics.min_spo2);
        bind_double(g.stmt, 9, session.metrics.spo2_baseline);
        bind_double(g.stmt, 10, session.metrics.time_below_90_pct);
        bind_double(g.stmt, 11, session.metrics.time_below_88_pct);
        bind_double(g.stmt, 12, session.metrics.odi_3pct);
        bind_int(g.stmt, 13, session.metrics.desat_count_3pct);
        bind_double(g.stmt, 14, session.metrics.avg_hr);
        bind_int(g.stmt, 15, session.metrics.min_hr);
        bind_int(g.stmt, 16, session.metrics.max_hr);
        bind_int(g.stmt, 17, session.metrics.valid_samples);
        bind_int(g.stmt, 18, session.metrics.total_samples);
        bind_text(g.stmt, 19, session.date_str());
        bind_text(g.stmt, 20, origin.source);
        bind_text(g.stmt, 21, origin.device_name);

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: saveOximetrySession error: " << sqlite3_errmsg(db_) << std::endl;
            exec("ROLLBACK");
            return false;
        }

        // Get session id
        StmtGuard g2;
        sqlite3_prepare_v2(db_, "SELECT id FROM oximetry_sessions WHERE filename = ?",
                            -1, &g2.stmt, nullptr);
        bind_text(g2.stmt, 1, session.filename);

        int64_t session_id = 0;
        if (sqlite3_step(g2.stmt) == SQLITE_ROW) {
            session_id = sqlite3_column_int64(g2.stmt, 0);
        }

        // Delete existing samples for this session (upsert pattern)
        StmtGuard g3;
        sqlite3_prepare_v2(db_, "DELETE FROM oximetry_samples WHERE oximetry_session_id = ?",
                            -1, &g3.stmt, nullptr);
        bind_int64(g3.stmt, 1, session_id);
        sqlite3_step(g3.stmt);

        // Insert samples (batch)
        if (!session.samples.empty()) {
            const char* sample_sql = R"(
                INSERT INTO oximetry_samples
                    (oximetry_session_id, timestamp, spo2, heart_rate,
                     motion, vibration, valid, source)
                VALUES (?, ?, ?, ?, ?, ?, ?, 'vld')
            )";

            StmtGuard gs;
            sqlite3_prepare_v2(db_, sample_sql, -1, &gs.stmt, nullptr);

            for (const auto& s : session.samples) {
                sqlite3_reset(gs.stmt);
                sqlite3_clear_bindings(gs.stmt);

                bind_int64(gs.stmt, 1, session_id);
                bind_text(gs.stmt, 2, fmtOximetryTimestamp(s.timestamp));
                bind_int(gs.stmt, 3, static_cast<int>(s.spo2));
                bind_int(gs.stmt, 4, static_cast<int>(s.heart_rate));
                bind_int(gs.stmt, 5, static_cast<int>(s.motion));
                bind_int(gs.stmt, 6, static_cast<int>(s.vibration));
                bind_int(gs.stmt, 7, s.valid() ? 1 : 0);

                if (sqlite3_step(gs.stmt) != SQLITE_DONE) {
                    std::cerr << "SQLite: oximetry sample insert error: "
                              << sqlite3_errmsg(db_) << std::endl;
                }
            }
        }

        // The ring's own file for this night has landed: it supersedes the
        // live stand-in the bridge polled into, so that one goes, on this
        // event and in this transaction. SDD-078: a Garmin night is not the
        // ring's file and leaves it.
        if (!isLiveOximetryFilename(session.filename) && oximetryOriginSupersedesLive(origin.source)) {
            const std::string night = oximetrySleepDay(session.start_time);
            const std::string live_of_night =
                "SELECT id FROM oximetry_sessions WHERE device_id = ? AND " +
                sql::isLiveOxiFilename("filename") + " AND " +
                sql::sleepDay("start_time", DbType::SQLITE) + " = date(?)";
            for (const std::string del : {
                     "DELETE FROM oximetry_samples WHERE oximetry_session_id IN (" +
                         live_of_night + ")",
                     "DELETE FROM oximetry_sessions WHERE id IN (" + live_of_night + ")"}) {
                StmtGuard gd;
                sqlite3_prepare_v2(db_, del.c_str(), -1, &gd.stmt, nullptr);
                bind_text(gd.stmt, 1, device_id);
                bind_text(gd.stmt, 2, night);
                if (sqlite3_step(gd.stmt) != SQLITE_DONE) {
                    std::cerr << "SQLite: superseding the live oximetry session failed: "
                              << sqlite3_errmsg(db_) << std::endl;
                    exec("ROLLBACK");
                    return false;
                }
            }
        }

        exec("COMMIT");
        std::cout << "SQLite: Oximetry session saved (" << session.filename
                  << ", " << session.samples.size() << " samples)" << std::endl;
        return true;

    } catch (const std::exception& e) {
        exec("ROLLBACK");
        std::cerr << "SQLite: Failed to save oximetry session: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// oximetrySessionExists
// ---------------------------------------------------------------------------

bool SQLiteDatabase::oximetrySessionExists(const std::string& device_id,
                                            const std::string& filename) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const char* sql = R"(
        SELECT EXISTS(
            SELECT 1 FROM oximetry_sessions
            WHERE device_id = ? AND filename = ?
        )
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, filename);

    bool exists = false;
    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        exists = sqlite3_column_int(g.stmt, 0) != 0;
    }

    return exists;
}

bool SQLiteDatabase::saveLiveOximetrySample(const std::string& device_id,
                                              std::chrono::system_clock::time_point wall_clock,
                                              int spo2, int hr, int motion) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    try {
        // Get or create a "live" session for today. Stamped with the caller's
        // ring wall clock (rendered like every other ring timestamp), not
        // datetime('now'), so all three engines store the same reading.
        const std::string live_filename = liveOximetryFilename(wall_clock);
        const std::string ts = fmtOximetryTimestamp(wall_clock);

        // Check if session exists
        StmtGuard g1;
        sqlite3_prepare_v2(db_,
            "SELECT id FROM oximetry_sessions WHERE device_id = ? AND filename = ?",
            -1, &g1.stmt, nullptr);
        bind_text(g1.stmt, 1, device_id);
        bind_text(g1.stmt, 2, live_filename);

        int64_t session_id = 0;
        if (sqlite3_step(g1.stmt) == SQLITE_ROW) {
            session_id = sqlite3_column_int64(g1.stmt, 0);
        } else {
            // Create session for today, opened at this sample.
            StmtGuard g2;
            sqlite3_prepare_v2(db_, R"(
                INSERT INTO oximetry_sessions
                    (device_id, filename, start_time, end_time, duration_seconds,
                     sample_interval, valid_samples, total_samples)
                VALUES (?, ?, ?, ?, 0, 0, 0, 0)
            )", -1, &g2.stmt, nullptr);
            bind_text(g2.stmt, 1, device_id);
            bind_text(g2.stmt, 2, live_filename);
            bind_text(g2.stmt, 3, ts);
            bind_text(g2.stmt, 4, ts);
            if (sqlite3_step(g2.stmt) != SQLITE_DONE) return false;
            session_id = sqlite3_last_insert_rowid(db_);
        }

        // Insert sample
        StmtGuard gs;
        sqlite3_prepare_v2(db_, R"(
            INSERT INTO oximetry_samples
                (oximetry_session_id, timestamp, spo2, heart_rate,
                 motion, vibration, valid, source)
            VALUES (?, ?, ?, ?, ?, 0, 1, 'live')
        )", -1, &gs.stmt, nullptr);
        bind_int64(gs.stmt, 1, session_id);
        bind_text(gs.stmt, 2, ts);
        bind_int(gs.stmt, 3, spo2);
        bind_int(gs.stmt, 4, hr);
        bind_int(gs.stmt, 5, motion);

        if (sqlite3_step(gs.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: live sample insert error: " << sqlite3_errmsg(db_) << std::endl;
            return false;
        }

        // Update session end_time and counts
        StmtGuard gu;
        sqlite3_prepare_v2(db_, R"(
            UPDATE oximetry_sessions SET
                end_time = ?,
                duration_seconds = CAST(ROUND((julianday(?) - julianday(start_time)) * 86400) AS INTEGER),
                total_samples = (SELECT COUNT(*) FROM oximetry_samples WHERE oximetry_session_id = ?),
                valid_samples = (SELECT COUNT(*) FROM oximetry_samples WHERE oximetry_session_id = ? AND valid = 1)
            WHERE id = ?
        )", -1, &gu.stmt, nullptr);
        bind_text(gu.stmt, 1, ts);
        bind_text(gu.stmt, 2, ts);
        bind_int64(gu.stmt, 3, session_id);
        bind_int64(gu.stmt, 4, session_id);
        bind_int64(gu.stmt, 5, session_id);
        sqlite3_step(gu.stmt);

        return true;

    } catch (const std::exception& e) {
        std::cerr << "SQLite: saveLiveOximetrySample error: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// Oximetry read paths. Mirrors DatabaseService (PostgreSQL) so MQTT sensors,
// PDF reports and the daily aggregation behave identically on every backend.
// The duration_seconds > 60 floor drops the stub sessions the ring writes when
// it is picked up and put down again.
// ---------------------------------------------------------------------------

IDatabase::OxiSummary SQLiteDatabase::getOximetrySummary(
    const std::string& device_id, const std::string& date,
    const std::string& next_day) {

    OxiSummary s;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return s;

    // Filed under the date it started on, which is the next one after midnight;
    // sleepDay then keeps the night's own, not the following evening's.
    const std::string sql = R"(
        SELECT avg_spo2, min_spo2, spo2_baseline, odi_3pct,
               time_below_90, time_below_88, avg_hr, min_hr, max_hr,
               valid_samples, duration_seconds, desat_count,
               CASE WHEN COALESCE(source, '') = 'apple_watch' THEN 1 ELSE 0 END AS spot
        FROM oximetry_sessions
        WHERE device_id = ?
          AND (cpap_session_date = ? OR cpap_session_date = ?)
          AND )" + sql::sleepDay("start_time", DbType::SQLITE) + " = " + sql::castDate(4, DbType::SQLITE) + R"(
          AND duration_seconds > 60
        ORDER BY spot ASC, duration_seconds DESC
        LIMIT 1
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, date);
    bind_text(g.stmt, 3, next_day);
    bind_text(g.stmt, 4, sql::nightOfFolder(date));

    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        s.found            = true;
        s.avg_spo2         = col_double(g.stmt, 0);
        s.min_spo2         = col_double(g.stmt, 1);
        s.spo2_baseline    = col_double(g.stmt, 2);
        s.odi_3pct         = col_double(g.stmt, 3);
        s.time_below_90    = col_double(g.stmt, 4);
        s.time_below_88    = col_double(g.stmt, 5);
        s.avg_hr           = col_double(g.stmt, 6);
        s.min_hr           = col_int(g.stmt, 7);
        s.max_hr           = col_int(g.stmt, 8);
        s.valid_samples    = col_int(g.stmt, 9);
        s.duration_seconds = col_int(g.stmt, 10);
        s.desat_count      = col_int(g.stmt, 11);
        s.spot_readings    = col_int(g.stmt, 12) == 1;   // SDD-098
    }

    return s;
}

IDatabase::OxiRangeSummary SQLiteDatabase::getOximetryRangeSummary(
    const std::string& device_id, const std::string& start,
    const std::string& end) {

    OxiRangeSummary s;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return s;

    const char* sql = R"(
        SELECT COUNT(*)              AS nights,
               ROUND(AVG(avg_spo2), 1)      AS avg_spo2,
               MIN(min_spo2)                AS min_spo2,
               ROUND(AVG(odi_3pct), 1)      AS avg_odi,
               ROUND(AVG(time_below_90), 1) AS avg_below_90,
               ROUND(AVG(avg_hr), 0)        AS avg_hr
        FROM oximetry_sessions
        WHERE device_id = ?
          AND cpap_session_date >= ? AND cpap_session_date <= ?
          AND duration_seconds > 60
          AND COALESCE(source, '') <> 'apple_watch'
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, start);
    bind_text(g.stmt, 3, end);

    if (sqlite3_step(g.stmt) == SQLITE_ROW) {
        s.nights = col_int(g.stmt, 0);
        // COUNT(*) is always a row, so nights==0 means "no data", not "no result".
        if (s.nights > 0) {
            s.found        = true;
            s.avg_spo2     = col_double(g.stmt, 1);
            s.min_spo2     = col_double(g.stmt, 2);
            s.avg_odi      = col_double(g.stmt, 3);
            s.avg_below_90 = col_double(g.stmt, 4);
            s.avg_hr       = col_double(g.stmt, 5);
        }
    }

    return s;
}

std::vector<IDatabase::OxiNightlyPoint> SQLiteDatabase::getOximetryNightlySpo2(
    const std::string& device_id, const std::string& start, const std::string& end) {

    std::vector<OxiNightlyPoint> pts;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return pts;

    // SDD-047: one point per night, and the night is every recording of it. The
    // longest recording used to stand for the night, so a night recorded in
    // two parts charted only one. The mean is weighted by each recording's
    // duration and the low is the night's lowest. The same on every engine.
    const char* sql = R"(
        SELECT cpap_session_date,
               SUM(avg_spo2 * duration_seconds) / SUM(duration_seconds) AS avg_spo2,
               MIN(min_spo2) AS min_spo2
        FROM oximetry_sessions
        WHERE device_id = ?
          AND cpap_session_date >= ? AND cpap_session_date <= ?
          AND avg_spo2 IS NOT NULL AND duration_seconds > 60
          AND COALESCE(source, '') <> 'apple_watch'
        GROUP BY cpap_session_date
        ORDER BY cpap_session_date ASC
    )";

    StmtGuard g;
    sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr);
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, start);
    bind_text(g.stmt, 3, end);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        OxiNightlyPoint p;
        p.date     = col_text(g.stmt, 0);
        p.avg_spo2 = col_is_null(g.stmt, 1) ? 0 : col_double(g.stmt, 1);
        p.min_spo2 = col_is_null(g.stmt, 2) ? 0 : col_double(g.stmt, 2);
        pts.push_back(p);
    }

    return pts;
}

// ---------------------------------------------------------------------------
// SDD-004: equipment profiles + supplies
//
// Conventions (shared by all three backends, see IDatabase.h):
//   replace_after_days == -1  <-> SQL NULL ("use the type default")
//   client_uuid == ""         <-> SQL NULL
//   started_using_at == ""    <-> SQL NULL; started_epoch is derived on read
// SQLite stores booleans as INTEGER 0/1 and timestamps as TEXT.
// ---------------------------------------------------------------------------

namespace {

// "YYYY-MM-DD", "YYYY-MM-DD HH:MM:SS" or "YYYY-MM-DDTHH:MM:SS[Z|±hh:mm]".
// Returns unix seconds (UTC), or 0 when unset/unparseable.
long long iso_to_epoch(const std::string& iso) {
    if (iso.size() < 10) return 0;

    std::tm tm{};
    tm.tm_year = std::atoi(iso.substr(0, 4).c_str()) - 1900;
    tm.tm_mon  = std::atoi(iso.substr(5, 2).c_str()) - 1;
    tm.tm_mday = std::atoi(iso.substr(8, 2).c_str());
    if (iso.size() >= 19) {
        tm.tm_hour = std::atoi(iso.substr(11, 2).c_str());
        tm.tm_min  = std::atoi(iso.substr(14, 2).c_str());
        tm.tm_sec  = std::atoi(iso.substr(17, 2).c_str());
    }
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31) return 0;

    time_t t = timegm_utc(&tm);
    return t < 0 ? 0 : static_cast<long long>(t);
}

// created_at/updated_at cross the contract as ISO-8601 UTC with a trailing Z
// ("YYYY-MM-DDTHH:MM:SSZ"), identically on every backend: the sync layer does
// last-write-wins by comparing these strings, so the shape must not drift.
// SQLite stores datetime('now') as "YYYY-MM-DD HH:MM:SS" (already UTC).
std::string to_iso_z(const std::string& ts) {
    if (ts.size() < 19) return ts;
    std::string out = ts.substr(0, 19);
    out[10] = 'T';
    out += 'Z';
    return out;
}

// started_using_at is user-supplied and may arrive date-only ("2024-03-01"),
// space-separated, or already ISO-Z. Postgres re-renders it as full ISO-Z on read,
// so normalise here too and the column round-trips identically on every backend.
// "" stays "" (unset).
std::string normalize_started(const std::string& ts) {
    if (ts.empty()) return ts;
    if (ts.size() == 10) return ts + "T00:00:00Z";   // date-only
    return to_iso_z(ts);
}

// "" binds as NULL (client_uuid, started_using_at)
void bind_text_or_null(sqlite3_stmt* s, int i, const std::string& v) {
    if (v.empty()) sqlite3_bind_null(s, i);
    else           bind_text(s, i, v);
}

// -1 binds as NULL (replace_after_days, default_replace_after_days)
void bind_days_or_null(sqlite3_stmt* s, int i, int days) {
    if (days < 0) sqlite3_bind_null(s, i);
    else          bind_int(s, i, days);
}

constexpr const char* kTypeCols =
    "id, type_key, label, category, default_replace_after_days, is_system, active";

constexpr const char* kProfileCols =
    "id, client_uuid, name, active, deleted, created_at, updated_at";

constexpr const char* kItemCols =
    "id, profile_id, client_uuid, type_key, category, brand, model, variant, "
    "started_using_at, replace_after_days, notes, active, deleted, created_at, updated_at";

} // namespace

IDatabase::EquipmentType SQLiteDatabase::parseEquipmentTypeRow(sqlite3_stmt* s) {
    EquipmentType t;
    t.id                         = col_int(s, 0);
    t.type_key                   = col_text(s, 1);
    t.label                      = col_text(s, 2);
    t.category                   = col_text(s, 3);
    t.default_replace_after_days = col_is_null(s, 4) ? -1 : sqlite3_column_int(s, 4);
    t.is_system                  = col_int(s, 5) != 0;
    t.active                     = col_int(s, 6) != 0;
    return t;
}

IDatabase::EquipmentProfile SQLiteDatabase::parseEquipmentProfileRow(sqlite3_stmt* s) {
    EquipmentProfile p;
    p.id          = col_int(s, 0);
    p.client_uuid = col_text(s, 1);
    p.name        = col_text(s, 2);
    p.active      = col_int(s, 3) != 0;
    p.deleted     = col_int(s, 4) != 0;
    p.created_at  = to_iso_z(col_text(s, 5));
    p.updated_at  = to_iso_z(col_text(s, 6));
    return p;
}

IDatabase::EquipmentItem SQLiteDatabase::parseEquipmentItemRow(sqlite3_stmt* s) {
    EquipmentItem it;
    it.id                 = col_int(s, 0);
    it.profile_id         = col_int(s, 1);
    it.client_uuid        = col_text(s, 2);
    it.type_key           = col_text(s, 3);
    it.category           = col_text(s, 4);
    it.brand              = col_text(s, 5);
    it.model              = col_text(s, 6);
    it.variant            = col_text(s, 7);
    // Normalise on read so the same stored instant reads back identically on every
    // backend. Postgres re-renders this column as ISO-Z; without this, writing
    // "2024-03-01" would read back "2024-03-01" here but "2024-03-01T00:00:00Z"
    // there, and any client comparing the raw strings across backends would see a
    // spurious difference. started_epoch already agreed; this makes the text agree.
    it.started_using_at   = normalize_started(col_text(s, 8));
    it.started_epoch      = iso_to_epoch(it.started_using_at);
    it.replace_after_days = col_is_null(s, 9) ? -1 : sqlite3_column_int(s, 9);
    it.notes              = col_text(s, 10);
    it.active             = col_int(s, 11) != 0;
    it.deleted            = col_int(s, 12) != 0;
    it.created_at         = to_iso_z(col_text(s, 13));
    it.updated_at         = to_iso_z(col_text(s, 14));
    return it;
}

// -- Types --------------------------------------------------------------------

std::vector<IDatabase::EquipmentType> SQLiteDatabase::listEquipmentTypes() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentType> out;
    if (!db_) return out;

    const std::string sql = std::string("SELECT ") + kTypeCols +
        " FROM cpap_equipment_types WHERE active = 1 "
        " ORDER BY is_system DESC, id";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: listEquipmentTypes error: " << sqlite3_errmsg(db_) << std::endl;
        return out;
    }
    while (sqlite3_step(g.stmt) == SQLITE_ROW) out.push_back(parseEquipmentTypeRow(g.stmt));
    return out;
}

std::optional<IDatabase::EquipmentType>
SQLiteDatabase::resolveEquipmentType(const std::string& type_key) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    // Deliberately NOT filtered on active: an item may still reference a type
    // the user has since retired, and SupplyStatus needs its default interval.
    const std::string sql = std::string("SELECT ") + kTypeCols +
        " FROM cpap_equipment_types WHERE type_key = ?";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: resolveEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return std::nullopt;
    }
    bind_text(g.stmt, 1, type_key);

    if (sqlite3_step(g.stmt) == SQLITE_ROW) return parseEquipmentTypeRow(g.stmt);
    return std::nullopt;
}

int SQLiteDatabase::addEquipmentType(const EquipmentType& t) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;

    const char* sql = R"(
        INSERT INTO cpap_equipment_types
            (type_key, label, category, default_replace_after_days, is_system, active)
        VALUES (?, ?, ?, ?, ?, ?)
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: addEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    bind_text(g.stmt, 1, t.type_key);
    bind_text(g.stmt, 2, t.label);
    bind_text(g.stmt, 3, t.category);
    bind_days_or_null(g.stmt, 4, t.default_replace_after_days);
    bind_int(g.stmt, 5, t.is_system ? 1 : 0);
    bind_int(g.stmt, 6, t.active ? 1 : 0);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        // Duplicate type_key lands here (UNIQUE constraint)
        std::cerr << "SQLite: addEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    return static_cast<int>(sqlite3_last_insert_rowid(db_));
}

bool SQLiteDatabase::updateEquipmentType(int id, const EquipmentType& t) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    // is_system is never reassigned by an update. On a seeded row type_key and
    // category are pinned too: renaming the 'machine' type would orphan every
    // item referencing it. Label/interval/active stay editable.
    const char* sql = R"(
        UPDATE cpap_equipment_types SET
            type_key = CASE WHEN is_system = 1 THEN type_key ELSE ? END,
            label    = ?,
            category = CASE WHEN is_system = 1 THEN category ELSE ? END,
            default_replace_after_days = ?, active = ?,
            updated_at = datetime('now')
        WHERE id = ?
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: updateEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bind_text(g.stmt, 1, t.type_key);
    bind_text(g.stmt, 2, t.label);
    bind_text(g.stmt, 3, t.category);
    bind_days_or_null(g.stmt, 4, t.default_replace_after_days);
    bind_int(g.stmt, 5, t.active ? 1 : 0);
    bind_int(g.stmt, 6, id);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: updateEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SQLiteDatabase::deleteEquipmentType(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    // Soft delete, and never a seeded system row.
    const char* sql = R"(
        UPDATE cpap_equipment_types
           SET active = 0, updated_at = datetime('now')
         WHERE id = ? AND is_system = 0
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: deleteEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bind_int(g.stmt, 1, id);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: deleteEquipmentType error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

// -- Profiles -----------------------------------------------------------------

std::vector<IDatabase::EquipmentProfile>
SQLiteDatabase::listEquipmentProfiles(bool include_deleted) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentProfile> out;
    if (!db_) return out;

    const std::string sql = std::string("SELECT ") + kProfileCols +
        " FROM cpap_equipment_profiles WHERE (deleted = 0 OR ? = 1) ORDER BY id";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: listEquipmentProfiles error: " << sqlite3_errmsg(db_) << std::endl;
        return out;
    }
    bind_int(g.stmt, 1, include_deleted ? 1 : 0);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) out.push_back(parseEquipmentProfileRow(g.stmt));
    return out;
}

std::optional<IDatabase::EquipmentProfile> SQLiteDatabase::getEquipmentProfile(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    const std::string sql = std::string("SELECT ") + kProfileCols +
        // get-by-id is the controller's existence check: a tombstone reads as absent.
        " FROM cpap_equipment_profiles WHERE id = ? AND deleted = 0";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: getEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
        return std::nullopt;
    }
    bind_int(g.stmt, 1, id);

    if (sqlite3_step(g.stmt) == SQLITE_ROW) return parseEquipmentProfileRow(g.stmt);
    return std::nullopt;
}

int SQLiteDatabase::upsertEquipmentProfile(const EquipmentProfile& p,
                                           const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;

    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);

    if (p.id > 0) {
        const char* sql = R"(
            UPDATE cpap_equipment_profiles SET
                client_uuid = ?, name = ?, active = ?, deleted = ?,
                updated_at = COALESCE(NULLIF(?, ''), datetime('now'))
            WHERE id = ?
        )";

        StmtGuard g;
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
            std::cerr << "SQLite: upsertEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
            return -1;
        }
        bind_text_or_null(g.stmt, 1, p.client_uuid);
        bind_text(g.stmt, 2, p.name);
        bind_int(g.stmt, 3, p.active ? 1 : 0);
        bind_int(g.stmt, 4, p.deleted ? 1 : 0);
        bind_text(g.stmt, 5, ts);
        bind_int(g.stmt, 6, p.id);

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: upsertEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
            return -1;
        }
        return sqlite3_changes(db_) > 0 ? p.id : -1;
    }

    const char* sql = R"(
        INSERT INTO cpap_equipment_profiles
            (client_uuid, name, active, deleted, updated_at)
        VALUES (?, ?, ?, ?, COALESCE(NULLIF(?, ''), datetime('now')))
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: upsertEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    bind_text_or_null(g.stmt, 1, p.client_uuid);
    bind_text(g.stmt, 2, p.name);
    bind_int(g.stmt, 3, p.active ? 1 : 0);
    bind_int(g.stmt, 4, p.deleted ? 1 : 0);
    bind_text(g.stmt, 5, ts);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: upsertEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    return static_cast<int>(sqlite3_last_insert_rowid(db_));
}

bool SQLiteDatabase::tombstoneEquipmentProfile(int id,
                                              const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);

    // Soft cascade: the FK cascade only fires on a hard DELETE, so the items of a
    // tombstoned profile are tombstoned explicitly. Clearing active as well frees
    // the one-live-machine slot for the profile.
    const char* sql_profile = R"(
        UPDATE cpap_equipment_profiles
           SET deleted = 1, active = 0,
               updated_at = COALESCE(NULLIF(?, ''), datetime('now'))
         WHERE id = ? AND deleted = 0
    )";
    const char* sql_items = R"(
        UPDATE cpap_equipment_items
           SET deleted = 1, active = 0,
               updated_at = COALESCE(NULLIF(?, ''), datetime('now'))
         WHERE profile_id = ? AND deleted = 0
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql_profile, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: tombstoneEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bind_text(g.stmt, 1, ts);
    bind_int(g.stmt, 2, id);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: tombstoneEquipmentProfile error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    if (sqlite3_changes(db_) == 0) return false;

    StmtGuard gi;
    if (sqlite3_prepare_v2(db_, sql_items, -1, &gi.stmt, nullptr) == SQLITE_OK) {
        bind_text(gi.stmt, 1, ts);
        bind_int(gi.stmt, 2, id);
        if (sqlite3_step(gi.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: tombstoneEquipmentProfile items error: "
                      << sqlite3_errmsg(db_) << std::endl;
        }
    }
    return true;
}

int SQLiteDatabase::ensureDefaultEquipmentProfile() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;

    StmtGuard g;
    if (sqlite3_prepare_v2(db_,
            "SELECT id FROM cpap_equipment_profiles WHERE deleted = 0 "
            "ORDER BY active DESC, id LIMIT 1",
            -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: ensureDefaultEquipmentProfile error: "
                  << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    if (sqlite3_step(g.stmt) == SQLITE_ROW) return sqlite3_column_int(g.stmt, 0);

    EquipmentProfile p;
    p.name = "My CPAP";
    int id = upsertEquipmentProfile(p, "");
    if (id > 0) {
        std::cout << "SQLite: Created default equipment profile 'My CPAP' (id "
                  << id << ")" << std::endl;
    }
    return id;
}

// -- Items --------------------------------------------------------------------

std::vector<IDatabase::EquipmentItem> SQLiteDatabase::listEquipmentItems(bool include_history) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentItem> out;
    if (!db_) return out;

    // Tombstones stay hidden either way; include_history adds retired rows.
    const std::string sql = std::string("SELECT ") + kItemCols +
        " FROM cpap_equipment_items"
        " WHERE deleted = 0 AND (active = 1 OR ? = 1)"
        " ORDER BY CASE WHEN category = 'machine' THEN 0 ELSE 1 END, id";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: listEquipmentItems error: " << sqlite3_errmsg(db_) << std::endl;
        return out;
    }
    bind_int(g.stmt, 1, include_history ? 1 : 0);

    while (sqlite3_step(g.stmt) == SQLITE_ROW) out.push_back(parseEquipmentItemRow(g.stmt));
    return out;
}

std::optional<IDatabase::EquipmentItem> SQLiteDatabase::getEquipmentItem(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    const std::string sql = std::string("SELECT ") + kItemCols +
        // get-by-id is the controller's existence check: a tombstone reads as absent.
        " FROM cpap_equipment_items WHERE id = ? AND deleted = 0";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: getEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
        return std::nullopt;
    }
    bind_int(g.stmt, 1, id);

    if (sqlite3_step(g.stmt) == SQLITE_ROW) return parseEquipmentItemRow(g.stmt);
    return std::nullopt;
}

bool SQLiteDatabase::profileHasMachine(int profile_id, int exclude_item_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const char* sql = R"(
        SELECT EXISTS(
            SELECT 1 FROM cpap_equipment_items
             WHERE profile_id = ? AND category = 'machine'
               AND active = 1 AND deleted = 0
               AND id <> ?
        )
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: profileHasMachine error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bind_int(g.stmt, 1, profile_id);
    bind_int(g.stmt, 2, exclude_item_id);

    bool has = false;
    if (sqlite3_step(g.stmt) == SQLITE_ROW) has = sqlite3_column_int(g.stmt, 0) != 0;
    return has;
}

int SQLiteDatabase::upsertEquipmentItem(const EquipmentItem& item,
                                        const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;

    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);

    // HARD RULE: category is never stored empty. A caller that omits it gets the
    // category of its type from the catalog, falling back to 'accessory' for an
    // unknown type_key — otherwise category = '' would never match 'machine' and
    // the one-machine-per-profile rule would silently not apply.
    std::string category = item.category;
    if (category.empty()) {
        auto type = resolveEquipmentType(item.type_key);  // recursive mutex: re-entrant
        category = (type && !type->category.empty()) ? type->category : "accessory";
    }

    // The partial unique index idx_eq_one_machine_per_profile is the DB-level
    // backstop for the one-live-machine rule; a violating write fails here.
    if (item.id > 0) {
        const char* sql = R"(
            UPDATE cpap_equipment_items SET
                profile_id = ?, client_uuid = ?, type_key = ?, category = ?,
                brand = ?, model = ?, variant = ?, started_using_at = ?,
                replace_after_days = ?, notes = ?, active = ?, deleted = ?,
                updated_at = COALESCE(NULLIF(?, ''), datetime('now'))
            WHERE id = ?
        )";

        StmtGuard g;
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
            std::cerr << "SQLite: upsertEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
            return -1;
        }
        bind_int(g.stmt, 1, item.profile_id);
        bind_text_or_null(g.stmt, 2, item.client_uuid);
        bind_text(g.stmt, 3, item.type_key);
        bind_text(g.stmt, 4, category);
        bind_text(g.stmt, 5, item.brand);
        bind_text(g.stmt, 6, item.model);
        bind_text(g.stmt, 7, item.variant);
        bind_text_or_null(g.stmt, 8, item.started_using_at);
        bind_days_or_null(g.stmt, 9, item.replace_after_days);
        bind_text(g.stmt, 10, item.notes);
        bind_int(g.stmt, 11, item.active ? 1 : 0);
        bind_int(g.stmt, 12, item.deleted ? 1 : 0);
        bind_text(g.stmt, 13, ts);
        bind_int(g.stmt, 14, item.id);

        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: upsertEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
            return -1;
        }
        return sqlite3_changes(db_) > 0 ? item.id : -1;
    }

    const char* sql = R"(
        INSERT INTO cpap_equipment_items
            (profile_id, client_uuid, type_key, category, brand, model, variant,
             started_using_at, replace_after_days, notes, active, deleted, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?,
                COALESCE(NULLIF(?, ''), datetime('now')))
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: upsertEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    bind_int(g.stmt, 1, item.profile_id);
    bind_text_or_null(g.stmt, 2, item.client_uuid);
    bind_text(g.stmt, 3, item.type_key);
    bind_text(g.stmt, 4, category);
    bind_text(g.stmt, 5, item.brand);
    bind_text(g.stmt, 6, item.model);
    bind_text(g.stmt, 7, item.variant);
    bind_text_or_null(g.stmt, 8, item.started_using_at);
    bind_days_or_null(g.stmt, 9, item.replace_after_days);
    bind_text(g.stmt, 10, item.notes);
    bind_int(g.stmt, 11, item.active ? 1 : 0);
    bind_int(g.stmt, 12, item.deleted ? 1 : 0);
    bind_text(g.stmt, 13, ts);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: upsertEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
        return -1;
    }
    return static_cast<int>(sqlite3_last_insert_rowid(db_));
}

bool SQLiteDatabase::tombstoneEquipmentItem(int id,
                                           const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);

    const char* sql = R"(
        UPDATE cpap_equipment_items
           SET deleted = 1, active = 0,
               updated_at = COALESCE(NULLIF(?, ''), datetime('now'))
         WHERE id = ? AND deleted = 0
    )";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) {
        std::cerr << "SQLite: tombstoneEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    bind_text(g.stmt, 1, ts);
    bind_int(g.stmt, 2, id);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: tombstoneEquipmentItem error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

// ---------------------------------------------------------------------------
// SDD-007: cleaning schedules
//
// Storage only. The due state is never persisted; callers hand these rows to
// computeCleaningStatus, which keeps state and storage from disagreeing the way
// a cached column eventually would.
// ---------------------------------------------------------------------------

namespace {
constexpr const char* kCleaningTaskCols =
    "id, profile_id, item_id, client_uuid, task_key, label, interval_days, "
    "time_minutes, start_date, enabled, last_done_at, deleted, created_at, updated_at";
}  // namespace

IDatabase::CleaningTask SQLiteDatabase::parseCleaningTaskRow(sqlite3_stmt* s) {
    CleaningTask t;
    t.id            = col_int(s, 0);
    t.profile_id    = col_int(s, 1);
    t.item_id       = col_is_null(s, 2) ? 0 : sqlite3_column_int(s, 2);
    t.client_uuid   = col_text(s, 3);
    t.task_key      = col_text(s, 4);
    t.label         = col_text(s, 5);
    t.interval_days = col_int(s, 6);
    t.time_minutes  = col_int(s, 7);
    t.start_date    = col_text(s, 8);
    t.enabled       = col_int(s, 9) != 0;
    t.last_done_at  = col_is_null(s, 10) ? "" : col_text(s, 10);
    t.deleted       = col_int(s, 11) != 0;
    t.created_at    = col_text(s, 12);
    t.updated_at    = col_text(s, 13);
    // Epochs are derived here so every backend hands the pure function the same
    // shape and the conversion lives at exactly one boundary per engine.
    t.start_date_epoch = iso_to_epoch(t.start_date);
    t.last_done_epoch  = t.last_done_at.empty() ? 0 : iso_to_epoch(t.last_done_at);
    return t;
}

std::vector<IDatabase::CleaningTaskType> SQLiteDatabase::listCleaningTaskTypes() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CleaningTaskType> out;
    if (!db_) return out;

    const char* sql =
        "SELECT id, task_key, label, applies_to_type_key, default_interval_days, "
        "is_system, active FROM cleaning_task_types WHERE active = 1 ORDER BY id";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        CleaningTaskType t;
        t.id                    = col_int(g.stmt, 0);
        t.task_key              = col_text(g.stmt, 1);
        t.label                 = col_text(g.stmt, 2);
        t.applies_to_type_key   = col_is_null(g.stmt, 3) ? "" : col_text(g.stmt, 3);
        t.default_interval_days = col_int(g.stmt, 4);
        t.is_system             = col_int(g.stmt, 5) != 0;
        t.active                = col_int(g.stmt, 6) != 0;
        out.push_back(t);
    }
    return out;
}

std::vector<IDatabase::CleaningTask> SQLiteDatabase::listCleaningTasks(int profile_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CleaningTask> out;
    if (!db_) return out;

    // profile_id 0 means "every profile"; tombstones never surface.
    std::string sql = std::string("SELECT ") + kCleaningTaskCols +
                      " FROM cleaning_tasks WHERE deleted = 0";
    if (profile_id > 0) sql += " AND profile_id = ?";
    sql += " ORDER BY id";

    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    if (profile_id > 0) bind_int(g.stmt, 1, profile_id);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) out.push_back(parseCleaningTaskRow(g.stmt));
    return out;
}

std::optional<IDatabase::CleaningTask> SQLiteDatabase::getCleaningTask(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    std::string sql = std::string("SELECT ") + kCleaningTaskCols +
                      " FROM cleaning_tasks WHERE id = ?";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    bind_int(g.stmt, 1, id);
    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;
    return parseCleaningTaskRow(g.stmt);
}

int SQLiteDatabase::upsertCleaningTask(const CleaningTask& t,
                                       const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;

    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);

    if (t.id > 0) {
        const char* sql = R"(
            UPDATE cleaning_tasks
               SET profile_id = ?, item_id = ?, client_uuid = ?, task_key = ?,
                   label = ?, interval_days = ?, time_minutes = ?, start_date = ?,
                   enabled = ?,
                   updated_at = COALESCE(NULLIF(?, ''), datetime('now','localtime'))
             WHERE id = ? AND deleted = 0
        )";
        StmtGuard g;
        if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return -1;
        bind_int(g.stmt, 1, t.profile_id);
        if (t.item_id > 0) bind_int(g.stmt, 2, t.item_id); else bind_null(g.stmt, 2);
        bind_text_or_null(g.stmt, 3, t.client_uuid);
        bind_text(g.stmt, 4, t.task_key);
        bind_text(g.stmt, 5, t.label);
        bind_int(g.stmt, 6, t.interval_days);
        bind_int(g.stmt, 7, t.time_minutes);
        bind_text(g.stmt, 8, t.start_date);
        bind_int(g.stmt, 9, t.enabled ? 1 : 0);
        bind_text(g.stmt, 10, ts);
        bind_int(g.stmt, 11, t.id);
        if (sqlite3_step(g.stmt) != SQLITE_DONE) {
            std::cerr << "SQLite: upsertCleaningTask update error: "
                      << sqlite3_errmsg(db_) << std::endl;
            return -1;
        }
        return sqlite3_changes(db_) > 0 ? t.id : -1;
    }

    const char* sql = R"(
        INSERT INTO cleaning_tasks
            (profile_id, item_id, client_uuid, task_key, label, interval_days,
             time_minutes, start_date, enabled, created_at, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?,
                COALESCE(NULLIF(?, ''), datetime('now','localtime')),
                COALESCE(NULLIF(?, ''), datetime('now','localtime')))
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return -1;
    bind_int(g.stmt, 1, t.profile_id);
    if (t.item_id > 0) bind_int(g.stmt, 2, t.item_id); else bind_null(g.stmt, 2);
    bind_text_or_null(g.stmt, 3, t.client_uuid);
    bind_text(g.stmt, 4, t.task_key);
    bind_text(g.stmt, 5, t.label);
    bind_int(g.stmt, 6, t.interval_days);
    bind_int(g.stmt, 7, t.time_minutes);
    bind_text(g.stmt, 8, t.start_date);
    bind_int(g.stmt, 9, t.enabled ? 1 : 0);
    bind_text(g.stmt, 10, ts);
    bind_text(g.stmt, 11, ts);

    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        // A duplicate (profile_id, task_key) lands here, which is exactly what
        // makes /suggest idempotent: the second call fails the unique index
        // rather than creating a second copy of the same task.
        return -1;
    }
    return static_cast<int>(sqlite3_last_insert_rowid(db_));
}

bool SQLiteDatabase::tombstoneCleaningTask(int id,
                                           const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const std::string ts = sanitizeUpdatedAtOverride(updated_at_override);
    const char* sql = R"(
        UPDATE cleaning_tasks
           SET deleted = 1, enabled = 0,
               updated_at = COALESCE(NULLIF(?, ''), datetime('now','localtime'))
         WHERE id = ? AND deleted = 0
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    bind_text(g.stmt, 1, ts);
    bind_int(g.stmt, 2, id);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) return false;
    return sqlite3_changes(db_) > 0;
}

bool SQLiteDatabase::markCleaningTaskDone(int id, const std::string& done_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;

    const std::string ts = sanitizeUpdatedAtOverride(done_at_override);
    const char* sql = R"(
        UPDATE cleaning_tasks
           SET last_done_at = COALESCE(NULLIF(?, ''), datetime('now','localtime')),
               updated_at   = COALESCE(NULLIF(?, ''), datetime('now','localtime'))
         WHERE id = ? AND deleted = 0
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    bind_text(g.stmt, 1, ts);
    bind_text(g.stmt, 2, ts);
    bind_int(g.stmt, 3, id);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) return false;
    return sqlite3_changes(db_) > 0;
}

// ---------------------------------------------------------------------------
// Sync folder ledger (SDD-008)
// ---------------------------------------------------------------------------

namespace {
constexpr const char* kSyncFolderCols =
    "date_folder, files_listed, complete, stable, last_total_size, "
    "last_file_count, str_due, str_day, sidecars_due, resync_size, resync_count";

FolderLedger parseSyncFolderRow(sqlite3_stmt* s) {
    FolderLedger f;
    f.date_folder     = col_text(s, 0);
    f.files_listed    = col_int(s, 1) != 0;
    f.complete        = col_int(s, 2) != 0;
    f.stable          = col_int(s, 3) != 0;
    f.last_total_size = sqlite3_column_int64(s, 4);
    f.last_file_count = col_int(s, 5);
    f.str_due         = col_int(s, 6) != 0;
    f.str_day         = col_is_null(s, 7) ? "" : col_text(s, 7);
    f.sidecars_due    = col_int(s, 8) != 0;
    f.resync_size     = sqlite3_column_int64(s, 9);
    f.resync_count    = col_int(s, 10);
    return f;
}
} // namespace

std::vector<FolderLedger> SQLiteDatabase::listSyncFolders() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FolderLedger> out;
    if (!db_) return out;

    const std::string sql = std::string("SELECT ") + kSyncFolderCols +
                            " FROM cpap_sync_folders ORDER BY date_folder";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(g.stmt) == SQLITE_ROW) out.push_back(parseSyncFolderRow(g.stmt));
    return out;
}

std::optional<FolderLedger> SQLiteDatabase::getSyncFolder(const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;

    const std::string sql = std::string("SELECT ") + kSyncFolderCols +
                            " FROM cpap_sync_folders WHERE date_folder = ?";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK)
        return std::nullopt;
    bind_text(g.stmt, 1, date_folder);
    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;
    return parseSyncFolderRow(g.stmt);
}

bool SQLiteDatabase::upsertSyncFolder(const FolderLedger& f) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || f.date_folder.empty()) return false;

    // Upsert on the natural key: a re-scan of the same night updates in place
    // rather than accumulating rows.
    const char* sql = R"(
        INSERT INTO cpap_sync_folders
            (date_folder, files_listed, complete, stable, last_total_size,
             last_file_count, str_due, str_day, sidecars_due, resync_size,
             resync_count, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now','localtime'))
        ON CONFLICT(date_folder) DO UPDATE SET
            files_listed    = excluded.files_listed,
            complete        = excluded.complete,
            stable          = excluded.stable,
            last_total_size = excluded.last_total_size,
            last_file_count = excluded.last_file_count,
            str_due         = excluded.str_due,
            str_day         = excluded.str_day,
            sidecars_due    = excluded.sidecars_due,
            resync_size     = excluded.resync_size,
            resync_count    = excluded.resync_count,
            updated_at      = datetime('now','localtime')
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    bind_text(g.stmt, 1, f.date_folder);
    bind_int(g.stmt, 2, f.files_listed ? 1 : 0);
    bind_int(g.stmt, 3, f.complete ? 1 : 0);
    bind_int(g.stmt, 4, f.stable ? 1 : 0);
    sqlite3_bind_int64(g.stmt, 5, f.last_total_size);
    bind_int(g.stmt, 6, f.last_file_count);
    bind_int(g.stmt, 7, f.str_due ? 1 : 0);
    bind_text_or_null(g.stmt, 8, f.str_day);
    bind_int(g.stmt, 9, f.sidecars_due ? 1 : 0);
    sqlite3_bind_int64(g.stmt, 10, f.resync_size);
    bind_int(g.stmt, 11, f.resync_count);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: upsertSyncFolder error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return true;
}

// ── platform SDD-059 D5: what CpapDash has acknowledged ──────────────────────

namespace {
constexpr const char* kCpapDashSentCols =
    "root, path, machine, acked_to, acked_md5, updated_at, source";

IDatabase::CpapDashSent parseCpapDashSentRow(sqlite3_stmt* s) {
    IDatabase::CpapDashSent r;
    r.root       = col_text(s, 0);
    r.path       = col_text(s, 1);
    r.machine    = col_text(s, 2);
    r.acked_to   = sqlite3_column_int64(s, 3);
    r.acked_md5  = col_text(s, 4);
    r.updated_at = col_text(s, 5);
    r.source     = col_text(s, 6);   // SDD-079 D3: NULL reads ""
    return r;
}
} // namespace

std::optional<IDatabase::CpapDashSent> SQLiteDatabase::getCpapDashSent(const std::string& root,
                                                                       const std::string& path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    const std::string sql = std::string("SELECT ") + kCpapDashSentCols +
                            " FROM cpapdash_sent WHERE root = ? AND path = ?";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) return std::nullopt;
    bind_text(g.stmt, 1, root);
    bind_text(g.stmt, 2, path);
    if (sqlite3_step(g.stmt) != SQLITE_ROW) return std::nullopt;
    return parseCpapDashSentRow(g.stmt);
}

std::vector<IDatabase::CpapDashSent> SQLiteDatabase::listCpapDashSent(const std::string& root) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CpapDashSent> out;
    if (!db_) return out;
    const std::string sql = std::string("SELECT ") + kCpapDashSentCols + " FROM cpapdash_sent" +
                            (root.empty() ? "" : " WHERE root = ?") + " ORDER BY root, path";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) return out;
    if (!root.empty()) bind_text(g.stmt, 1, root);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) out.push_back(parseCpapDashSentRow(g.stmt));
    return out;
}

bool SQLiteDatabase::upsertCpapDashSent(const CpapDashSent& row) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || row.root.empty() || row.path.empty()) return false;
    const char* sql = R"(
        INSERT INTO cpapdash_sent (root, path, machine, acked_to, acked_md5, updated_at, source)
        VALUES (?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(root, path) DO UPDATE SET
            machine    = excluded.machine,
            acked_to   = excluded.acked_to,
            acked_md5  = excluded.acked_md5,
            updated_at = excluded.updated_at,
            source     = excluded.source
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    bind_text(g.stmt, 1, row.root);
    bind_text(g.stmt, 2, row.path);
    bind_text(g.stmt, 3, row.machine);
    sqlite3_bind_int64(g.stmt, 4, row.acked_to);
    bind_text(g.stmt, 5, row.acked_md5);
    bind_text(g.stmt, 6, row.updated_at);
    // SDD-079 D3: "" is NULL, a row that never said its source.
    if (row.source.empty()) sqlite3_bind_null(g.stmt, 7);
    else bind_text(g.stmt, 7, row.source);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: upsertCpapDashSent error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return true;
}

bool SQLiteDatabase::clearCpapDashSent(const std::string& root) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return false;
    const std::string sql =
        std::string("DELETE FROM cpapdash_sent") + (root.empty() ? "" : " WHERE root = ?");
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    if (!root.empty()) bind_text(g.stmt, 1, root);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: clearCpapDashSent error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return true;
}

// ── SDD-086 D4: prisma run cursors ──────────────────────────────────────────

std::vector<IDatabase::PrismaCursor> SQLiteDatabase::prismaCursors(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<PrismaCursor> out;
    if (!db_) return out;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_,
                           "SELECT run, file, night, session_start, position, done, file_size, file_mtime_ns,"
                           " closed FROM cpap_prisma_cursors WHERE device_id = ? ORDER BY run, file",
                           -1, &g.stmt, nullptr) != SQLITE_OK)
        return out;
    bind_text(g.stmt, 1, device_id);
    while (sqlite3_step(g.stmt) == SQLITE_ROW) {
        PrismaCursor c;
        c.run           = col_text(g.stmt, 0);
        c.file          = col_text(g.stmt, 1);
        c.night         = col_text(g.stmt, 2);
        c.session_start = col_text(g.stmt, 3);
        c.position      = sqlite3_column_int64(g.stmt, 4);
        c.done          = sqlite3_column_int64(g.stmt, 5);
        c.file_size     = sqlite3_column_int64(g.stmt, 6);
        c.file_mtime_ns = sqlite3_column_int64(g.stmt, 7);
        c.closed        = sqlite3_column_int(g.stmt, 8) != 0;
        out.push_back(std::move(c));
    }
    return out;
}

bool SQLiteDatabase::upsertPrismaCursor(const std::string& device_id, const PrismaCursor& c) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || device_id.empty() || c.run.empty() || c.file.empty()) return false;
    const char* sql = R"(
        INSERT INTO cpap_prisma_cursors
            (device_id, run, file, night, session_start, position, done, file_size, file_mtime_ns,
             closed, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now','localtime'))
        ON CONFLICT(device_id, run, file) DO UPDATE SET
            night         = excluded.night,
            session_start = excluded.session_start,
            position      = excluded.position,
            done          = excluded.done,
            file_size     = excluded.file_size,
            file_mtime_ns = excluded.file_mtime_ns,
            closed        = excluded.closed,
            updated_at    = excluded.updated_at
    )";
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, sql, -1, &g.stmt, nullptr) != SQLITE_OK) return false;
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, c.run);
    bind_text(g.stmt, 3, c.file);
    bind_text(g.stmt, 4, c.night);
    bind_text(g.stmt, 5, c.session_start);
    sqlite3_bind_int64(g.stmt, 6, c.position);
    sqlite3_bind_int64(g.stmt, 7, c.done);
    sqlite3_bind_int64(g.stmt, 8, c.file_size);
    sqlite3_bind_int64(g.stmt, 9, c.file_mtime_ns);
    sqlite3_bind_int(g.stmt, 10, c.closed ? 1 : 0);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) {
        std::cerr << "SQLite: upsertPrismaCursor error: " << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    return true;
}

int SQLiteDatabase::deletePrismaCursors(const std::string& device_id, const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return -1;
    StmtGuard g;
    if (sqlite3_prepare_v2(db_, "DELETE FROM cpap_prisma_cursors WHERE device_id = ? AND night = ?", -1,
                           &g.stmt, nullptr) != SQLITE_OK)
        return -1;
    bind_text(g.stmt, 1, device_id);
    bind_text(g.stmt, 2, night);
    if (sqlite3_step(g.stmt) != SQLITE_DONE) return -1;
    return sqlite3_changes(db_);
}

// ── SDD-092: a stored night tells the web UI ────────────────────────────────
// Each write the UI shows sends one `night` frame once it is committed. Inside
// replaceNight() the night's own transaction is open, so the steps stay quiet
// and replaceNight sends the frame after its commit.

bool SQLiteDatabase::saveSession(const CPAPSession& session) {
    const bool ok = saveSessionImpl(session);
    if (ok && !night_txn_) liveChanged("night", {{"device_id", session.device_id}});
    return ok;
}

bool SQLiteDatabase::markSessionCompleted(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
    const bool ok = markSessionCompletedImpl(device_id, session_start);
    if (ok && !night_txn_) liveChanged("night", {{"device_id", device_id}});
    return ok;
}

bool SQLiteDatabase::markSessionCompletedAt(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start,
    const std::chrono::system_clock::time_point& session_end) {
    const bool ok = markSessionCompletedAtImpl(device_id, session_start, session_end);
    if (ok && !night_txn_) liveChanged("night", {{"device_id", device_id}});
    return ok;
}

IDatabase::NightReplaceResult SQLiteDatabase::replaceNight(
    const std::string& device_id, const std::string& date_folder,
    const std::vector<NightSessionWrite>& sessions) {
    auto r = replaceNightImpl(device_id, date_folder, sessions);
    if (r.ok) liveChanged("night", {{"device_id", device_id}, {"date", date_folder}});
    return r;
}

IDatabase::RemoveNightResult SQLiteDatabase::removeNight(const std::string& device_id,
                                                         const std::string& night) {
    auto r = removeNightImpl(device_id, night);
    if (r.ok) liveChanged("night", {{"device_id", device_id}, {"date", night}});
    return r;
}

bool SQLiteDatabase::restoreNight(const std::string& device_id, const std::string& night) {
    const bool ok = restoreNightImpl(device_id, night);
    if (ok) liveChanged("night", {{"device_id", device_id}, {"date", night}});
    return ok;
}

bool SQLiteDatabase::saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) {
    const bool ok = saveSTRDailyRecordsImpl(records);
    if (ok && !records.empty())
        liveChanged("night", {{"device_id", records.front().device_id}});
    return ok;
}

bool SQLiteDatabase::saveOximetrySessionFrom(const std::string& device_id,
                                             const cpapdash::parser::OximetrySession& session,
                                             const OximetryOrigin& origin) {
    const bool ok = saveOximetrySessionFromImpl(device_id, session, origin);
    if (ok) liveChanged("oximetry", {{"device_id", device_id}});
    return ok;
}

} // namespace hms_cpap
