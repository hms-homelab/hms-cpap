export interface AppConfig {
  device_id: string;
  device_name: string;
  /** #94, read only: the name the dashboard's title gives the machine. */
  machine_name?: string;
  /** SDD-022: WHERE files come from. ezshare | flashair | local */
  transport: string;
  /** SDD-022: WHAT wrote them. resmed | lowenstein | sefam | bmc | philips | resvent */
  format: string;
  /**
   * LEGACY. The backend still writes it for one release so a rollback is not
   * stranded, and still reads it when `transport` is absent. Do not branch on
   * it in new code.
   */
  source: string;
  ezshare_url: string;
  ezshare_range: boolean;
  /** SDD-056 */
  flashair_url: string;
  /** SDD-074 decision 2: show times on the machine's clock (default) or this computer's. */
  display_clock?: 'machine' | 'host';
  /** The nightly usage target, hours, 1 to 12 (4 when unset): the dashboard's "Xh+ target met". */
  usage_target_hours?: number;
  /** SDD-082 D-082-2: the last compliance rule a report was generated with. */
  compliance_rule_hours?: number;
  compliance_rule_share?: number;
  /** SDD-041 D1: apply a newer release without asking, once idle. Off by default. */
  auto_update?: boolean;
  local_dir: string;
  /**
   * SDD-012: where collected card files are written. Required by the Mule and
   * Miner path, and until now settable only in the first-run wizard, so an
   * onboarded user had to edit config.json to move where their nights land.
   * Applies to every source, unlike local_dir.
   */
  archive_dir: string;
  burst_interval: number;
  /**
   * SDD-001: how far SpO2 must fall below its baseline, in percent, to count as
   * a desaturation. 3 (the parser's default, the AASM rule) unless set; 1 to 10.
   */
  desat_drop_pct?: number;
  web_port: number;
  /** Angular bundle location. A wrong value serves no UI at all. */
  static_dir: string;
  setup_complete: boolean;
  database: {
    type: string;
    sqlite_path: string;
    host: string;
    port: number;
    name: string;
    user: string;
    password: string;
  };
  mqtt: {
    enabled: boolean;
    broker: string;
    port: number;
    username: string;
    password: string;
    client_id: string;
  };
  llm: {
    enabled: boolean;
    provider: string;
    endpoint: string;
    model: string;
    api_key: string;
    max_tokens: number;
    prompt_file: string;
  };
  ml_training: {
    enabled: boolean;
    schedule: string;
    model_dir: string;
    min_days: number;
    max_training_days: number;
  };
  o2ring: {
    /** Set a drifted O2Ring-S to the time now, when it is not measuring.
     *  Direct Bluetooth only. */
    set_clock?: boolean;
    /** SDD-107 D7: 'auto' (default; a named ring, else a connected Mule & Miner's),
     *  'off' (no ring), or 'set' (the mode and mule_url below only). */
    source: 'auto' | 'off' | 'set';
    enabled: boolean;
    mode: string;          // 'http' | 'ble'
    mule_url: string;      // for HTTP mode
  };
  /** SDD-057: the AirSense 11 read over this host's own Bluetooth. The pairing
   *  is made from Settings and never lives in the config. */
  airsense11_ble: {
    enabled: boolean;
    /** #108: the paired machine, set by hand or saved by hms-cpap after the
     *  pairing; only it is connected to. Empty: the first AirSense 11 the
     *  scan finds. Settings never sends it back (save() drops it), so a page
     *  opened before the machine was saved cannot blank it. */
    address: string;
    paired_serial?: string;  // #108: saved from the machine's first session
    capture?: boolean;     // SDD-071: record each night as the machine sends it
    /** PR #106: split the streamed waveform at every gap instead of joining
     *  gaps under 60 s with zeros. Every AirSense 11 stream, this host's
     *  Bluetooth or a bridge's. Applied live. */
    strict_stream_gaps?: boolean;
    live_stats?: boolean;  // the machine's live figures, as Home Assistant sensors
  };
  /** SDD-064: a DreamStation 2 read over this host's own Bluetooth, after the
   *  night (when another source says the night ended, or on Read now). The
   *  pairing is the OS's own and never lives in the config. */
  ds2_ble?: {
    enabled: boolean;
    address: string;       // empty: the first DreamStation 2 the scan finds
    read_mode?: 'daily' | 'manual';   // SDD-064 D5a: once a day at read_at, or only on Read now
    read_at?: string;                 // "HH:MM", local
  };
  /** SDD-085: a Löwenstein prisma read over this host's own Bluetooth: live
   *  values while the blower runs, and an after-night read on the DreamStation
   *  2's rule. The pairing and the reader's key never live in the config. */
  prisma_ble?: {
    enabled: boolean;
    address: string;       // empty: the first prisma the scan finds
    read_mode?: 'daily' | 'manual';
    read_at?: string;      // "HH:MM", local
  };
  sleephq: {
    enabled: boolean;
    client_id: string;
    client_secret: string;
    auto_on_session: boolean;   // upload when a live session completes
    auto_on_backfill: boolean;  // upload when local-mode/backfill ingests a night
    quiet_minutes: number;      // SDD-003: archive must be quiet this long first
  };
  /** SDD-012: requires LLM and PostgreSQL; shown disabled without them. */
  agent: {
    enabled: boolean;
    embed_model: string;
    temperature: number;
    max_iterations: number;
  };
  sleep_stage: {
    enabled: boolean;
    live_inference: boolean;
    model_dir: string;
    model_version: string;
  };
  /**
   * Support log. A copy of everything the service prints, kept on disk so a
   * user can send it. `file` empty means the default: next to the program if
   * that folder is writable, otherwise beside config.json.
   */
  logging: {
    enabled: boolean;
    file: string;
    max_mb: number;
    keep: number;
  };
  /** SDD-004 optional cloud mirror. Local stays the source of truth. */
  cpapdash: {
    enabled: boolean;
    api_url: string;
    token: string;      // redacted to '********' on read; resend it to keep
    auto_sync: boolean;
    /** platform SDD-059: "Send my nights to CpapDash", on the same token. */
    stream: boolean;
    /** "Let CpapDash support read this install's logs". Off by default. */
    support_logs?: boolean;
    /** hms-cpap SDD-100: "Let my paired phones reach this install from anywhere". */
    remote?: boolean;
  };
  /** SDD-104: "Let devices on the home network read the card". Off by default. */
  serve_cards?: { enabled: boolean };
  /**
   * SDD-078: Garmin SpO2 as an oximetry source. The password is masked like
   * the token above; Garmin's own session tokens are read back masked and
   * never sent from here.
   */
  garmin?: {
    enabled: boolean;
    email: string;
    password: string;   // redacted to '********' on read; resend it to keep
    signed_in?: boolean;
    device_name?: string;
  };
}

