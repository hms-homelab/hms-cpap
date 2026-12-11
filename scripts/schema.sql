-- HMS-CPAP Database Schema
-- PostgreSQL 13+
--
-- This schema is automatically created by HMS-CPAP when using SQLite.
-- For PostgreSQL, run this file manually before first start:
--   psql -h localhost -U maestro -d cpap_monitoring -f scripts/schema.sql
--
-- Version: 3.2.0
-- Date: 2026-04-02

-- =============================================================================
-- Core Tables
-- =============================================================================

-- Device registry
CREATE TABLE IF NOT EXISTS cpap_devices (
    device_id       TEXT PRIMARY KEY,
    device_name     TEXT,
    serial_number   TEXT,
    model_id        INT DEFAULT 0,
    version_id      INT DEFAULT 0,
    last_seen       TIMESTAMP DEFAULT NOW(),
    created_at      TIMESTAMP DEFAULT NOW()
);

-- CPAP Sessions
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
);

CREATE INDEX IF NOT EXISTS idx_cpap_sessions_device
    ON cpap_sessions(device_id);
CREATE INDEX IF NOT EXISTS idx_cpap_sessions_start
    ON cpap_sessions(device_id, session_start DESC);
CREATE INDEX IF NOT EXISTS idx_cpap_sessions_status
    ON cpap_sessions(device_id, session_status);
CREATE INDEX IF NOT EXISTS idx_cpap_sessions_checkpoint_files
    ON cpap_sessions USING GIN(checkpoint_files);

-- Session metrics (one row per session)
-- cpap_session_files (SDD-014): which files actually make up a session.
-- The cpap_sessions.*_file_path columns hold one path per kind and cannot
-- describe a night made of several mask-on blocks.
CREATE TABLE IF NOT EXISTS cpap_session_files (
    id          SERIAL PRIMARY KEY,
    session_id  INT NOT NULL,
    kind        VARCHAR(8) NOT NULL,
    rel_path    TEXT NOT NULL,
    UNIQUE (session_id, rel_path)
);
CREATE INDEX IF NOT EXISTS idx_session_files_session ON cpap_session_files(session_id);

CREATE TABLE IF NOT EXISTS cpap_session_metrics (
    id                     SERIAL PRIMARY KEY,
    session_id             INT NOT NULL UNIQUE,
    total_events           INT DEFAULT 0,
    ahi                    FLOAT DEFAULT 0,
    -- SDD-024: see schema_sqlite.sql. 'ahi' | 'ungraded', defaulting to 'ahi'.
    index_kind             TEXT DEFAULT 'ahi',
    obstructive_apneas     INT DEFAULT 0,
    central_apneas         INT DEFAULT 0,
    hypopneas              INT DEFAULT 0,
    reras                  INT DEFAULT 0,
    clear_airway_apneas    INT DEFAULT 0,
    -- SDD-047 D2: see schema_sqlite.sql. NULL until counted.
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
);

-- Breathing summaries (per-interval aggregates)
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
);

-- Breath-by-breath detail (zero-crossing detection)
CREATE TABLE IF NOT EXISTS cpap_breaths (
    id                SERIAL PRIMARY KEY,
    session_id        INTEGER NOT NULL REFERENCES cpap_sessions(id) ON DELETE CASCADE,
    onset             TIMESTAMP NOT NULL,
    tidal_volume      REAL,
    inspiratory_time  REAL,
    expiratory_time   REAL,
    flow_limitation   REAL,
    UNIQUE (session_id, onset)
);

