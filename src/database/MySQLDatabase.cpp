#ifdef WITH_MYSQL

#include "database/MySQLDatabase.h"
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
#include <cmath>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <stdexcept>

namespace hms_cpap {

// ---------------------------------------------------------------------------
// RAII wrapper for MYSQL_STMT
// ---------------------------------------------------------------------------
struct MysqlStmtGuard {
    MYSQL_STMT* stmt = nullptr;
    ~MysqlStmtGuard() { if (stmt) mysql_stmt_close(stmt); }
};

// ---------------------------------------------------------------------------
// RAII wrapper for MYSQL_RES (result metadata)
// ---------------------------------------------------------------------------
struct MysqlResGuard {
    MYSQL_RES* res = nullptr;
    ~MysqlResGuard() { if (res) mysql_free_result(res); }
};

// ---------------------------------------------------------------------------
// Bind-param builder helper
// ---------------------------------------------------------------------------

/// Holds ownership of buffers that MYSQL_BIND references point to.
/// Must outlive the mysql_stmt_execute() call.
struct ParamBinder {
    std::vector<MYSQL_BIND> binds;
    // Storage for string data, null indicators, lengths
    struct Slot {
        std::string str_val;
        long long   ll_val = 0;
        int         int_val = 0;
        double      dbl_val = 0.0;
        my_bool     is_null = 0;
        unsigned long length = 0;
    };
    std::vector<Slot> slots;

    explicit ParamBinder(size_t n) : binds(n), slots(n) {
        std::memset(binds.data(), 0, sizeof(MYSQL_BIND) * n);
    }

    void bindText(int idx, const std::string& v) {
        auto& s = slots[idx];
        s.str_val = v;
        s.length = static_cast<unsigned long>(s.str_val.size());
        s.is_null = 0;
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_STRING;
        b.buffer = const_cast<char*>(s.str_val.c_str());
        b.buffer_length = s.length;
        b.length = &s.length;
        b.is_null = &s.is_null;
    }

    void bindInt(int idx, int v) {
        auto& s = slots[idx];
        s.int_val = v;
        s.is_null = 0;
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_LONG;
        b.buffer = &s.int_val;
        b.is_null = &s.is_null;
    }

    void bindInt64(int idx, int64_t v) {
        auto& s = slots[idx];
        s.ll_val = static_cast<long long>(v);
        s.is_null = 0;
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_LONGLONG;
        b.buffer = &s.ll_val;
        b.is_null = &s.is_null;
    }

    void bindDouble(int idx, double v) {
        auto& s = slots[idx];
        s.dbl_val = v;
        s.is_null = 0;
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_DOUBLE;
        b.buffer = &s.dbl_val;
        b.is_null = &s.is_null;
    }

    void bindNull(int idx) {
        auto& s = slots[idx];
        s.is_null = 1;
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_NULL;
        b.is_null = &s.is_null;
    }

    void bindOptDouble(int idx, const std::optional<double>& v, double fallback = 0.0) {
        bindDouble(idx, v.value_or(fallback));
    }

    void bindOptInt(int idx, const std::optional<int>& v, int fallback = 0) {
        bindInt(idx, v.value_or(fallback));
    }

    /// SDD-004: "" is stored as SQL NULL (client_uuid, started_using_at)
    void bindTextOrNull(int idx, const std::string& v) {
        if (v.empty()) bindNull(idx);
        else           bindText(idx, v);
    }

    /// SDD-004: -1 is stored as SQL NULL (replace_after_days, default_replace_after_days)
    void bindDaysOrNull(int idx, int days) {
        if (days < 0) bindNull(idx);
        else          bindInt(idx, days);
    }

    MYSQL_BIND* data() { return binds.data(); }
};

// ---------------------------------------------------------------------------
// Multi-row INSERT
// ---------------------------------------------------------------------------

// Rows per multi-row INSERT. A night's rows used to go one statement each, one
// network round trip per row: a night's breaths, minutes and events took 24 s
// at a 2 ms round trip, and a night with an oximeter's SpO2 almost two
// minutes. 500 rows of the widest table (19 columns) stay far under the
// 65535 placeholders a statement may hold.
constexpr std::size_t kRowsPerInsert = 500;

/// [n] rows as multi-row prepared INSERTs of kRowsPerInsert: [head]
/// "INSERT ... VALUES ", [cols] placeholders a row, [tail] the ON DUPLICATE KEY
/// clause (or ""). [bind](p, base, i) binds row i from parameter [base] on.
template <class Bind>
void insertInBatches(MYSQL* conn, const char* what, std::size_t n, int cols,
                     const std::string& head, const std::string& tail, Bind bind) {
    std::string tuple = "(";
    for (int c = 0; c < cols; ++c) tuple += c ? ", ?" : "?";
    tuple += ")";
    for (std::size_t from = 0; from < n; from += kRowsPerInsert) {
        const std::size_t rows = std::min(kRowsPerInsert, n - from);
        std::string sql = head;
        for (std::size_t r = 0; r < rows; ++r) {
            if (r) sql += ", ";
            sql += tuple;
        }
        sql += tail;

        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn);
        if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) {
            std::cerr << "MySQL: " << what << " prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
            return;
        }
        ParamBinder p(rows * static_cast<std::size_t>(cols));
        for (std::size_t r = 0; r < rows; ++r) bind(p, static_cast<int>(r) * cols, from + r);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: " << what << " error: " << mysql_stmt_error(g.stmt) << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// Result-row fetch helper
// ---------------------------------------------------------------------------

/// Manages MYSQL_BIND output buffers for fetching result rows.
struct ResultBinder {
    std::vector<MYSQL_BIND> binds;
    struct Col {
        double      dbl_val = 0.0;
        long long   ll_val = 0;
        int         int_val = 0;
        char        str_buf[256] = {};
        unsigned long length = 0;
        my_bool     is_null = 0;
        my_bool     error = 0;
    };
    std::vector<Col> cols;
    /// Backing storage for columns wider than Col::str_buf (see bindColStringN).
    std::vector<std::unique_ptr<char[]>> wide_bufs;

    explicit ResultBinder(size_t n) : binds(n), cols(n) {
        std::memset(binds.data(), 0, sizeof(MYSQL_BIND) * n);
    }

    void bindColDouble(int idx) {
        auto& c = cols[idx];
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_DOUBLE;
        b.buffer = &c.dbl_val;
        b.is_null = &c.is_null;
        b.error = &c.error;
    }

    void bindColInt(int idx) {
        auto& c = cols[idx];
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_LONG;
        b.buffer = &c.int_val;
        b.is_null = &c.is_null;
        b.error = &c.error;
    }

    void bindColInt64(int idx) {
        auto& c = cols[idx];
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_LONGLONG;
        b.buffer = &c.ll_val;
        b.is_null = &c.is_null;
        b.error = &c.error;
    }

    void bindColString(int idx, size_t max_len = 256) {
        auto& c = cols[idx];
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_STRING;
        b.buffer = c.str_buf;
        b.buffer_length = max_len > sizeof(c.str_buf) ? sizeof(c.str_buf) : max_len;
        b.length = &c.length;
        b.is_null = &c.is_null;
        b.error = &c.error;
    }

    /// Like bindColString but for columns that do not fit in Col::str_buf
    /// (e.g. free-text notes). Storage lives in wide_bufs and outlives the fetch.
    void bindColStringN(int idx, size_t max_len) {
        wide_bufs.emplace_back(new char[max_len]());
        auto& c = cols[idx];
        auto& b = binds[idx];
        b.buffer_type = MYSQL_TYPE_STRING;
        b.buffer = wide_bufs.back().get();
        b.buffer_length = static_cast<unsigned long>(max_len);
        b.length = &c.length;
        b.is_null = &c.is_null;
        b.error = &c.error;
    }

    double colDouble(int idx) const {
        return cols[idx].is_null ? 0.0 : cols[idx].dbl_val;
    }
    int colInt(int idx) const {
        return cols[idx].is_null ? 0 : cols[idx].int_val;
    }
    int64_t colInt64(int idx) const {
        return cols[idx].is_null ? 0 : static_cast<int64_t>(cols[idx].ll_val);
    }
    std::string colText(int idx) const {
        if (cols[idx].is_null) return "";
        // *length is the server-side length, which can exceed our buffer when the
        // value was truncated -- clamp so we never read past the binding.
        unsigned long len = cols[idx].length;
        if (len > binds[idx].buffer_length) len = binds[idx].buffer_length;
        return std::string(static_cast<const char*>(binds[idx].buffer), len);
    }
    bool colIsNull(int idx) const { return cols[idx].is_null != 0; }

    std::optional<double> colOptDouble(int idx) const {
        if (cols[idx].is_null) return std::nullopt;
        return cols[idx].dbl_val;
    }
    std::optional<int> colOptInt(int idx) const {
        if (cols[idx].is_null) return std::nullopt;
        return cols[idx].int_val;
    }

    MYSQL_BIND* data() { return binds.data(); }
};

/// Upper bound for a fetched checkpoint_files JSON object. A night tops out around
/// a few dozen filename/size pairs, so this leaves generous headroom while staying
/// a single allocation.
constexpr size_t kCheckpointJsonMax = 65536;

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

MySQLDatabase::MySQLDatabase(const std::string& host,
                             unsigned int port,
                             const std::string& user,
                             const std::string& password,
                             const std::string& database)
    : host_(host), port_(port), user_(user), password_(password), database_(database) {}

MySQLDatabase::~MySQLDatabase() {
    disconnect();
}

// ---------------------------------------------------------------------------
// Format timestamp
// ---------------------------------------------------------------------------

// SDD-074 D4: a CPAP time point is a label (the machine's wall clock counted
// as UTC), written back with gmtime and no host zone.
std::string MySQLDatabase::fmtTimestamp(const std::chrono::system_clock::time_point& tp) {
    return wall::text(tp);
}

// Renders an oximetry time_point back to the wall clock the ring displayed.
//
// gmtime, not localtime, and that is not a typo. Every timestamp column in this
// schema holds bare local wall clock with no zone attached, which each source
// reaches by a matched parse/render pair:
//
//   CPAP      EDF wall clock -> mktime (local) -> localtime  -> same wall clock
//   Oximetry  ring wall clock -> timegm (UTC)  -> gmtime     -> same wall clock
//
// The oximetry parsers (VLDParser, O2RingCsvParser) deliberately read the ring's
// printed time AS IF it were UTC, so gmtime is the only render that gives it back.
// Pairing their timegm parse with localtime silently shifted every oximetry
// timestamp by the host's UTC offset, putting the SpO2 charts hours away from the
// CPAP charts for the same night. cpap_session_date never had this problem because
// OximetrySession::date_str() already renders with gmtime.
std::string MySQLDatabase::fmtOximetryTimestamp(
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

bool MySQLDatabase::connect() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);

    if (conn_) return true;  // already open

    conn_ = mysql_init(nullptr);
    if (!conn_) {
        std::cerr << "MySQL: mysql_init() failed" << std::endl;
        return false;
    }

    // Enable auto-reconnect. Deprecated in MySQL 8.0 and removed in 8.4, where
    // merely setting it prints a warning on every connection; the client library
    // reconnects on its own there. MariaDB still needs and honours it.
#if defined(MARIADB_BASE_VERSION) || defined(MARIADB_VERSION_ID) || \
    (defined(MYSQL_VERSION_ID) && MYSQL_VERSION_ID < 80000)
    my_bool reconnect = 1;
    mysql_options(conn_, MYSQL_OPT_RECONNECT, &reconnect);
#endif

    // Set connection timeout
    unsigned int timeout = 10;
    mysql_options(conn_, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);

    if (!mysql_real_connect(conn_, host_.c_str(), user_.c_str(), password_.c_str(),
                            database_.c_str(), port_, nullptr, 0)) {
        std::cerr << "MySQL: Connection failed: " << mysql_error(conn_) << std::endl;
        mysql_close(conn_);
        conn_ = nullptr;
        health::model().databaseFailed();   // SDD-084
        return false;
    }

    // Use UTF-8
    mysql_set_character_set(conn_, "utf8mb4");

    // Pin the session to UTC. SDD-004 renders created_at/updated_at with a literal
    // trailing 'Z', and those columns default to NOW() — on a server running local
    // time that would stamp a local wall clock and label it UTC, so the same row
    // would compare differently against the SQLite/Postgres backends and corrupt
    // the sync layer's last-write-wins. Postgres converts explicitly and SQLite's
    // datetime('now') is UTC by definition; this makes MySQL agree.
    if (mysql_query(conn_, "SET time_zone = '+00:00'") != 0) {
        std::cerr << "MySQL: WARNING - could not set session time_zone to UTC: "
                  << mysql_error(conn_) << std::endl;
    }

    createSchema();

    std::cout << "MySQL: Connected to " << host_ << ":" << port_
              << "/" << database_ << std::endl;
    health::model().databaseAnswered();
    return true;
}

void MySQLDatabase::disconnect() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (conn_) {
        mysql_close(conn_);
        conn_ = nullptr;
        std::cout << "MySQL: Disconnected" << std::endl;
    }
}

bool MySQLDatabase::isConnected() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return conn_ != nullptr;
}

bool MySQLDatabase::exec(const std::string& sql) {
    if (mysql_query(conn_, sql.c_str()) != 0) {
        std::cerr << "MySQL exec error: " << mysql_error(conn_) << std::endl;
        return false;
    }
    // Consume any result set
    MYSQL_RES* res = mysql_store_result(conn_);
    if (res) mysql_free_result(res);
    return true;
}

void* MySQLDatabase::rawConnection() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return static_cast<void*>(conn_);
}

// ---------------------------------------------------------------------------
// Schema
// ---------------------------------------------------------------------------

