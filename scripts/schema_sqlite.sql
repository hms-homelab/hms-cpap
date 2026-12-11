-- HMS-CPAP Database Schema — SQLite
--
-- SQLite schema is auto-created by HMS-CPAP on first run.
-- This file is provided for reference and manual database setup.
--
-- Version: 3.2.0
-- Date: 2026-04-02

-- Device registry
CREATE TABLE IF NOT EXISTS cpap_devices (
    device_id       TEXT PRIMARY KEY,
    device_name     TEXT,
    serial_number   TEXT,
    model_id        INTEGER DEFAULT 0,
    version_id      INTEGER DEFAULT 0,
    last_seen       TEXT DEFAULT (datetime('now')),
    created_at      TEXT DEFAULT (datetime('now'))
);

-- CPAP Sessions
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
);

CREATE INDEX IF NOT EXISTS idx_cpap_sessions_device
    ON cpap_sessions(device_id);
CREATE INDEX IF NOT EXISTS idx_cpap_sessions_start
    ON cpap_sessions(device_id, session_start);

-- Session metrics (one row per session)
-- cpap_session_files (SDD-014): which files actually make up a session.
CREATE TABLE IF NOT EXISTS cpap_session_files (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id  INTEGER NOT NULL,
    kind        TEXT NOT NULL,
    rel_path    TEXT NOT NULL,
    UNIQUE (session_id, rel_path)
);
CREATE INDEX IF NOT EXISTS idx_session_files_session ON cpap_session_files(session_id);
CREATE INDEX IF NOT EXISTS idx_session_files_path ON cpap_session_files(rel_path);

CREATE TABLE IF NOT EXISTS cpap_session_metrics (
    id                     INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id             INTEGER NOT NULL UNIQUE,
    total_events           INTEGER DEFAULT 0,
    ahi                    REAL DEFAULT 0,
    -- SDD-024: is `ahi` above actually an apnea-HYPOPNEA index? A Sefam S.Box
    -- scores apneas and does not mark hypopneas, so its number is a different
    -- measurement and must never be graded against AHI thresholds. Stored, not
    -- withheld: 'ahi' | 'ungraded'. Defaults to 'ahi' so every existing row
    -- keeps reading as ResMed with no backfill.
    index_kind             TEXT DEFAULT 'ahi',
    obstructive_apneas     INTEGER DEFAULT 0,
    central_apneas         INTEGER DEFAULT 0,
    hypopneas              INTEGER DEFAULT 0,
    reras                  INTEGER DEFAULT 0,
    clear_airway_apneas    INTEGER DEFAULT 0,
    -- SDD-047 D2: ResMed's bare "Apnea", an apnea it did not classify. It
    -- counts toward the AHI, so a night's index needs it among the typed
    -- counts. NULL until counted: a row older than the column is counted from
    -- its stored events at startup.
    unclassified_apneas    INTEGER,
    avg_event_duration     REAL,
    max_event_duration     REAL,
    time_in_apnea_percent  REAL,
    avg_spo2               REAL,
    min_spo2               REAL,
    spo2_drops             INTEGER,
    odi                    REAL,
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
    created_at             TEXT DEFAULT (datetime('now')),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- Breathing summaries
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
);

-- Breath-by-breath detail (zero-crossing detection)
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
);