-- Events (apneas, hypopneas, RERAs)
CREATE TABLE IF NOT EXISTS cpap_events (
    id                SERIAL PRIMARY KEY,
    session_id        INT NOT NULL,
    event_type        TEXT,
    event_timestamp   TIMESTAMP NOT NULL,
    duration_seconds  FLOAT DEFAULT 0,
    details           TEXT,
    UNIQUE (session_id, event_timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- Vitals (SpO2, heart rate)
CREATE TABLE IF NOT EXISTS cpap_vitals (
    id          SERIAL PRIMARY KEY,
    session_id  INT NOT NULL,
    timestamp   TIMESTAMP NOT NULL,
    spo2        FLOAT,
    heart_rate  INT,
    UNIQUE (session_id, timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- Calculated metrics (per-minute respiratory data)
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
    therapy_pressure     FLOAT,   -- SDD-030: PLD Press (IPAP on a bi-level)
    UNIQUE (session_id, timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- STR daily summary (therapy day records from STR.EDF)
CREATE TABLE IF NOT EXISTS cpap_daily_summary (
    id                SERIAL PRIMARY KEY,
    device_id         TEXT NOT NULL,
    record_date       DATE NOT NULL,
    mask_pairs        JSONB DEFAULT '[]',
    mask_events       INT DEFAULT 0,
    duration_minutes  FLOAT DEFAULT 0,
    -- Hours of therapy ON THIS DAY, from either writer.
    patient_hours     FLOAT DEFAULT 0,
    -- ResMed's lifetime PatientHours counter. STR-only, NULL otherwise.
    machine_hours     FLOAT,
    ahi               FLOAT, hi FLOAT, ai FLOAT, oai FLOAT, cai FLOAT, uai FLOAT,
    -- SDD-024: see schema_sqlite.sql.
    index_kind        TEXT DEFAULT 'ahi',
    -- SDD-026: the STR's own copy of the indexes and duration; the shared
    -- columns are ours wherever the night has sessions. index_source is
    -- 'computed' or 'str'.
    ahi_str           FLOAT, hi_str FLOAT, ai_str FLOAT, oai_str FLOAT, cai_str FLOAT, uai_str FLOAT,
    rin_str           FLOAT,
    duration_minutes_str FLOAT,
    index_source      TEXT,
    -- SDD-033 D1: the STR's copy of the percentiles our sessions also fill;
    -- on a night of more than one session they are the night's.
    leak_50_str       FLOAT,
    leak_95_str       FLOAT,
    mask_press_50_str FLOAT,
    spo2_50_str       FLOAT,
    rin               FLOAT, csr FLOAT,
    mask_press_50     FLOAT, mask_press_95 FLOAT, mask_press_max FLOAT,
    -- Issue #56: the delivered therapy pressure (PLD Press), ours only.
    therapy_press_50  FLOAT, therapy_press_95 FLOAT, therapy_press_max FLOAT,
    leak_50          FLOAT, leak_95 FLOAT, leak_max FLOAT,
    -- SDD-085: a machine's own leak figure whose unit is not confirmed (a
    -- prisma over Bluetooth), never in the L/min leak columns.
    leak_raw_50      FLOAT, leak_raw_95 FLOAT, leak_raw_max FLOAT,
    spo2_50           FLOAT, spo2_95 FLOAT,
    resp_rate_50      FLOAT, tid_vol_50 FLOAT, min_vent_50 FLOAT,
    mode              INT, epr_level FLOAT, pressure_setting FLOAT,
    fault_device      INT DEFAULT 0,
    fault_alarm       INT DEFAULT 0,
    created_at        TIMESTAMP DEFAULT NOW(),
    updated_at        TIMESTAMP DEFAULT NOW(),
    UNIQUE (device_id, record_date)
);

-- AI-generated summaries (daily, weekly, monthly)
-- SDD-020: what ResMed's own servers say about the same nights. Deliberately a
-- separate table from cpap_daily_summary, which is what OUR parser read off the
-- card; joining the two for display is the point, mixing them would destroy the
-- provenance that makes the comparison mean anything.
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
    -- 0 when ResMed returned an all-zero night: they have NO DATA for that
    -- date, which is not the same as a night with no therapy.
    has_data         INT DEFAULT 0,
    fetched_at       TIMESTAMP DEFAULT NOW()
);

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
    source          TEXT NOT NULL DEFAULT 'llm',   -- SDD-013: 'llm' or 'local'
    created_at      TIMESTAMP NOT NULL DEFAULT NOW()
);

CREATE INDEX IF NOT EXISTS idx_cpap_summaries_device_period
    ON cpap_summaries(device_id, period, range_end DESC);

-- =============================================================================
-- Triggers
-- =============================================================================

CREATE OR REPLACE FUNCTION update_updated_at_column()
RETURNS TRIGGER AS $$
BEGIN
    NEW.updated_at = NOW();
    RETURN NEW;
END;
$$ language 'plpgsql';

DO $$ BEGIN
    CREATE TRIGGER update_cpap_sessions_updated_at
        BEFORE UPDATE ON cpap_sessions
        FOR EACH ROW EXECUTE FUNCTION update_updated_at_column();
EXCEPTION WHEN duplicate_object THEN NULL;
END $$;

DO $$ BEGIN
    CREATE TRIGGER update_cpap_daily_summary_updated_at
        BEFORE UPDATE ON cpap_daily_summary
        FOR EACH ROW EXECUTE FUNCTION update_updated_at_column();
EXCEPTION WHEN duplicate_object THEN NULL;
END $$;

-- =============================================================================
-- Sleep Stage Inference (Phase 20)
-- =============================================================================

-- Per-epoch sleep stage predictions (30s epochs)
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
);

CREATE INDEX IF NOT EXISTS idx_cpap_sleep_stages_session
    ON cpap_sleep_stages(session_id);

-- =============================================================================
-- Equipment Profiles and Supplies (SDD-004)
-- =============================================================================
-- MUST stay identical to the migration in src/database/DatabaseService.cpp
-- (DatabaseService::connect). Drift between the two is what forced v4.4.10.
--
-- Conventions: replace_after_days NULL = use the type default;
--              client_uuid NULL offline (only used for optional cloud sync);
--              deleted = TRUE is a tombstone (hidden from lists, kept for sync).

-- Catalog of equipment types (6 seeded system rows + user-defined)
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
);