void MySQLDatabase::createSchema() {
    // cpap_devices
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_devices (
            device_id       VARCHAR(255) PRIMARY KEY,
            device_name     VARCHAR(255),
            serial_number   VARCHAR(255),
            model_id        INT DEFAULT 0,
            version_id      INT DEFAULT 0,
            last_seen       DATETIME DEFAULT NOW(),
            created_at      DATETIME DEFAULT NOW()
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_sessions
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_sessions (
            id                INT AUTO_INCREMENT PRIMARY KEY,
            device_id         VARCHAR(255) NOT NULL,
            session_start     DATETIME NOT NULL,
            session_end       DATETIME,
            duration_seconds  INT DEFAULT 0,
            data_records      INT DEFAULT 0,
            brp_file_path     VARCHAR(512),
            eve_file_path     VARCHAR(512),
            sad_file_path     VARCHAR(512),
            pld_file_path     VARCHAR(512),
            csl_file_path     VARCHAR(512),
            checkpoint_files  JSON,
            force_completed   TINYINT DEFAULT 0,
            created_at        DATETIME DEFAULT NOW(),
            updated_at        DATETIME DEFAULT NOW() ON UPDATE NOW(),
            UNIQUE KEY uq_device_session (device_id, session_start)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_session_files (SDD-014): which files actually make up a session.
    // rel_path is indexed with a length prefix because a 512-char VARCHAR
    // exceeds InnoDB's key limit on utf8mb4.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_session_files (
            id          INT AUTO_INCREMENT PRIMARY KEY,
            session_id  INT NOT NULL,
            kind        VARCHAR(8) NOT NULL,
            rel_path    VARCHAR(512) NOT NULL,
            source      VARCHAR(16),
            UNIQUE KEY uq_session_file (session_id, rel_path(255)),
            KEY idx_session_files_session (session_id),
            KEY idx_session_files_path (rel_path(255))
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");
    backfillSessionFiles();

    // cpap_session_metrics
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_session_metrics (
            id                     INT AUTO_INCREMENT PRIMARY KEY,
            session_id             INT NOT NULL UNIQUE,
            total_events           INT DEFAULT 0,
            ahi                    DOUBLE DEFAULT 0,
            index_kind             VARCHAR(16) DEFAULT 'ahi',   -- SDD-024
            index_events           VARCHAR(16) DEFAULT 'machine',   -- SDD-058 D4
            obstructive_apneas     INT DEFAULT 0,
            central_apneas         INT DEFAULT 0,
            hypopneas              INT DEFAULT 0,
            reras                  INT DEFAULT 0,
            clear_airway_apneas    INT DEFAULT 0,
            unclassified_apneas    INT,                         -- SDD-047 D2
            avg_event_duration     DOUBLE,
            max_event_duration     DOUBLE,
            time_in_apnea_percent  DOUBLE,
            avg_spo2               DOUBLE,
            min_spo2               DOUBLE,
            avg_heart_rate         INT,
            max_heart_rate         INT,
            min_heart_rate         INT,
            avg_mask_pressure      DOUBLE,
            avg_epr_pressure       DOUBLE,
            avg_snore              DOUBLE,
            leak_p50               DOUBLE,
            leak_p95               DOUBLE,
            avg_leak_rate          DOUBLE,
            max_leak_rate          DOUBLE,
            avg_target_ventilation DOUBLE,
            therapy_mode           INT,
            spo2_drops             INT,
            odi                    DOUBLE,
            created_at             DATETIME DEFAULT NOW(),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_breathing_summary
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_breathing_summary (
            id              INT AUTO_INCREMENT PRIMARY KEY,
            session_id      INT NOT NULL,
            timestamp       DATETIME NOT NULL,
            avg_flow_rate   DOUBLE,
            max_flow_rate   DOUBLE,
            min_flow_rate   DOUBLE,
            avg_pressure    DOUBLE,
            max_pressure    DOUBLE,
            min_pressure    DOUBLE,
            UNIQUE KEY uq_session_ts (session_id, timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_events
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_events (
            id                INT AUTO_INCREMENT PRIMARY KEY,
            session_id        INT NOT NULL,
            event_type        VARCHAR(64),
            event_timestamp   DATETIME NOT NULL,
            duration_seconds  DOUBLE DEFAULT 0,
            details           TEXT,
            UNIQUE KEY uq_session_event_ts (session_id, event_timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // SDD-058 D4: the events computed from the flow, apart from the machine's.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_computed_events (
            id                INT AUTO_INCREMENT PRIMARY KEY,
            session_id        INT NOT NULL,
            event_type        VARCHAR(64),
            event_timestamp   DATETIME NOT NULL,
            duration_seconds  DOUBLE DEFAULT 0,
            details           TEXT,
            KEY idx_computed_events_session (session_id),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_breaths
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_breaths (
            id                INT AUTO_INCREMENT PRIMARY KEY,
            session_id        INT NOT NULL,
            onset             DATETIME NOT NULL,
            tidal_volume      DOUBLE,
            inspiratory_time  DOUBLE,
            expiratory_time   DOUBLE,
            flow_limitation   DOUBLE,
            UNIQUE KEY uq_session_onset (session_id, onset),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_vitals
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_vitals (
            id          INT AUTO_INCREMENT PRIMARY KEY,
            session_id  INT NOT NULL,
            timestamp   DATETIME NOT NULL,
            spo2        DOUBLE,
            heart_rate  INT,
            UNIQUE KEY uq_session_vital_ts (session_id, timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_calculated_metrics
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_calculated_metrics (
            id                   INT AUTO_INCREMENT PRIMARY KEY,
            session_id           INT NOT NULL,
            timestamp            DATETIME NOT NULL,
            respiratory_rate     DOUBLE,
            tidal_volume         DOUBLE,
            minute_ventilation   DOUBLE,
            inspiratory_time     DOUBLE,
            expiratory_time      DOUBLE,
            ie_ratio             DOUBLE,
            flow_limitation      DOUBLE,
            leak_rate            DOUBLE,
            flow_p95             DOUBLE,
            flow_p90             DOUBLE,
            pressure_p95         DOUBLE,
            pressure_p90         DOUBLE,
            mask_pressure        DOUBLE,
            epr_pressure         DOUBLE,
            snore_index          DOUBLE,
            target_ventilation   DOUBLE,
            therapy_pressure     DOUBLE,
            UNIQUE KEY uq_session_calc_ts (session_id, timestamp),
            FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_daily_summary (STR records)
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_daily_summary (
            id                INT AUTO_INCREMENT PRIMARY KEY,
            device_id         VARCHAR(255) NOT NULL,
            record_date       DATE NOT NULL,
            mask_pairs        JSON DEFAULT (JSON_ARRAY()),
            mask_events       INT DEFAULT 0,
            duration_minutes  DOUBLE DEFAULT 0,
            -- Hours of therapy ON THIS DAY, from either writer.
            patient_hours     DOUBLE DEFAULT 0,
            -- ResMed's lifetime PatientHours counter. STR-only, NULL otherwise.
            machine_hours     DOUBLE,
            ahi               DOUBLE,
            hi DOUBLE, ai DOUBLE, oai DOUBLE, cai DOUBLE, uai DOUBLE,
            index_kind        VARCHAR(16) DEFAULT 'ahi',   -- SDD-024
            rin               DOUBLE, csr DOUBLE,
            mask_press_50     DOUBLE, mask_press_95 DOUBLE, mask_press_max DOUBLE,
            therapy_press_50  DOUBLE, therapy_press_95 DOUBLE, therapy_press_max DOUBLE,
            leak_50           DOUBLE, leak_95 DOUBLE, leak_max DOUBLE,
            spo2_50           DOUBLE, spo2_95 DOUBLE,
            resp_rate_50      DOUBLE, tid_vol_50 DOUBLE, min_vent_50 DOUBLE,
            mode              INT, epr_level DOUBLE, pressure_setting DOUBLE,
            fault_device      INT DEFAULT 0,
            fault_alarm       INT DEFAULT 0,
            created_at        DATETIME DEFAULT NOW(),
            updated_at        DATETIME DEFAULT NOW() ON UPDATE NOW(),
            UNIQUE KEY uq_device_date (device_id, record_date)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // SDD-020: what ResMed's own servers say about the same nights. Kept apart
    // from cpap_daily_summary, which is what OUR parser read off the card;
    // joining them for display is the point, mixing them would destroy the
    // provenance that makes the comparison mean anything.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_myair_records (
            record_date      DATE PRIMARY KEY,
            total_usage_min  DOUBLE DEFAULT 0,
            sleep_score      INT DEFAULT 0,
            usage_score      INT DEFAULT 0,
            ahi_score        INT DEFAULT 0,
            mask_score       INT DEFAULT 0,
            leak_score       INT DEFAULT 0,
            ahi              DOUBLE DEFAULT 0,
            mask_pair_count  INT DEFAULT 0,
            leak_percentile  DOUBLE DEFAULT 0,
            -- 0 when ResMed returned an all-zero night: they have NO DATA for
            -- that date, which is not the same as a night with no therapy.
            has_data         INT DEFAULT 0,
            fetched_at       DATETIME DEFAULT NOW()
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_summaries (AI-generated)
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_summaries (
            id              INT AUTO_INCREMENT PRIMARY KEY,
            device_id       VARCHAR(255) NOT NULL,
            period          ENUM('daily', 'weekly', 'monthly') NOT NULL,
            range_start     DATE NOT NULL,
            range_end       DATE NOT NULL,
            nights_count    INT NOT NULL DEFAULT 1,
            avg_ahi         DOUBLE,
            avg_usage_hours DOUBLE,
            compliance_pct  DOUBLE,
            summary_text    TEXT NOT NULL,
            source          VARCHAR(16) NOT NULL DEFAULT 'llm',
            created_at      DATETIME NOT NULL DEFAULT NOW(),
            KEY idx_cpap_summaries_device_period (device_id, period, range_end)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // -- Oximetry (O2 Ring) ---------------------------------------------------
    // Mirrors SQLiteDatabase and scripts/schema_sqlite.sql. cpap_session_date is
    // the YYYYMMDD night the ring session belongs to, which is what every read
    // path filters on; it is deliberately not a DATE so it round-trips as the
    // same string on all three backends. filename is UNIQUE because upsert
    // identity is the source file, letting a re-upload replace rather than
    // duplicate a night.
    exec(R"(
        CREATE TABLE IF NOT EXISTS oximetry_sessions (
            id               INT AUTO_INCREMENT PRIMARY KEY,
            device_id        VARCHAR(255) NOT NULL,
            filename         VARCHAR(255) NOT NULL UNIQUE,
            start_time       DATETIME NOT NULL,
            end_time         DATETIME NOT NULL,
            duration_seconds INT,
            sample_interval  DOUBLE,
            avg_spo2         DOUBLE,
            min_spo2         DOUBLE,
            spo2_baseline    DOUBLE,
            time_below_90    DOUBLE,
            time_below_88    DOUBLE,
            odi_3pct         DOUBLE,
            desat_count      INT,
            avg_hr           DOUBLE,
            min_hr           INT,
            max_hr           INT,
            valid_samples    INT,
            total_samples    INT,
            cpap_session_date VARCHAR(8),
            source           VARCHAR(32),
            device_name      VARCHAR(255),
            created_at       DATETIME NOT NULL DEFAULT NOW(),
            -- Every oximetry read path filters on exactly this pair. Declared
            -- inline rather than as a separate CREATE INDEX so re-running the
            -- schema stays silent (MySQL has no CREATE INDEX IF NOT EXISTS).
            KEY idx_oximetry_device_date (device_id, cpap_session_date)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    exec(R"(
        CREATE TABLE IF NOT EXISTS oximetry_samples (
            id                  INT AUTO_INCREMENT PRIMARY KEY,
            oximetry_session_id INT,
            timestamp           DATETIME NOT NULL,
            spo2                INT,
            heart_rate          INT,
            motion              INT,
            vibration           INT,
            valid               TINYINT,
            source              VARCHAR(16) DEFAULT 'vld',
            KEY idx_oximetry_samples_session (oximetry_session_id),
            CONSTRAINT fk_oximetry_samples_session
                FOREIGN KEY (oximetry_session_id)
                REFERENCES oximetry_sessions(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // -- SDD-004: equipment profiles + supplies -------------------------------
    // Local-first mirror of the cloud model (hms-cpapdash-api SDD-035), minus
    // user_id: hms-cpap is single-household. A profile ("setup") owns exactly one
    // machine plus its accessories; supply wear is COMPUTED on read, never stored.
    // client_uuid exists only so optional cloud sync is idempotent; it is unused
    // offline. Keep this in lockstep with scripts/schema_mysql.sql.
    //
    // started_using_at is VARCHAR, not DATETIME, on purpose: it is an ISO-8601
    // string that must round-trip byte-for-byte with the SQLite/Postgres backends
    // and the phone app so all three compute identical due dates.

    // cpap_equipment_types -- catalog: seeded system defaults + user customs
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_equipment_types (
            id                          INT AUTO_INCREMENT PRIMARY KEY,
            type_key                    VARCHAR(64) NOT NULL,
            label                       VARCHAR(128) NOT NULL,
            category                    VARCHAR(32) NOT NULL,
            default_replace_after_days  INT,
            is_system                   TINYINT(1) DEFAULT 0,
            active                      TINYINT(1) DEFAULT 1,
            created_at                  DATETIME DEFAULT NOW(),
            updated_at                  DATETIME DEFAULT NOW() ON UPDATE NOW(),
            UNIQUE KEY uq_eq_type_key (type_key)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_equipment_profiles -- named setups.
    // MySQL UNIQUE allows repeated NULLs, so uq_eq_profile_uuid is exactly the
    // "UNIQUE WHERE client_uuid IS NOT NULL" the other backends express as a
    // partial index.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_equipment_profiles (
            id           INT AUTO_INCREMENT PRIMARY KEY,
            client_uuid  VARCHAR(64),
            name         VARCHAR(128) NOT NULL,
            active       TINYINT(1) DEFAULT 1,
            deleted      TINYINT(1) DEFAULT 0,
            created_at   DATETIME DEFAULT NOW(),
            updated_at   DATETIME DEFAULT NOW() ON UPDATE NOW(),
            UNIQUE KEY uq_eq_profile_uuid (client_uuid)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // cpap_equipment_items -- the gear; category is denormalized from the type.
    // HARD RULE "at most one live machine per profile" CANNOT be an index here:
    // MySQL has no partial/filtered indexes. profileHasMachine() is the guard.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_equipment_items (
            id                  INT AUTO_INCREMENT PRIMARY KEY,
            profile_id          INT NOT NULL,
            client_uuid         VARCHAR(64),
            type_key            VARCHAR(64) NOT NULL,
            category            VARCHAR(32) NOT NULL DEFAULT 'accessory',
            brand               VARCHAR(128) DEFAULT '',
            model               VARCHAR(128) DEFAULT '',
            variant             VARCHAR(128),
            started_using_at    VARCHAR(32),
            replace_after_days  INT,
            notes               VARCHAR(1000),
            active              TINYINT(1) DEFAULT 1,
            deleted             TINYINT(1) DEFAULT 0,
            created_at          DATETIME DEFAULT NOW(),
            updated_at          DATETIME DEFAULT NOW() ON UPDATE NOW(),
            UNIQUE KEY uq_eq_item_uuid (client_uuid),
            KEY idx_eq_item_profile (profile_id, active),
            FOREIGN KEY (profile_id) REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // Seed the six system types verbatim from the app's supply_defaults.dart, so
    // local, cloud and the phone app all compute the same due dates.
    // INSERT IGNORE + UNIQUE(type_key) makes this idempotent.
    exec(R"(
        INSERT IGNORE INTO cpap_equipment_types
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
            id                    INT AUTO_INCREMENT PRIMARY KEY,
            task_key              VARCHAR(32) NOT NULL UNIQUE,
            label                 VARCHAR(64) NOT NULL,
            applies_to_type_key   VARCHAR(32),
            default_interval_days INT NOT NULL,
            is_system             TINYINT(1) DEFAULT 0,
            active                TINYINT(1) DEFAULT 1,
            created_at            DATETIME DEFAULT NOW()
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    exec(R"(
        CREATE TABLE IF NOT EXISTS cleaning_tasks (
            id             INT AUTO_INCREMENT PRIMARY KEY,
            profile_id     INT NOT NULL,
            item_id        INT,
            client_uuid    VARCHAR(64),
            task_key       VARCHAR(32) NOT NULL,
            label          VARCHAR(64) NOT NULL,
            interval_days  INT NOT NULL,
            time_minutes   INT NOT NULL DEFAULT 510,
            start_date     VARCHAR(10) NOT NULL,
            enabled        TINYINT(1) DEFAULT 0,
            last_done_at   DATETIME,
            deleted        TINYINT(1) DEFAULT 0,
            created_at     DATETIME DEFAULT NOW(),
            updated_at     DATETIME DEFAULT NOW() ON UPDATE NOW(),
            UNIQUE KEY uq_cleaning_task_uuid (client_uuid),
            KEY idx_cleaning_tasks_profile (profile_id, deleted),
            CONSTRAINT fk_cleaning_tasks_profile
                FOREIGN KEY (profile_id) REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
            CONSTRAINT fk_cleaning_tasks_item
                FOREIGN KEY (item_id) REFERENCES cpap_equipment_items(id) ON DELETE SET NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // The seven presets from SDD-043, verbatim. INSERT IGNORE + UNIQUE(task_key)
    // makes this idempotent, matching the equipment seed.
    exec(R"(
        INSERT IGNORE INTO cleaning_task_types
            (task_key, label, applies_to_type_key, default_interval_days, is_system)
        VALUES
            ('mask_wipe',        'Wipe the mask cushion',         'mask',        1, 1),
            ('mask_wash',        'Wash the mask and cushion',     'mask',        7, 1),
            ('headgear_wash',    'Wash the headgear',             'headgear',    7, 1),
            ('tubing_wash',      'Wash the tubing',               'tubing',      7, 1),
            ('humidifier_empty', 'Empty and rinse the water tub', 'humidifier',  1, 1),
            ('humidifier_wash',  'Wash the water tub',            'humidifier',  7, 1),
            ('filter_check',     'Check the filter',              'filter',     30, 1)
    )");

    // SDD-008: one row per date folder on the card, recording whether the
    // night's FILES all arrived. Derived state about a transfer, not user data:
    // rebuildable from the card, never synced, safe to wipe. date_folder is the
    // natural key, so a re-scan updates in place instead of duplicating a night.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_sync_folders (
            date_folder     VARCHAR(8) PRIMARY KEY,
            files_listed    TINYINT(1) DEFAULT 0,
            complete        TINYINT(1) DEFAULT 0,
            stable          TINYINT(1) DEFAULT 0,
            last_total_size BIGINT NOT NULL DEFAULT -1,
            last_file_count INT NOT NULL DEFAULT -1,
            str_due         TINYINT(1) DEFAULT 0,
            str_day         VARCHAR(8),
            sidecars_due    TINYINT(1) DEFAULT 0,
            resync_size     BIGINT NOT NULL DEFAULT -1,
            resync_count    INT NOT NULL DEFAULT 0,
            updated_at      DATETIME DEFAULT NOW() ON UPDATE NOW(),
            KEY idx_sync_folders_debt (str_due, sidecars_due)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // platform SDD-059 D5: what CpapDash has acknowledged, per card file. A row
    // moves only on a file_ack with ok; a fresh connection resumes from it.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpapdash_sent (
            root        VARCHAR(255) NOT NULL,
            path        VARCHAR(255) NOT NULL,
            machine     VARCHAR(64)  NOT NULL,
            acked_to    BIGINT       NOT NULL,
            acked_md5   CHAR(32)     NOT NULL,
            updated_at  VARCHAR(32)  NOT NULL,
            PRIMARY KEY (root, path)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // SDD-029: nights an operator removed; every re-ingest path consults it.
    // night is YYYYMMDD (strDayForSessionStart). Reparse clears the row.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_removed_nights (
            device_id   VARCHAR(64) NOT NULL,
            night       CHAR(8) NOT NULL,
            removed_at  DATETIME DEFAULT NOW(),
            PRIMARY KEY (device_id, night)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // SDD-086 D4: where the read of a growing prisma run stopped, per run
    // file. removeNight drops a night's rows with it.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_prisma_cursors (
            device_id      VARCHAR(64)  NOT NULL,
            run            VARCHAR(128) NOT NULL,
            file           VARCHAR(16)  NOT NULL,
            night          CHAR(8)      NOT NULL,
            session_start  VARCHAR(19)  NOT NULL DEFAULT '',
            position       BIGINT       NOT NULL DEFAULT 0,
            done           BIGINT       NOT NULL DEFAULT 0,
            file_size      BIGINT       NOT NULL DEFAULT 0,
            file_mtime_ns  BIGINT       NOT NULL DEFAULT 0,
            closed         INT          NOT NULL DEFAULT 0,
            updated_at     DATETIME DEFAULT NOW(),
            PRIMARY KEY (device_id, run, file),
            KEY idx_prisma_cursors_night (device_id, night)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // Report jobs. ReportGeneratorService and BaseReportGenerator have always read
    // and written this table and nothing ever declared it, so every PDF request
    // died on a missing table in the database log and never in front of the user
    // who asked. Reported by todd3835 alongside issue #21.
    //
    // status is pending -> ready | error; completed_at is set on either end state.
    // The index is inline as KEY for the same reason as the tables above.
    exec(R"(
        CREATE TABLE IF NOT EXISTS cpap_reports (
            id            INT AUTO_INCREMENT PRIMARY KEY,
            device_id     VARCHAR(191) NOT NULL,
            range_start   DATE,
            range_end     DATE,
            nights_count  INT,
            filename      TEXT,
            filepath      TEXT,
            status        VARCHAR(16) NOT NULL DEFAULT 'pending',
            error_msg     TEXT,
            created_at    DATETIME DEFAULT CURRENT_TIMESTAMP,
            completed_at  DATETIME NULL,
            KEY idx_cpap_reports_device_created (device_id, created_at)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
    )");

    // Indexes are declared inline as KEY in the CREATE TABLE statements above.
    // MySQL has no CREATE INDEX IF NOT EXISTS, so issuing them separately raised
    // "Duplicate key name" on every single connect, three lines of noise per
    // connection with nothing wrong.
    //
    // The two former cpap_sessions indexes are gone rather than moved: they were
    // redundant against UNIQUE KEY uq_device_session (device_id, session_start),
    // which already serves device_id as its leftmost prefix and the exact pair.

    // CREATE TABLE IF NOT EXISTS only helps a fresh database. An install created
    // by an older build keeps its old table shape forever, so bring it forward.
    migrateSchema();

    std::cout << "MySQL: Schema created/verified" << std::endl;
}

bool MySQLDatabase::columnExists(const std::string& table, const std::string& column) {
    if (!conn_) return false;

    const char* sql =
        "SELECT COUNT(*) FROM information_schema.COLUMNS "
        "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = ? AND COLUMN_NAME = ?";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;

    ParamBinder p(2);
    p.bindText(0, table);
    p.bindText(1, column);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return false;

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    bool found = false;
    if (mysql_stmt_fetch(g.stmt) == 0) found = r.colInt(0) > 0;
    return found;
}

bool MySQLDatabase::tableExists(const std::string& table) {
    if (!conn_) return false;

    const char* sql =
        "SELECT COUNT(*) FROM information_schema.TABLES "
        "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = ?";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;

    ParamBinder p(1);
    p.bindText(0, table);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return false;

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    bool found = false;
    if (mysql_stmt_fetch(g.stmt) == 0) found = r.colInt(0) > 0;
    return found;
}

int MySQLDatabase::addColumnIfMissing(const std::string& table,
                                      const std::string& column,
                                      const std::string& definition) {
    // Checked rather than fired-and-ignored. MariaDB understands ADD COLUMN IF NOT
    // EXISTS but Oracle MySQL does not, and letting it fail on every connect is
    // what produced the "Duplicate key name" style log spam this backend just shed.
    if (!tableExists(table)) return 0;      // fresh CREATE TABLE will handle it
    if (columnExists(table, column)) return 0;

    if (!exec("ALTER TABLE " + table + " ADD COLUMN " + column + " " + definition)) {
        std::cerr << "MySQL: migration failed to add " << table << "." << column
                  << std::endl;
        return 0;
    }
    std::cout << "MySQL: migration added " << table << "." << column << std::endl;
    return 1;
}

void MySQLDatabase::migrateSchema() {
    // Mirrors the version-gated migrations DatabaseService runs for PostgreSQL and
    // the ALTER pass SQLiteDatabase runs, so all three engines converge on the same
    // shape. Every column the current CREATE TABLE statements declare is listed
    // here; adding a column above without adding it here leaves existing MySQL
    // installs broken, which is what tests/database/test_MySQLMigration.cpp guards.
    struct Missing { const char* table; const char* column; const char* ddl; };

    static const Missing kColumns[] = {
        // v2.0.0 — PLD / ASV metrics
        // SDD-024: is the `ahi` beside it an apnea-HYPOPNEA index, or apneas
        // only? DEFAULT 'ahi' so existing rows keep reading as ResMed.
        {"cpap_session_metrics", "index_kind",             "VARCHAR(16) DEFAULT 'ahi'"},
        {"cpap_daily_summary",   "index_kind",             "VARCHAR(16) DEFAULT 'ahi'"},
        // SDD-058 D4: which set of events the index was counted from.
        {"cpap_session_metrics", "index_events",           "VARCHAR(16) DEFAULT 'machine'"},
        {"cpap_session_metrics", "avg_mask_pressure",      "DOUBLE"},
        {"cpap_session_metrics", "avg_epr_pressure",       "DOUBLE"},
        {"cpap_session_metrics", "avg_snore",              "DOUBLE"},
        {"cpap_session_metrics", "avg_leak_rate",          "DOUBLE"},
        {"cpap_session_metrics", "max_leak_rate",          "DOUBLE"},
        {"cpap_session_metrics", "avg_target_ventilation", "DOUBLE"},
        {"cpap_session_metrics", "therapy_mode",           "INT"},
        {"cpap_calculated_metrics", "mask_pressure",       "DOUBLE"},
        {"cpap_calculated_metrics", "epr_pressure",        "DOUBLE"},
        {"cpap_calculated_metrics", "snore_index",         "DOUBLE"},
        {"cpap_calculated_metrics", "target_ventilation",  "DOUBLE"},
        {"cpap_calculated_metrics", "therapy_pressure",    "DOUBLE"},   // SDD-030

        // v2.2.0 — desaturation metrics. SDD-001: spo2_drops was in the
        // CREATE TABLE only, so a table older than it never gained the column.
        {"cpap_session_metrics", "spo2_drops",             "INT"},
        {"cpap_session_metrics", "odi",                    "DOUBLE"},

        // SDD-047 D2: the unclassified apnea, counted toward the AHI and never
        // stored before. No default: NULL is "not counted yet" (see below).
        {"cpap_session_metrics", "unclassified_apneas",    "INT"},

        // SDD-077 D1: where each session file came from. No default: NULL is
        // "not filled yet" (see below).
        {"cpap_session_files", "source",                   "VARCHAR(16)"},

        // SDD-079 D3: the source CpapDash was told for each file. No default:
        // NULL is a row from before 7.0.0, which gets one source note.
        {"cpapdash_sent", "source",                        "VARCHAR(16) NULL"},

        // Session bookkeeping the collector and SleepHQ export both read.
        {"cpap_sessions", "session_end",       "DATETIME"},
        {"cpap_sessions", "data_records",      "INT DEFAULT 0"},
        {"cpap_sessions", "brp_file_path",     "VARCHAR(512)"},
        {"cpap_sessions", "eve_file_path",     "VARCHAR(512)"},
        {"cpap_sessions", "sad_file_path",     "VARCHAR(512)"},
        {"cpap_sessions", "pld_file_path",     "VARCHAR(512)"},
        {"cpap_sessions", "csl_file_path",     "VARCHAR(512)"},
        {"cpap_sessions", "checkpoint_files",  "JSON"},
        {"cpap_sessions", "force_completed",   "TINYINT DEFAULT 0"},
        // SDD-074: the machine's offset each session was read with; NULL for
        // a session read before the column existed.
        {"cpap_sessions", "machine_offset_s",  "INT"},
        {"cpap_sessions", "created_at",        "DATETIME DEFAULT NOW()"},
        {"cpap_sessions", "updated_at",        "DATETIME DEFAULT NOW() ON UPDATE NOW()"},

        // Daily summary grew the STR-derived columns.
        {"cpap_daily_summary", "mask_pairs",       "JSON DEFAULT (JSON_ARRAY())"},
        {"cpap_daily_summary", "mask_events",      "INT DEFAULT 0"},
        {"cpap_daily_summary", "patient_hours",    "DOUBLE DEFAULT 0"},
        {"cpap_daily_summary", "machine_hours",    "DOUBLE"},
        {"cpap_daily_summary", "hi",               "DOUBLE"},
        {"cpap_daily_summary", "ai",               "DOUBLE"},
        {"cpap_daily_summary", "oai",              "DOUBLE"},
        {"cpap_daily_summary", "cai",              "DOUBLE"},
        {"cpap_daily_summary", "uai",              "DOUBLE"},
        {"cpap_daily_summary", "rin",              "DOUBLE"},
        {"cpap_daily_summary", "csr",              "DOUBLE"},
        {"cpap_daily_summary", "mode",             "INT"},
        {"cpap_daily_summary", "epr_level",        "DOUBLE"},
        {"cpap_daily_summary", "pressure_setting", "DOUBLE"},
        {"cpap_daily_summary", "fault_device",     "INT DEFAULT 0"},
        {"cpap_daily_summary", "fault_alarm",      "INT DEFAULT 0"},
        // SDD-026: the STR's own copy beside the shared, computed columns.
        {"cpap_daily_summary", "ahi_str",              "DOUBLE"},
        {"cpap_daily_summary", "hi_str",               "DOUBLE"},
        {"cpap_daily_summary", "ai_str",               "DOUBLE"},
        {"cpap_daily_summary", "oai_str",              "DOUBLE"},
        {"cpap_daily_summary", "cai_str",              "DOUBLE"},
        {"cpap_daily_summary", "uai_str",              "DOUBLE"},
        {"cpap_daily_summary", "rin_str",              "DOUBLE"},
        {"cpap_daily_summary", "duration_minutes_str", "DOUBLE"},
        {"cpap_daily_summary", "index_source",         "VARCHAR(16)"},
        // SDD-033 D1: the STR's copy of the percentiles our sessions also fill.
        {"cpap_daily_summary", "leak_50_str",          "DOUBLE"},
        {"cpap_daily_summary", "leak_95_str",          "DOUBLE"},
        {"cpap_daily_summary", "mask_press_50_str",    "DOUBLE"},
        {"cpap_daily_summary", "spo2_50_str",          "DOUBLE"},
        // Issue #56: the night's therapy pressure (PLD Press), not the mask's.
        {"cpap_daily_summary", "therapy_press_50",     "DOUBLE"},
        {"cpap_daily_summary", "therapy_press_95",     "DOUBLE"},
        {"cpap_daily_summary", "therapy_press_max",    "DOUBLE"},
        // SDD-085: a machine's own leak figure whose unit is not confirmed (a
        // prisma over Bluetooth), never in the L/min leak columns.
        {"cpap_daily_summary", "leak_raw_50",          "DOUBLE"},
        {"cpap_daily_summary", "leak_raw_95",          "DOUBLE"},
        {"cpap_daily_summary", "leak_raw_max",         "DOUBLE"},
        // SDD-082 B10: the STR's settings the clinician report reads.
        {"cpap_daily_summary", "family",               "INT DEFAULT 0"},
        {"cpap_daily_summary", "apap_min_pressure",    "DOUBLE"},
        {"cpap_daily_summary", "apap_max_pressure",    "DOUBLE"},
        {"cpap_daily_summary", "bl_min_epap",          "DOUBLE"},
        {"cpap_daily_summary", "bl_max_ipap",          "DOUBLE"},
        {"cpap_daily_summary", "bl_ps",                "DOUBLE"},
        {"cpap_daily_summary", "bl_ipap",              "DOUBLE"},
        {"cpap_daily_summary", "bl_epap",              "DOUBLE"},
        // SDD-082: the rule a compliance report was judged against (JSON text).
        {"cpap_reports", "rule", "TEXT"},

        // SDD-013: what wrote the summary ('llm' or 'local').
        {"cpap_summaries", "source", "VARCHAR(16) NOT NULL DEFAULT 'llm'"},
        // SDD-013 D-701-3: the fact block a local summary was written from.
        {"cpap_summaries", "facts", "TEXT"},

        // Oximetry metrics, added with the tables themselves.
        {"oximetry_sessions", "avg_spo2",      "DOUBLE"},
        {"oximetry_sessions", "min_spo2",      "DOUBLE"},
        {"oximetry_sessions", "spo2_baseline", "DOUBLE"},
        {"oximetry_sessions", "time_below_90", "DOUBLE"},
        {"oximetry_sessions", "time_below_88", "DOUBLE"},
        {"oximetry_sessions", "odi_3pct",      "DOUBLE"},
        {"oximetry_sessions", "desat_count",   "INT"},
        {"oximetry_sessions", "cpap_session_date", "VARCHAR(8)"},
        // SDD-078 D3: where each recording came from (backfilled below).
        {"oximetry_sessions", "source",        "VARCHAR(32)"},
        {"oximetry_sessions", "device_name",   "VARCHAR(255)"},
        {"oximetry_samples",  "spo2",          "INT"},
        {"oximetry_samples",  "motion",        "INT"},
        {"oximetry_samples",  "vibration",     "INT"},
        {"oximetry_samples",  "valid",         "TINYINT"},
        {"oximetry_samples",  "source",        "VARCHAR(16) DEFAULT 'vld'"},

        // SDD-007 cleaning schedules. New tables, so CREATE TABLE covers a fresh
        // install and addColumnIfMissing no-ops when the table is absent. Listed
        // anyway because the next column added here must not repeat the mistake
        // that made 4.6.3 necessary: an install that already has the table never
        // gains anything CREATE TABLE declares later.
        {"cleaning_task_types", "applies_to_type_key",   "VARCHAR(32)"},
        {"cleaning_task_types", "default_interval_days", "INT NOT NULL DEFAULT 7"},
        {"cleaning_task_types", "is_system",             "TINYINT(1) DEFAULT 0"},
        {"cleaning_task_types", "active",                "TINYINT(1) DEFAULT 1"},
        {"cleaning_tasks", "item_id",       "INT"},
        {"cleaning_tasks", "client_uuid",   "VARCHAR(64)"},
        {"cleaning_tasks", "label",         "VARCHAR(64) NOT NULL DEFAULT ''"},
        {"cleaning_tasks", "interval_days", "INT NOT NULL DEFAULT 7"},
        {"cleaning_tasks", "time_minutes",  "INT NOT NULL DEFAULT 510"},
        {"cleaning_tasks", "start_date",    "VARCHAR(10) NOT NULL DEFAULT ''"},
        {"cleaning_tasks", "enabled",       "TINYINT(1) DEFAULT 0"},
        {"cleaning_tasks", "last_done_at",  "DATETIME"},
        {"cleaning_tasks", "deleted",       "TINYINT(1) DEFAULT 0"},
        {"cleaning_tasks", "created_at",    "DATETIME DEFAULT NOW()"},
        {"cleaning_tasks", "updated_at",    "DATETIME DEFAULT NOW() ON UPDATE NOW()"},

        // SDD-008 sync folder ledger. Same rule as above: an install that
        // already has the table never gains anything CREATE TABLE declares
        // later, so every column is listed here from the start.
        {"cpap_sync_folders", "files_listed",    "TINYINT(1) DEFAULT 0"},
        {"cpap_sync_folders", "complete",        "TINYINT(1) DEFAULT 0"},
        {"cpap_sync_folders", "stable",          "TINYINT(1) DEFAULT 0"},
        {"cpap_sync_folders", "last_total_size", "BIGINT NOT NULL DEFAULT -1"},
        {"cpap_sync_folders", "last_file_count", "INT NOT NULL DEFAULT -1"},
        {"cpap_sync_folders", "str_due",         "TINYINT(1) DEFAULT 0"},
        {"cpap_sync_folders", "str_day",         "VARCHAR(8)"},
        {"cpap_sync_folders", "sidecars_due",    "TINYINT(1) DEFAULT 0"},
        {"cpap_sync_folders", "resync_size",     "BIGINT NOT NULL DEFAULT -1"},
        {"cpap_sync_folders", "resync_count",    "INT NOT NULL DEFAULT 0"},
        {"cpap_sync_folders", "updated_at",      "DATETIME DEFAULT NOW() ON UPDATE NOW()"},

        // SDD-004 equipment
        {"cpap_equipment_items", "variant",            "VARCHAR(128)"},
        {"cpap_equipment_items", "started_using_at",   "VARCHAR(32)"},
        {"cpap_equipment_items", "replace_after_days", "INT"},
        {"cpap_equipment_items", "notes",              "VARCHAR(1000)"},
    };

    int applied = 0;
    for (const auto& c : kColumns) {
        applied += addColumnIfMissing(c.table, c.column, c.ddl);
    }
    if (applied > 0) {
        std::cout << "MySQL: schema migration applied " << applied << " column(s)"
                  << std::endl;
    }

    // SDD-078 D3: a recording stored before it had a source reads as the
    // ring's, or as an upload where the upload page stored it.
    if (tableExists("oximetry_sessions")) exec(sql::oxiSourceBackfill());

    // SDD-047 D2: a metrics row that predates unclassified_apneas is counted
    // from its own stored events, once; every save after this writes the
    // parser's count. Idempotent: a counted row is never NULL again.
    exec("UPDATE cpap_session_metrics m"
         "   SET m.unclassified_apneas = (SELECT COUNT(*) FROM cpap_events e"
         "                                 WHERE e.session_id = m.session_id"
         "                                   AND e.event_type = 'Apnea')"
         " WHERE m.unclassified_apneas IS NULL");

    // SDD-077 D1: a file row that predates source is filled from its path,
    // once; that is the last time the path decides anything. Idempotent: a
    // filled row is never NULL again.
    exec("UPDATE cpap_session_files"
         "   SET source = CASE WHEN rel_path LIKE 'as11/%' THEN 'ble-as11'"
         "                     WHEN rel_path LIKE 'ds2/%'  THEN 'ble-ds2'"
         "                     ELSE 'card' END"
         " WHERE source IS NULL");

    // Split ResMed's lifetime PatientHours counter out of patient_hours, which
    // two writers had been filling with two different quantities. Runs after the
    // loop above, so machine_hours is guaranteed to exist by now.
    //
    // Guarded on patient_hours > 24, which no day's usage can reach, so it can
    // only touch a row the STR path wrote the counter into. That guard also
    // makes it idempotent, since after it runs those rows no longer match.
    if (mysql_query(conn_,
                    "UPDATE cpap_daily_summary"
                    "   SET machine_hours = patient_hours,"
                    "       patient_hours = duration_minutes / 60.0"
                    " WHERE patient_hours > 24") == 0) {
        const auto rows = mysql_affected_rows(conn_);
        if (rows > 0) {
            std::cout << "MySQL: repaired " << rows
                      << " daily row(s) holding the machine counter in patient_hours"
                      << std::endl;
        }
    }
}

// ---------------------------------------------------------------------------
// saveSession
// ---------------------------------------------------------------------------

bool MySQLDatabase::saveSessionImpl(const CPAPSession& session) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) { std::cerr << "MySQL: Not connected" << std::endl; return false; }

    // Inside replaceNight() the night's transaction is the one: a START
    // TRANSACTION here would commit it implicitly, and a ROLLBACK would end
    // it. A failure is returned and the night rolls back.
    const bool own_txn = !night_txn_;
    if (own_txn) exec("START TRANSACTION");

    try {
        upsertDevice(session);

        int64_t session_id = insertSession(session);
        std::cout << "MySQL: Session ID: " << session_id << std::endl;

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
        std::cout << "MySQL: Session saved successfully" << std::endl;
        return true;

    } catch (const std::exception& e) {
        if (own_txn) exec("ROLLBACK");
        std::cerr << "MySQL: Failed to save session: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// replaceNight: the delete and every save of the night, one transaction
// ---------------------------------------------------------------------------

IDatabase::NightReplaceResult MySQLDatabase::replaceNightImpl(
    const std::string& device_id, const std::string& date_folder,
    const std::vector<NightSessionWrite>& sessions) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_ || night_txn_) return {};

    if (!exec("START TRANSACTION")) return {};
    night_txn_ = true;
    NightReplaceResult r;
    try {
        r = writeNightSteps(*this, device_id, date_folder, sessions);
    } catch (const std::exception& e) {
        std::cerr << "MySQL: replaceNight " << date_folder << ": " << e.what() << std::endl;
        r = {};
    }
    night_txn_ = false;
    if (!r.ok || !exec("COMMIT")) {
        exec("ROLLBACK");
        std::cerr << "MySQL: night " << date_folder << " not replaced, kept as it was" << std::endl;
        return {};
    }
    return r;
}

// ---------------------------------------------------------------------------
// upsertDevice
// ---------------------------------------------------------------------------

void MySQLDatabase::upsertDevice(const CPAPSession& session) {
    const char* sql = R"(
        INSERT INTO cpap_devices (device_id, device_name, serial_number, model_id, version_id, last_seen)
        VALUES (?, ?, ?, ?, ?, NOW())
        ON DUPLICATE KEY UPDATE
            device_name   = VALUES(device_name),
            serial_number = VALUES(serial_number),
            model_id      = VALUES(model_id),
            version_id    = VALUES(version_id),
            last_seen     = NOW()
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
        std::cerr << "MySQL: upsertDevice prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
        return;
    }

    ParamBinder p(5);
    p.bindText(0, session.device_id);
    p.bindText(1, session.device_name);
    p.bindText(2, session.serial_number);
    p.bindInt(3, session.model_id.value_or(0));
    p.bindInt(4, session.version_id.value_or(0));

    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: upsertDevice error: " << mysql_stmt_error(g.stmt) << std::endl;
    }
}

// ---------------------------------------------------------------------------
// insertSession
// ---------------------------------------------------------------------------

int64_t MySQLDatabase::insertSession(const CPAPSession& session) {
    std::string start_str = fmtTimestamp(session.session_start.value());

    const char* sql = R"(
        INSERT INTO cpap_sessions
            (device_id, session_start, session_end, duration_seconds, data_records,
             brp_file_path, eve_file_path, sad_file_path, pld_file_path, csl_file_path,
             machine_offset_s)
        VALUES (?, ?, NULL, ?, ?, ?, ?, ?, ?, ?, ?)
        ON DUPLICATE KEY UPDATE
            machine_offset_s = VALUES(machine_offset_s),
            duration_seconds = VALUES(duration_seconds),
            data_records     = VALUES(data_records),
            brp_file_path    = VALUES(brp_file_path),
            eve_file_path    = VALUES(eve_file_path),
            sad_file_path    = VALUES(sad_file_path),
            pld_file_path    = VALUES(pld_file_path),
            csl_file_path    = VALUES(csl_file_path)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
        std::cerr << "MySQL: insertSession prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
        return 0;
    }

    ParamBinder p(10);
    p.bindText(0, session.device_id);
    p.bindText(1, start_str);
    p.bindInt(2, session.duration_seconds.value_or(0));
    p.bindInt(3, session.data_records);
    p.bindText(4, session.brp_file_path.value_or(""));
    p.bindText(5, session.eve_file_path.value_or(""));
    p.bindText(6, session.sad_file_path.value_or(""));
    p.bindText(7, session.pld_file_path.value_or(""));
    p.bindText(8, session.csl_file_path.value_or(""));
    p.bindInt64(9, machine_clocks::offsetAtWall(session.device_id,
                                                wall::seconds(session.session_start.value())));

    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: insertSession error: " << mysql_stmt_error(g.stmt) << std::endl;
        return 0;
    }

    // ON DUPLICATE KEY UPDATE: LAST_INSERT_ID() may not reflect actual row.
    // Look up by unique key.
    const char* lookup_sql = "SELECT id FROM cpap_sessions WHERE device_id = ? AND session_start = ?";
    MysqlStmtGuard g2;
    g2.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g2.stmt, lookup_sql, std::strlen(lookup_sql));

    ParamBinder p2(2);
    p2.bindText(0, session.device_id);
    p2.bindText(1, start_str);
    mysql_stmt_bind_param(g2.stmt, p2.data());
    mysql_stmt_execute(g2.stmt);

    ResultBinder r(1);
    r.bindColInt64(0);
    mysql_stmt_bind_result(g2.stmt, r.data());
    mysql_stmt_store_result(g2.stmt);

    int64_t id = 0;
    if (mysql_stmt_fetch(g2.stmt) == 0) {
        id = r.colInt64(0);
    }
    return id;
}

// ---------------------------------------------------------------------------
// insertBreathingSummaries
// ---------------------------------------------------------------------------

void MySQLDatabase::insertBreathingSummaries(int64_t session_id,
                                              const std::vector<BreathingSummary>& summaries) {
    if (summaries.empty()) return;

    // The newest write of a minute wins. A session saved again as it grows
    // (a Luna's .000 handed on mid-minute) brings the minute it cut short,
    // now whole; keeping the first write left that minute partial for good.
    // Batched; a later row of the same minute in one statement updates the
    // earlier one, as the row-at-a-time inserts did.
    insertInBatches(conn_, "insertBreathingSummaries", summaries.size(), 8,
        "INSERT INTO cpap_breathing_summary"
        " (session_id, timestamp, avg_flow_rate, max_flow_rate, min_flow_rate,"
        " avg_pressure, max_pressure, min_pressure) VALUES ",
        " ON DUPLICATE KEY UPDATE"
        " avg_flow_rate = VALUES(avg_flow_rate),"
        " max_flow_rate = VALUES(max_flow_rate),"
        " min_flow_rate = VALUES(min_flow_rate),"
        " avg_pressure  = VALUES(avg_pressure),"
        " max_pressure  = VALUES(max_pressure),"
        " min_pressure  = VALUES(min_pressure)",
        [&](ParamBinder& p, int b, std::size_t i) {
            const auto& s = summaries[i];
            p.bindInt64(b + 0, session_id);
            p.bindText(b + 1, fmtTimestamp(s.timestamp));
            // A minute the parser marks unmeasured carries 0 placeholders, not
            // readings: it is stored as NULL, so no chart or average reads a 0.
            auto bindMeasured = [&](int idx, bool measured, double v) {
                if (measured) p.bindDouble(b + idx, v);
                else p.bindNull(b + idx);
            };
            bindMeasured(2, s.flow_measured, s.avg_flow_rate);
            bindMeasured(3, s.flow_measured, s.max_flow_rate);
            bindMeasured(4, s.flow_measured, s.min_flow_rate);
            bindMeasured(5, s.pressure_measured, s.avg_pressure);
            bindMeasured(6, s.pressure_measured, s.max_pressure);
            bindMeasured(7, s.pressure_measured, s.min_pressure);
        });
}

// ---------------------------------------------------------------------------
// insertEvents
// ---------------------------------------------------------------------------

void MySQLDatabase::insertEvents(int64_t session_id, const std::vector<CPAPEvent>& events) {
    if (events.empty()) return;

    insertInBatches(conn_, "insertEvents", events.size(), 5,
        "INSERT IGNORE INTO cpap_events"
        " (session_id, event_type, event_timestamp, duration_seconds, details) VALUES ",
        "",
        [&](ParamBinder& p, int b, std::size_t i) {
            const auto& e = events[i];
            p.bindInt64(b + 0, session_id);
            p.bindText(b + 1, eventTypeToString(e.event_type));
            p.bindText(b + 2, fmtTimestamp(e.timestamp));
            p.bindDouble(b + 3, e.duration_seconds);
            p.bindText(b + 4, e.details.value_or(""));
        });
}

void MySQLDatabase::insertDesaturations(int64_t session_id, const std::vector<DesatEvent>& desats) {
    if (desats.empty()) return;
    insertInBatches(conn_, "insertDesaturations", desats.size(), 5,
        "INSERT IGNORE INTO cpap_events"
        " (session_id, event_type, event_timestamp, duration_seconds, details) VALUES ",
        "",
        [&](ParamBinder& p, int b, std::size_t i) {
            const auto& d = desats[i];
            char details[96];
            std::snprintf(details, sizeof(details), "{\"nadir\":%.1f,\"depth\":%.1f}", d.nadir, d.depth);
            p.bindInt64(b + 0, session_id);
            p.bindText(b + 1, "Desaturation");
            p.bindText(b + 2, fmtTimestamp(d.onset));
            p.bindDouble(b + 3, d.duration_seconds);
            p.bindText(b + 4, std::string(details));
        });
}

// SDD-001: the session's stored desaturations, before a save writes them again.
void MySQLDatabase::deleteDesaturations(int64_t session_id) {
    const char* sql =
        "DELETE FROM cpap_events WHERE session_id = ? AND event_type = 'Desaturation'";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
        std::cerr << "MySQL: deleteDesaturations prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
        return;
    }
    ParamBinder p(1);
    p.bindInt64(0, session_id);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: deleteDesaturations error: " << mysql_stmt_error(g.stmt) << std::endl;
    }
}

void MySQLDatabase::insertBreaths(int64_t session_id, const std::vector<Breath>& breaths) {
    if (breaths.empty()) return;
    insertInBatches(conn_, "insertBreaths", breaths.size(), 6,
        "INSERT IGNORE INTO cpap_breaths"
        " (session_id, onset, tidal_volume, inspiratory_time, expiratory_time, flow_limitation) VALUES ",
        "",
        [&](ParamBinder& p, int base, std::size_t i) {
            const auto& b = breaths[i];
            p.bindInt64(base + 0, session_id);
            p.bindText(base + 1, fmtTimestamp(b.onset));
            p.bindDouble(base + 2, b.tidal_volume);
            p.bindDouble(base + 3, b.inspiratory_time);
            p.bindDouble(base + 4, b.expiratory_time);
            p.bindDouble(base + 5, b.flow_limitation);
        });
}

// ---------------------------------------------------------------------------
// insertVitals
// ---------------------------------------------------------------------------

void MySQLDatabase::insertVitals(int64_t session_id, const std::vector<CPAPVitals>& vitals) {
    if (vitals.empty()) return;

    // Batched: an oximeter's SpO2 is a row a second, 28800 a night.
    insertInBatches(conn_, "insertVitals", vitals.size(), 4,
        "INSERT IGNORE INTO cpap_vitals (session_id, timestamp, spo2, heart_rate) VALUES ",
        "",
        [&](ParamBinder& p, int b, std::size_t i) {
            const auto& v = vitals[i];
            p.bindInt64(b + 0, session_id);
            p.bindText(b + 1, fmtTimestamp(v.timestamp));
            if (v.spo2.has_value()) p.bindDouble(b + 2, v.spo2.value());
            else p.bindNull(b + 2);
            if (v.heart_rate.has_value()) p.bindInt(b + 3, v.heart_rate.value());
            else p.bindNull(b + 3);
        });
}

// ---------------------------------------------------------------------------
// insertSessionMetrics
// ---------------------------------------------------------------------------

void MySQLDatabase::insertSessionMetrics(int64_t session_id, const SessionMetrics& m) {
    const char* sql = R"(
        INSERT INTO cpap_session_metrics
            (session_id, total_events, ahi, obstructive_apneas, central_apneas,
             hypopneas, reras, clear_airway_apneas,
             avg_spo2, min_spo2, avg_heart_rate, max_heart_rate, min_heart_rate,
             avg_mask_pressure, avg_epr_pressure, avg_snore,
             leak_p50, leak_p95, avg_leak_rate, max_leak_rate,
             avg_target_ventilation, therapy_mode, spo2_drops, odi,
             -- SDD-024, missed here when the column landed (2026-09-06): every
             -- session on MySQL took the column default and an apnea-only
             -- index went out named AHI, the exact thing SDD-024 prevents.
             index_kind,
             unclassified_apneas)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON DUPLICATE KEY UPDATE
            total_events           = VALUES(total_events),
            ahi                    = VALUES(ahi),
            obstructive_apneas     = VALUES(obstructive_apneas),
            central_apneas         = VALUES(central_apneas),
            hypopneas              = VALUES(hypopneas),
            reras                  = VALUES(reras),
            clear_airway_apneas    = VALUES(clear_airway_apneas),
            unclassified_apneas    = VALUES(unclassified_apneas),
            avg_spo2               = VALUES(avg_spo2),
            min_spo2               = VALUES(min_spo2),
            avg_heart_rate         = VALUES(avg_heart_rate),
            max_heart_rate         = VALUES(max_heart_rate),
            min_heart_rate         = VALUES(min_heart_rate),
            avg_mask_pressure      = VALUES(avg_mask_pressure),
            avg_epr_pressure       = VALUES(avg_epr_pressure),
            avg_snore              = VALUES(avg_snore),
            leak_p50               = VALUES(leak_p50),
            leak_p95               = VALUES(leak_p95),
            avg_leak_rate          = VALUES(avg_leak_rate),
            max_leak_rate          = VALUES(max_leak_rate),
            avg_target_ventilation = VALUES(avg_target_ventilation),
            therapy_mode           = VALUES(therapy_mode),
            spo2_drops             = VALUES(spo2_drops),
            odi                    = VALUES(odi),
            index_kind             = VALUES(index_kind)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
        std::cerr << "MySQL: insertSessionMetrics prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
        return;
    }

    ParamBinder p(26);   // SDD-024: index_kind is the 25th; SDD-047: unclassified the 26th
    p.bindInt64(0, session_id);
    p.bindInt(1, m.total_events);
    p.bindDouble(2, m.ahi);
    p.bindInt(3, m.obstructive_apneas);
    p.bindInt(4, m.central_apneas);
    p.bindInt(5, m.hypopneas);
    p.bindInt(6, m.reras);
    p.bindInt(7, m.clear_airway_apneas);
    p.bindOptDouble(8, m.avg_spo2);
    p.bindOptDouble(9, m.min_spo2);
    p.bindOptInt(10, m.avg_heart_rate);
    p.bindOptInt(11, m.max_heart_rate);
    p.bindOptInt(12, m.min_heart_rate);
    p.bindOptDouble(13, m.avg_mask_pressure);
    p.bindOptDouble(14, m.avg_epr_pressure);
    p.bindOptDouble(15, m.avg_snore);
    p.bindOptDouble(16, m.leak_p50);
    p.bindOptDouble(17, m.leak_p95);
    p.bindOptDouble(18, m.avg_leak_rate);
    p.bindOptDouble(19, m.max_leak_rate);
    p.bindOptDouble(20, m.avg_target_ventilation);
    p.bindOptInt(21, m.therapy_mode);
    p.bindOptInt(22, m.spo2_drops);
    p.bindOptDouble(23, m.odi);
    // SDD-024: text, as the other two backends store it.
    const std::string index_kind =
        m.index_kind == SessionMetrics::IndexKind::AHI ? "ahi" : "ungraded";
    p.bindText(24, index_kind);
    p.bindInt(25, m.unclassified_apneas);

    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: insertSessionMetrics error: " << mysql_stmt_error(g.stmt) << std::endl;
    }
}

// ---------------------------------------------------------------------------
// insertCalculatedMetrics
// ---------------------------------------------------------------------------

void MySQLDatabase::insertCalculatedMetrics(int64_t session_id,
                                             const std::vector<BreathingSummary>& summaries) {
    if (summaries.empty()) return;

    // Fills in, never erases: the first save of a minute can come from a BRP
    // alone, before the PLD with its mask pressure, EPR and snore has landed,
    // and INSERT IGNORE kept that half-empty row forever. Same shape as the
    // SQLite and PostgreSQL upserts. VALUES() is what MariaDB and every MySQL
    // in the field understand; the row alias form is 8.0.19+ only.
    const char* head = R"(
        INSERT INTO cpap_calculated_metrics
            (session_id, timestamp, respiratory_rate, tidal_volume, minute_ventilation,
             inspiratory_time, expiratory_time, ie_ratio, flow_limitation, leak_rate,
             flow_p95, flow_p90, pressure_p95, pressure_p90,
             mask_pressure, epr_pressure, snore_index, target_ventilation,
             therapy_pressure)
        VALUES )";
    const char* tail = R"(
        ON DUPLICATE KEY UPDATE
            respiratory_rate   = COALESCE(VALUES(respiratory_rate),   respiratory_rate),
            tidal_volume       = COALESCE(VALUES(tidal_volume),       tidal_volume),
            minute_ventilation = COALESCE(VALUES(minute_ventilation), minute_ventilation),
            inspiratory_time   = COALESCE(VALUES(inspiratory_time),   inspiratory_time),
            expiratory_time    = COALESCE(VALUES(expiratory_time),    expiratory_time),
            ie_ratio           = COALESCE(VALUES(ie_ratio),           ie_ratio),
            flow_limitation    = COALESCE(VALUES(flow_limitation),    flow_limitation),
            leak_rate          = COALESCE(VALUES(leak_rate),          leak_rate),
            flow_p95           = COALESCE(VALUES(flow_p95),           flow_p95),
            flow_p90           = COALESCE(VALUES(flow_p90),           flow_p90),
            pressure_p95       = COALESCE(VALUES(pressure_p95),       pressure_p95),
            pressure_p90       = COALESCE(VALUES(pressure_p90),       pressure_p90),
            mask_pressure      = COALESCE(VALUES(mask_pressure),      mask_pressure),
            epr_pressure       = COALESCE(VALUES(epr_pressure),       epr_pressure),
            snore_index        = COALESCE(VALUES(snore_index),        snore_index),
            target_ventilation = COALESCE(VALUES(target_ventilation), target_ventilation),
            therapy_pressure   = COALESCE(VALUES(therapy_pressure),   therapy_pressure)
    )";

    // Only the rows that carry any of the values this table holds.
    // leak_rate, ie_ratio, epr_pressure and therapy_pressure were missing
    // from this list, so a minute that had only those was dropped. That is
    // every minute a Löwenstein records: those machines report no
    // respiratory rate and no tidal volume, so their per-minute leak and
    // EPR were computed and then discarded (issue 15).
    std::vector<const BreathingSummary*> rows;
    rows.reserve(summaries.size());
    for (const auto& s : summaries) {
        if (!s.respiratory_rate && !s.tidal_volume && !s.minute_ventilation &&
            !s.flow_limitation && !s.mask_pressure && !s.snore_index &&
            !s.target_ventilation && !s.leak_rate && !s.ie_ratio &&
            !s.epr_pressure && !s.therapy_pressure) continue;
        rows.push_back(&s);
    }

    insertInBatches(conn_, "insertCalculatedMetrics", rows.size(), 19, head, tail,
        [&](ParamBinder& p, int b, std::size_t i) {
            const auto& s = *rows[i];
            p.bindInt64(b + 0, session_id);
            p.bindText(b + 1, fmtTimestamp(s.timestamp));

            auto bind_opt = [&](int idx, const std::optional<double>& v) {
                if (v) p.bindDouble(b + idx, *v);
                else p.bindNull(b + idx);
            };

            bind_opt(18, s.therapy_pressure);   // SDD-030
            bind_opt(2, s.respiratory_rate);
            bind_opt(3, s.tidal_volume);
            bind_opt(4, s.minute_ventilation);
            bind_opt(5, s.inspiratory_time);
            bind_opt(6, s.expiratory_time);
            bind_opt(7, s.ie_ratio);
            bind_opt(8, s.flow_limitation);
            bind_opt(9, s.leak_rate);
            bind_opt(10, s.flow_p95);
            p.bindNull(b + 11);  // flow_p90 placeholder
            bind_opt(12, s.pressure_p95);
            p.bindNull(b + 13);  // pressure_p90 placeholder
            bind_opt(14, s.mask_pressure);
            bind_opt(15, s.epr_pressure);
            bind_opt(16, s.snore_index);
            bind_opt(17, s.target_ventilation);
        });
}

// ---------------------------------------------------------------------------
// sessionExists
// ---------------------------------------------------------------------------

bool MySQLDatabase::sessionExists(const std::string& device_id,
                                   const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT EXISTS(
            SELECT 1 FROM cpap_sessions
            WHERE device_id = ?
              AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                    AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
        )
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, ts);
    p.bindText(2, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    bool exists = false;
    if (mysql_stmt_fetch(g.stmt) == 0) {
        exists = r.colInt(0) != 0;
    }

    if (exists) {
        std::cout << "MySQL: Session " << ts << " already exists" << std::endl;
    }
    return exists;
}

// ---------------------------------------------------------------------------
// getLastSessionStart
// ---------------------------------------------------------------------------

std::optional<std::chrono::system_clock::time_point>
MySQLDatabase::getLastSessionStart(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    const char* sql = R"(
        SELECT DATE_FORMAT(session_start, '%Y-%m-%d %H:%i:%s') FROM cpap_sessions
        WHERE device_id = ?
        ORDER BY session_start DESC
        LIMIT 1
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(1);
    p.bindText(0, device_id);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    ResultBinder r(1);
    r.bindColString(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) != 0) {
        std::cout << "MySQL: No previous sessions for " << device_id << std::endl;
        return std::nullopt;
    }

    std::string ts_str = r.colText(0);
    std::tm tm = {};
    std::istringstream ss(ts_str);
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) {
        std::cerr << "MySQL: Failed to parse timestamp: " << ts_str << std::endl;
        return std::nullopt;
    }
    auto tp = wall::point(wall::labelOf(tm));   // SDD-074 D4
    std::cout << "MySQL: Last session for " << device_id << " at " << ts_str << std::endl;
    return tp;
}

std::optional<std::chrono::system_clock::time_point>
MySQLDatabase::getSessionStartForSleepDay(const std::string& device_id,
                                           const std::string& sleep_day,
                                           bool open_only) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    // Noon to noon, the same rule PostgreSQL and SQLite use: a night starting
    // at 22:00 and one starting at 02:00 the next morning are the SAME sleep
    // day. This returned std::nullopt unconditionally, which made the AI
    // summary endpoint answer "failed" for every date and left
    // forceCompleteSession unable to find a night. Issue 24.
    std::string sql =
        "SELECT session_start FROM cpap_sessions"
        " WHERE device_id = ?"
        "   AND DATE(session_start - INTERVAL 12 HOUR) = DATE(?)";
    if (open_only) sql += " AND session_end IS NULL";
    sql += " ORDER BY session_start LIMIT 1";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return std::nullopt;

    ParamBinder p(2);
    p.bindText(0, device_id);
    p.bindText(1, sleep_day);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return std::nullopt;

    ResultBinder r(1);
    r.bindColString(0, 32);
    mysql_stmt_bind_result(g.stmt, r.data());
    if (mysql_stmt_store_result(g.stmt) != 0) return std::nullopt;
    if (mysql_stmt_fetch(g.stmt) != 0) return std::nullopt;

    std::tm tm = {};
    std::istringstream ss(r.colText(0));
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) return std::nullopt;
    return wall::point(wall::labelOf(tm));   // SDD-074 D4
}

// ---------------------------------------------------------------------------
// getSessionMetrics
// ---------------------------------------------------------------------------

std::optional<SessionMetrics> MySQLDatabase::getSessionMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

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
          AND s.session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                  AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, ts);
    p.bindText(2, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    // 28 output columns
    ResultBinder r(28);
    for (int i = 0; i < 28; ++i) r.bindColDouble(i);
    // Override int columns
    r.bindColInt(0);   // total_events
    r.bindColInt(2);   // OA
    r.bindColInt(3);   // CA
    r.bindColInt(4);   // hypopneas
    r.bindColInt(5);   // reras
    r.bindColInt(6);   // CA clear
    r.bindColInt(12);  // avg_heart_rate
    r.bindColInt(13);  // max_heart_rate
    r.bindColInt(14);  // min_heart_rate

    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) != 0) return std::nullopt;

    SessionMetrics m;
    m.total_events        = r.colInt(0);
    m.ahi                 = r.colDouble(1);
    m.obstructive_apneas  = r.colInt(2);
    m.central_apneas      = r.colInt(3);
    m.hypopneas           = r.colInt(4);
    m.reras               = r.colInt(5);
    m.clear_airway_apneas = r.colInt(6);

    m.avg_event_duration    = r.colOptDouble(7);
    m.max_event_duration    = r.colOptDouble(8);
    m.time_in_apnea_percent = r.colOptDouble(9);
    m.usage_hours           = r.colOptDouble(15);
    m.usage_percent         = r.colOptDouble(16);
    m.avg_leak_rate         = r.colOptDouble(17);
    m.max_leak_rate         = r.colOptDouble(18);
    m.avg_respiratory_rate  = r.colOptDouble(19);
    m.avg_tidal_volume      = r.colOptDouble(20);
    m.avg_minute_ventilation = r.colOptDouble(21);
    m.avg_inspiratory_time  = r.colOptDouble(22);
    m.avg_expiratory_time   = r.colOptDouble(23);
    m.avg_ie_ratio          = r.colOptDouble(24);
    m.avg_flow_limitation   = r.colOptDouble(25);
    m.flow_p95              = r.colOptDouble(26);
    m.pressure_p95          = r.colOptDouble(27);

    if (!r.colIsNull(10) && r.colDouble(10) > 0)
        m.avg_spo2 = r.colDouble(10);
    if (!r.colIsNull(12) && r.colInt(12) > 0)
        m.avg_heart_rate = r.colInt(12);

    return m;
}

// ---------------------------------------------------------------------------
// markSessionCompleted
// ---------------------------------------------------------------------------

bool MySQLDatabase::markSessionCompletedImpl(const std::string& device_id,
                                          const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    std::string ts = fmtTimestamp(session_start);
    // SDD-074 D5: the end is the machine's clock now, never the server's NOW().
    const std::string end = fmtTimestamp(machineEndNow(device_id, session_start));

    const char* sql = R"(
        UPDATE cpap_sessions
        SET session_end = CAST(? AS DATETIME), updated_at = NOW()
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
          AND session_end IS NULL
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(4);
    p.bindText(0, end);
    p.bindText(1, device_id);
    p.bindText(2, ts);
    p.bindText(3, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    my_ulonglong changes = mysql_stmt_affected_rows(g.stmt);

    if (changes > 0) {
        std::cout << "MySQL: Marked session " << ts << " as COMPLETED" << std::endl;
        return true;
    }
    std::cout << "MySQL: Session already has session_end set" << std::endl;
    return false;
}

// SDD-037 D2: the same close, with the end the parse computed.
bool MySQLDatabase::markSessionCompletedAtImpl(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::chrono::system_clock::time_point& session_end) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    std::string ts  = fmtTimestamp(session_start);
    std::string end = fmtTimestamp(session_end);

    const char* sql = R"(
        UPDATE cpap_sessions
        SET session_end = CAST(? AS DATETIME), updated_at = NOW()
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
          AND session_end IS NULL
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(4);
    p.bindText(0, end);
    p.bindText(1, device_id);
    p.bindText(2, ts);
    p.bindText(3, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    if (mysql_stmt_affected_rows(g.stmt) > 0) {
        std::cout << "MySQL: Marked session " << ts << " as COMPLETED at " << end << std::endl;
        return true;
    }
    std::cout << "MySQL: Session already has session_end set" << std::endl;
    return false;
}

// ---------------------------------------------------------------------------
// reopenSession
// ---------------------------------------------------------------------------

bool MySQLDatabase::reopenSession(const std::string& device_id,
                                   const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        UPDATE cpap_sessions
        SET session_end = NULL, updated_at = NOW()
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
          AND session_end IS NOT NULL
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, ts);
    p.bindText(2, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    my_ulonglong changes = mysql_stmt_affected_rows(g.stmt);

    if (changes > 0) {
        std::cout << "MySQL: Reopened session " << ts << std::endl;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// deleteSessionsByDateFolder
// ---------------------------------------------------------------------------

int MySQLDatabase::deleteSessionsByDateFolder(const std::string& device_id,
                                               const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;

    std::string pattern = "%DATALOG/" + date_folder + "/%";
    // Issue #126: and on the folder's night, as on SQLite and Postgres.
    const std::string night = sql::nightOfFolder(date_folder);
    const int nparams = night.empty() ? 2 : 3;

    // SDD-029: child rows first, as the SQLite and Postgres versions always
    // did. cpap_session_files is not ON DELETE CASCADE, so deleting only the
    // sessions here left every one of the night's file rows orphaned.
    {
        const std::string child_sql =
            "DELETE FROM cpap_session_files WHERE session_id IN ("
            "  SELECT id FROM ("
            "    SELECT id FROM cpap_sessions"
            "    WHERE device_id = ? AND brp_file_path LIKE ?" +
            sql::onNight("session_start", night, 3, DbType::MYSQL) +
            "  ) AS doomed)";
        MysqlStmtGuard cg;
        cg.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(cg.stmt, child_sql.c_str(), child_sql.size()) == 0) {
            ParamBinder cp(nparams);
            cp.bindText(0, device_id);
            cp.bindText(1, pattern);
            if (!night.empty()) cp.bindText(2, night);
            mysql_stmt_bind_param(cg.stmt, cp.data());
            mysql_stmt_execute(cg.stmt);
        }
    }

    const std::string sql =
        "DELETE FROM cpap_sessions WHERE device_id = ? AND brp_file_path LIKE ?" +
        sql::onNight("session_start", night, 3, DbType::MYSQL);

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size());

    ParamBinder p(nparams);
    p.bindText(0, device_id);
    p.bindText(1, pattern);
    if (!night.empty()) p.bindText(2, night);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: deleteSessionsByDateFolder error: " << mysql_stmt_error(g.stmt) << std::endl;
        return -1;
    }
    return static_cast<int>(mysql_stmt_affected_rows(g.stmt));
}

// ---------------------------------------------------------------------------
// SDD-029: removing a night
// ---------------------------------------------------------------------------

namespace {
std::string mysqlIsoDateOf(const std::string& night) {
    if (night.size() != 8) return night;
    return night.substr(0, 4) + "-" + night.substr(4, 2) + "-" + night.substr(6, 2);
}
}  // namespace

IDatabase::RemoveNightResult MySQLDatabase::removeNightImpl(const std::string& device_id,
                                                        const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    RemoveNightResult r;
    if (!conn_ || night.size() != 8) return r;
    const std::string day = mysqlIsoDateOf(night);

    // One statement with text parameters; the rows it changed, -1 on error.
    auto run = [&](const char* sql, const std::vector<std::string>& args) -> int {
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return -1;
        ParamBinder p(static_cast<int>(args.size()));
        for (size_t i = 0; i < args.size(); ++i) p.bindText(static_cast<int>(i), args[i]);
        if (!args.empty()) mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: removeNight: " << mysql_stmt_error(g.stmt) << std::endl;
            return -1;
        }
        return static_cast<int>(mysql_stmt_affected_rows(g.stmt));
    };

    // The night rule, DATE(session_start - 12 h), is the one getSessionStartForSleepDay uses.
    exec("START TRANSACTION");
    const int rec = run("INSERT IGNORE INTO cpap_removed_nights (device_id, night) VALUES (?, ?)",
                        {device_id, night});
    const int files = run(
        "DELETE FROM cpap_session_files WHERE session_id IN ("
        "  SELECT id FROM (SELECT id FROM cpap_sessions WHERE device_id = ?"
        "    AND DATE(session_start - INTERVAL 12 HOUR) = ?) AS doomed)",
        {device_id, day});
    r.sessions = run(
        "DELETE FROM cpap_sessions WHERE device_id = ?"
        "  AND DATE(session_start - INTERVAL 12 HOUR) = ?",
        {device_id, day});
    r.daily = run("DELETE FROM cpap_daily_summary WHERE device_id = ? AND record_date = ?",
                  {device_id, day});
    r.oximetry = run("DELETE FROM oximetry_sessions WHERE DATE(start_time - INTERVAL 12 HOUR) = ?",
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
        exec("ROLLBACK");
        std::cerr << "MySQL: removeNight " << night << " rolled back" << std::endl;
        return RemoveNightResult{};
    }
    exec("COMMIT");
    r.ok = true;
    return r;
}

std::vector<std::string> MySQLDatabase::removedNights(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::string> out;
    if (!conn_) return out;
    auto rows = executeQuery(
        "SELECT night FROM cpap_removed_nights WHERE device_id = ? ORDER BY night", {device_id});
    if (!rows.isArray()) return out;
    for (const auto& row : rows) out.push_back(row["night"].asString());
    return out;
}

bool MySQLDatabase::restoreNightImpl(const std::string& device_id, const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;
    const char* sql = "DELETE FROM cpap_removed_nights WHERE device_id = ? AND night = ?";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;
    ParamBinder p(2);
    p.bindText(0, device_id);
    p.bindText(1, night);
    mysql_stmt_bind_param(g.stmt, p.data());
    return mysql_stmt_execute(g.stmt) == 0;
}

// ---------------------------------------------------------------------------
// SDD-034: the session key on an old database. Read-only.
// ---------------------------------------------------------------------------

IDatabase::SessionKeyReport MySQLDatabase::inspectSessionKey() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    SessionKeyReport report;
    if (!conn_) return report;

    // executeQuery hands back whatever the column was, text included.
    auto asInt = [](const Json::Value& v) {
        return v.isNull() ? 0 : (v.isString() ? std::atoi(v.asCString()) : v.asInt());
    };

    // A unique index whose two columns are device_id and session_start, in
    // that order. information_schema answers it in one statement, whatever the
    // index is called (uq_device_session on a table this build created).
    auto rows = executeQuery(
        "SELECT COUNT(*) AS n FROM ("
        "  SELECT index_name FROM information_schema.statistics"
        "   WHERE table_schema = DATABASE() AND table_name = 'cpap_sessions'"
        "     AND non_unique = 0 AND column_name IN ('device_id', 'session_start')"
        "   GROUP BY index_name HAVING COUNT(DISTINCT column_name) = 2"
        "      AND MAX(seq_in_index) = 2) k",
        {});
    report.key_present = rows.isArray() && !rows.empty() && asInt(rows[0u]["n"]) > 0;
    if (report.key_present) return report;

    auto dup = executeQuery(
        "SELECT COUNT(*) AS groups_n, COALESCE(SUM(n), 0) AS rows_n FROM ("
        "  SELECT COUNT(*) AS n FROM cpap_sessions"
        "   GROUP BY device_id, session_start HAVING COUNT(*) > 1) d",
        {});
    if (dup.isArray() && !dup.empty()) {
        report.duplicate_groups = asInt(dup[0u]["groups_n"]);
        report.duplicate_rows = asInt(dup[0u]["rows_n"]);
    }
    return report;
}

// The tables that hang off a session row. Deleted explicitly rather than left
// to ON DELETE CASCADE: cpap_session_files declares no cascade, and the others
// only cascade where the install actually kept the foreign keys.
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

IDatabase::SessionKeyRepair MySQLDatabase::repairSessionKey() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    SessionKeyRepair out;
    if (!conn_) return out;

    const auto before = inspectSessionKey();
    if (before.key_present) {           // nothing to do, and nothing to delete
        out.ok = true;
        out.key_added = true;
        return out;
    }
    out.groups = before.duplicate_groups;

    // The loser ids go in a temporary table first. MySQL refuses a DELETE whose
    // subquery reads the table being deleted from (error 1093), so the pick and
    // the delete have to be two statements over two tables. CREATE/DROP
    // TEMPORARY TABLE is the one DDL that does not implicitly commit, so this
    // still sits inside the transaction below.
    exec("DROP TEMPORARY TABLE IF EXISTS sdd034_losers");
    if (!exec("CREATE TEMPORARY TABLE sdd034_losers (id BIGINT PRIMARY KEY) ENGINE=InnoDB"))
        return out;

    auto give_up = [&]() {
        exec("ROLLBACK");
        exec("DROP TEMPORARY TABLE IF EXISTS sdd034_losers");
        out.rows_deleted = 0;
        return out;
    };

    if (!exec("START TRANSACTION")) {
        exec("DROP TEMPORARY TABLE IF EXISTS sdd034_losers");
        return out;
    }

    // Longer duration wins; on a tie the larger id does, so exactly one row per
    // start survives.
    if (!exec("INSERT INTO sdd034_losers (id) SELECT s.id FROM cpap_sessions s "
              "WHERE EXISTS (SELECT 1 FROM cpap_sessions o "
              "  WHERE o.device_id = s.device_id AND o.session_start = s.session_start "
              "    AND (COALESCE(o.duration_seconds, 0) > COALESCE(s.duration_seconds, 0) "
              "      OR (COALESCE(o.duration_seconds, 0) = COALESCE(s.duration_seconds, 0) "
              "          AND o.id > s.id)))"))
        return give_up();

    for (const char* table : kSessionChildTables) {
        if (!tableExists(table)) continue;
        if (!exec(std::string("DELETE FROM ") + table +
                  " WHERE session_id IN (SELECT id FROM sdd034_losers)"))
            return give_up();
    }
    if (!exec("DELETE FROM cpap_sessions WHERE id IN (SELECT id FROM sdd034_losers)"))
        return give_up();
    const int deleted = static_cast<int>(mysql_affected_rows(conn_));

    if (!exec("COMMIT")) return give_up();
    exec("DROP TEMPORARY TABLE IF EXISTS sdd034_losers");
    out.rows_deleted = deleted;

    // ALTER TABLE commits by itself, which is why it comes after the deletes
    // rather than inside them. It fails if a duplicate we did not account for
    // is still there, and the table is then left exactly as the deletes made it.
    if (!exec("ALTER TABLE cpap_sessions "
              "ADD UNIQUE KEY uq_device_session (device_id, session_start)"))
        return out;

    out.ok = true;
    out.key_added = inspectSessionKey().key_present;
    return out;
}