-- Events
CREATE TABLE IF NOT EXISTS cpap_events (
    id                INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id        INTEGER NOT NULL,
    event_type        TEXT,
    event_timestamp   TEXT NOT NULL,
    duration_seconds  REAL DEFAULT 0,
    details           TEXT,
    UNIQUE (session_id, event_timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- Vitals
CREATE TABLE IF NOT EXISTS cpap_vitals (
    id          INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id  INTEGER NOT NULL,
    timestamp   TEXT NOT NULL,
    spo2        REAL,
    heart_rate  INTEGER,
    UNIQUE (session_id, timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- Calculated metrics (per-minute)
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
    therapy_pressure     REAL,    -- SDD-030: PLD Press (IPAP on a bi-level)
    UNIQUE (session_id, timestamp),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

-- STR daily summary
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
    -- SDD-024. The dashboard and the 30-day trend read THIS table, so the kind
    -- has to travel with the number here too, not only per session.
    index_kind        TEXT DEFAULT 'ahi',
    rin               REAL, csr REAL,
    -- SDD-026: the machine's own copy of the index family and of the night's
    -- duration. The shared columns above are OURS wherever the night has
    -- sessions; these keep what the STR said, so the official figure stays on
    -- the page. index_source says which writer filled the shared columns:
    -- 'computed' (sessions) or 'str' (STR only, no sessions for that night).
    ahi_str           REAL, hi_str REAL, ai_str REAL, oai_str REAL, cai_str REAL, uai_str REAL,
    rin_str           REAL,
    duration_minutes_str REAL,
    index_source      TEXT,
    -- SDD-033 D1: the STR's copy of the percentiles our sessions also fill;
    -- on a night of more than one session they are the night's.
    leak_50_str       REAL,
    leak_95_str       REAL,
    mask_press_50_str REAL,
    spo2_50_str       REAL,
    mask_press_50     REAL, mask_press_95 REAL, mask_press_max REAL,
    -- Issue #56: the delivered therapy pressure (PLD Press), ours only.
    therapy_press_50  REAL, therapy_press_95 REAL, therapy_press_max REAL,
    leak_50          REAL, leak_95 REAL, leak_max REAL,
    -- SDD-085: a machine's own leak figure whose unit is not confirmed (a
    -- prisma over Bluetooth), never in the L/min leak columns.
    leak_raw_50      REAL, leak_raw_95 REAL, leak_raw_max REAL,
    spo2_50           REAL, spo2_95 REAL,
    resp_rate_50      REAL, tid_vol_50 REAL, min_vent_50 REAL,
    mode              INTEGER, epr_level REAL, pressure_setting REAL,
    fault_device      INTEGER DEFAULT 0,
    fault_alarm       INTEGER DEFAULT 0,
    created_at        TEXT DEFAULT (datetime('now')),
    updated_at        TEXT DEFAULT (datetime('now')),
    UNIQUE (device_id, record_date)
);

-- AI-generated summaries
-- SDD-020: what ResMed's own servers say about the same nights. Deliberately a
-- separate table from cpap_daily_summary, which is what OUR parser read off the
-- card; joining the two for display is the point, mixing them would destroy the
-- provenance that makes the comparison mean anything.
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
    -- 0 when ResMed returned an all-zero night: they have NO DATA for that
    -- date, which is not the same as a night with no therapy.
    has_data         INTEGER DEFAULT 0,
    fetched_at       TEXT DEFAULT (datetime('now'))
);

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
    source          TEXT NOT NULL DEFAULT 'llm',   -- SDD-013: 'llm' or 'local'
    created_at      TEXT NOT NULL DEFAULT (datetime('now'))
);

CREATE INDEX IF NOT EXISTS idx_cpap_summaries_device_period
    ON cpap_summaries(device_id, period, range_end DESC);

-- =============================================================================
-- Sleep Stage Inference (Phase 20)
-- =============================================================================

-- Per-epoch sleep stage predictions (30s epochs)
CREATE TABLE IF NOT EXISTS cpap_sleep_stages (
    id                 INTEGER PRIMARY KEY AUTOINCREMENT,
    session_id         INTEGER NOT NULL,
    epoch_start_ts     TEXT NOT NULL,
    epoch_duration_sec INTEGER NOT NULL DEFAULT 30,
    stage              INTEGER NOT NULL,         -- 0=Wake 1=Light 2=Deep 3=REM
    confidence         REAL NOT NULL,
    provisional        INTEGER NOT NULL DEFAULT 0,
    model_version      TEXT NOT NULL,
    UNIQUE (session_id, epoch_start_ts),
    FOREIGN KEY (session_id) REFERENCES cpap_sessions(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_cpap_sleep_stages_session
    ON cpap_sleep_stages(session_id);

-- =============================================================================
-- Equipment profiles + supplies (SDD-004)
-- =============================================================================
-- Local-first mirror of the cloud model (hms-cpapdash-api SDD-035), minus
-- user_id: hms-cpap is single-household. A profile ("setup") owns exactly one
-- machine plus its accessories; supply wear is COMPUTED on read, never stored.
-- client_uuid exists only so optional cloud sync is idempotent; unused offline.
-- Keep this in lockstep with SQLiteDatabase::createSchema().

-- Catalog: seeded system defaults + user customs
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
);

-- Named setups
CREATE TABLE IF NOT EXISTS cpap_equipment_profiles (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    client_uuid  TEXT,
    name         TEXT NOT NULL,
    active       INTEGER DEFAULT 1,
    deleted      INTEGER DEFAULT 0,
    created_at   TEXT DEFAULT (datetime('now')),
    updated_at   TEXT DEFAULT (datetime('now'))
);

-- The gear; category denormalized from the type so the one-machine-per-profile
-- index can enforce it at the DB level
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
);