-- A profile ("setup") owns exactly one machine plus its accessories
CREATE TABLE IF NOT EXISTS cpap_equipment_profiles (
    id          SERIAL PRIMARY KEY,
    client_uuid TEXT,
    name        TEXT NOT NULL,
    active      BOOLEAN NOT NULL DEFAULT TRUE,
    deleted     BOOLEAN NOT NULL DEFAULT FALSE,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    updated_at  TIMESTAMPTZ NOT NULL DEFAULT NOW()
);

-- Owned equipment; supply wear is COMPUTED on read, never stored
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
);

CREATE UNIQUE INDEX IF NOT EXISTS uq_cpap_equipment_profiles_uuid
    ON cpap_equipment_profiles(client_uuid) WHERE client_uuid IS NOT NULL;

-- Same for items: without this a replayed sync silently double-inserts
CREATE UNIQUE INDEX IF NOT EXISTS uq_cpap_equipment_items_uuid
    ON cpap_equipment_items(client_uuid) WHERE client_uuid IS NOT NULL;

-- HARD RULE: at most one live machine per profile
CREATE UNIQUE INDEX IF NOT EXISTS uq_cpap_equipment_one_machine
    ON cpap_equipment_items(profile_id)
    WHERE category = 'machine' AND active AND NOT deleted;

CREATE INDEX IF NOT EXISTS idx_cpap_equipment_items_profile
    ON cpap_equipment_items(profile_id);

-- Seeded system types -- verbatim from the phone app's supply_defaults.dart so
-- local, cloud and app all compute identical due dates. Idempotent.
INSERT INTO cpap_equipment_types
    (type_key, label, category, default_replace_after_days, is_system, active)
VALUES
    ('machine',    'Machine',    'machine',   NULL, TRUE, TRUE),
    ('mask',       'Mask',       'accessory',   90, TRUE, TRUE),
    ('tubing',     'Tubing',     'accessory',   90, TRUE, TRUE),
    ('filter',     'Filter',     'accessory',   30, TRUE, TRUE),
    ('humidifier', 'Humidifier', 'accessory',  180, TRUE, TRUE),
    ('headgear',   'Headgear',   'accessory',  180, TRUE, TRUE)