// ---------------------------------------------------------------------------
// SDD-051: re-file every row under a new device id, in one transaction.
// ---------------------------------------------------------------------------

int MySQLDatabase::moveDeviceId(const std::string& from, const std::string& to) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_ || from.empty() || to.empty() || from == to) return -1;
    if (!exec("START TRANSACTION")) return -1;

    int sessions_moved = 0;
    for (const char* table : kDeviceIdTables) {
        const std::string sql =
            std::string("UPDATE ") + table + " SET device_id = ? WHERE device_id = ?";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        ParamBinder p(2);
        p.bindText(0, to);
        p.bindText(1, from);
        if (!g.stmt || mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0 ||
            mysql_stmt_bind_param(g.stmt, p.data()) != 0 || mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: moveDeviceId " << table << ": "
                      << (g.stmt ? mysql_stmt_error(g.stmt) : mysql_error(conn_)) << std::endl;
            exec("ROLLBACK");
            return -1;
        }
        if (std::string(table) == "cpap_sessions")
            sessions_moved = static_cast<int>(mysql_stmt_affected_rows(g.stmt));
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

// One-shot fill from the older *_file_path columns, so nights parsed before this
// table existed keep the provenance they already had.
void MySQLDatabase::backfillSessionFiles() {
    if (!conn_) return;

    bool empty = true;
    {
        const char* sql = "SELECT 1 FROM cpap_session_files LIMIT 1";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return;
        if (mysql_stmt_execute(g.stmt) != 0) return;
        ResultBinder r(1);
        r.bindColInt(0);
        mysql_stmt_bind_result(g.stmt, r.data());
        if (mysql_stmt_store_result(g.stmt) != 0) return;
        empty = (mysql_stmt_fetch(g.stmt) != 0);
    }
    if (!empty) return;

    for (const char* kind : {"brp", "eve", "sad", "pld", "csl"}) {
        const std::string col = std::string(kind) + "_file_path";
        exec("INSERT IGNORE INTO cpap_session_files (session_id, kind, rel_path) "
             "SELECT id, '" + std::string(kind) + "', " + col +
             " FROM cpap_sessions WHERE " + col + " IS NOT NULL AND " + col + " != ''");
    }
}

bool MySQLDatabase::replaceSessionFiles(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<SessionFileRef>& files) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const std::string ts = fmtTimestamp(session_start);

    int session_id = -1;
    {
        // The nearest row within 5 s wins (SDD-077 D2): a card session saved
        // a few seconds off a Bluetooth row must get its own files.
        const char* sql = "SELECT id FROM cpap_sessions WHERE device_id = ? "
                          "AND ABS(TIMESTAMPDIFF(SECOND, session_start, ?)) <= 5 "
                          "ORDER BY ABS(TIMESTAMPDIFF(SECOND, session_start, ?)) LIMIT 1";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;
        ParamBinder p(3);
        p.bindText(0, device_id);
        p.bindText(1, ts);
        p.bindText(2, ts);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) return false;
        ResultBinder r(1);
        r.bindColInt(0);
        mysql_stmt_bind_result(g.stmt, r.data());
        if (mysql_stmt_store_result(g.stmt) != 0) return false;
        if (mysql_stmt_fetch(g.stmt) == 0) session_id = r.colInt(0);
    }
    if (session_id < 0) return false;

    {
        const char* sql = "DELETE FROM cpap_session_files WHERE session_id = ?";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;
        ParamBinder p(1);
        p.bindInt(0, session_id);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) return false;
    }

    for (const auto& f : files) {
        const char* sql = "INSERT IGNORE INTO cpap_session_files "
                          "(session_id, kind, rel_path, source) VALUES (?, ?, ?, ?)";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;
        ParamBinder p(4);
        p.bindInt(0, session_id);
        p.bindText(1, f.kind);
        p.bindText(2, f.rel_path);
        p.bindText(3, f.source);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: replaceSessionFiles insert error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            return false;
        }
    }
    return true;
}

