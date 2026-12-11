/// SDD-019. Null on a night with none of usage, AHI or leak: that is a night we
/// know nothing about, which is not the same as a night that scored zero.
export type SleepIndexBand = 'excellent' | 'good' | 'fair' | 'needs_attention';

export interface DashboardData {
  latest_night: {
    date: string;
    ahi: string;
    /** SDD-024: 'ahi' | 'ungraded'. Absent means a real AHI. */
    index_kind?: string;
    usage_hours: string;
    leak_avg: string;
    /** SDD-026: the machine's own figures for the night, null without an STR. */
    ahi_str?: string | null;
    duration_minutes_str?: string | null;
    /** SDD-026: 'computed' when our sessions filled the row, 'str' when only the STR did. */
    index_source?: string | null;
    /** SDD-085: a prisma night's leak, the machine's own figure (unit not confirmed). */
    leak_raw_95?: string | null;
    compliance_pct: string;
    therapy_mode: string;  // 0=CPAP, 1=APAP, 7=ASV, 8=ASVAuto
    sleep_index: number | null;
    sleep_index_band: SleepIndexBand | null;
  };
  sleep_index_7night: number | null;
  sleep_index_7night_band: SleepIndexBand | null;
  /**
   * SDD-024: each point carries its own kind, so a window spanning a machine
   * change can be recognised rather than assumed. The chart titles itself for
   * the weaker of the kinds present.
   */
  ahi_trend: { date: string; value: string; index_kind?: string }[];
  usage_trend: { date: string; value: string }[];
}

/// SDD-020: one night as we recorded it and as ResMed did.
///
/// `myair_present` is false when ResMed has NO DATA for that date, which is not
/// the same as a night with no therapy, and the deltas are null in that case
/// rather than measured against zero.
export interface MyAirComparisonRow {
  record_date: string;
  duration_minutes: string | number | null;
  ahi: string | number | null;
  /** SDD-024: 'ahi' | 'ungraded'. Absent means a real AHI. */
  index_kind?: string | null;
  leak_95: string | number | null;
  sleep_index: number | null;
  sleep_index_band: SleepIndexBand | null;

  /// False when CpapDash has no night for this date, which is every night for
  /// someone whose only data source is myAir.
  ours_present: boolean;
  myair_present: boolean;
  total_usage_min: string | number | null;
  sleep_score: string | number | null;
  usage_score: string | number | null;
  ahi_score: string | number | null;
  mask_score: string | number | null;
  leak_score: string | number | null;
  myair_ahi: string | number | null;
  mask_pair_count: string | number | null;
  leak_percentile: string | number | null;

  usage_delta_min: number | null;
  ahi_delta: number | null;
  leak_delta: number | null;
}

export interface SessionListItem {
  archive_only?: boolean;
  archive_chart_available?: boolean;
  sleep_day?: string;
  session_start: string;
  session_end: string | null;
  has_live?: string;
  duration_hours: string;
  ahi: string;
  /** SDD-024: 'ahi' | 'ungraded'. Absent means a real AHI. Per ROW, because a
   *  user who changed machines has both kinds in one list. */
  index_kind?: string;
  total_events: string;
  obstructive_apneas: string;
  central_apneas: string;
  hypopneas: string;
  reras: string;
  avg_spo2: string | null;
  avg_heart_rate: string | null;
  /** SDD-008 transfer-ledger state: 'live' | 'partial' | 'complete'. */
  night_state?: string;
  /** Issue #212: a partial AirSense 11 Bluetooth night that can be recovered
   *  from the machine (absent otherwise). */
  as11_recover?: boolean;
  /** '1' when the night exists only as an O2 ring recording (no CPAP session). */
  oximetry_only?: string;
  /** SDD-085: 'prisma_ble' for a summary-only night read over a prisma's Bluetooth. */
  night_source?: string | null;
  /** SDD-074: seconds to add to the stored times to show them on this
   *  computer's clock; 0 when times are shown on the machine's clock. */
  clock_shift_s?: number;
}