/**
 * SDD-005: a CpapDash Mule and Miner unit found on the LAN via mDNS
 * (`_cpapdash._tcp`). Mirrors the JSON from GET /api/discover/devices.
 */
export interface DiscoveredDevice {
  instance: string;       // mDNS instance label, which is the unit serial
  host: string;           // dotted-quad when an A record was supplied
  port: number;
  serial: string;
  fw: string;
  mode: string;           // 'proxy' (serves /dir + /download) or 'cloud'
  local_capable: boolean; // only a proxy-mode unit can feed a local install
  base_url: string;       // what gets written into config.ezshare_url
}

/** #108: GET /api/airsense11/ble/status, the parts Settings reads. */
export interface As11BleStatus {
  paired?: boolean;
  capture?: { enabled: boolean; path: string; bytes: number };
  /** The machine the pairing belongs to; null until one is known. */
  paired_machine?: { address: string; serial: string } | null;
  /** The saved machine said it no longer knows this pairing. */
  pairing_lost?: boolean;
  /** Other ResMed machines seen nearby, never connected to. `refused`: it
   *  was asked once and does not know this pairing. */
  others_nearby?: { name: string; address: string; last_seen: number; refused: boolean }[];
  [key: string]: any;
}

/** #108: the config as Settings saves it: without the paired AirSense 11
 *  (address, serial), which hms-cpap saves itself after the pairing. A page
 *  opened before that would otherwise send the old blank address back. */
export function withoutAs11Machine(cfg: AppConfig): AppConfig {
  const out: AppConfig = JSON.parse(JSON.stringify(cfg));
  if (out.airsense11_ble) {
    delete (out.airsense11_ble as Partial<AppConfig['airsense11_ble']>).address;
    delete out.airsense11_ble.paired_serial;
  }
  return out;
}