std::vector<SessionFileRef> MySQLDatabase::getSessionFilesForDateFolder(
    const std::string& device_id, const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<SessionFileRef> out;
    if (!conn_) return out;

    const std::string pattern = "%DATALOG/" + date_folder + "/%";
    const char* sql = R"(
        SELECT f.kind, f.rel_path, COALESCE(f.source, 'card')
        FROM cpap_session_files f
        JOIN cpap_sessions s ON s.id = f.session_id
        WHERE s.device_id = ? AND f.rel_path LIKE ?
        ORDER BY f.rel_path
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return out;
    ParamBinder p(2);
    p.bindText(0, device_id);
    p.bindText(1, pattern);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return out;

    ResultBinder r(3);
    r.bindColString(0, 16);
    r.bindColStringN(1, 512);
    r.bindColString(2, 16);
    mysql_stmt_bind_result(g.stmt, r.data());
    if (mysql_stmt_store_result(g.stmt) != 0) return out;
    while (mysql_stmt_fetch(g.stmt) == 0) {
        out.push_back({r.colText(0), r.colText(1), r.colText(2)});
    }
    return out;
}

// ---------------------------------------------------------------------------
// isForceCompleted / setForceCompleted
// ---------------------------------------------------------------------------

bool MySQLDatabase::isForceCompleted(const std::string& device_id,
                                      const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT COALESCE(force_completed, 0) FROM cpap_sessions
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
        LIMIT 1
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, ts);
    p.bindText(2, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) {
        return r.colInt(0) != 0;
    }
    return false;
}

bool MySQLDatabase::setForceCompleted(const std::string& device_id,
                                       const std::chrono::system_clock::time_point& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        UPDATE cpap_sessions SET force_completed = 1, updated_at = NOW()
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, ts);
    p.bindText(2, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    my_ulonglong changes = mysql_stmt_affected_rows(g.stmt);

    if (changes > 0) {
        std::cout << "MySQL: Session " << ts << " marked force_completed" << std::endl;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// getCheckpointFileSizes / updateCheckpointFileSizes
// ---------------------------------------------------------------------------

std::map<std::string, int> MySQLDatabase::getCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return {};

    std::string ts = fmtTimestamp(session_start);

    const char* sql = R"(
        SELECT checkpoint_files FROM cpap_sessions
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
        LIMIT 1
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, ts);
    p.bindText(2, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    // checkpoint_files is JSON, fetched as string. bindColString caps at the
    // 256-byte inline buffer, which silently truncates a night carrying more than
    // a handful of files and corrupts the parse, so take the wide buffer.
    ResultBinder r(1);
    r.bindColStringN(0, kCheckpointJsonMax);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) != 0 || r.colIsNull(0)) {
        return {};
    }

    std::map<std::string, int> file_sizes;
    parseCheckpointJson(r.colText(0), file_sizes);
    return file_sizes;
}

std::map<std::string, int> MySQLDatabase::getCheckpointFilesByFolder(
    const std::string& device_id,
    const std::string& date_folder) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return {};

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

    // JSON needs an explicit CHAR cast before LIKE.
    const char* sql = R"(
        SELECT checkpoint_files FROM cpap_sessions
        WHERE device_id = ?
          AND checkpoint_files IS NOT NULL
          AND (CAST(checkpoint_files AS CHAR) LIKE ?
            OR CAST(checkpoint_files AS CHAR) LIKE ?)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, like1);
    p.bindText(2, like2);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    ResultBinder r(1);
    r.bindColStringN(0, kCheckpointJsonMax);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    std::map<std::string, int> all_files;
    while (mysql_stmt_fetch(g.stmt) == 0) {
        if (r.colIsNull(0)) continue;
        parseCheckpointJson(r.colText(0), all_files);
    }

    return all_files;
}

bool MySQLDatabase::updateCheckpointFileSizes(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start,
    const std::map<std::string, int>& file_sizes) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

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
        SET checkpoint_files = ?, updated_at = NOW()
        WHERE device_id = ?
          AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(4);
    p.bindText(0, json_oss.str());
    p.bindText(1, device_id);
    p.bindText(2, ts);
    p.bindText(3, ts);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: updateCheckpointFileSizes error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }

    std::cout << "MySQL: Updated checkpoint_files (" << file_sizes.size() << " files)" << std::endl;
    return true;
}

// ---------------------------------------------------------------------------
// updateDeviceLastSeen
// ---------------------------------------------------------------------------