-- Seed the six system types verbatim from the app's supply_defaults.dart, so
-- local, cloud and the phone app all compute the same due dates.
INSERT OR IGNORE INTO cpap_equipment_types
    (type_key, label, category, default_replace_after_days, is_system)
VALUES
    ('machine',    'Machine',    'machine',   NULL, 1),
    ('mask',       'Mask',       'accessory',   90, 1),
    ('tubing',     'Tubing',     'accessory',   90, 1),
    ('filter',     'Filter',     'accessory',   30, 1),
    ('humidifier', 'Humidifier', 'accessory',  180, 1),
    ('headgear',   'Headgear',   'accessory',  180, 1);

CREATE UNIQUE INDEX IF NOT EXISTS idx_eq_profile_uuid
    ON cpap_equipment_profiles(client_uuid) WHERE client_uuid IS NOT NULL;
CREATE UNIQUE INDEX IF NOT EXISTS idx_eq_item_uuid
    ON cpap_equipment_items(client_uuid) WHERE client_uuid IS NOT NULL;
CREATE INDEX IF NOT EXISTS idx_eq_item_profile
    ON cpap_equipment_items(profile_id, active);
-- HARD RULE: at most one live machine per profile.
CREATE UNIQUE INDEX IF NOT EXISTS idx_eq_one_machine_per_profile
    ON cpap_equipment_items(profile_id)
    WHERE category = 'machine' AND active = 1 AND deleted = 0;

-- ── SDD-007: cleaning schedules ──────────────────────────────────────────────
-- The WASH half of equipment upkeep, deliberately separate from supplies: a mask
-- is REPLACED every 90 days and WIPED every day, and one interval cannot mean
-- both. Mirrors hms-cpapdash-api SDD-043 minus user_id (single household).
-- The seven presets are seeded verbatim from that SDD so a user running both
-- stacks sees one vocabulary.

CREATE TABLE IF NOT EXISTS cleaning_task_types (
    id                    INTEGER PRIMARY KEY AUTOINCREMENT,
    task_key              TEXT NOT NULL UNIQUE,
    label                 TEXT NOT NULL,
    applies_to_type_key   TEXT,
    default_interval_days INTEGER NOT NULL,
    is_system             INTEGER DEFAULT 0,
    active                INTEGER DEFAULT 1,
    created_at            TEXT DEFAULT (datetime('now','localtime'))
);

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
);

CREATE INDEX IF NOT EXISTS idx_cleaning_tasks_profile
    ON cleaning_tasks(profile_id, deleted);
CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_uuid
    ON cleaning_tasks(client_uuid) WHERE client_uuid IS NOT NULL;
CREATE UNIQUE INDEX IF NOT EXISTS idx_cleaning_tasks_profile_key
    ON cleaning_tasks(profile_id, task_key) WHERE deleted = 0;

-- SDD-008: one row per date folder on the card, recording whether the night's
-- FILES all arrived, which is a different question from whether the therapy
-- ended. Derived state about a transfer, not user data: rebuildable from the
-- card, never synced, safe to wipe. date_folder is the natural key, so a
-- re-scan updates in place instead of duplicating a night.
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
);
-- The sweep asks for outstanding debt every burst.
CREATE INDEX IF NOT EXISTS idx_sync_folders_debt
    ON cpap_sync_folders(str_due, sidecars_due);

-- platform SDD-059 D5: what CpapDash has acknowledged, per card file. A row
-- moves only on a file_ack with ok; a fresh connection resumes from it.
-- acked_md5 is the md5 of the acked bytes after an EDF's header, or of all of
-- [0, acked_to) for any other file. Cleared when the switch goes off and on.
CREATE TABLE IF NOT EXISTS cpapdash_sent (
    root        TEXT    NOT NULL,
    path        TEXT    NOT NULL,
    machine     TEXT    NOT NULL,
    acked_to    INTEGER NOT NULL,
    acked_md5   TEXT    NOT NULL,
    updated_at  TEXT    NOT NULL,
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
    device_id   TEXT NOT NULL,
    night       TEXT NOT NULL,
    removed_at  TEXT DEFAULT (datetime('now','localtime')),
    PRIMARY KEY (device_id, night)
);

-- SDD-086 D4: where the read of a growing prisma run stopped, per run file.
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
);
CREATE INDEX IF NOT EXISTS idx_prisma_cursors_night ON cpap_prisma_cursors(device_id, night);

INSERT OR IGNORE INTO cleaning_task_types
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
-- queries cast with created_at::text, which SQLite does not accept, so reports
-- are not usable on this backend until those are made portable.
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
    created_at    TEXT DEFAULT CURRENT_TIMESTAMP,
    completed_at  TEXT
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