export interface SessionDetail extends SessionListItem {
  session_end: string;
  duration_seconds?: string | number | null;
  clear_airway_apneas?: string | null;
  unclassified_apneas?: string | null;
  min_spo2: string | null;
  max_heart_rate: string | null;
  min_heart_rate: string | null;
  avg_event_duration: string | null;
  max_event_duration: string | null;
  therapy_mode: string;  // 0=CPAP, 1=APAP, 7=ASV, 8=ASVAuto
  /** SDD-001: SpO2 desaturations at the Settings threshold, and per hour. Null without SpO2. */
  spo2_drops?: string | number | null;
  odi?: string | number | null;
  events: SessionEvent[];
}

/**
 * The stored event names (cpapdash::parser::eventTypeToString). SDD-001 adds
 * 'Desaturation', an SpO2 event; the rest are respiratory or machine events.
 */
export type SessionEventType =
  | 'Obstructive' | 'Central' | 'Hypopnea' | 'Apnea' | 'Clear Airway' | 'RERA'
  | 'CSR' | 'Flow Limitation' | 'Periodic Breathing' | 'Large Leak'
  | 'Vibratory Snore' | 'Desaturation' | 'Other';

export interface SessionEvent {
  /** A SessionEventType, or a name a newer parser emits. */
  event_type: SessionEventType | string;
  event_timestamp: string;
  /** Seconds from the onset. SQLite sends it as text; -1 is "not known". */
  duration_seconds: string | number;
  /** A Desaturation's carries {"nadir":..,"depth":..}. */
  details: string | null;
}

/** SDD-001 F3: a night's breaths, column-oriented, from /api/sessions/{date}/breaths. */
export interface BreathData {
  onset: string[];
  tidal_volume: (number | string | null)[];
  inspiratory_time: (number | string | null)[];
  expiratory_time: (number | string | null)[];
  flow_limitation: (number | string | null)[];
}

/** SDD-009: one row from the cross-night /api/events search. */
export interface EventRow extends SessionEvent {
  sleep_day: string;
}

export interface TrendPoint {
  date: string;
  /**
   * SDD-024. The index trend carries the kind on every point, so the chart can
   * be titled for the index it actually plots.
   *
   * Declared even though the index signature would already admit it: the shared
   * isGradableAhi() helper takes a HasIndexKind, and a type whose only named
   * member is `date` has "no properties in common" with that interface. Naming
   * it is what lets a trend point be asked the same question a night or a
   * session is asked, through the one helper rather than a second copy of the
   * rule.
   */
  index_kind?: string;
  [key: string]: string | undefined;
}

export interface SignalData {
  archive_note?: string;
  point_source?: string[];
  timestamps: string[];
  flow_avg: (number | null)[];
  flow_max: (number | null)[];
  flow_min: (number | null)[];
  /** Measured at the mask (the high-resolution waveform, per minute). */
  pressure_avg: (number | null)[];
  pressure_max: (number | null)[];
  pressure_min: (number | null)[];
  /** Issue #56: the pressure the machine delivered (PLD Press), per minute.
   *  Absent from an older backend; NULL minutes on a night parsed before it
   *  was kept. */
  therapy_pressure?: (number | null)[];
  respiratory_rate: (number | null)[];
  tidal_volume: (number | null)[];
  minute_ventilation: (number | null)[];
  ie_ratio: (number | null)[];
  flow_limitation: (number | null)[];
  leak_rate: (number | null)[];
  mask_pressure: (number | null)[];
  epr_pressure: (number | null)[];
  snore_index: (number | null)[];
  target_ventilation: (number | null)[];
  /** The card format this install reads ('resmed', 'bmc', ...). Absent from an
   *  older backend. It decides what the pressure columns are called. */
  machine_format?: string;
}

export interface VitalsData {
  timestamps: string[];
  spo2: (number | null)[];
  spo2_min: (number | null)[];
  heart_rate: (number | null)[];
  hr_min: (number | null)[];
  hr_max: (number | null)[];
}

export interface OximetryData {
  timestamps: string[];
  spo2: (number | null)[];
  heart_rate: (number | null)[];
  motion: (number | null)[];
  // True once the ring's own recording has movement in it (older servers omit it).
  motion_available?: boolean;
  // SDD-078 D3: where the night's oximetry came from (older servers omit it).
  source?: string | null;
  device_name?: string | null;
  sources?: { source: string; device_name: string }[];
}