bool MySQLDatabase::updateDeviceLastSeen(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const char* sql = "UPDATE cpap_devices SET last_seen = NOW() WHERE device_id = ?";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(1);
    p.bindText(0, device_id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: updateDeviceLastSeen error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// saveSTRDailyRecords
// ---------------------------------------------------------------------------

bool MySQLDatabase::saveSTRDailyRecordsImpl(const std::vector<STRDailyRecord>& records) {
    if (records.empty()) return true;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    exec("START TRANSACTION");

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
                 -- Appended, not slotted in: the binds below are positional
                 -- with hardcoded indices and ParamBinder is sized by count.
                 machine_hours,
                 -- SDD-026: the machine's own copy, in its own columns.
                 ahi_str, hi_str, ai_str, oai_str, cai_str, uai_str, rin_str,
                 duration_minutes_str, index_source, updated_at,
                 -- SDD-033 D1: appended, for the same reason.
                 leak_50_str, leak_95_str, mask_press_50_str, spo2_50_str,
                 -- SDD-082 B10: the settings, appended (positional binds).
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
                    ?, 'str', NOW(),
                    ?, ?, ?, ?,
                    ?, ?, ?,
                    ?, ?, ?, ?, ?)
            ON DUPLICATE KEY UPDATE
                -- SDD-082 B10: the STR is the only writer of the settings.
                family = VALUES(family),
                apap_min_pressure = VALUES(apap_min_pressure),
                apap_max_pressure = VALUES(apap_max_pressure),
                bl_min_epap = VALUES(bl_min_epap), bl_max_ipap = VALUES(bl_max_ipap),
                bl_ps = VALUES(bl_ps), bl_ipap = VALUES(bl_ipap), bl_epap = VALUES(bl_epap),
                mask_pairs       = VALUES(mask_pairs),
                mask_events      = VALUES(mask_events),
                machine_hours    = VALUES(machine_hours),
                -- SDD-026: the STR's copy always lands in its own columns.
                ahi_str = VALUES(ahi_str), hi_str = VALUES(hi_str), ai_str = VALUES(ai_str),
                oai_str = VALUES(oai_str), cai_str = VALUES(cai_str), uai_str = VALUES(uai_str),
                rin_str = VALUES(rin_str),
                duration_minutes_str = VALUES(duration_minutes_str),
                leak_50_str = VALUES(leak_50_str), leak_95_str = VALUES(leak_95_str),
                mask_press_50_str = VALUES(mask_press_50_str),
                spo2_50_str = VALUES(spo2_50_str),
                -- The shared columns are OURS once the night has sessions.
                -- MySQL applies these assignments left to right and a later
                -- one sees the earlier result, so index_source is set LAST.
                duration_minutes = IF(index_source = 'computed', duration_minutes, VALUES(duration_minutes)),
                patient_hours    = IF(index_source = 'computed', patient_hours,    VALUES(patient_hours)),
                ahi = IF(index_source = 'computed', ahi, VALUES(ahi)),
                hi  = IF(index_source = 'computed', hi,  VALUES(hi)),
                ai  = IF(index_source = 'computed', ai,  VALUES(ai)),
                oai = IF(index_source = 'computed', oai, VALUES(oai)),
                cai = IF(index_source = 'computed', cai, VALUES(cai)),
                uai = IF(index_source = 'computed', uai, VALUES(uai)),
                rin = IF(index_source = 'computed', rin, VALUES(rin)),
                csr = VALUES(csr),
                -- Measured by our sessions too, so on a night we have
                -- sessions for the STR fills these only where ours is NULL
                -- (calculated metrics supersede the STR, 2026-09-13). These
                -- read index_source before it is reassigned at the end.
                mask_press_50    = IF(index_source = 'computed', COALESCE(mask_press_50, VALUES(mask_press_50)), VALUES(mask_press_50)),
                leak_50          = IF(index_source = 'computed', COALESCE(leak_50, VALUES(leak_50)), VALUES(leak_50)),
                leak_95          = IF(index_source = 'computed', COALESCE(leak_95, VALUES(leak_95)), VALUES(leak_95)),
                spo2_50          = IF(index_source = 'computed', COALESCE(spo2_50, VALUES(spo2_50)), VALUES(spo2_50)),
                leak_max = VALUES(leak_max),
                spo2_95 = VALUES(spo2_95),
                -- Issue #38: ours as well (the session aggregate's
                -- percentiles), so the same rule as leak and pressure.
                mask_press_95    = IF(index_source = 'computed', COALESCE(mask_press_95, VALUES(mask_press_95)), VALUES(mask_press_95)),
                mask_press_max   = IF(index_source = 'computed', COALESCE(mask_press_max, VALUES(mask_press_max)), VALUES(mask_press_max)),
                resp_rate_50     = IF(index_source = 'computed', COALESCE(resp_rate_50, VALUES(resp_rate_50)), VALUES(resp_rate_50)),
                tid_vol_50       = IF(index_source = 'computed', COALESCE(tid_vol_50, VALUES(tid_vol_50)), VALUES(tid_vol_50)),
                min_vent_50      = IF(index_source = 'computed', COALESCE(min_vent_50, VALUES(min_vent_50)), VALUES(min_vent_50)),
                mode = VALUES(mode), epr_level = VALUES(epr_level),
                pressure_setting = VALUES(pressure_setting),
                fault_device     = VALUES(fault_device),
                fault_alarm      = VALUES(fault_alarm),
                updated_at       = NOW(),
                index_source     = IF(index_source = 'computed', 'computed', 'str')
        )";

        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
            std::cerr << "MySQL: saveSTRDailyRecords prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
            exec("ROLLBACK");
            return false;
        }

        for (const auto& rec : records) {
            // Format date
            // SDD-074 D4: the STR's days and mask times are labels.
            const std::tm day_tm = wall::fieldsOf(wall::seconds(rec.record_date));
            std::ostringstream date_oss;
            date_oss << std::put_time(&day_tm, "%Y-%m-%d");

            // Build mask_pairs JSON
            std::ostringstream pairs_json;
            pairs_json << "[";
            for (size_t i = 0; i < rec.mask_pairs.size(); ++i) {
                if (i > 0) pairs_json << ",";
                std::tm on_tm = wall::fieldsOf(wall::seconds(rec.mask_pairs[i].first));
                std::tm off_tm = wall::fieldsOf(wall::seconds(rec.mask_pairs[i].second));
                std::ostringstream on_oss, off_oss;
                on_oss << std::put_time(&on_tm, "%Y-%m-%dT%H:%M:%S");
                off_oss << std::put_time(&off_tm, "%Y-%m-%dT%H:%M:%S");
                pairs_json << "{\"on\":\"" << on_oss.str() << "\",\"off\":\"" << off_oss.str() << "\"}";
            }
            pairs_json << "]";

            ParamBinder p(51);
            p.bindText(0, rec.device_id);
            p.bindText(1, date_oss.str());
            p.bindText(2, pairs_json.str());
            p.bindInt(3, rec.mask_events);
            p.bindDouble(4, rec.duration_minutes);
            // The day's hours. rec.patient_hours is the raw ResMed lifetime
            // counter and is bound to machine_hours at the end instead.
            p.bindDouble(5, rec.duration_minutes / 60.0);
            p.bindDouble(6, rec.ahi);
            p.bindDouble(7, rec.hi);
            p.bindDouble(8, rec.ai);
            p.bindDouble(9, rec.oai);
            p.bindDouble(10, rec.cai);
            p.bindDouble(11, rec.uai);
            p.bindDouble(12, rec.rin);
            p.bindDouble(13, rec.csr);
            p.bindDouble(14, rec.mask_press_50);
            p.bindDouble(15, rec.mask_press_95);
            p.bindDouble(16, rec.mask_press_max);
            p.bindDouble(17, rec.leak_50);
            p.bindDouble(18, rec.leak_95);
            p.bindDouble(19, rec.leak_max);
            p.bindDouble(20, rec.spo2_50);
            p.bindDouble(21, rec.spo2_95);
            p.bindDouble(22, rec.resp_rate_50);
            p.bindDouble(23, rec.tid_vol_50);
            p.bindDouble(24, rec.min_vent_50);
            p.bindInt(25, rec.mode);
            p.bindDouble(26, rec.epr_level);
            p.bindDouble(27, rec.pressure_setting);
            p.bindInt(28, rec.fault_device);
            p.bindInt(29, rec.fault_alarm);
            p.bindDouble(30, rec.patient_hours);  // the lifetime counter
            // SDD-026: the same seven indexes and the duration again, into
            // the columns that are the STR's own.
            p.bindDouble(31, rec.ahi);
            p.bindDouble(32, rec.hi);
            p.bindDouble(33, rec.ai);
            p.bindDouble(34, rec.oai);
            p.bindDouble(35, rec.cai);
            p.bindDouble(36, rec.uai);
            p.bindDouble(37, rec.rin);
            p.bindDouble(38, rec.duration_minutes);
            // SDD-033 D1: the STR's percentiles, NULL where the STR has none.
            auto bind_pct = [&](int i, std::optional<double> v) {
                if (v) p.bindDouble(i, *v); else p.bindNull(i);
            };
            bind_pct(39, strPercentile(rec.leak_50, true));
            bind_pct(40, strPercentile(rec.leak_95, true));
            bind_pct(41, strPercentile(rec.mask_press_50, false));
            bind_pct(42, strPercentile(rec.spo2_50, false));
            // SDD-082 B10: the family and the prescribed pressures.
            const StrSettings st = strSettingsOf(rec);
            p.bindInt(43, st.family);
            bind_pct(44, st.apap_min);
            bind_pct(45, st.apap_max);
            bind_pct(46, st.bl_min_epap);
            bind_pct(47, st.bl_max_ipap);
            bind_pct(48, st.bl_ps);
            bind_pct(49, st.bl_ipap);
            bind_pct(50, st.bl_epap);

            mysql_stmt_bind_param(g.stmt, p.data());
            if (mysql_stmt_execute(g.stmt) != 0) {
                std::cerr << "MySQL: saveSTRDailyRecords error: " << mysql_stmt_error(g.stmt) << std::endl;
            }
        }

        exec("COMMIT");
        std::cout << "MySQL: Saved " << records.size() << " STR daily records" << std::endl;
        return true;

    } catch (const std::exception& e) {
        exec("ROLLBACK");
        std::cerr << "MySQL: saveSTRDailyRecords error: " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// getLastSTRDate
// ---------------------------------------------------------------------------

std::optional<std::string> MySQLDatabase::getLastSTRDate(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    const char* sql = "SELECT DATE_FORMAT(MAX(record_date), '%Y-%m-%d') FROM cpap_daily_summary WHERE device_id = ?";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(1);
    p.bindText(0, device_id);
    mysql_stmt_bind_param(g.stmt, p.data());
    mysql_stmt_execute(g.stmt);

    ResultBinder r(1);
    r.bindColString(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0 && !r.colIsNull(0)) {
        return r.colText(0);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// aggregateDailySummaryFromSessions
// ---------------------------------------------------------------------------

bool MySQLDatabase::aggregateDailySummaryFromSessions(const std::string& device_id) {
    return aggregateDailySummary(device_id, "");
}

bool MySQLDatabase::aggregateDailySummaryForNight(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
    return aggregateDailySummary(device_id, fmtTimestamp(session_start));
}

bool MySQLDatabase::aggregateDailySummary(const std::string& device_id,
                                          const std::string& session_start) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    // One night, as on SQLite: a session is saved after every file a burst
    // downloads, and that save must not re-derive the whole history. The
    // extra ? is any time in the night wanted; it is absent for every night.
    const bool one_night = !session_start.empty();
    const std::string the_night = "DATE(DATE_SUB(CAST(? AS DATETIME), INTERVAL 12 HOUR))";
    const std::string of_sessions =
        one_night ? " AND DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)) = " + the_night + " "
                  : " ";
    const std::string of_summary = one_night ? " AND record_date = " + the_night + " " : " ";
    // Every statement here repeats "device_id = ?" then the night filter, so
    // the parameters are that pair (or the device alone), [groups] times over.
    const auto bindGroups = [&](ParamBinder& p, int groups) {
        int i = 0;
        for (int g = 0; g < groups; ++g) {
            p.bindText(i++, device_id);
            if (one_night) p.bindText(i++, session_start);
        }
    };
    const int per_group = one_night ? 2 : 1;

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
             mask_press_50, leak_50, leak_95, spo2_50, epr_level, mode,
             index_kind, index_source, updated_at)
        SELECT
            s.device_id,
            DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)) AS record_date,
            -- SDD-026 as amended 2026-09-13: the night's hours are the sum of
            -- OUR session spans and every index divides by them. Never the
            -- STR's Duration, which counts a mask-on only once it ends and so
            -- froze a live night at its first mask-off.
            ROUND(SUM(s.duration_seconds) / 60.0, 1),
            ROUND(SUM(s.duration_seconds) / 3600.0, 2),
)" + sql::nightIndexColumns("m", "s", DbType::MYSQL) + R"(,
            SUM(COALESCE(m.total_events,0)) AS mask_events,
            '[]' AS mask_pairs,
            -- SDD-033: session means by duration. The percentiles are ours
            -- here; D1 (the STR's on a multi-session night) is the statement
            -- after this one. MySQL leaves an INSERT ... SELECT that reads its
            -- own target undefined: joined here, it stopped updating the night.
            ROUND(COALESCE(
                SUM(CASE WHEN m.avg_mask_pressure > 0 THEN m.avg_mask_pressure * s.duration_seconds END)
                    / NULLIF(SUM(CASE WHEN m.avg_mask_pressure > 0 THEN s.duration_seconds END), 0),
                AVG(NULLIF(m.avg_mask_pressure, 0))), 1),
            -- Issue #38: a leak of 0 is a reading when the session has leak
            -- minutes (an AirSense 11 mostly reads 0). Only a session without
            -- any is "none", which Postgres stores as 0.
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
            -- SDD-024 / SDD-072 D1: the night's kind, as on SQLite (MAX over
            -- text: any ungraded session makes the night ungraded).
            MAX(COALESCE(m.index_kind, 'ahi')),
            'computed',
            NOW()
        FROM cpap_sessions s
        JOIN cpap_session_metrics m ON m.session_id = s.id
        WHERE s.device_id = ?)" + of_sessions + R"(
        GROUP BY s.device_id, DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR))
        ON DUPLICATE KEY UPDATE
            -- SDD-026: ours wins for the index family and the night's
            -- duration, and says so. The STR's copy sits in the _str columns
            -- untouched.
            duration_minutes = VALUES(duration_minutes),
            patient_hours    = VALUES(patient_hours),
            ahi = VALUES(ahi), hi = VALUES(hi), ai = VALUES(ai),
            oai = VALUES(oai), cai = VALUES(cai), uai = VALUES(uai), rin = VALUES(rin),
            index_source     = 'computed',
            mask_events      = VALUES(mask_events),
            -- Leak, pressure and SpO2 are measured by our sessions, so ours
            -- win wherever we have them (2026-09-13) and every re-parse
            -- updates them. Where ours is NULL the row keeps what it has,
            -- which is the STR's when one was read.
            mask_press_50    = COALESCE(VALUES(mask_press_50), mask_press_50),
            leak_50          = COALESCE(VALUES(leak_50), leak_50),
            leak_95          = COALESCE(VALUES(leak_95), leak_95),
            spo2_50          = COALESCE(VALUES(spo2_50), spo2_50),
            -- We do not compute these: mask pairs and mode are placeholders
            -- here and our EPR figure is a pressure, not the machine's level.
            -- Once an STR has written the row (ahi_str is set) they stay.
            mask_pairs       = IF(ahi_str IS NOT NULL, mask_pairs,    VALUES(mask_pairs)),
            epr_level        = IF(ahi_str IS NOT NULL, epr_level,     VALUES(epr_level)),
            mode             = IF(ahi_str IS NOT NULL, mode,          VALUES(mode)),
            updated_at       = NOW()
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) {
        std::cerr << "MySQL: aggregateDailySummaryFromSessions prepare error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }

    ParamBinder p(per_group);
    bindGroups(p, 1);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: aggregateDailySummaryFromSessions error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }

    // SDD-033 D1: on a night of more than one session the percentiles are the
    // STR's. Its own statement, counting sessions in cpap_sessions, so nothing
    // reads cpap_daily_summary while writing it.
    const std::string str_wins = R"(
        UPDATE cpap_daily_summary
           SET leak_50       = COALESCE(leak_50_str, leak_50),
               leak_95       = COALESCE(leak_95_str, leak_95),
               mask_press_50 = COALESCE(mask_press_50_str, mask_press_50),
               spo2_50       = COALESCE(spo2_50_str, spo2_50)
         WHERE device_id = ?)" + of_summary + R"(
           AND (SELECT COUNT(*) FROM cpap_sessions s
                 WHERE s.device_id = cpap_daily_summary.device_id
                   AND DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR))
                       = cpap_daily_summary.record_date) > 1
    )";

    MysqlStmtGuard u;
    u.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(u.stmt, str_wins.c_str(), str_wins.size()) != 0) {
        std::cerr << "MySQL: aggregateDailySummaryFromSessions (STR percentiles) prepare error: "
                  << mysql_stmt_error(u.stmt) << std::endl;
        return false;
    }
    ParamBinder up(per_group);
    bindGroups(up, 1);
    mysql_stmt_bind_param(u.stmt, up.data());
    if (mysql_stmt_execute(u.stmt) != 0) {
        std::cerr << "MySQL: aggregateDailySummaryFromSessions (STR percentiles) error: "
                  << mysql_stmt_error(u.stmt) << std::endl;
        return false;
    }

    // Issue #38: respiratory rate, tidal volume and minute ventilation (the
    // night's median), and mask pressure's 95th percentile and maximum, are
    // ours too, from the per-minute calculated metrics. Without this only an
    // STR ever wrote them, so every night newer than the STR charted as zero.
    // No percentile_cont here, so this is its formula: position p * (n - 1)
    // in the sorted minutes, interpolated between the rows either side, the
    // same number Postgres returns. A joined derived table, not WITH ...
    // UPDATE, which MariaDB does not take. tidal_volume is mL, the column is
    // litres like the STR's. The STR fills a night we have no calculated
    // metrics for.
    const std::string resp = R"(
        UPDATE cpap_daily_summary d
          JOIN (SELECT night,
                       MAX(CASE WHEN k = 'rr'   THEN val END) AS rr,
                       MAX(CASE WHEN k = 'tv'   THEN val END) AS tv,
                       MAX(CASE WHEN k = 'mv'   THEN val END) AS mv,
                       MAX(CASE WHEN k = 'mp95' THEN val END) AS mp95,
                       MAX(CASE WHEN k = 'mp95' THEN mx  END) AS mpmax,
                       MAX(CASE WHEN k = 'tp50' THEN val END) AS tp50,
                       MAX(CASE WHEN k = 'tp95' THEN val END) AS tp95,
                       MAX(CASE WHEN k = 'tp95' THEN mx  END) AS tpmax
                  FROM (SELECT night, k, lo + COALESCE(frac * (hi - lo), 0) AS val, mx
                          FROM (SELECT night, k,
                                       MAX(CASE WHEN rn = FLOOR(pos) + 1 THEN x END) AS lo,
                                       MAX(CASE WHEN rn = FLOOR(pos) + 2 THEN x END) AS hi,
                                       MAX(pos - FLOOR(pos))                         AS frac,
                                       MAX(x)                                        AS mx
                                  FROM (SELECT night, k, x,
                                               ROW_NUMBER() OVER (PARTITION BY night, k ORDER BY x) AS rn,
                                               p * (COUNT(*) OVER (PARTITION BY night, k) - 1)      AS pos
                                          FROM (SELECT DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)) AS night,
                                                       'rr' AS k, 0.5 AS p, c.respiratory_rate AS x
                                                  FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
                                                 WHERE s.device_id = ? AND c.respiratory_rate > 0)" + of_sessions + R"(
                                                UNION ALL
                                                SELECT DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)), 'tv', 0.5, c.tidal_volume
                                                  FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
                                                 WHERE s.device_id = ? AND c.tidal_volume > 0)" + of_sessions + R"(
                                                UNION ALL
                                                SELECT DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)), 'mv', 0.5, c.minute_ventilation
                                                  FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
                                                 WHERE s.device_id = ? AND c.minute_ventilation > 0)" + of_sessions + R"(
                                                UNION ALL
                                                SELECT DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)), 'mp95', 0.95, c.mask_pressure
                                                  FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
                                                 WHERE s.device_id = ? AND c.mask_pressure > 0)" + of_sessions + R"(
                                                UNION ALL
                                                SELECT DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)), 'tp50', 0.5, c.therapy_pressure
                                                  FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
                                                 WHERE s.device_id = ? AND c.therapy_pressure > 0)" + of_sessions + R"(
                                                UNION ALL
                                                SELECT DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)), 'tp95', 0.95, c.therapy_pressure
                                                  FROM cpap_calculated_metrics c JOIN cpap_sessions s ON s.id = c.session_id
                                                 WHERE s.device_id = ? AND c.therapy_pressure > 0)" + of_sessions + R"() v) r
                                 GROUP BY night, k) q) pct
                 GROUP BY night) x
            ON x.night = d.record_date
           SET d.resp_rate_50   = COALESCE(ROUND(x.rr, 1), d.resp_rate_50),
               d.tid_vol_50     = COALESCE(ROUND(x.tv / 1000.0, 3), d.tid_vol_50),
               d.min_vent_50    = COALESCE(ROUND(x.mv, 2), d.min_vent_50),
               d.mask_press_95  = COALESCE(ROUND(x.mp95, 2), d.mask_press_95),
               d.mask_press_max = COALESCE(ROUND(x.mpmax, 2), d.mask_press_max),
               -- Issue #56: the delivered therapy pressure. No STR copy exists,
               -- so a night without calculated metrics keeps NULL.
               d.therapy_press_50  = COALESCE(ROUND(x.tp50, 2), d.therapy_press_50),
               d.therapy_press_95  = COALESCE(ROUND(x.tp95, 2), d.therapy_press_95),
               d.therapy_press_max = COALESCE(ROUND(x.tpmax, 2), d.therapy_press_max)
         WHERE d.device_id = ?)" + of_summary + R"(
    )";

    MysqlStmtGuard rs;
    rs.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(rs.stmt, resp.c_str(), resp.size()) != 0) {
        std::cerr << "MySQL: aggregateDailySummaryFromSessions (respiratory) prepare error: "
                  << mysql_stmt_error(rs.stmt) << std::endl;
        return false;
    }
    ParamBinder rp(7 * per_group);
    bindGroups(rp, 7);
    mysql_stmt_bind_param(rs.stmt, rp.data());
    if (mysql_stmt_execute(rs.stmt) != 0) {
        std::cerr << "MySQL: aggregateDailySummaryFromSessions (respiratory) error: "
                  << mysql_stmt_error(rs.stmt) << std::endl;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// getNightlyMetrics
// ---------------------------------------------------------------------------

std::optional<SessionMetrics> MySQLDatabase::getNightlyMetrics(
    const std::string& device_id,
    const std::chrono::system_clock::time_point& session_start) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    std::string ts = fmtTimestamp(session_start);

    // MySQL version of the nightly aggregation query.
    // sleep_day = DATE(DATE_SUB(session_start, INTERVAL 12 HOUR))
    // SDD-033: events summed (D2), minute figures over the night's minutes
    // (each session hands up a sum and a count), and a multi-session night's
    // leak percentiles from the STR's copy (D1). The AHI is the daily
    // summary's formula (SDD-047 D2). As on SQLite.
    const std::string sql = R"(
        SELECT
            SUM(s.duration_seconds)                          AS total_seconds,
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
            CASE WHEN SUM(s.duration_seconds) > 0
                      AND SUM(sm.avg_event_duration * sm.total_events) IS NOT NULL
                 THEN ROUND(SUM(sm.avg_event_duration * sm.total_events)
                          / SUM(s.duration_seconds) * 100.0, 4)
                 ELSE 0 END                                  AS time_in_apnea_pct,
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
            SUM(c.s_therapy) / NULLIF(SUM(c.n_therapy), 0) AS avg_therapy_pressure,
            -- SDD-024, missed on this engine: without it every night read back
            -- as an AHI, so a Sefam night's apnea-only index was published
            -- under that name. MAX over text, as on the other two backends:
            -- 'ungraded' sorts after 'ahi', so a night holding ANY ungraded
            -- session reads as ungraded.
            MAX(COALESCE(sm.index_kind, 'ahi')) AS index_kind,
            SUM(sm.unclassified_apneas)          AS unclassified_apneas,
            -- SDD-001: the night's desaturations and ODI (sql::nightOdi).
            )" + sql::nightSpo2Drops("sm") + R"(  AS spo2_drops,
            )" + sql::nightOdi("sm", "s") + R"(   AS odi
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
              AND d.record_date = DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR))
        WHERE s.device_id = ?
          AND DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)) = (
              SELECT DATE(DATE_SUB(session_start, INTERVAL 12 HOUR))
              FROM cpap_sessions
              WHERE device_id = ?
                AND session_start BETWEEN DATE_SUB(CAST(? AS DATETIME), INTERVAL 5 SECOND)
                                      AND DATE_ADD(CAST(? AS DATETIME), INTERVAL 5 SECOND)
              LIMIT 1
          )
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) {
        std::cerr << "MySQL: getNightlyMetrics prepare error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return std::nullopt;
    }

    ParamBinder p(4);
    p.bindText(0, device_id);
    p.bindText(1, device_id);
    p.bindText(2, ts);
    p.bindText(3, ts);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: getNightlyMetrics error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return std::nullopt;
    }

    // 39 output columns (indices 0-38; 35 is index_kind, text)
    ResultBinder r(39);
    for (int i = 0; i < 35; ++i) r.bindColDouble(i);
    r.bindColString(35);   // SDD-024 index_kind
    r.bindColDouble(37);   // SDD-001 spo2_drops (a SUM, so a DECIMAL)
    r.bindColDouble(38);   // SDD-001 odi
    // Override int columns
    r.bindColInt(1);   // total_events
    r.bindColInt(2);   // OA
    r.bindColInt(3);   // CA
    r.bindColInt(4);   // hypopneas
    r.bindColInt(5);   // reras
    r.bindColInt(6);   // CA_clear
    r.bindColInt(33);  // therapy_mode
    r.bindColInt(36);  // SDD-047 D2 unclassified apneas

    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) != 0) return std::nullopt;
    if (r.colIsNull(0)) return std::nullopt;  // total_seconds

    // Column order:
    //  0=total_seconds  1=total_events  2=OA  3=CA  4=hyp  5=rera  6=CA_clear
    //  7=avg_evt_dur  8=max_evt_dur  9=usage_hours  10=usage_pct  11=ahi
    // 12=time_apnea_pct  13=avg_leak  14=max_leak  15=avg_rr  16=avg_tv
    // 17=avg_mv  18=avg_it  19=avg_et  20=avg_ie  21=avg_fl  22=fp95  23=pp95
    // 24=avg_mask_pressure  25=avg_epr_pressure  26=avg_snore  27=avg_target_ventilation
    // 28=avg_pressure  29=max_pressure  30=min_pressure
    // 31=leak_p50  32=leak_p95_sess  33=therapy_mode  34=avg_therapy_pressure
    // 35=index_kind (text)  36=unclassified_apneas  37=spo2_drops  38=odi
    SessionMetrics m;
    m.total_events        = r.colInt(1);
    m.ahi                 = r.colDouble(11);
    m.obstructive_apneas  = r.colInt(2);
    m.central_apneas      = r.colInt(3);
    m.hypopneas           = r.colInt(4);
    m.reras               = r.colInt(5);
    m.clear_airway_apneas = r.colInt(6);
    m.unclassified_apneas = r.colIsNull(36) ? 0 : r.colInt(36);

    m.avg_event_duration    = r.colOptDouble(7);
    m.max_event_duration    = r.colOptDouble(8);
    m.time_in_apnea_percent = r.colOptDouble(12);
    m.usage_hours           = r.colOptDouble(9);
    m.usage_percent         = r.colOptDouble(10);
    m.avg_leak_rate         = r.colOptDouble(13);
    m.max_leak_rate         = r.colOptDouble(14);
    m.avg_respiratory_rate  = r.colOptDouble(15);
    m.avg_tidal_volume      = r.colOptDouble(16);
    m.avg_minute_ventilation = r.colOptDouble(17);
    m.avg_inspiratory_time  = r.colOptDouble(18);
    m.avg_expiratory_time   = r.colOptDouble(19);
    m.avg_ie_ratio          = r.colOptDouble(20);
    m.avg_flow_limitation   = r.colOptDouble(21);
    m.flow_p95              = r.colOptDouble(22);
    m.pressure_p95          = r.colOptDouble(23);
    m.avg_pressure          = r.colOptDouble(28);
    m.max_pressure          = r.colOptDouble(29);
    m.min_pressure          = r.colOptDouble(30);
    m.avg_mask_pressure     = r.colOptDouble(24);
    m.avg_epr_pressure      = r.colOptDouble(25);
    m.avg_snore             = r.colOptDouble(26);
    if (!r.colIsNull(27) && r.colDouble(27) > 0)
        m.avg_target_ventilation = r.colDouble(27);
    m.leak_p50              = r.colOptDouble(31);
    m.leak_p95              = r.colOptDouble(32);
    m.therapy_mode          = r.colOptInt(33);
    m.avg_therapy_pressure  = r.colOptDouble(34);   // SDD-030
    if (!r.colIsNull(37))                           // SDD-001
        m.spo2_drops = static_cast<int>(std::lround(r.colDouble(37)));
    m.odi                   = r.colOptDouble(38);
    // SDD-024: an apnea-only index must not come back named AHI.
    m.index_kind = (r.colText(35) == "ungraded") ? SessionMetrics::IndexKind::Ungraded
                                                 : SessionMetrics::IndexKind::AHI;

    return m;
}