ON CONFLICT (type_key) DO NOTHING;

-- ── SDD-007: cleaning schedules ──────────────────────────────────────────────
-- The WASH half of equipment upkeep, deliberately separate from supplies: a mask
-- is REPLACED every 90 days and WIPED every day, and one interval cannot mean
-- both. Mirrors hms-cpapdash-api SDD-043 minus user_id (single household).
-- The seven presets are seeded verbatim from that SDD so a user running both
-- stacks sees one vocabulary.

CREATE TABLE IF NOT EXISTS cleaning_task_types (
    id                    SERIAL PRIMARY KEY,
    task_key              VARCHAR(32) NOT NULL UNIQUE,
    label                 VARCHAR(64) NOT NULL,
    applies_to_type_key   VARCHAR(32),
    default_interval_days INTEGER NOT NULL,
    is_system             BOOLEAN NOT NULL DEFAULT FALSE,
    active                BOOLEAN NOT NULL DEFAULT TRUE,
    created_at            TIMESTAMP DEFAULT CURRENT_TIMESTAMP
);

CREATE TABLE IF NOT EXISTS cleaning_tasks (
    id             SERIAL PRIMARY KEY,
    profile_id     INTEGER NOT NULL REFERENCES cpap_equipment_profiles(id) ON DELETE CASCADE,
    item_id        INTEGER REFERENCES cpap_equipment_items(id) ON DELETE SET NULL,
    client_uuid    VARCHAR(64),
    task_key       VARCHAR(32) NOT NULL,
    label          VARCHAR(64) NOT NULL,
    interval_days  INTEGER NOT NULL CHECK (interval_days > 0),
    time_minutes   INTEGER NOT NULL DEFAULT 510 CHECK (time_minutes BETWEEN 0 AND 1439),
    start_date     VARCHAR(10) NOT NULL,
    enabled        BOOLEAN NOT NULL DEFAULT FALSE,
    last_done_at   TIMESTAMP,
    deleted        BOOLEAN NOT NULL DEFAULT FALSE,
    created_at     TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    updated_at     TIMESTAMP DEFAULT CURRENT_TIMESTAMP
);

CREATE INDEX IF NOT EXISTS idx_cleaning_tasks_profile
    ON cleaning_tasks(profile_id) WHERE NOT deleted;
CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_uuid
    ON cleaning_tasks(client_uuid) WHERE client_uuid IS NOT NULL;
-- Makes /suggest idempotent under a concurrent caller, not just a polite one.
CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_profile_key
    ON cleaning_tasks(profile_id, task_key) WHERE NOT deleted;

-- SDD-008: one row per date folder on the card, recording whether the night's
-- FILES all arrived, which is a different question from whether the therapy
-- ended. Derived state about a transfer, not user data: rebuildable from the
-- card, never synced, safe to wipe. date_folder is the natural key, so a
-- re-scan updates in place instead of duplicating a night.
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
);
-- The sweep asks for outstanding debt every burst.
CREATE INDEX IF NOT EXISTS idx_sync_folders_debt
    ON cpap_sync_folders(str_due, sidecars_due);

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
);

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
    night       VARCHAR(8)  NOT NULL,
    removed_at  TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    PRIMARY KEY (device_id, night)
);

-- SDD-086 D4: where the read of a growing prisma run stopped, per run file.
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
);
CREATE INDEX IF NOT EXISTS idx_prisma_cursors_night ON cpap_prisma_cursors(device_id, night);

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
ON CONFLICT (task_key) DO NOTHING;

-- Report jobs. ReportGeneratorService and BaseReportGenerator have always read
-- and written this table, but nothing declared it, so every PDF request died on
-- `relation "cpap_reports" does not exist` in the database log and never in
-- front of the user who asked. Reported by todd3835 alongside issue #21.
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
);

CREATE INDEX IF NOT EXISTS idx_cpap_reports_device_created
    ON cpap_reports(device_id, created_at DESC);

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
