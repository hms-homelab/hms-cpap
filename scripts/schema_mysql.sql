-- HMS-CPAP Database Schema — MySQL/MariaDB
--
-- MySQL schema is auto-created by HMS-CPAP on first run.
-- This file is provided for reference and manual database setup.
--
-- Version: 3.2.0
-- Date: 2026-04-02

-- Device registry
CREATE TABLE IF NOT EXISTS cpap_devices (
    device_id       VARCHAR(255) PRIMARY KEY,
    device_name     VARCHAR(255),
    serial_number   VARCHAR(255),
    model_id        INT DEFAULT 0,
    version_id      INT DEFAULT 0,
    last_seen       DATETIME DEFAULT NOW(),
    created_at      DATETIME DEFAULT NOW()
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- CPAP Sessions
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
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE INDEX idx_cpap_sessions_device ON cpap_sessions(device_id);
CREATE INDEX idx_cpap_sessions_start ON cpap_sessions(device_id, session_start);

-- Session metrics (one row per session)
-- cpap_session_files (SDD-014): which files actually make up a session.
-- rel_path is indexed with a length prefix: a 512-char VARCHAR exceeds InnoDB's
-- key limit on utf8mb4.
CREATE TABLE IF NOT EXISTS cpap_session_files (
    id          INT AUTO_INCREMENT PRIMARY KEY,
    session_id  INT NOT NULL,
    kind        VARCHAR(8) NOT NULL,
    rel_path    VARCHAR(512) NOT NULL,
    UNIQUE KEY uq_session_file (session_id, rel_path(255)),
    KEY idx_session_files_session (session_id),
    KEY idx_session_files_path (rel_path(255))
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS cpap_session_metrics (
    id                     INT AUTO_INCREMENT PRIMARY KEY,
    session_id             INT NOT NULL UNIQUE,
    total_events           INT DEFAULT 0,
    ahi                    DOUBLE DEFAULT 0,
    -- SDD-024: see schema_sqlite.sql. 'ahi' | 'ungraded', defaulting to 'ahi'.
    index_kind             VARCHAR(16) DEFAULT 'ahi',
    obstructive_apneas     INT DEFAULT 0,
    central_apneas         INT DEFAULT 0,
    hypopneas              INT DEFAULT 0,
    reras                  INT DEFAULT 0,
    clear_airway_apneas    INT DEFAULT 0,
    -- SDD-047 D2: see schema_sqlite.sql. NULL until counted.
    unclassified_apneas    INT,
    avg_event_duration     DOUBLE,
    max_event_duration     DOUBLE,
    time_in_apnea_percent  DOUBLE,
    avg_spo2               DOUBLE,
    min_spo2               DOUBLE,
    spo2_drops             INT,
    odi                    DOUBLE,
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
    created_at             DATETIME DEFAULT NOW(),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Breathing summaries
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
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Breath-by-breath detail (zero-crossing detection)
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
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Events
CREATE TABLE IF NOT EXISTS cpap_events (
    id                INT AUTO_INCREMENT PRIMARY KEY,
    session_id        INT NOT NULL,
    event_type        VARCHAR(64),
    event_timestamp   DATETIME NOT NULL,
    duration_seconds  DOUBLE DEFAULT 0,
    details           TEXT,
    UNIQUE KEY uq_session_event_ts (session_id, event_timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Vitals
CREATE TABLE IF NOT EXISTS cpap_vitals (
    id          INT AUTO_INCREMENT PRIMARY KEY,
    session_id  INT NOT NULL,
    timestamp   DATETIME NOT NULL,
    spo2        DOUBLE,
    heart_rate  INT,
    UNIQUE KEY uq_session_vital_ts (session_id, timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Calculated metrics (per-minute)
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
    therapy_pressure     DOUBLE,  -- SDD-030: PLD Press (IPAP on a bi-level)
    UNIQUE KEY uq_session_calc_ts (session_id, timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- STR daily summary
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
    ahi               DOUBLE, hi DOUBLE, ai DOUBLE, oai DOUBLE, cai DOUBLE, uai DOUBLE,
    -- SDD-024: see schema_sqlite.sql.
    index_kind        VARCHAR(16) DEFAULT 'ahi',
    -- SDD-026: the STR's own copy of the indexes and duration; the shared
    -- columns are ours wherever the night has sessions. index_source is
    -- 'computed' or 'str'.
    ahi_str           DOUBLE, hi_str DOUBLE, ai_str DOUBLE, oai_str DOUBLE, cai_str DOUBLE, uai_str DOUBLE,
    rin_str           DOUBLE,
    duration_minutes_str DOUBLE,
    index_source      VARCHAR(16),
    -- SDD-033 D1: the STR's copy of the percentiles our sessions also fill;
    -- on a night of more than one session they are the night's.
    leak_50_str       DOUBLE,
    leak_95_str       DOUBLE,
    mask_press_50_str DOUBLE,
    spo2_50_str       DOUBLE,
    rin               DOUBLE, csr DOUBLE,
    mask_press_50     DOUBLE, mask_press_95 DOUBLE, mask_press_max DOUBLE,
    -- Issue #56: the delivered therapy pressure (PLD Press), ours only.
    therapy_press_50  DOUBLE, therapy_press_95 DOUBLE, therapy_press_max DOUBLE,
    leak_50          DOUBLE, leak_95 DOUBLE, leak_max DOUBLE,
    -- SDD-085: a machine's own leak figure whose unit is not confirmed (a
    -- prisma over Bluetooth), never in the L/min leak columns.
    leak_raw_50      DOUBLE, leak_raw_95 DOUBLE, leak_raw_max DOUBLE,
    spo2_50           DOUBLE, spo2_95 DOUBLE,
    resp_rate_50      DOUBLE, tid_vol_50 DOUBLE, min_vent_50 DOUBLE,
    mode              INT, epr_level DOUBLE, pressure_setting DOUBLE,
    fault_device      INT DEFAULT 0,
    fault_alarm       INT DEFAULT 0,
    created_at        DATETIME DEFAULT NOW(),
    updated_at        DATETIME DEFAULT NOW() ON UPDATE NOW(),
    UNIQUE KEY uq_device_date (device_id, record_date)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- AI-generated summaries
-- SDD-020: what ResMed's own servers say about the same nights. Deliberately a
-- separate table from cpap_daily_summary, which is what OUR parser read off the
-- card; joining the two for display is the point, mixing them would destroy the
-- provenance that makes the comparison mean anything.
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
    -- 0 when ResMed returned an all-zero night: they have NO DATA for that
    -- date, which is not the same as a night with no therapy.
    has_data         INT DEFAULT 0,
    fetched_at       DATETIME DEFAULT NOW()
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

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
    source          VARCHAR(16) NOT NULL DEFAULT 'llm',   -- SDD-013: 'llm' or 'local'
    created_at      DATETIME NOT NULL DEFAULT NOW()
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE INDEX idx_cpap_summaries_device_period
    ON cpap_summaries(device_id, period, range_end DESC);

-- =============================================================================
-- Sleep Stage Inference (Phase 20)
-- =============================================================================

-- Per-epoch sleep stage predictions (30s epochs)
CREATE TABLE IF NOT EXISTS cpap_sleep_stages (
    id                 INT AUTO_INCREMENT PRIMARY KEY,
    session_id         INT NOT NULL,
    epoch_start_ts     DATETIME(3) NOT NULL,
    epoch_duration_sec INT NOT NULL DEFAULT 30,
    stage              TINYINT NOT NULL,         -- 0=Wake 1=Light 2=Deep 3=REM
    confidence         FLOAT NOT NULL,
    provisional        TINYINT(1) NOT NULL DEFAULT 0,
    model_version      VARCHAR(64) NOT NULL,
    UNIQUE KEY uq_session_epoch (session_id, epoch_start_ts),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE INDEX idx_cpap_sleep_stages_session
    ON cpap_sleep_stages(session_id);

-- =============================================================================
-- SDD-004: Equipment profiles + supplies
-- =============================================================================
-- Local-first mirror of the cloud model (hms-cpapdash-api SDD-035), minus
-- user_id: hms-cpap is single-household. A profile ("setup") owns exactly one
-- machine plus its accessories; supply wear is COMPUTED on read, never stored.
-- client_uuid exists only so optional cloud sync is idempotent; it is unused
-- offline. Keep this in lockstep with MySQLDatabase::createSchema().
--
-- started_using_at is VARCHAR, not DATETIME, on purpose: it is an ISO-8601
-- string that must round-trip byte-for-byte with the SQLite/Postgres backends
-- and the phone app so all three compute identical due dates.

-- Catalog: seeded system defaults + user customs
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
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Named setups. MySQL UNIQUE allows repeated NULLs, so uq_eq_profile_uuid is
-- exactly the "UNIQUE WHERE client_uuid IS NOT NULL" the other backends express
-- as a partial index.
CREATE TABLE IF NOT EXISTS cpap_equipment_profiles (
    id           INT AUTO_INCREMENT PRIMARY KEY,
    client_uuid  VARCHAR(64),
    name         VARCHAR(128) NOT NULL,
    active       TINYINT(1) DEFAULT 1,
    deleted      TINYINT(1) DEFAULT 0,
    created_at   DATETIME DEFAULT NOW(),
    updated_at   DATETIME DEFAULT NOW() ON UPDATE NOW(),
    UNIQUE KEY uq_eq_profile_uuid (client_uuid)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- The gear; category is denormalized from the type.
-- HARD RULE "at most one live machine per profile" CANNOT be an index here:
-- MySQL has no partial/filtered indexes. IDatabase::profileHasMachine() is the
-- portable application guard the controller calls before any machine write.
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
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Seed the six system types verbatim from the app's supply_defaults.dart, so
-- local, cloud and the phone app all compute the same due dates.
-- INSERT IGNORE + UNIQUE(type_key) makes this idempotent.
INSERT IGNORE INTO cpap_equipment_types
    (type_key, label, category, default_replace_after_days, is_system)
VALUES
    ('machine',    'Machine',    'machine',   NULL, 1),
    ('mask',       'Mask',       'accessory',   90, 1),
    ('tubing',     'Tubing',     'accessory',   90, 1),
    ('filter',     'Filter',     'accessory',   30, 1),
    ('humidifier', 'Humidifier', 'accessory',  180, 1),
    ('headgear',   'Headgear',   'accessory',  180, 1);

-- ── SDD-007: cleaning schedules ──────────────────────────────────────────────
-- The WASH half of equipment upkeep, deliberately separate from supplies: a mask
-- is REPLACED every 90 days and WIPED every day, and one interval cannot mean
-- both. Mirrors hms-cpapdash-api SDD-043 minus user_id (single household).
-- The seven presets are seeded verbatim from that SDD so a user running both
-- stacks sees one vocabulary.

CREATE TABLE IF NOT EXISTS cleaning_task_types (
    id                    INT AUTO_INCREMENT PRIMARY KEY,
    task_key              VARCHAR(32) NOT NULL UNIQUE,
    label                 VARCHAR(64) NOT NULL,
    applies_to_type_key   VARCHAR(32),
    default_interval_days INT NOT NULL,
    is_system             TINYINT(1) DEFAULT 0,
    active                TINYINT(1) DEFAULT 1,
    created_at            DATETIME DEFAULT NOW()
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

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
    FOREIGN KEY (profile_id) REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
    FOREIGN KEY (item_id) REFERENCES cpap_equipment_items(id) ON DELETE SET NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- SDD-008: one row per date folder on the card, recording whether the night's
-- FILES all arrived, which is a different question from whether the therapy
-- ended. Derived state about a transfer, not user data: rebuildable from the
-- card, never synced, safe to wipe. date_folder is the natural key, so a
-- re-scan updates in place instead of duplicating a night.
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
    -- The sweep asks for outstanding debt every burst.
    KEY idx_sync_folders_debt (str_due, sidecars_due)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- platform SDD-059 D5: what CpapDash has acknowledged, per card file. A row
-- moves only on a file_ack with ok; a fresh connection resumes from it.
-- acked_md5 is the md5 of the acked bytes after an EDF's header, or of all of
-- [0, acked_to) for any other file. Cleared when the switch goes off and on.
CREATE TABLE IF NOT EXISTS cpapdash_sent (
    root        VARCHAR(255) NOT NULL,
    path        VARCHAR(255) NOT NULL,
    machine     VARCHAR(64)  NOT NULL,
    acked_to    BIGINT       NOT NULL,
    acked_md5   CHAR(32)     NOT NULL,
    updated_at  VARCHAR(32)  NOT NULL,
    PRIMARY KEY (root, path)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- SDD-046: a night is over after an hour with no growth. Times are epoch
-- seconds. Created at runtime by utils/NightQuiet.h; listed here for reference.
CREATE TABLE IF NOT EXISTS cpap_night_quiet (
    device_id    VARCHAR(128) NOT NULL,
    date_folder  VARCHAR(8)   NOT NULL,
    last_growth  BIGINT NOT NULL DEFAULT 0,
    newest_start BIGINT NOT NULL DEFAULT 0,
    announced    BIGINT NOT NULL DEFAULT 0,
    str_sig      VARCHAR(255) NOT NULL DEFAULT '',
    PRIMARY KEY (device_id, date_folder)
);

-- Issue #214: AirSense 11 Bluetooth nights in progress, until the machine's
-- Summary says each is over (utils/As11OpenNights.h).
CREATE TABLE IF NOT EXISTS cpap_as11_open_nights (
    device_id    VARCHAR(128) NOT NULL,
    date_folder  VARCHAR(8)   NOT NULL,
    newest_start BIGINT NOT NULL DEFAULT 0,
    grew_at      BIGINT NOT NULL DEFAULT 0,
    PRIMARY KEY (device_id, date_folder)
);

-- SDD-054: the machine's clock, learned from its card (drift and zone, in
-- seconds). Created at runtime by utils/MachineClock.h; listed here for reference.
CREATE TABLE IF NOT EXISTS cpap_machine_clock (
    device_id   VARCHAR(128) NOT NULL PRIMARY KEY,
    drift_s     BIGINT NOT NULL DEFAULT 0,
    zone_s      BIGINT NOT NULL DEFAULT 0,
    zone_known  INTEGER NOT NULL DEFAULT 0,
    updated_at  BIGINT NOT NULL DEFAULT 0,
    clock_setting  VARCHAR(64) NOT NULL DEFAULT '',   -- SDD-074 D1
    learned_from   VARCHAR(16) NOT NULL DEFAULT '',   -- issue #95: card_stamps | brp_growth
    learned_night  VARCHAR(8)  NOT NULL DEFAULT '',
    learned_nights INTEGER NOT NULL DEFAULT 0
);

-- SDD-054 D9: each folder's listing as the card gave it, with each file's done
-- mark (JSON), and the folder's edf_done / fully_done. A fully done folder is
-- never listed again. Created at runtime by utils/FolderListingStore.h.
CREATE TABLE IF NOT EXISTS cpap_folder_listing (
    device_id   VARCHAR(128) NOT NULL,
    date_folder VARCHAR(8)   NOT NULL,
    files       TEXT NOT NULL,
    listed_at   BIGINT NOT NULL DEFAULT 0,
    edf_done    INTEGER NOT NULL DEFAULT 0,
    fully_done  INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (device_id, date_folder)
);

-- SDD-029: nights an operator removed; every re-ingest path consults it.
-- night is YYYYMMDD (strDayForSessionStart). Reparse clears the row.
CREATE TABLE IF NOT EXISTS cpap_removed_nights (
    device_id   VARCHAR(64) NOT NULL,
    night       CHAR(8) NOT NULL,
    removed_at  DATETIME DEFAULT NOW(),
    PRIMARY KEY (device_id, night)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- SDD-086 D4: where the read of a growing prisma run stopped, per run file.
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
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

INSERT IGNORE INTO cleaning_task_types
    (task_key, label, applies_to_type_key, default_interval_days, is_system)
VALUES
    ('mask_wipe',        'Wipe the mask cushion',         'mask',        1, 1),
    ('mask_wash',        'Wash the mask and cushion',     'mask',        7, 1),
    ('headgear_wash',    'Wash the headgear',             'headgear',    7, 1),
    ('tubing_wash',      'Wash the tubing',               'tubing',      7, 1),
    ('humidifier_empty', 'Empty and rinse the water tub', 'humidifier',  1, 1),
    ('humidifier_wash',  'Wash the water tub',            'humidifier',  7, 1),
    ('filter_check',     'Check the filter',              'filter',     30, 1);

-- Report jobs. Declared for parity with the PostgreSQL schema; note the report
-- queries cast with created_at::text, which MySQL does not accept, so reports
-- are not usable on this backend until those are made portable.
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
    created_at    TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    completed_at  TIMESTAMP NULL,
    INDEX idx_cpap_reports_device_created (device_id, created_at)
);

-- =============================================================================
-- An Apple Watch's night, pushed from the iPhone (SDD-098)
-- =============================================================================
-- What the watch sent is filed here first, as instants (unix seconds, UTC);
-- the night's recording is built from it. hms-cpap creates both tables itself
-- on first use, the same on every engine.

CREATE TABLE IF NOT EXISTS watch_readings (
    kind    VARCHAR(16) NOT NULL,            -- spo2 | heart_rate | resp_rate
    at_utc  BIGINT NOT NULL,
    value   DOUBLE PRECISION NOT NULL,
    source  VARCHAR(191) NOT NULL,
    PRIMARY KEY (kind, at_utc, source)
);

CREATE TABLE IF NOT EXISTS watch_sleep_stages (
    start_utc BIGINT NOT NULL,
    end_utc   BIGINT NOT NULL,
    stage     VARCHAR(8) NOT NULL,           -- in_bed | awake | core | deep | rem
    source    VARCHAR(191) NOT NULL,
    sleep_day VARCHAR(10) NOT NULL,          -- YYYY-MM-DD, the date 12 hours before the start
    PRIMARY KEY (start_utc, end_utc, stage, source)
);