// ---------------------------------------------------------------------------
// getMetricsForDateRange
// ---------------------------------------------------------------------------

std::vector<SessionMetrics> MySQLDatabase::getMetricsForDateRange(
    const std::string& device_id, int days_back) {

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return {};

    // Compute cutoff timestamp string. Never before 1970: days_back arrives from
    // a summary request, and on Windows localtime() returns null for a time
    // before the epoch, which fmtTimestamp's put_time then dereferences. 64-bit
    // hours, so a large days_back cannot overflow either.
    const auto cutoff = (std::max)(
        machine_clocks::nowWall(device_id, std::chrono::system_clock::now()) -
            std::chrono::hours(static_cast<long long>(days_back) * 24),
        std::chrono::system_clock::from_time_t(86400));
    std::string cutoff_str = fmtTimestamp(cutoff);

    // One row per sleep-night, same aggregation as getNightlyMetrics
    const std::string sql = R"(
        SELECT
            DATE_FORMAT(DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR)), '%Y-%m-%d') AS sleep_day,
            SUM(s.duration_seconds)                          AS total_seconds,
            -- SDD-033: the same rules as getNightlyMetrics.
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
            SUM(sm.unclassified_apneas)          AS unclassified_apneas,
            -- SDD-072 D1: what getNightlyMetrics gives the same night, its
            -- index kind (SDD-024) and its therapy pressure (SDD-030).
            MAX(COALESCE(sm.index_kind, 'ahi'))  AS index_kind,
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
              AND d.record_date = DATE(DATE_SUB(s.session_start, INTERVAL 12 HOUR))
        WHERE s.device_id = ?
          AND s.session_start >= CAST(? AS DATETIME)
          AND s.session_end IS NOT NULL
        -- By the selected column itself. Grouped by the bare DATE(...) while
        -- selecting DATE_FORMAT(DATE(...)), MySQL 8's default
        -- ONLY_FULL_GROUP_BY refused the whole query.
        GROUP BY sleep_day
        ORDER BY sleep_day ASC
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    // Said, not swallowed: a failure here used to come back as "0 nights",
    // which reads as an empty account rather than a broken query.
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) {
        std::cerr << "MySQL: getMetricsForDateRange prepare error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return {};
    }

    ParamBinder p(2);
    p.bindText(0, device_id);
    p.bindText(1, cutoff_str);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: getMetricsForDateRange error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return {};
    }

    // 33 output columns (0-32; 31 is index_kind, text)
    ResultBinder r(33);
    r.bindColString(0);  // sleep_day
    for (int i = 1; i < 33; ++i) r.bindColDouble(i);
    r.bindColString(31);  // SDD-072 D1: index_kind
    // Override int columns
    r.bindColInt(2);   // total_events
    r.bindColInt(3);   // OA
    r.bindColInt(4);   // CA
    r.bindColInt(5);   // hypopneas
    r.bindColInt(6);   // reras
    r.bindColInt(7);   // CA_clear
    r.bindColInt(29);  // therapy_mode
    r.bindColInt(30);  // unclassified_apneas (issue #78)

    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    std::vector<SessionMetrics> nights;
    while (mysql_stmt_fetch(g.stmt) == 0) {
        if (r.colIsNull(1)) continue;  // total_seconds

        SessionMetrics m;
        m.sleep_day           = r.colText(0);
        m.total_events        = r.colInt(2);
        m.ahi                 = r.colDouble(12);
        m.obstructive_apneas  = r.colInt(3);
        m.central_apneas      = r.colInt(4);
        m.hypopneas           = r.colInt(5);
        m.reras               = r.colInt(6);
        m.clear_airway_apneas = r.colInt(7);

        m.avg_event_duration     = r.colOptDouble(8);
        m.max_event_duration     = r.colOptDouble(9);
        m.usage_hours            = r.colOptDouble(10);
        m.usage_percent          = r.colOptDouble(11);
        m.avg_leak_rate          = r.colOptDouble(13);
        m.max_leak_rate          = r.colOptDouble(14);
        m.avg_respiratory_rate   = r.colOptDouble(15);
        m.avg_tidal_volume       = r.colOptDouble(16);
        m.avg_minute_ventilation = r.colOptDouble(17);
        m.avg_flow_limitation    = r.colOptDouble(18);
        m.pressure_p95           = r.colOptDouble(19);
        m.avg_pressure           = r.colOptDouble(24);
        m.max_pressure           = r.colOptDouble(25);
        m.min_pressure           = r.colOptDouble(26);
        m.avg_mask_pressure      = r.colOptDouble(20);
        m.avg_epr_pressure       = r.colOptDouble(21);
        m.avg_snore              = r.colOptDouble(22);
        if (!r.colIsNull(23) && r.colDouble(23) > 0)
            m.avg_target_ventilation = r.colDouble(23);
        m.leak_p50               = r.colOptDouble(27);
        m.leak_p95               = r.colOptDouble(28);
        m.therapy_mode           = r.colOptInt(29);
        m.unclassified_apneas    = r.colIsNull(30) ? 0 : r.colInt(30);   // issue #78
        m.index_kind = (r.colText(31) == "ungraded") ? SessionMetrics::IndexKind::Ungraded
                                                     : SessionMetrics::IndexKind::AHI;
        m.avg_therapy_pressure   = r.colOptDouble(32);   // SDD-072 D1

        nights.push_back(std::move(m));
    }

    std::cout << "MySQL: getMetricsForDateRange(" << days_back << " days) returned "
              << nights.size() << " nights" << std::endl;
    return nights;
}

// ---------------------------------------------------------------------------
// saveSummary
// ---------------------------------------------------------------------------

bool MySQLDatabase::saveSummary(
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
    if (!conn_) return false;

    const char* sql = R"(
        INSERT INTO cpap_summaries
            (device_id, period, range_start, range_end, nights_count,
             avg_ahi, avg_usage_hours, compliance_pct, summary_text, source)
        VALUES (?, ?, CAST(? AS DATE), CAST(? AS DATE), ?, ?, ?, ?, ?, ?)
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    mysql_stmt_prepare(g.stmt, sql, std::strlen(sql));

    ParamBinder p(10);
    p.bindText(0, device_id);
    p.bindText(1, period);
    p.bindText(2, range_start);
    p.bindText(3, range_end);
    p.bindInt(4, nights_count);
    p.bindDouble(5, avg_ahi);
    p.bindDouble(6, avg_usage_hours);
    p.bindDouble(7, compliance_pct);
    p.bindText(8, summary_text);
    p.bindText(9, source);

    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: saveSummary error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }

    std::cout << "MySQL: Saved " << period << " summary (" << range_start
              << " to " << range_end << ", " << nights_count << " nights)" << std::endl;
    return true;
}

// ---------------------------------------------------------------------------
// Oximetry (O2 Ring)
//
// Ported from SQLiteDatabase/DatabaseService so MQTT sensors, PDF reports and the
// daily aggregation behave identically on every backend. The duration_seconds > 60
// floor on reads drops the stub sessions the ring writes when it is picked up and
// put down again.
// ---------------------------------------------------------------------------

bool MySQLDatabase::saveOximetrySession(const std::string& device_id,
                                        const cpapdash::parser::OximetrySession& session) {
    return saveOximetrySessionFrom(device_id, session, OximetryOrigin{});
}

bool MySQLDatabase::saveOximetrySessionFromImpl(const std::string& device_id,
                                            const cpapdash::parser::OximetrySession& session,
                                            const OximetryOrigin& origin) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) { std::cerr << "MySQL: Not connected" << std::endl; return false; }

    exec("START TRANSACTION");

    // Upsert on filename: re-uploading a night replaces it rather than duplicating.
    const char* sql = R"(
        INSERT INTO oximetry_sessions
            (device_id, filename, start_time, end_time, duration_seconds,
             sample_interval, avg_spo2, min_spo2, spo2_baseline,
             time_below_90, time_below_88, odi_3pct, desat_count,
             avg_hr, min_hr, max_hr, valid_samples, total_samples,
             cpap_session_date, source, device_name)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON DUPLICATE KEY UPDATE
            source            = VALUES(source),
            device_name       = VALUES(device_name),
            start_time        = VALUES(start_time),
            end_time          = VALUES(end_time),
            duration_seconds  = VALUES(duration_seconds),
            sample_interval   = VALUES(sample_interval),
            avg_spo2          = VALUES(avg_spo2),
            min_spo2          = VALUES(min_spo2),
            spo2_baseline     = VALUES(spo2_baseline),
            time_below_90     = VALUES(time_below_90),
            time_below_88     = VALUES(time_below_88),
            odi_3pct          = VALUES(odi_3pct),
            desat_count       = VALUES(desat_count),
            avg_hr            = VALUES(avg_hr),
            min_hr            = VALUES(min_hr),
            max_hr            = VALUES(max_hr),
            valid_samples     = VALUES(valid_samples),
            total_samples     = VALUES(total_samples),
            cpap_session_date = VALUES(cpap_session_date)
    )";

    {
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
            std::cerr << "MySQL: saveOximetrySession prepare error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            exec("ROLLBACK");
            return false;
        }

        std::string start_str = fmtOximetryTimestamp(session.start_time);
        std::string end_str   = fmtOximetryTimestamp(session.end_time);
        std::string date_str  = session.date_str();

        ParamBinder p(21);
        p.bindText(0, device_id);
        p.bindText(1, session.filename);
        p.bindText(2, start_str);
        p.bindText(3, end_str);
        p.bindInt(4, session.duration_seconds);
        p.bindDouble(5, session.sample_interval);
        p.bindDouble(6, session.metrics.avg_spo2);
        p.bindDouble(7, session.metrics.min_spo2);
        p.bindDouble(8, session.metrics.spo2_baseline);
        p.bindDouble(9, session.metrics.time_below_90_pct);
        p.bindDouble(10, session.metrics.time_below_88_pct);
        p.bindDouble(11, session.metrics.odi_3pct);
        p.bindInt(12, session.metrics.desat_count_3pct);
        p.bindDouble(13, session.metrics.avg_hr);
        p.bindInt(14, session.metrics.min_hr);
        p.bindInt(15, session.metrics.max_hr);
        p.bindInt(16, session.metrics.valid_samples);
        p.bindInt(17, session.metrics.total_samples);
        p.bindText(18, date_str);
        p.bindText(19, origin.source);
        p.bindText(20, origin.device_name);
        mysql_stmt_bind_param(g.stmt, p.data());

        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: saveOximetrySession error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            exec("ROLLBACK");
            return false;
        }
    }

    // LAST_INSERT_ID() is unreliable after ON DUPLICATE KEY UPDATE, so resolve the
    // row by its unique key, same as insertSession does.
    int64_t session_id = 0;
    {
        const char* lookup = "SELECT id FROM oximetry_sessions WHERE filename = ?";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        mysql_stmt_prepare(g.stmt, lookup, std::strlen(lookup));

        ParamBinder p(1);
        p.bindText(0, session.filename);
        mysql_stmt_bind_param(g.stmt, p.data());
        mysql_stmt_execute(g.stmt);

        ResultBinder r(1);
        r.bindColInt64(0);
        mysql_stmt_bind_result(g.stmt, r.data());
        mysql_stmt_store_result(g.stmt);
        if (mysql_stmt_fetch(g.stmt) == 0) session_id = r.colInt64(0);
    }

    if (session_id == 0) {
        std::cerr << "MySQL: saveOximetrySession could not resolve session id" << std::endl;
        exec("ROLLBACK");
        return false;
    }

    // Replace samples wholesale so an upsert cannot leave stale rows behind.
    {
        const char* del = "DELETE FROM oximetry_samples WHERE oximetry_session_id = ?";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        mysql_stmt_prepare(g.stmt, del, std::strlen(del));
        ParamBinder p(1);
        p.bindInt64(0, session_id);
        mysql_stmt_bind_param(g.stmt, p.data());
        mysql_stmt_execute(g.stmt);
    }

    if (!session.samples.empty()) {
        const char* ins = R"(
            INSERT INTO oximetry_samples
                (oximetry_session_id, timestamp, spo2, heart_rate,
                 motion, vibration, valid, source)
            VALUES (?, ?, ?, ?, ?, ?, ?, 'vld')
        )";

        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, ins, std::strlen(ins)) != 0) {
            std::cerr << "MySQL: oximetry sample prepare error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            exec("ROLLBACK");
            return false;
        }

        for (const auto& s : session.samples) {
            std::string ts = fmtOximetryTimestamp(s.timestamp);
            ParamBinder p(7);
            p.bindInt64(0, session_id);
            p.bindText(1, ts);
            p.bindInt(2, static_cast<int>(s.spo2));
            p.bindInt(3, static_cast<int>(s.heart_rate));
            p.bindInt(4, static_cast<int>(s.motion));
            p.bindInt(5, static_cast<int>(s.vibration));
            p.bindInt(6, s.valid() ? 1 : 0);
            mysql_stmt_bind_param(g.stmt, p.data());

            if (mysql_stmt_execute(g.stmt) != 0) {
                std::cerr << "MySQL: oximetry sample insert error: "
                          << mysql_stmt_error(g.stmt) << std::endl;
            }
        }
    }

    // The ring's own file for this night has landed: it supersedes the live
    // stand-in the bridge polled into, so that one goes, on this event and in
    // this transaction. The sessions DELETE filters directly rather than
    // through a subquery: MySQL refuses a subquery on the table being deleted.
    // SDD-078: a Garmin night is not the ring's file and leaves it.
    if (!isLiveOximetryFilename(session.filename) && oximetryOriginSupersedesLive(origin.source)) {
        const std::string night = oximetrySleepDay(session.start_time);
        const std::string live_of_night =
            "device_id = ? AND " + sql::isLiveOxiFilename("filename") + " AND " +
            sql::sleepDay("start_time", DbType::MYSQL) + " = CAST(? AS DATE)";
        for (const std::string del : {
                 "DELETE FROM oximetry_samples WHERE oximetry_session_id IN "
                 "(SELECT id FROM oximetry_sessions WHERE " + live_of_night + ")",
                 "DELETE FROM oximetry_sessions WHERE " + live_of_night}) {
            MysqlStmtGuard g;
            g.stmt = mysql_stmt_init(conn_);
            ParamBinder p(2);
            p.bindText(0, device_id);
            p.bindText(1, night);
            if (mysql_stmt_prepare(g.stmt, del.c_str(), del.size()) != 0 ||
                mysql_stmt_bind_param(g.stmt, p.data()) != 0 ||
                mysql_stmt_execute(g.stmt) != 0) {
                std::cerr << "MySQL: superseding the live oximetry session failed: "
                          << mysql_stmt_error(g.stmt) << std::endl;
                exec("ROLLBACK");
                return false;
            }
        }
    }

    exec("COMMIT");
    std::cout << "MySQL: Oximetry session saved (" << session.filename
              << ", " << session.samples.size() << " samples)" << std::endl;
    return true;
}

bool MySQLDatabase::oximetrySessionExists(const std::string& device_id,
                                           const std::string& filename) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const char* sql =
        "SELECT EXISTS(SELECT 1 FROM oximetry_sessions "
        "WHERE device_id = ? AND filename = ?)";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;

    ParamBinder p(2);
    p.bindText(0, device_id);
    p.bindText(1, filename);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return false;

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    bool exists = false;
    if (mysql_stmt_fetch(g.stmt) == 0) exists = r.colInt(0) != 0;
    return exists;
}

bool MySQLDatabase::saveLiveOximetrySample(const std::string& device_id,
                                            std::chrono::system_clock::time_point wall_clock,
                                            int spo2, int hr, int motion) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    // One synthetic session per day collects the live stream. Stamped with the
    // caller's ring wall clock, never NOW(): NOW() is the MySQL server's time
    // zone (UTC in most containers), while every other ring row holds the
    // ring's own wall clock.
    const std::string live_filename = liveOximetryFilename(wall_clock);
    const std::string ts = fmtOximetryTimestamp(wall_clock);

    int64_t session_id = 0;
    {
        const char* sel = "SELECT id FROM oximetry_sessions WHERE device_id = ? AND filename = ?";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        mysql_stmt_prepare(g.stmt, sel, std::strlen(sel));
        ParamBinder p(2);
        p.bindText(0, device_id);
        p.bindText(1, live_filename);
        mysql_stmt_bind_param(g.stmt, p.data());
        mysql_stmt_execute(g.stmt);

        ResultBinder r(1);
        r.bindColInt64(0);
        mysql_stmt_bind_result(g.stmt, r.data());
        mysql_stmt_store_result(g.stmt);
        if (mysql_stmt_fetch(g.stmt) == 0) session_id = r.colInt64(0);
    }

    if (session_id == 0) {
        const char* ins = R"(
            INSERT INTO oximetry_sessions
                (device_id, filename, start_time, end_time, duration_seconds,
                 sample_interval, valid_samples, total_samples)
            VALUES (?, ?, ?, ?, 0, 0, 0, 0)
        )";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        mysql_stmt_prepare(g.stmt, ins, std::strlen(ins));
        ParamBinder p(4);
        p.bindText(0, device_id);
        p.bindText(1, live_filename);
        p.bindText(2, ts);
        p.bindText(3, ts);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: live oximetry session insert error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            return false;
        }
        session_id = static_cast<int64_t>(mysql_insert_id(conn_));
    }

    {
        const char* ins = R"(
            INSERT INTO oximetry_samples
                (oximetry_session_id, timestamp, spo2, heart_rate,
                 motion, vibration, valid, source)
            VALUES (?, ?, ?, ?, ?, 0, 1, 'live')
        )";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        mysql_stmt_prepare(g.stmt, ins, std::strlen(ins));
        ParamBinder p(5);
        p.bindInt64(0, session_id);
        p.bindText(1, ts);
        p.bindInt(2, spo2);
        p.bindInt(3, hr);
        p.bindInt(4, motion);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: live sample insert error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            return false;
        }
    }

    {
        const char* upd = R"(
            UPDATE oximetry_sessions SET
                end_time = ?,
                duration_seconds = TIMESTAMPDIFF(SECOND, start_time, ?),
                total_samples = (SELECT COUNT(*) FROM (
                    SELECT id FROM oximetry_samples WHERE oximetry_session_id = ?
                ) AS t),
                valid_samples = (SELECT COUNT(*) FROM (
                    SELECT id FROM oximetry_samples WHERE oximetry_session_id = ? AND valid = 1
                ) AS v)
            WHERE id = ?
        )";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        mysql_stmt_prepare(g.stmt, upd, std::strlen(upd));
        ParamBinder p(5);
        p.bindText(0, ts);
        p.bindText(1, ts);
        p.bindInt64(2, session_id);
        p.bindInt64(3, session_id);
        p.bindInt64(4, session_id);
        mysql_stmt_bind_param(g.stmt, p.data());
        mysql_stmt_execute(g.stmt);
    }

    return true;
}

IDatabase::OxiSummary MySQLDatabase::getOximetrySummary(
    const std::string& device_id, const std::string& date,
    const std::string& next_day) {

    OxiSummary s;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return s;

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
          AND )" + sql::sleepDay("start_time", DbType::MYSQL) + " = " + sql::castDate(4, DbType::MYSQL) + R"(
          AND duration_seconds > 60
        ORDER BY spot ASC, duration_seconds DESC
        LIMIT 1
    )";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return s;

    ParamBinder p(4);
    p.bindText(0, device_id);
    p.bindText(1, date);
    p.bindText(2, next_day);
    p.bindText(3, sql::nightOfFolder(date));
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return s;

    ResultBinder r(13);
    for (int i = 0; i < 7; ++i) r.bindColDouble(i);
    for (int i = 7; i < 13; ++i) r.bindColInt(i);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) {
        s.found            = true;
        s.avg_spo2         = r.colDouble(0);
        s.min_spo2         = r.colDouble(1);
        s.spo2_baseline    = r.colDouble(2);
        s.odi_3pct         = r.colDouble(3);
        s.time_below_90    = r.colDouble(4);
        s.time_below_88    = r.colDouble(5);
        s.avg_hr           = r.colDouble(6);
        s.min_hr           = r.colInt(7);
        s.max_hr           = r.colInt(8);
        s.valid_samples    = r.colInt(9);
        s.duration_seconds = r.colInt(10);
        s.desat_count      = r.colInt(11);
        s.spot_readings    = r.colInt(12) == 1;   // SDD-098
    }

    return s;
}

IDatabase::OxiRangeSummary MySQLDatabase::getOximetryRangeSummary(
    const std::string& device_id, const std::string& start,
    const std::string& end) {

    OxiRangeSummary s;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return s;

    const char* sql = R"(
        SELECT COUNT(*)                     AS nights,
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

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return s;

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, start);
    p.bindText(2, end);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return s;

    ResultBinder r(6);
    r.bindColInt(0);
    for (int i = 1; i < 6; ++i) r.bindColDouble(i);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) {
        s.nights = r.colInt(0);
        // COUNT(*) is always a row, so nights==0 means "no data", not "no result".
        if (s.nights > 0) {
            s.found        = true;
            s.avg_spo2     = r.colDouble(1);
            s.min_spo2     = r.colDouble(2);
            s.avg_odi      = r.colDouble(3);
            s.avg_below_90 = r.colDouble(4);
            s.avg_hr       = r.colDouble(5);
        }
    }

    return s;
}

std::vector<IDatabase::OxiNightlyPoint> MySQLDatabase::getOximetryNightlySpo2(
    const std::string& device_id, const std::string& start, const std::string& end) {

    std::vector<OxiNightlyPoint> pts;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return pts;

    // SDD-047: one row per night covering every recording of it, the mean
    // weighted by duration and the low the night's lowest. As on SQLite. Every
    // selected column is an aggregate, so ONLY_FULL_GROUP_BY has nothing to
    // reject.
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

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) {
        std::cerr << "MySQL: getOximetryNightlySpo2 prepare error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return pts;
    }

    ParamBinder p(3);
    p.bindText(0, device_id);
    p.bindText(1, start);
    p.bindText(2, end);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return pts;

    ResultBinder r(3);
    r.bindColString(0, 16);
    r.bindColDouble(1);
    r.bindColDouble(2);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    while (mysql_stmt_fetch(g.stmt) == 0) {
        OxiNightlyPoint pt;
        pt.date     = r.colText(0);
        pt.avg_spo2 = r.colIsNull(1) ? 0 : r.colDouble(1);
        pt.min_spo2 = r.colIsNull(2) ? 0 : r.colDouble(2);
        pts.push_back(pt);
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
// MySQL stores booleans as TINYINT(1) 0/1 and timestamps as DATETIME, which are
// read back through DATE_FORMAT so the ISO-ish strings match the other backends.
// ---------------------------------------------------------------------------

namespace {

// "YYYY-MM-DD", "YYYY-MM-DD HH:MM:SS" or "YYYY-MM-DDTHH:MM:SS[Z|+hh:mm]".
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

/// started_using_at is user-supplied and stored VARCHAR, so it may arrive
/// date-only ("2024-03-01"), space-separated, or already ISO-Z. Postgres
/// re-renders it as full ISO-Z on read; normalise here so the column round-trips
/// identically on every backend. "" stays "" (unset).
std::string normalize_started(const std::string& ts) {
    if (ts.empty()) return ts;
    if (ts.size() == 10) return ts + "T00:00:00Z";   // date-only
    if (ts.size() < 19) return ts;
    std::string out = ts.substr(0, 19);
    out[10] = 'T';
    out += 'Z';
    return out;
}

/// Equipment writes accept an ISO-8601 UTC override ("2026-07-19T11:00:00Z") that
/// must land in updated_at verbatim when mirroring a cloud row. A DATETIME column
/// will not take the 'T' separator or the trailing 'Z', so render it as
/// "YYYY-MM-DD HH:MM:SS". "" (no override) and anything that does not parse to
/// that shape return "", which makes the statement's NOW() fallback stamp the
/// current time instead of writing garbage into the column.
std::string eqTsOverride(const std::string& iso) {
    // Shared gate first, so every engine accepts and rejects exactly the same
    // strings; only the wire format differs. MySQL DATETIME will not take the
    // trailing "Z", so the canonical form is rewritten to "YYYY-MM-DD HH:MM:SS".
    const std::string canon = IDatabase::sanitizeUpdatedAtOverride(iso);
    if (canon.empty()) return {};
    std::string out = canon.substr(0, 19);
    out[10] = ' ';
    return out;
}

/// mysql_stmt_init + prepare with the file's usual error logging.
bool eqPrepare(MYSQL* conn, MysqlStmtGuard& g, const std::string& sql, const char* who) {
    g.stmt = mysql_stmt_init(conn);
    if (!g.stmt) {
        std::cerr << "MySQL: " << who << " stmt_init failed: " << mysql_error(conn) << std::endl;
        return false;
    }
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) {
        std::cerr << "MySQL: " << who << " prepare error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return true;
}

/// SELECT EXISTS(...) with a single int parameter.
bool eqExistsById(MYSQL* conn, const char* sql, int id, const char* who) {
    MysqlStmtGuard g;
    if (!eqPrepare(conn, g, sql, who)) return false;

    ParamBinder p(1);
    p.bindInt(0, id);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: " << who << " error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    bool exists = false;
    if (mysql_stmt_fetch(g.stmt) == 0) exists = r.colInt(0) != 0;
    return exists;
}

// MySQL reports 0 affected rows when an UPDATE writes identical values (and
// updated_at = NOW() has only second resolution), whereas SQLite counts matched
// rows. Treat "no change but the row is still there" as success so all three
// backends agree.
bool eqUpdateSucceeded(MYSQL* conn, MYSQL_STMT* stmt, const char* exists_sql,
                       int id, const char* who) {
    if (mysql_stmt_affected_rows(stmt) > 0) return true;
    return eqExistsById(conn, exists_sql, id, who);
}

// ISO-8601 UTC with a trailing Z, byte-identical to what SQLite and Postgres
// emit: the sync layer does last-write-wins by comparing these strings, so the
// shape has to match exactly. 'T' and 'Z' are literals (no % prefix).
const char* kEqTsFmt = "'%Y-%m-%dT%H:%i:%sZ'";

const std::string kTypeCols =
    "id, type_key, label, category, default_replace_after_days, is_system, active";

const std::string kProfileCols =
    std::string("id, client_uuid, name, active, deleted, ")
    + "DATE_FORMAT(created_at, " + kEqTsFmt + "), "
    + "DATE_FORMAT(updated_at, " + kEqTsFmt + ")";

const std::string kItemCols =
    std::string("id, profile_id, client_uuid, type_key, category, brand, model, variant, ")
    + "started_using_at, replace_after_days, notes, active, deleted, "
    + "DATE_FORMAT(created_at, " + kEqTsFmt + "), "
    + "DATE_FORMAT(updated_at, " + kEqTsFmt + ")";

// Column buffers are sized in BYTES, but the schema is utf8mb4 and the widths
// are CHARACTERS -- a multi-byte value would be silently truncated on fetch, so
// every text buffer below is 4 bytes per declared character.
constexpr size_t kUtf8mb4 = 4;

void bindTypeRow(ResultBinder& r) {
    r.bindColInt(0);                          // id
    r.bindColString(1, 64 * kUtf8mb4);        // type_key
    r.bindColStringN(2, 128 * kUtf8mb4);      // label
    r.bindColString(3, 32 * kUtf8mb4);        // category
    r.bindColInt(4);              // default_replace_after_days (nullable)
    r.bindColInt(5);              // is_system
    r.bindColInt(6);              // active
}

IDatabase::EquipmentType parseTypeRow(const ResultBinder& r) {
    IDatabase::EquipmentType t;
    t.id                         = r.colInt(0);
    t.type_key                   = r.colText(1);
    t.label                      = r.colText(2);
    t.category                   = r.colText(3);
    t.default_replace_after_days = r.colIsNull(4) ? -1 : r.colInt(4);
    t.is_system                  = r.colInt(5) != 0;
    t.active                     = r.colInt(6) != 0;
    return t;
}

void bindProfileRow(ResultBinder& r) {
    r.bindColInt(0);                          // id
    r.bindColString(1, 64 * kUtf8mb4);        // client_uuid
    r.bindColStringN(2, 128 * kUtf8mb4);      // name
    r.bindColInt(3);                          // active
    r.bindColInt(4);                          // deleted
    r.bindColString(5, 32);                   // created_at (ASCII ISO-8601)
    r.bindColString(6, 32);                   // updated_at (ASCII ISO-8601)
}

IDatabase::EquipmentProfile parseProfileRow(const ResultBinder& r) {
    IDatabase::EquipmentProfile p;
    p.id          = r.colInt(0);
    p.client_uuid = r.colText(1);
    p.name        = r.colText(2);
    p.active      = r.colInt(3) != 0;
    p.deleted     = r.colInt(4) != 0;
    p.created_at  = r.colText(5);
    p.updated_at  = r.colText(6);
    return p;
}

void bindItemRow(ResultBinder& r) {
    r.bindColInt(0);                          // id
    r.bindColInt(1);                          // profile_id
    r.bindColString(2, 64 * kUtf8mb4);        // client_uuid
    r.bindColString(3, 64 * kUtf8mb4);        // type_key
    r.bindColString(4, 32 * kUtf8mb4);        // category
    r.bindColStringN(5, 128 * kUtf8mb4);      // brand
    r.bindColStringN(6, 128 * kUtf8mb4);      // model
    r.bindColStringN(7, 128 * kUtf8mb4);      // variant
    r.bindColString(8, 32);                   // started_using_at (ASCII ISO-8601)
    r.bindColInt(9);                          // replace_after_days (nullable)
    r.bindColStringN(10, 1000 * kUtf8mb4);    // notes (VARCHAR(1000) utf8mb4)
    r.bindColInt(11);                         // active
    r.bindColInt(12);                         // deleted
    r.bindColString(13, 32);                  // created_at (ASCII ISO-8601)
    r.bindColString(14, 32);                  // updated_at (ASCII ISO-8601)
}

IDatabase::EquipmentItem parseItemRow(const ResultBinder& r) {
    IDatabase::EquipmentItem it;
    it.id                 = r.colInt(0);
    it.profile_id         = r.colInt(1);
    it.client_uuid        = r.colText(2);
    it.type_key           = r.colText(3);
    it.category           = r.colText(4);
    it.brand              = r.colText(5);
    it.model              = r.colText(6);
    it.variant            = r.colText(7);
    it.started_using_at   = normalize_started(r.colText(8));
    it.started_epoch      = iso_to_epoch(it.started_using_at);
    it.replace_after_days = r.colIsNull(9) ? -1 : r.colInt(9);
    it.notes              = r.colText(10);
    it.active             = r.colInt(11) != 0;
    it.deleted            = r.colInt(12) != 0;
    it.created_at         = r.colText(13);
    it.updated_at         = r.colText(14);
    return it;
}

} // namespace

// -- Types --------------------------------------------------------------------

std::vector<IDatabase::EquipmentType> MySQLDatabase::listEquipmentTypes() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentType> out;
    if (!conn_) return out;

    const std::string sql = "SELECT " + kTypeCols +
        " FROM cpap_equipment_types WHERE active = 1"
        " ORDER BY is_system DESC, id";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "listEquipmentTypes")) return out;

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: listEquipmentTypes error: " << mysql_stmt_error(g.stmt) << std::endl;
        return out;
    }

    ResultBinder r(7);
    bindTypeRow(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    while (mysql_stmt_fetch(g.stmt) == 0) out.push_back(parseTypeRow(r));
    return out;
}

std::optional<IDatabase::EquipmentType>
MySQLDatabase::resolveEquipmentType(const std::string& type_key) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    // Deliberately NOT filtered on active: an item may still reference a type
    // the user has since retired, and SupplyStatus needs its default interval.
    const std::string sql = "SELECT " + kTypeCols +
        " FROM cpap_equipment_types WHERE type_key = ?";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "resolveEquipmentType")) return std::nullopt;

    ParamBinder p(1);
    p.bindText(0, type_key);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: resolveEquipmentType error: " << mysql_stmt_error(g.stmt) << std::endl;
        return std::nullopt;
    }

    ResultBinder r(7);
    bindTypeRow(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) return parseTypeRow(r);
    return std::nullopt;
}

int MySQLDatabase::addEquipmentType(const EquipmentType& t) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;

    const char* sql = R"(
        INSERT INTO cpap_equipment_types
            (type_key, label, category, default_replace_after_days, is_system, active)
        VALUES (?, ?, ?, ?, ?, ?)
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "addEquipmentType")) return -1;

    ParamBinder p(6);
    p.bindText(0, t.type_key);
    p.bindText(1, t.label);
    p.bindText(2, t.category);
    p.bindDaysOrNull(3, t.default_replace_after_days);
    p.bindInt(4, t.is_system ? 1 : 0);
    p.bindInt(5, t.active ? 1 : 0);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        // Duplicate type_key lands here (UNIQUE constraint)
        std::cerr << "MySQL: addEquipmentType error: " << mysql_stmt_error(g.stmt) << std::endl;
        return -1;
    }
    return static_cast<int>(mysql_stmt_insert_id(g.stmt));
}

bool MySQLDatabase::updateEquipmentType(int id, const EquipmentType& t) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    // is_system is never reassigned by an update, and on a seeded row type_key
    // and category are pinned as well: renaming the 'machine' type would orphan
    // every item referencing it.
    const char* sql = R"(
        UPDATE cpap_equipment_types SET
            type_key = CASE WHEN is_system = 1 THEN type_key ELSE ? END,
            label    = ?,
            category = CASE WHEN is_system = 1 THEN category ELSE ? END,
            default_replace_after_days = ?, active = ?,
            updated_at = NOW()
        WHERE id = ?
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "updateEquipmentType")) return false;

    ParamBinder p(6);
    p.bindText(0, t.type_key);
    p.bindText(1, t.label);
    p.bindText(2, t.category);
    p.bindDaysOrNull(3, t.default_replace_after_days);
    p.bindInt(4, t.active ? 1 : 0);
    p.bindInt(5, id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: updateEquipmentType error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return eqUpdateSucceeded(conn_, g.stmt,
        "SELECT EXISTS(SELECT 1 FROM cpap_equipment_types WHERE id = ?)",
        id, "updateEquipmentType");
}

bool MySQLDatabase::deleteEquipmentType(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    // Soft delete, and never a seeded system row.
    const char* sql = R"(
        UPDATE cpap_equipment_types
           SET active = 0, updated_at = NOW()
         WHERE id = ? AND is_system = 0
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "deleteEquipmentType")) return false;

    ParamBinder p(1);
    p.bindInt(0, id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: deleteEquipmentType error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return eqUpdateSucceeded(conn_, g.stmt,
        "SELECT EXISTS(SELECT 1 FROM cpap_equipment_types WHERE id = ? AND is_system = 0)",
        id, "deleteEquipmentType");
}

// -- Profiles -----------------------------------------------------------------

std::vector<IDatabase::EquipmentProfile>
MySQLDatabase::listEquipmentProfiles(bool include_deleted) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentProfile> out;
    if (!conn_) return out;

    const std::string sql = "SELECT " + kProfileCols +
        " FROM cpap_equipment_profiles WHERE (deleted = 0 OR ? = 1) ORDER BY id";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "listEquipmentProfiles")) return out;

    ParamBinder p(1);
    p.bindInt(0, include_deleted ? 1 : 0);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: listEquipmentProfiles error: " << mysql_stmt_error(g.stmt) << std::endl;
        return out;
    }

    ResultBinder r(7);
    bindProfileRow(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    while (mysql_stmt_fetch(g.stmt) == 0) out.push_back(parseProfileRow(r));
    return out;
}

std::optional<IDatabase::EquipmentProfile> MySQLDatabase::getEquipmentProfile(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    const std::string sql = "SELECT " + kProfileCols +
        // A tombstoned profile must read as absent: this is the controller's
        // existence check, not a sync accessor.
        " FROM cpap_equipment_profiles WHERE id = ? AND deleted = 0";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "getEquipmentProfile")) return std::nullopt;

    ParamBinder p(1);
    p.bindInt(0, id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: getEquipmentProfile error: " << mysql_stmt_error(g.stmt) << std::endl;
        return std::nullopt;
    }

    ResultBinder r(7);
    bindProfileRow(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) return parseProfileRow(r);
    return std::nullopt;
}

int MySQLDatabase::upsertEquipmentProfile(const EquipmentProfile& p,
                                          const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;

    const std::string ts = eqTsOverride(updated_at_override);

    if (p.id > 0) {
        const char* sql = R"(
            UPDATE cpap_equipment_profiles SET
                client_uuid = ?, name = ?, active = ?, deleted = ?,
                updated_at = COALESCE(NULLIF(?, ''), NOW())
            WHERE id = ?
        )";

        MysqlStmtGuard g;
        if (!eqPrepare(conn_, g, sql, "upsertEquipmentProfile")) return -1;

        ParamBinder b(6);
        b.bindTextOrNull(0, p.client_uuid);
        b.bindText(1, p.name);
        b.bindInt(2, p.active ? 1 : 0);
        b.bindInt(3, p.deleted ? 1 : 0);
        b.bindText(4, ts);
        b.bindInt(5, p.id);
        mysql_stmt_bind_param(g.stmt, b.data());

        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: upsertEquipmentProfile error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            return -1;
        }
        return eqUpdateSucceeded(conn_, g.stmt,
            "SELECT EXISTS(SELECT 1 FROM cpap_equipment_profiles WHERE id = ?)",
            p.id, "upsertEquipmentProfile") ? p.id : -1;
    }

    const char* sql = R"(
        INSERT INTO cpap_equipment_profiles
            (client_uuid, name, active, deleted, updated_at)
        VALUES (?, ?, ?, ?, COALESCE(NULLIF(?, ''), NOW()))
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "upsertEquipmentProfile")) return -1;

    ParamBinder b(5);
    b.bindTextOrNull(0, p.client_uuid);
    b.bindText(1, p.name);
    b.bindInt(2, p.active ? 1 : 0);
    b.bindInt(3, p.deleted ? 1 : 0);
    b.bindText(4, ts);
    mysql_stmt_bind_param(g.stmt, b.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: upsertEquipmentProfile error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return -1;
    }
    return static_cast<int>(mysql_stmt_insert_id(g.stmt));
}

bool MySQLDatabase::tombstoneEquipmentProfile(int id,
                                              const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const std::string ts = eqTsOverride(updated_at_override);

    // Soft cascade: the FK cascade only fires on a hard DELETE, so the items of a
    // tombstoned profile are tombstoned explicitly. Clearing active as well frees
    // the one-live-machine slot for the profile.
    const char* sql_profile = R"(
        UPDATE cpap_equipment_profiles
           SET deleted = 1, active = 0,
               updated_at = COALESCE(NULLIF(?, ''), NOW())
         WHERE id = ? AND deleted = 0
    )";
    const char* sql_items = R"(
        UPDATE cpap_equipment_items
           SET deleted = 1, active = 0,
               updated_at = COALESCE(NULLIF(?, ''), NOW())
         WHERE profile_id = ? AND deleted = 0
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql_profile, "tombstoneEquipmentProfile")) return false;

    ParamBinder p(2);
    p.bindText(0, ts);
    p.bindInt(1, id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: tombstoneEquipmentProfile error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    // deleted flips 0 -> 1, so a matched row always reports as affected here.
    if (mysql_stmt_affected_rows(g.stmt) == 0) return false;

    MysqlStmtGuard gi;
    if (eqPrepare(conn_, gi, sql_items, "tombstoneEquipmentProfile items")) {
        ParamBinder pi(2);
        pi.bindText(0, ts);
        pi.bindInt(1, id);
        mysql_stmt_bind_param(gi.stmt, pi.data());
        if (mysql_stmt_execute(gi.stmt) != 0) {
            std::cerr << "MySQL: tombstoneEquipmentProfile items error: "
                      << mysql_stmt_error(gi.stmt) << std::endl;
        }
    }
    return true;
}

int MySQLDatabase::ensureDefaultEquipmentProfile() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;

    const char* sql = R"(
        SELECT id FROM cpap_equipment_profiles WHERE deleted = 0
        ORDER BY active DESC, id LIMIT 1
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "ensureDefaultEquipmentProfile")) return -1;

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: ensureDefaultEquipmentProfile error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return -1;
    }

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) return r.colInt(0);

    EquipmentProfile p;
    p.name = "My CPAP";
    int id = upsertEquipmentProfile(p, "");  // local write: stamp now()
    if (id > 0) {
        std::cout << "MySQL: Created default equipment profile 'My CPAP' (id "
                  << id << ")" << std::endl;
    }
    return id;
}

// -- Items --------------------------------------------------------------------

std::vector<IDatabase::EquipmentItem> MySQLDatabase::listEquipmentItems(bool include_history) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<EquipmentItem> out;
    if (!conn_) return out;

    // Tombstones stay hidden either way; include_history adds retired rows.
    const std::string sql = "SELECT " + kItemCols +
        " FROM cpap_equipment_items"
        " WHERE deleted = 0 AND (active = 1 OR ? = 1)"
        " ORDER BY CASE WHEN category = 'machine' THEN 0 ELSE 1 END, id";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "listEquipmentItems")) return out;

    ParamBinder p(1);
    p.bindInt(0, include_history ? 1 : 0);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: listEquipmentItems error: " << mysql_stmt_error(g.stmt) << std::endl;
        return out;
    }

    ResultBinder r(15);
    bindItemRow(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    while (mysql_stmt_fetch(g.stmt) == 0) out.push_back(parseItemRow(r));
    return out;
}

std::optional<IDatabase::EquipmentItem> MySQLDatabase::getEquipmentItem(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    const std::string sql = "SELECT " + kItemCols +
        // Tombstones read as absent (see getEquipmentProfile).
        " FROM cpap_equipment_items WHERE id = ? AND deleted = 0";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "getEquipmentItem")) return std::nullopt;

    ParamBinder p(1);
    p.bindInt(0, id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: getEquipmentItem error: " << mysql_stmt_error(g.stmt) << std::endl;
        return std::nullopt;
    }

    ResultBinder r(15);
    bindItemRow(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    if (mysql_stmt_fetch(g.stmt) == 0) return parseItemRow(r);
    return std::nullopt;
}

bool MySQLDatabase::profileHasMachine(int profile_id, int exclude_item_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    // MySQL has no partial unique index, so this IS the enforcement of the
    // one-live-machine-per-profile rule on this backend.
    const char* sql = R"(
        SELECT EXISTS(
            SELECT 1 FROM cpap_equipment_items
             WHERE profile_id = ? AND category = 'machine'
               AND active = 1 AND deleted = 0
               AND id <> ?
        )
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "profileHasMachine")) return false;

    ParamBinder p(2);
    p.bindInt(0, profile_id);
    p.bindInt(1, exclude_item_id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: profileHasMachine error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }

    ResultBinder r(1);
    r.bindColInt(0);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    bool has = false;
    if (mysql_stmt_fetch(g.stmt) == 0) has = r.colInt(0) != 0;
    return has;
}

int MySQLDatabase::upsertEquipmentItem(const EquipmentItem& item,
                                       const std::string& updated_at_override) {
    // An empty category is resolved from the type before anything is written --
    // storing '' would make category = 'machine' never match and silently disable
    // the one-machine-per-profile rule. Unknown types fall back to 'accessory'.
    std::string category = item.category;
    if (category.empty()) {
        if (auto t = resolveEquipmentType(item.type_key)) category = t->category;
        if (category.empty()) category = "accessory";
    }

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;

    const std::string ts = eqTsOverride(updated_at_override);

    // NOTE: unlike SQLite/Postgres there is no DB-level backstop for the
    // one-live-machine rule here -- MySQL cannot express a partial unique index.
    // Callers must consult profileHasMachine() before writing a machine row.
    if (item.id > 0) {
        const char* sql = R"(
            UPDATE cpap_equipment_items SET
                profile_id = ?, client_uuid = ?, type_key = ?, category = ?,
                brand = ?, model = ?, variant = ?, started_using_at = ?,
                replace_after_days = ?, notes = ?, active = ?, deleted = ?,
                updated_at = COALESCE(NULLIF(?, ''), NOW())
            WHERE id = ?
        )";

        MysqlStmtGuard g;
        if (!eqPrepare(conn_, g, sql, "upsertEquipmentItem")) return -1;

        ParamBinder p(14);
        p.bindInt(0, item.profile_id);
        p.bindTextOrNull(1, item.client_uuid);
        p.bindText(2, item.type_key);
        p.bindText(3, category);
        p.bindText(4, item.brand);
        p.bindText(5, item.model);
        p.bindText(6, item.variant);
        p.bindTextOrNull(7, item.started_using_at);
        p.bindDaysOrNull(8, item.replace_after_days);
        p.bindText(9, item.notes);
        p.bindInt(10, item.active ? 1 : 0);
        p.bindInt(11, item.deleted ? 1 : 0);
        p.bindText(12, ts);
        p.bindInt(13, item.id);
        mysql_stmt_bind_param(g.stmt, p.data());

        if (mysql_stmt_execute(g.stmt) != 0) {
            std::cerr << "MySQL: upsertEquipmentItem error: "
                      << mysql_stmt_error(g.stmt) << std::endl;
            return -1;
        }
        return eqUpdateSucceeded(conn_, g.stmt,
            "SELECT EXISTS(SELECT 1 FROM cpap_equipment_items WHERE id = ?)",
            item.id, "upsertEquipmentItem") ? item.id : -1;
    }

    const char* sql = R"(
        INSERT INTO cpap_equipment_items
            (profile_id, client_uuid, type_key, category, brand, model, variant,
             started_using_at, replace_after_days, notes, active, deleted, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?,
                COALESCE(NULLIF(?, ''), NOW()))
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "upsertEquipmentItem")) return -1;

    ParamBinder p(13);
    p.bindInt(0, item.profile_id);
    p.bindTextOrNull(1, item.client_uuid);
    p.bindText(2, item.type_key);
    p.bindText(3, category);
    p.bindText(4, item.brand);
    p.bindText(5, item.model);
    p.bindText(6, item.variant);
    p.bindTextOrNull(7, item.started_using_at);
    p.bindDaysOrNull(8, item.replace_after_days);
    p.bindText(9, item.notes);
    p.bindInt(10, item.active ? 1 : 0);
    p.bindInt(11, item.deleted ? 1 : 0);
    p.bindText(12, ts);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: upsertEquipmentItem error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return -1;
    }
    return static_cast<int>(mysql_stmt_insert_id(g.stmt));
}

bool MySQLDatabase::tombstoneEquipmentItem(int id,
                                           const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const char* sql = R"(
        UPDATE cpap_equipment_items
           SET deleted = 1, active = 0,
               updated_at = COALESCE(NULLIF(?, ''), NOW())
         WHERE id = ? AND deleted = 0
    )";

    MysqlStmtGuard g;
    if (!eqPrepare(conn_, g, sql, "tombstoneEquipmentItem")) return false;

    ParamBinder p(2);
    p.bindText(0, eqTsOverride(updated_at_override));
    p.bindInt(1, id);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: tombstoneEquipmentItem error: "
                  << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    // deleted flips 0 -> 1, so a matched row always reports as affected here.
    return mysql_stmt_affected_rows(g.stmt) > 0;
}

// -- Generic query ------------------------------------------------------------

int MySQLDatabase::insertReturningId(const std::string& sql,
                                    const std::vector<std::string>& params) {
    // MySQL has no RETURNING at all, so the id comes from the connection.
    // mysql_insert_id is per-CONNECTION, so the insert and the read have to be
    // one critical section or a concurrent insert lands between them and this
    // returns the other row's id. mutex_ is recursive, so holding it across
    // executeQuery is safe and is what makes the pair atomic.
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;
    executeQuery(sql, params);
    const my_ulonglong id = mysql_insert_id(conn_);
    return id > 0 ? static_cast<int>(id) : -1;
}

// SDD-039 D1: the checked door. Runs the same query and reports whether it ran,
// reading the error executeQuery() records below.
IDatabase::QueryOutcome MySQLDatabase::executeQueryChecked(
    const std::string& sql, const std::vector<std::string>& params) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);   // recursive: executeQuery locks too
    last_query_error_.clear();
    QueryOutcome out;
    out.rows = executeQuery(sql, params);
    if (!last_query_error_.empty()) {
        out.ok = false;
        out.error = last_query_error_;
    }
    return out;
}

Json::Value MySQLDatabase::executeQuery(const std::string& sql,
                                        const std::vector<std::string>& params) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    Json::Value arr(Json::arrayValue);
    if (!conn_) {
        last_query_error_ = "no database connection";
        health::model().databaseFailed();   // SDD-084: not answering
        return arr;
    }

    MYSQL_STMT* stmt = mysql_stmt_init(conn_);
    if (!stmt) {
        last_query_error_ = "mysql_stmt_init failed";
        health::model().databaseFailed();
        return arr;
    }
    // SDD-084: the client's own errors (2000 to 2999: the server gone, the
    // connection lost or refused) are the database not answering; a server
    // error (a statement it refused) is the server answering.
    auto tellHealth = [stmt] {
        const unsigned int e = mysql_stmt_errno(stmt);
        if (e >= 2000 && e < 3000) health::model().databaseFailed();
        else health::model().databaseAnswered();
    };

    // RAII cleanup
    struct StmtClose { MYSQL_STMT* s; ~StmtClose() { mysql_stmt_close(s); } } guard{stmt};

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0) {
        // SDD-039 D1: remembered so executeQueryChecked() can tell a caller that
        // this query did not run, instead of handing back an empty result that
        // reads as "no data".
        last_query_error_ = mysql_stmt_error(stmt) ? mysql_stmt_error(stmt) : "prepare failed";
        std::cerr << "MySQL::executeQuery prepare error: " << last_query_error_ << std::endl;
        tellHealth();
        return arr;
    }

    // Bind input params (all as strings)
    std::vector<MYSQL_BIND> in_binds(params.size());
    std::vector<unsigned long> param_lengths(params.size());
    memset(in_binds.data(), 0, sizeof(MYSQL_BIND) * params.size());
    for (size_t i = 0; i < params.size(); ++i) {
        param_lengths[i] = params[i].size();
        in_binds[i].buffer_type = MYSQL_TYPE_STRING;
        in_binds[i].buffer = const_cast<char*>(params[i].c_str());
        in_binds[i].buffer_length = params[i].size();
        in_binds[i].length = &param_lengths[i];
    }
    if (!params.empty()) {
        mysql_stmt_bind_param(stmt, in_binds.data());
    }

    if (mysql_stmt_execute(stmt) != 0) {
        std::cerr << "MySQL::executeQuery execute error: " << mysql_stmt_error(stmt) << std::endl;
        tellHealth();
        return arr;
    }
    health::model().databaseAnswered();

    // Get result metadata
    MYSQL_RES* meta = mysql_stmt_result_metadata(stmt);
    if (!meta) return arr;  // no result set (not a SELECT)

    unsigned int num_cols = mysql_num_fields(meta);
    MYSQL_FIELD* fields = mysql_fetch_fields(meta);

    // Collect column names
    std::vector<std::string> col_names(num_cols);
    for (unsigned int c = 0; c < num_cols; ++c) {
        col_names[c] = fields[c].name;
    }

    // Bind output buffers (all as strings)
    std::vector<MYSQL_BIND> out_binds(num_cols);
    std::vector<std::vector<char>> buffers(num_cols, std::vector<char>(4096));
    std::vector<unsigned long> lengths(num_cols);
    // Not a vector: where my_bool aliases to bool (Oracle MySQL 8+),
    // std::vector<bool> is the bitset specialisation and &nulls[c] would not
    // yield an addressable my_bool* for MYSQL_BIND::is_null.
    std::unique_ptr<my_bool[]> nulls(new my_bool[num_cols]());
    memset(out_binds.data(), 0, sizeof(MYSQL_BIND) * num_cols);
    for (unsigned int c = 0; c < num_cols; ++c) {
        out_binds[c].buffer_type = MYSQL_TYPE_STRING;
        out_binds[c].buffer = buffers[c].data();
        out_binds[c].buffer_length = buffers[c].size();
        out_binds[c].length = &lengths[c];
        out_binds[c].is_null = &nulls[c];
    }
    mysql_stmt_bind_result(stmt, out_binds.data());
    mysql_stmt_store_result(stmt);

    while (mysql_stmt_fetch(stmt) == 0) {
        Json::Value obj;
        for (unsigned int c = 0; c < num_cols; ++c) {
            if (nulls[c]) {
                obj[col_names[c]] = Json::nullValue;
            } else {
                obj[col_names[c]] = std::string(buffers[c].data(), lengths[c]);
            }
        }
        arr.append(obj);
    }

    mysql_free_result(meta);
    return arr;
}

// ---------------------------------------------------------------------------
// SDD-007: cleaning schedules
//
// Storage only. Due state is computed on read by computeCleaningStatus, never
// persisted, so there is no cached column to go stale.
// ---------------------------------------------------------------------------

namespace {
constexpr const char* kCleaningCols =
    "id, profile_id, item_id, client_uuid, task_key, label, interval_days, "
    "time_minutes, start_date, enabled, last_done_at, deleted, created_at, updated_at";

// Binds the 14 columns above, in order, so list/get cannot drift apart.
void bindCleaningCols(ResultBinder& r) {
    r.bindColInt(0);            // id
    r.bindColInt(1);            // profile_id
    r.bindColInt(2);            // item_id
    r.bindColString(3, 64);     // client_uuid
    r.bindColString(4, 32);     // task_key
    r.bindColString(5, 64);     // label
    r.bindColInt(6);            // interval_days
    r.bindColInt(7);            // time_minutes
    r.bindColString(8, 16);     // start_date
    r.bindColInt(9);            // enabled
    r.bindColString(10, 32);    // last_done_at
    r.bindColInt(11);           // deleted
    r.bindColString(12, 32);    // created_at
    r.bindColString(13, 32);    // updated_at
}

IDatabase::CleaningTask readCleaningRow(const ResultBinder& r) {
    IDatabase::CleaningTask t;
    t.id            = r.colInt(0);
    t.profile_id    = r.colInt(1);
    t.item_id       = r.colIsNull(2) ? 0 : r.colInt(2);
    t.client_uuid   = r.colIsNull(3) ? "" : r.colText(3);
    t.task_key      = r.colText(4);
    t.label         = r.colText(5);
    t.interval_days = r.colInt(6);
    t.time_minutes  = r.colInt(7);
    t.start_date    = r.colText(8);
    t.enabled       = r.colInt(9) != 0;
    t.last_done_at  = r.colIsNull(10) ? "" : r.colText(10);
    t.deleted       = r.colInt(11) != 0;
    t.created_at    = r.colIsNull(12) ? "" : r.colText(12);
    t.updated_at    = r.colIsNull(13) ? "" : r.colText(13);
    t.start_date_epoch = iso_to_epoch(t.start_date);
    t.last_done_epoch  = t.last_done_at.empty() ? 0 : iso_to_epoch(t.last_done_at);
    return t;
}
}  // namespace

std::vector<IDatabase::CleaningTaskType> MySQLDatabase::listCleaningTaskTypes() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CleaningTaskType> out;
    if (!conn_) return out;

    const char* sql =
        "SELECT id, task_key, label, applies_to_type_key, default_interval_days, "
        "is_system, active FROM cleaning_task_types WHERE active = 1 ORDER BY id";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return out;
    if (mysql_stmt_execute(g.stmt) != 0) return out;

    ResultBinder r(7);
    r.bindColInt(0);
    r.bindColString(1, 32);
    r.bindColString(2, 64);
    r.bindColString(3, 32);
    r.bindColInt(4);
    r.bindColInt(5);
    r.bindColInt(6);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);

    while (mysql_stmt_fetch(g.stmt) == 0) {
        CleaningTaskType t;
        t.id                    = r.colInt(0);
        t.task_key              = r.colText(1);
        t.label                 = r.colText(2);
        t.applies_to_type_key   = r.colIsNull(3) ? "" : r.colText(3);
        t.default_interval_days = r.colInt(4);
        t.is_system             = r.colInt(5) != 0;
        t.active                = r.colInt(6) != 0;
        out.push_back(t);
    }
    return out;
}

std::vector<IDatabase::CleaningTask> MySQLDatabase::listCleaningTasks(int profile_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CleaningTask> out;
    if (!conn_) return out;

    // profile_id 0 means every profile; tombstones never surface.
    std::string sql = std::string("SELECT ") + kCleaningCols +
                      " FROM cleaning_tasks WHERE deleted = 0";
    if (profile_id > 0) sql += " AND profile_id = ?";
    sql += " ORDER BY id";

    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return out;

    ParamBinder p(profile_id > 0 ? 1 : 0);
    if (profile_id > 0) {
        p.bindInt(0, profile_id);
        mysql_stmt_bind_param(g.stmt, p.data());
    }
    if (mysql_stmt_execute(g.stmt) != 0) return out;

    ResultBinder r(14);
    bindCleaningCols(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    while (mysql_stmt_fetch(g.stmt) == 0) out.push_back(readCleaningRow(r));
    return out;
}

std::optional<IDatabase::CleaningTask> MySQLDatabase::getCleaningTask(int id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    std::string sql = std::string("SELECT ") + kCleaningCols +
                      " FROM cleaning_tasks WHERE id = ?";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return std::nullopt;

    ParamBinder p(1);
    p.bindInt(0, id);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return std::nullopt;

    ResultBinder r(14);
    bindCleaningCols(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    if (mysql_stmt_fetch(g.stmt) != 0) return std::nullopt;
    return readCleaningRow(r);
}

int MySQLDatabase::upsertCleaningTask(const CleaningTask& t,
                                      const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;

    const std::string ts = updated_at_override;

    if (t.id > 0) {
        const char* sql = R"(
            UPDATE cleaning_tasks
               SET profile_id = ?, item_id = ?, client_uuid = NULLIF(?, ''),
                   task_key = ?, label = ?, interval_days = ?, time_minutes = ?,
                   start_date = ?, enabled = ?,
                   updated_at = COALESCE(NULLIF(?, ''), NOW())
             WHERE id = ? AND deleted = 0
        )";
        MysqlStmtGuard g;
        g.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return -1;

        ParamBinder p(11);
        p.bindInt(0, t.profile_id);
        if (t.item_id > 0) p.bindInt(1, t.item_id); else p.bindNull(1);
        p.bindText(2, t.client_uuid);
        p.bindText(3, t.task_key);
        p.bindText(4, t.label);
        p.bindInt(5, t.interval_days);
        p.bindInt(6, t.time_minutes);
        p.bindText(7, t.start_date);
        p.bindInt(8, t.enabled ? 1 : 0);
        p.bindText(9, ts);
        p.bindInt(10, t.id);
        mysql_stmt_bind_param(g.stmt, p.data());
        if (mysql_stmt_execute(g.stmt) != 0) return -1;
        return mysql_stmt_affected_rows(g.stmt) > 0 ? t.id : -1;
    }

    // MySQL has NO partial indexes, so the "one live task per (profile, key)"
    // rule that SQLite and PostgreSQL get from a UNIQUE ... WHERE NOT deleted
    // index has to be enforced here instead. Same call this repo already makes
    // for the one-machine-per-profile rule (see MySQLDatabase.h). A plain UNIQUE
    // KEY would be wrong: it would also count tombstones, so deleting a task
    // would permanently block its key from being used again.
    {
        const char* dup =
            "SELECT 1 FROM cleaning_tasks "
            "WHERE profile_id = ? AND task_key = ? AND deleted = 0 LIMIT 1";
        MysqlStmtGuard dg;
        dg.stmt = mysql_stmt_init(conn_);
        if (mysql_stmt_prepare(dg.stmt, dup, std::strlen(dup)) == 0) {
            ParamBinder dp(2);
            dp.bindInt(0, t.profile_id);
            dp.bindText(1, t.task_key);
            mysql_stmt_bind_param(dg.stmt, dp.data());
            if (mysql_stmt_execute(dg.stmt) == 0) {
                ResultBinder dr(1);
                dr.bindColInt(0);
                mysql_stmt_bind_result(dg.stmt, dr.data());
                mysql_stmt_store_result(dg.stmt);
                if (mysql_stmt_fetch(dg.stmt) == 0) return -1;   // already exists
            }
        }
    }

    const char* sql = R"(
        INSERT INTO cleaning_tasks
            (profile_id, item_id, client_uuid, task_key, label, interval_days,
             time_minutes, start_date, enabled, created_at, updated_at)
        VALUES (?, ?, NULLIF(?, ''), ?, ?, ?, ?, ?, ?,
                COALESCE(NULLIF(?, ''), NOW()), COALESCE(NULLIF(?, ''), NOW()))
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return -1;

    ParamBinder p(11);
    p.bindInt(0, t.profile_id);
    if (t.item_id > 0) p.bindInt(1, t.item_id); else p.bindNull(1);
    p.bindText(2, t.client_uuid);
    p.bindText(3, t.task_key);
    p.bindText(4, t.label);
    p.bindInt(5, t.interval_days);
    p.bindInt(6, t.time_minutes);
    p.bindText(7, t.start_date);
    p.bindInt(8, t.enabled ? 1 : 0);
    p.bindText(9, ts);
    p.bindText(10, ts);
    mysql_stmt_bind_param(g.stmt, p.data());

    if (mysql_stmt_execute(g.stmt) != 0) {
        // A duplicate (profile_id, task_key) lands here, which is what makes
        // /suggest idempotent rather than duplicating the same task.
        return -1;
    }
    return static_cast<int>(mysql_insert_id(conn_));
}

bool MySQLDatabase::tombstoneCleaningTask(int id,
                                          const std::string& updated_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const char* sql = R"(
        UPDATE cleaning_tasks
           SET deleted = 1, enabled = 0,
               updated_at = COALESCE(NULLIF(?, ''), NOW())
         WHERE id = ? AND deleted = 0
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;

    ParamBinder p(2);
    p.bindText(0, updated_at_override);
    p.bindInt(1, id);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return false;
    return mysql_stmt_affected_rows(g.stmt) > 0;
}

bool MySQLDatabase::markCleaningTaskDone(int id, const std::string& done_at_override) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;

    const char* sql = R"(
        UPDATE cleaning_tasks
           SET last_done_at = COALESCE(NULLIF(?, ''), NOW()),
               updated_at   = COALESCE(NULLIF(?, ''), NOW())
         WHERE id = ? AND deleted = 0
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, std::strlen(sql)) != 0) return false;

    ParamBinder p(3);
    p.bindText(0, done_at_override);
    p.bindText(1, done_at_override);
    p.bindInt(2, id);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return false;
    return mysql_stmt_affected_rows(g.stmt) > 0;
}

// ---------------------------------------------------------------------------
// Sync folder ledger (SDD-008)
// ---------------------------------------------------------------------------

namespace {
constexpr const char* kSyncFolderCols =
    "date_folder, files_listed, complete, stable, last_total_size, "
    "last_file_count, str_due, str_day, sidecars_due, resync_size, resync_count";

// Binds the 10 columns above, in order, so list/get cannot drift apart.
void bindSyncFolderCols(ResultBinder& r) {
    r.bindColString(0, 16);   // date_folder
    r.bindColInt(1);          // files_listed
    r.bindColInt(2);          // complete
    r.bindColInt(3);          // stable
    r.bindColInt64(4);        // last_total_size
    r.bindColInt(5);          // last_file_count
    r.bindColInt(6);          // str_due
    r.bindColString(7, 16);   // str_day
    r.bindColInt(8);          // sidecars_due
    r.bindColInt64(9);        // resync_size
    r.bindColInt(10);         // resync_count
}

FolderLedger readSyncFolderRow(const ResultBinder& r) {
    FolderLedger f;
    f.date_folder     = r.colText(0);
    f.files_listed    = r.colInt(1) != 0;
    f.complete        = r.colInt(2) != 0;
    f.stable          = r.colInt(3) != 0;
    f.last_total_size = r.colInt64(4);
    f.last_file_count = r.colInt(5);
    f.str_due         = r.colInt(6) != 0;
    f.str_day         = r.colIsNull(7) ? "" : r.colText(7);
    f.sidecars_due    = r.colInt(8) != 0;
    f.resync_size     = r.colInt64(9);
    f.resync_count    = r.colInt(10);
    return f;
}
} // namespace

std::vector<FolderLedger> MySQLDatabase::listSyncFolders() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FolderLedger> out;
    if (!conn_) return out;

    const std::string sql = std::string("SELECT ") + kSyncFolderCols +
                            " FROM cpap_sync_folders ORDER BY date_folder";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return out;
    if (mysql_stmt_execute(g.stmt) != 0) return out;

    ResultBinder r(11);
    bindSyncFolderCols(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    while (mysql_stmt_fetch(g.stmt) == 0) out.push_back(readSyncFolderRow(r));
    return out;
}

std::optional<FolderLedger> MySQLDatabase::getSyncFolder(const std::string& date_folder) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;

    const std::string sql = std::string("SELECT ") + kSyncFolderCols +
                            " FROM cpap_sync_folders WHERE date_folder = ?";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return std::nullopt;

    ParamBinder p(1);
    p.bindText(0, date_folder);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return std::nullopt;

    ResultBinder r(11);
    bindSyncFolderCols(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    if (mysql_stmt_fetch(g.stmt) != 0) return std::nullopt;
    return readSyncFolderRow(r);
}

bool MySQLDatabase::upsertSyncFolder(const FolderLedger& f) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_ || f.date_folder.empty()) return false;

    // Upsert on the natural key: a re-scan of the same night updates in place
    // rather than accumulating rows.
    const char* sql = R"(
        INSERT INTO cpap_sync_folders
            (date_folder, files_listed, complete, stable, last_total_size,
             last_file_count, str_due, str_day, sidecars_due, resync_size, resync_count)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON DUPLICATE KEY UPDATE
            files_listed    = VALUES(files_listed),
            complete        = VALUES(complete),
            stable          = VALUES(stable),
            last_total_size = VALUES(last_total_size),
            last_file_count = VALUES(last_file_count),
            str_due         = VALUES(str_due),
            str_day         = VALUES(str_day),
            sidecars_due    = VALUES(sidecars_due),
            resync_size     = VALUES(resync_size),
            resync_count    = VALUES(resync_count)
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, strlen(sql)) != 0) return false;

    ParamBinder p(11);
    p.bindText(0, f.date_folder);
    p.bindInt(1, f.files_listed ? 1 : 0);
    p.bindInt(2, f.complete ? 1 : 0);
    p.bindInt(3, f.stable ? 1 : 0);
    p.bindInt64(4, f.last_total_size);
    p.bindInt(5, f.last_file_count);
    p.bindInt(6, f.str_due ? 1 : 0);
    p.bindTextOrNull(7, f.str_day);
    p.bindInt(8, f.sidecars_due ? 1 : 0);
    p.bindInt64(9, f.resync_size);
    p.bindInt(10, f.resync_count);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: upsertSyncFolder error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return true;
}

// ── platform SDD-059 D5: what CpapDash has acknowledged ──────────────────────

namespace {
constexpr const char* kCpapDashSentCols =
    "root, path, machine, acked_to, acked_md5, updated_at, source";
constexpr int kCpapDashSentColCount = 7;

void bindCpapDashSentCols(ResultBinder& r) {
    r.bindColString(0, 1024);   // root
    r.bindColString(1, 1024);   // path
    r.bindColString(2, 256);    // machine
    r.bindColInt64(3);          // acked_to
    r.bindColString(4, 64);     // acked_md5
    r.bindColString(5, 64);     // updated_at
    r.bindColString(6, 32);     // source (SDD-079 D3), NULL before 7.0.0
}

IDatabase::CpapDashSent readCpapDashSentRow(const ResultBinder& r) {
    IDatabase::CpapDashSent s;
    s.root       = r.colText(0);
    s.path       = r.colText(1);
    s.machine    = r.colText(2);
    s.acked_to   = r.colInt64(3);
    s.acked_md5  = r.colText(4);
    s.updated_at = r.colText(5);
    s.source     = r.colText(6);
    return s;
}
} // namespace

std::optional<IDatabase::CpapDashSent> MySQLDatabase::getCpapDashSent(const std::string& root,
                                                                      const std::string& path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return std::nullopt;
    const std::string sql = std::string("SELECT ") + kCpapDashSentCols +
                            " FROM cpapdash_sent WHERE root = ? AND path = ?";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return std::nullopt;
    ParamBinder p(2);
    p.bindText(0, root);
    p.bindText(1, path);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return std::nullopt;
    ResultBinder r(kCpapDashSentColCount);
    bindCpapDashSentCols(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    if (mysql_stmt_fetch(g.stmt) != 0) return std::nullopt;
    return readCpapDashSentRow(r);
}

std::vector<IDatabase::CpapDashSent> MySQLDatabase::listCpapDashSent(const std::string& root) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CpapDashSent> out;
    if (!conn_) return out;
    const std::string sql = std::string("SELECT ") + kCpapDashSentCols + " FROM cpapdash_sent" +
                            (root.empty() ? "" : " WHERE root = ?") + " ORDER BY root, path";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return out;
    ParamBinder p(1);
    if (!root.empty()) {
        p.bindText(0, root);
        mysql_stmt_bind_param(g.stmt, p.data());
    }
    if (mysql_stmt_execute(g.stmt) != 0) return out;
    ResultBinder r(kCpapDashSentColCount);
    bindCpapDashSentCols(r);
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    while (mysql_stmt_fetch(g.stmt) == 0) out.push_back(readCpapDashSentRow(r));
    return out;
}

bool MySQLDatabase::upsertCpapDashSent(const CpapDashSent& row) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_ || row.root.empty() || row.path.empty()) return false;
    const char* sql = R"(
        INSERT INTO cpapdash_sent (root, path, machine, acked_to, acked_md5, updated_at, source)
        VALUES (?, ?, ?, ?, ?, ?, ?)
        ON DUPLICATE KEY UPDATE
            machine    = VALUES(machine),
            acked_to   = VALUES(acked_to),
            acked_md5  = VALUES(acked_md5),
            updated_at = VALUES(updated_at),
            source     = VALUES(source)
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, strlen(sql)) != 0) return false;
    ParamBinder p(7);
    p.bindText(0, row.root);
    p.bindText(1, row.path);
    p.bindText(2, row.machine);
    p.bindInt64(3, row.acked_to);
    p.bindText(4, row.acked_md5);
    p.bindText(5, row.updated_at);
    p.bindTextOrNull(6, row.source);   // SDD-079 D3: "" is NULL
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: upsertCpapDashSent error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return true;
}

bool MySQLDatabase::clearCpapDashSent(const std::string& root) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return false;
    const std::string sql =
        std::string("DELETE FROM cpapdash_sent") + (root.empty() ? "" : " WHERE root = ?");
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql.c_str(), sql.size()) != 0) return false;
    ParamBinder p(1);
    if (!root.empty()) {
        p.bindText(0, root);
        mysql_stmt_bind_param(g.stmt, p.data());
    }
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: clearCpapDashSent error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return true;
}

// ── SDD-086 D4: prisma run cursors ──────────────────────────────────────────

std::vector<IDatabase::PrismaCursor> MySQLDatabase::prismaCursors(const std::string& device_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<PrismaCursor> out;
    if (!conn_) return out;
    const char* sql =
        "SELECT run, file, night, session_start, position, done, file_size, file_mtime_ns, closed"
        " FROM cpap_prisma_cursors WHERE device_id = ? ORDER BY run, file";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, strlen(sql)) != 0) return out;
    ParamBinder p(1);
    p.bindText(0, device_id);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return out;
    ResultBinder r(9);
    r.bindColString(0, 512);   // run
    r.bindColString(1, 64);    // file
    r.bindColString(2, 32);    // night
    r.bindColString(3, 64);    // session_start
    r.bindColInt64(4);         // position
    r.bindColInt64(5);         // done
    r.bindColInt64(6);         // file_size
    r.bindColInt64(7);         // file_mtime_ns
    r.bindColInt64(8);         // closed
    mysql_stmt_bind_result(g.stmt, r.data());
    mysql_stmt_store_result(g.stmt);
    while (mysql_stmt_fetch(g.stmt) == 0) {
        PrismaCursor c;
        c.run           = r.colText(0);
        c.file          = r.colText(1);
        c.night         = r.colText(2);
        c.session_start = r.colText(3);
        c.position      = r.colInt64(4);
        c.done          = r.colInt64(5);
        c.file_size     = r.colInt64(6);
        c.file_mtime_ns = r.colInt64(7);
        c.closed        = r.colInt64(8) != 0;
        out.push_back(std::move(c));
    }
    return out;
}

bool MySQLDatabase::upsertPrismaCursor(const std::string& device_id, const PrismaCursor& c) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_ || device_id.empty() || c.run.empty() || c.file.empty()) return false;
    const char* sql = R"(
        INSERT INTO cpap_prisma_cursors
            (device_id, run, file, night, session_start, position, done, file_size, file_mtime_ns,
             closed, updated_at)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, NOW())
        ON DUPLICATE KEY UPDATE
            night         = VALUES(night),
            session_start = VALUES(session_start),
            position      = VALUES(position),
            done          = VALUES(done),
            file_size     = VALUES(file_size),
            file_mtime_ns = VALUES(file_mtime_ns),
            closed        = VALUES(closed),
            updated_at    = NOW()
    )";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, strlen(sql)) != 0) return false;
    ParamBinder p(10);
    p.bindText(0, device_id);
    p.bindText(1, c.run);
    p.bindText(2, c.file);
    p.bindText(3, c.night);
    p.bindText(4, c.session_start);
    p.bindInt64(5, c.position);
    p.bindInt64(6, c.done);
    p.bindInt64(7, c.file_size);
    p.bindInt64(8, c.file_mtime_ns);
    p.bindInt(9, c.closed ? 1 : 0);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) {
        std::cerr << "MySQL: upsertPrismaCursor error: " << mysql_stmt_error(g.stmt) << std::endl;
        return false;
    }
    return true;
}

int MySQLDatabase::deletePrismaCursors(const std::string& device_id, const std::string& night) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!conn_) return -1;
    const char* sql = "DELETE FROM cpap_prisma_cursors WHERE device_id = ? AND night = ?";
    MysqlStmtGuard g;
    g.stmt = mysql_stmt_init(conn_);
    if (mysql_stmt_prepare(g.stmt, sql, strlen(sql)) != 0) return -1;
    ParamBinder p(2);
    p.bindText(0, device_id);
    p.bindText(1, night);
    mysql_stmt_bind_param(g.stmt, p.data());
    if (mysql_stmt_execute(g.stmt) != 0) return -1;
    return static_cast<int>(mysql_stmt_affected_rows(g.stmt));
}


// ── SDD-092: a stored night tells the web UI ────────────────────────────────
// As in SQLiteDatabase: one frame per committed write; replaceNight's steps
// stay quiet inside the night's transaction and replaceNight sends it after.

bool MySQLDatabase::saveSession(const CPAPSession& session) {
    const bool ok = saveSessionImpl(session);
    if (ok && !night_txn_) liveChanged("night", {{"device_id", session.device_id}});
    return ok;
}

bool MySQLDatabase::markSessionCompleted(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start) {
    const bool ok = markSessionCompletedImpl(device_id, session_start);
    if (ok && !night_txn_) liveChanged("night", {{"device_id", device_id}});
    return ok;
}

bool MySQLDatabase::markSessionCompletedAt(
    const std::string& device_id, const std::chrono::system_clock::time_point& session_start,
    const std::chrono::system_clock::time_point& session_end) {
    const bool ok = markSessionCompletedAtImpl(device_id, session_start, session_end);
    if (ok && !night_txn_) liveChanged("night", {{"device_id", device_id}});
    return ok;
}

IDatabase::NightReplaceResult MySQLDatabase::replaceNight(
    const std::string& device_id, const std::string& date_folder,
    const std::vector<NightSessionWrite>& sessions) {
    auto r = replaceNightImpl(device_id, date_folder, sessions);
    if (r.ok) liveChanged("night", {{"device_id", device_id}, {"date", date_folder}});
    return r;
}

IDatabase::RemoveNightResult MySQLDatabase::removeNight(const std::string& device_id,
                                                        const std::string& night) {
    auto r = removeNightImpl(device_id, night);
    if (r.ok) liveChanged("night", {{"device_id", device_id}, {"date", night}});
    return r;
}

bool MySQLDatabase::restoreNight(const std::string& device_id, const std::string& night) {
    const bool ok = restoreNightImpl(device_id, night);
    if (ok) liveChanged("night", {{"device_id", device_id}, {"date", night}});
    return ok;
}

bool MySQLDatabase::saveSTRDailyRecords(const std::vector<STRDailyRecord>& records) {
    const bool ok = saveSTRDailyRecordsImpl(records);
    if (ok && !records.empty())
        liveChanged("night", {{"device_id", records.front().device_id}});
    return ok;
}

bool MySQLDatabase::saveOximetrySessionFrom(const std::string& device_id,
                                            const cpapdash::parser::OximetrySession& session,
                                            const OximetryOrigin& origin) {
    const bool ok = saveOximetrySessionFromImpl(device_id, session, origin);
    if (ok) liveChanged("oximetry", {{"device_id", device_id}});
    return ok;
}

} // namespace hms_cpap

#endif // WITH_MYSQL
