import { Injectable } from '@angular/core';
import { HttpClient, HttpParams } from '@angular/common/http';
import { Observable } from 'rxjs';
import { DashboardData, SessionListItem, SessionDetail, SessionEvent, EventRow, TrendPoint, SignalData, VitalsData, OximetryData, MyAirComparisonRow, BreathData } from '../models/session.model';
import { AppConfig, DiscoveredDevice } from '../models/config.model';
import { EquipmentType, EquipmentProfile, EquipmentItem, EquipmentItemPayload } from '../models/equipment.model';
import { CleaningTask, CleaningTaskType, CleaningSuggestResult } from '../models/cleaning.model';
import type { ClockView, DevicesAnswer } from '../pages/devices/devices-model';
import type { WatchNight } from '../utils/watch-night';

@Injectable({ providedIn: 'root' })
export class CpapApiService {
  constructor(private http: HttpClient) {}

  /** Tail of the support log for the Logs page. */
  getLogs(lines = 2000): Observable<LogTail> {
    return this.http.get<LogTail>('/api/logs', { params: { lines } as any });
  }

  /** SDD-059: the lines written since byte `after` of the file `fileId`. */
  getLogsAfter(after: number, fileId: string, lines = 2000): Observable<LogTail> {
    return this.http.get<LogTail>('/api/logs', { params: { after, file_id: fileId, lines } as any });
  }

  /** SDD-059: the `lines` lines that end at byte `before`. */
  getLogsBefore(before: number, lines = 2000): Observable<LogTail> {
    return this.http.get<LogTail>('/api/logs', { params: { before, lines } as any });
  }

  getHealth(): Observable<{ service: string; status: string; version: string }> {
    return this.http.get<{ service: string; status: string; version: string }>('/health');
  }

  getDashboard(): Observable<DashboardData> {
    return this.http.get<DashboardData>('/api/dashboard');
  }

  getRealtime(): Observable<any> {
    return this.http.get<any>('/api/realtime');
  }

  /**
   * `opened`: this is the list being opened, not refreshed. SDD-078 D2: the
   * opening is an event that asks Garmin for a night still missing; a refresh
   * must not be one, or the refresh timer would become a polling loop.
   */
  getSessions(limit = 20, offset = 0, opened = false): Observable<SessionListItem[]> {
    let params = new HttpParams().set('limit', limit).set('offset', offset);
    if (opened) params = params.set('opened', 1);
    return this.http.get<SessionListItem[]>('/api/sessions', { params });
  }

  getSessionDetail(date: string): Observable<SessionDetail[]> {
    return this.http.get<SessionDetail[]>(`/api/sessions/${date}`);
  }

  getTrend(metric: string, days = 30): Observable<TrendPoint[]> {
    const params = new HttpParams().set('days', days);
    return this.http.get<TrendPoint[]>(`/api/trends/${metric}`, { params });
  }

  getConfig(): Observable<AppConfig> {
    return this.http.get<AppConfig>('/api/config');
  }

  updateConfig(partial: Partial<AppConfig>): Observable<AppConfig> {
    return this.http.put<AppConfig>('/api/config', partial);
  }

  /**
   * SDD-012: restart the service so restart-required settings take effect.
   *
   * Answers 202 and then restarts, so the response arrives before the process
   * goes away. `restarting: false` means this install cannot restart itself
   * (no executable path) and the user has to do it, which the caller must say
   * rather than spin on a process that is never coming back.
   */
  restartService(): Observable<{ accepted: boolean; restarting: boolean;
                                 restart_mode: string; message?: string }> {
    return this.http.post<{ accepted: boolean; restarting: boolean;
                            restart_mode: string; message?: string }>(
      '/api/config/restart', {});
  }

  /// SDD-006: what this build can actually do. The wizard must not offer a
  /// backend the binary was not compiled with, because since 4.6.3 that is a
  /// refuse-to-boot condition rather than a silent SQLite fallback.
  getCapabilities(): Observable<any> {
    return this.http.get('/api/capabilities');
  }

  /// SDD-090: machines the CpapDash Home Assistant integration owns, with
  /// the integration's presence (information only).
  getHaOwners(): Observable<{ owners: HaOwner[] }> {
    return this.http.get<{ owners: HaOwner[] }>('/api/ha/owner');
  }

  /// SDD-090: "Send over MQTT again": gives the machine back to MQTT,
  /// whichever Home Assistant owned it.
  releaseHaOwner(deviceId: string): Observable<{ ok: boolean }> {
    return this.http.post<{ ok: boolean }>('/api/ha/owner/release', { device_id: deviceId });
  }

  /// SDD-020: our nights beside ResMed's, per component. Returns an empty array
  /// rather than an error when myAir is not configured, so a caller that asks
  /// anyway gets one shape back.
  getMyAirComparison(start: string, end: string): Observable<MyAirComparisonRow[]> {
    return this.http.get<MyAirComparisonRow[]>('/api/myair/compare',
      { params: { start, end } });
  }

  /// SDD-020 settings page. Nothing here ever returns a credential: connect
  /// takes the password once and answers with a status.
  getMyAirStatus(): Observable<any> {
    return this.http.get('/api/myair/status');
  }

  /// platform SDD-059: where "Send my nights to CpapDash" stands.
  getCpapDashStreamStatus(): Observable<CpapDashStreamStatus> {
    return this.http.get<CpapDashStreamStatus>('/api/cpapdash/stream');
  }

  /// hms-cpap SDD-105: "Disconnect from CpapDash". The answer's status and
  /// body say which line to show (see cpapdash-disconnect.ts).
  disconnectCpapDash(): Observable<CpapDashDisconnectAnswer> {
    return this.http.post<CpapDashDisconnectAnswer>('/api/cpapdash/disconnect', {});
  }

  /// hms-cpap SDD-100 R10: remote access, its phones and waiting pairings.
  getRemote(): Observable<RemoteStatus> {
    return this.http.get<RemoteStatus>('/api/remote');
  }

  answerRemotePairing(id: string, confirm: boolean): Observable<{ state: string }> {
    return this.http.post<{ state: string }>(
      `/api/remote/pair/${encodeURIComponent(id)}/${confirm ? 'confirm' : 'decline'}`, {});
  }

  removeRemotePhone(id: string): Observable<{ removed: string }> {
    return this.http.delete<{ removed: string }>(`/api/remote/phones/${encodeURIComponent(id)}`);
  }

  myairConnect(username: string, password: string, region: string): Observable<any> {
    return this.http.post('/api/myair/connect', { username, password, region });
  }

  myairVerify(code: string): Observable<any> {
    return this.http.post('/api/myair/verify', { code });
  }

  myairDisconnect(): Observable<any> {
    return this.http.post('/api/myair/disconnect', {});
  }

  /// SDD-057: pairing an AirSense 11 over this host's Bluetooth, in two steps
  /// because the machine shows its code only after the first.
  getAs11BleStatus(): Observable<{compiled: boolean; enabled: boolean; available: boolean;
                                  paired: boolean; pairing: boolean;
                                  capture?: {enabled: boolean; path: string; bytes: number}}> {
    return this.http.get<any>('/api/airsense11/ble/status');
  }

  as11PairStart(): Observable<any> {
    return this.http.post('/api/airsense11/ble/pair/start', {});
  }

  as11PairConfirm(code: string): Observable<any> {
    return this.http.post('/api/airsense11/ble/pair/confirm', { code });
  }

  as11PairCancel(): Observable<any> {
    return this.http.post('/api/airsense11/ble/pair/cancel', {});
  }

  /// The Mule & Miner units streaming to this host (docs/MULE_LOCAL_STREAM.md),
  /// and their firmware: what each runs, what is published, and an update
  /// sent to the unit over the local network.
  getMuleUnits(): Observable<{ units: MuleUnit[] }> {
    return this.http.get<{ units: MuleUnit[] }>('/api/mule');
  }

  getMuleFirmware(serial: string): Observable<MuleFirmware> {
    return this.http.get<MuleFirmware>(`/api/mule/${encodeURIComponent(serial)}/firmware`);
  }

  /**
   * One command to one unit (POST /api/mule/command). Sent at once when the
   * unit is online and idle, else when it is; the answer shows in the unit's
   * commands under its req_id.
   */
  sendMuleCommand(serial: string, cmd: string, args: Record<string, any> = {}): Observable<any> {
    return this.http.post('/api/mule/command', { serial, cmd, ...args });
  }

  /** SDD-065: a DreamStation 2 read through the unit now, from the stored bookmarks. */
  muleDs2Read(serial: string): Observable<any> {
    return this.http.post(`/api/mule/${encodeURIComponent(serial)}/ds2/read`, {});
  }

  /** SDD-085: read a unit's prisma now (the night it holds, or a read when the machine is idle). */
  mulePrismaRead(serial: string): Observable<any> {
    return this.http.post(`/api/mule/${encodeURIComponent(serial)}/prisma/read`, {});
  }

  /** SDD-065: the first day whose sessions the unit's DreamStation 2 reads import. */
  muleDs2ImportFrom(serial: string, date: string): Observable<any> {
    return this.http.post(`/api/mule/${encodeURIComponent(serial)}/ds2/import-from`, { date });
  }

  /** The pairing code printed on the unit, which CpapDash's release check asks for; '' forgets it. */
  setMulePairingCode(serial: string, code: string): Observable<any> {
    return this.http.post(`/api/mule/${encodeURIComponent(serial)}/pairing`, { code });
  }

  /** From CpapDash's latest release: mule, miner or both. `confirm`: past the recording warning. */
  startMuleUpdate(serial: string, target: 'mule' | 'miner' | 'both', confirm = false): Observable<any> {
    return this.http.post(`/api/mule/${encodeURIComponent(serial)}/update`, confirm ? { target, confirm } : { target });
  }

  /** An image file the owner has, for one of the two. */
  uploadMuleImage(serial: string, target: 'mule' | 'miner', file: File, confirm = false): Observable<any> {
    const form = new FormData();
    form.append('target', target);
    if (confirm) form.append('confirm', 'true');
    form.append('image', file, file.name);
    return this.http.post(`/api/mule/${encodeURIComponent(serial)}/update`, form);
  }

  /** A command still queued, taken back before it is sent (409 once sent). */
  cancelMuleCommand(reqId: number): Observable<any> {
    return this.http.delete('/api/mule/command', { params: { req_id: String(reqId) } });
  }

  cancelSleepBridgeCommand(reqId: number): Observable<any> {
    return this.http.delete('/api/sleepbridge/command', { params: { req_id: String(reqId) } });
  }

  /// SDD-062: every device this hms-cpap reads or talks to, in one read.
  /// `fresh` also reads the published versions now (the page's first load).
  getDevices(fresh = false): Observable<DevicesAnswer> {
    return this.http.get<DevicesAnswer>('/api/devices', fresh ? { params: { fresh: '1' } } : {});
  }

  /// SDD-074: the zone names this computer knows, for the Time zone search.
  getClockZones(): Observable<{ zones: string[]; source: string }> {
    return this.http.get<{ zones: string[]; source: string }>('/api/clock/zones');
  }

  /// SDD-074: a machine's (or the ring's) clock: '' this computer, '+10:00', or a zone name.
  setDeviceClock(deviceId: string, setting: string): Observable<{ ok: boolean; clock: ClockView }> {
    return this.http.put<{ ok: boolean; clock: ClockView }>('/api/devices/clock', { device_id: deviceId, setting });
  }

  /// SDD-074 decision 3: back up the machine's nights, then read every archived night again.
  rereadDeviceNights(deviceId: string): Observable<{ ok: boolean; backup: string[] }> {
    return this.http.post<{ ok: boolean; backup: string[] }>('/api/devices/clock/reread', { device_id: deviceId });
  }

  /** A local name; '' clears it. Never sent to the device. */
  renameDevice(kind: string, id: string, name: string): Observable<any> {
    return this.http.put(`/api/devices/${encodeURIComponent(kind)}/${encodeURIComponent(id)}/name`, { name });
  }

  /** Stop listing an away Mule & Miner or Sleep Bridge. Its data stays. */
  forgetDevice(kind: string, id: string): Observable<any> {
    return this.http.delete(`/api/devices/${encodeURIComponent(kind)}/${encodeURIComponent(id)}`);
  }

  /** The public release for one bridge, read now. */
  getSleepBridgeRelease(sender: string): Observable<any> {
    return this.http.get('/api/sleepbridge/release', { params: { sender } });
  }

  /** The public release, downloaded, checked and sent to one bridge. */
  startSleepBridgeRelease(sender: string, confirm = false): Observable<any> {
    return this.http.post(`/api/sleepbridge/${encodeURIComponent(sender)}/update`,
                          confirm ? { source: 'release', confirm } : { source: 'release' });
  }

  /** The machine's summary, pulled now (SDD-062). */
  as11Pull(): Observable<any> {
    return this.http.post('/api/airsense11/ble/pull', {});
  }

  /** Issue #212: a partial Bluetooth night recovered from the machine again. */
  as11RecoverNight(night: string): Observable<any> {
    return this.http.post(`/api/airsense11/ble/nights/${encodeURIComponent(night.replace(/-/g, ''))}/recover`, {});
  }

  /** The saved AirSense 11 pairing removed. */
  as11ForgetPairing(): Observable<any> {
    return this.http.delete('/api/airsense11/ble/pairing');
  }

  /** #108: "Pair a different machine": the pairing and the saved machine removed. */
  as11ForgetMachine(): Observable<any> {
    return this.http.delete('/api/airsense11/ble/machine');
  }

  /** #67: the machine's OS object forgotten and the adapter power-cycled, now. */
  as11ResetBluetooth(): Observable<any> {
    return this.http.post('/api/airsense11/ble/reset', {});
  }

  // ── SDD-064: a DreamStation 2 over this host's Bluetooth ──

  /** Pairing, the machine, the last and next read. */
  getDs2BleStatus(): Observable<any> {
    return this.http.get<any>('/api/ds2/ble/status');
  }

  /** Starts the OS pairing (numeric comparison); follow it on the status. */
  ds2PairStart(): Observable<any> {
    return this.http.post('/api/ds2/ble/pair/start', {});
  }

  /** The person's answer to the six-digit code. */
  ds2PairConfirm(match: boolean): Observable<any> {
    return this.http.post('/api/ds2/ble/pair/confirm', { match });
  }

  ds2PairCancel(): Observable<any> {
    return this.http.post('/api/ds2/ble/pair/cancel', {});
  }

  /** Reads now, in the background; the status says when it is done. */
  ds2Read(): Observable<any> {
    return this.http.post('/api/ds2/ble/read', {});
  }

  /** The first day whose sessions are imported ("YYYY-MM-DD"); earlier ones are skipped and never kept. */
  ds2ImportFrom(date: string): Observable<any> {
    return this.http.post('/api/ds2/ble/import-from', { date });
  }

  /** The pairing removed (the OS bond where the OS allows it). */
  ds2ForgetPairing(): Observable<any> {
    return this.http.delete('/api/ds2/ble/pairing');
  }

  // ── SDD-085: a Löwenstein prisma over this host's Bluetooth ──

  /** Pairing, the link, the machine, the last read and the summary-only nights. */
  getPrismaBleStatus(): Observable<any> {
    return this.http.get<any>('/api/prisma/ble/status');
  }

  /** D3: refused unless the person ticked that the prisma app stops connecting. */
  prismaPairStart(understood: boolean): Observable<any> {
    return this.http.post('/api/prisma/ble/pair/start', { understood });
  }

  /** The four digits on the machine's screen. */
  prismaPairCode(code: string): Observable<any> {
    return this.http.post('/api/prisma/ble/pair/code', { code });
  }

  prismaPairCancel(): Observable<any> {
    return this.http.post('/api/prisma/ble/pair/cancel', {});
  }

  /** The after-night read, on the next link with therapy off. */
  prismaRead(): Observable<any> {
    return this.http.post('/api/prisma/ble/read', {});
  }

  prismaForgetPairing(): Observable<any> {
    return this.http.delete('/api/prisma/ble/pairing');
  }

  /** The card at its saved address, probed now: an ez Share's listing, or a FlashAir's own. */
  testSource(transport: 'ezshare' | 'flashair'): Observable<{ status: string; url: string; error?: string;
                                                              bridge_serial?: string; bridge_fw?: string }> {
    return this.http.get<any>('/api/config/test-ezshare', { params: { transport } });
  }

  /** The Sleep Bridges streaming to this host (docs/SLEEP_BRIDGE_LOCAL_STREAM.md). */
  getSleepBridges(): Observable<SleepBridgeStatus> {
    return this.http.get<SleepBridgeStatus>('/api/sleepbridge');
  }

  /**
   * SDD-073 D4 / D8: this bridge's folder becomes the source (Local folder,
   * its card format). restart: true restarts hms-cpap in place (Devices page);
   * the web wizard sends false, its own finish restarts.
   */
  useSleepBridge(sender: string, restart: boolean): Observable<SleepBridgeUse> {
    return this.http.post<SleepBridgeUse>(`/api/sleepbridge/${encodeURIComponent(sender)}/use`, { restart });
  }

  /**
   * platform SDD-074 D6: forgets a card this bridge has seen (its `key` as
   * GET /api/sleepbridge lists it); never the one in its slot.
   */
  forgetSleepBridgeCard(sender: string, key: string): Observable<{ forgotten: string; card_read_dropped: boolean }> {
    return this.http.post<{ forgotten: string; card_read_dropped: boolean }>(
      `/api/sleepbridge/${encodeURIComponent(sender)}/cards/forget`, { key });
  }

  /** SDD-073 D3: a QR code of `text`, as rows of '0' and '1' (no quiet zone). */
  getSleepBridgeQr(text: string): Observable<{ size: number; rows: string[] }> {
    return this.http.get<{ size: number; rows: string[] }>('/api/sleepbridge/qr', { params: { text } });
  }

  /** A firmware image file to one bridge, sent over its own stream connection. */
  uploadSleepBridgeImage(sender: string, file: File, confirm = false): Observable<any> {
    const fd = new FormData();
    if (confirm) fd.append('confirm', 'true');
    fd.append('file', file, file.name);
    return this.http.post(`/api/sleepbridge/${encodeURIComponent(sender)}/update`, fd);
  }

  /** One command to one bridge (docs/SLEEP_BRIDGE_LOCAL_STREAM.md, "Commands"). */
  sleepBridgeCommand(body: { sender: string; cmd: string; [arg: string]: unknown }): Observable<any> {
    return this.http.post('/api/sleepbridge/command', body);
  }

  completeSetup(): Observable<any> {
    return this.http.post('/api/setup', {});
  }

  // SDD-006 phase 2. All three refuse with 403 once setup is complete, so a
  // finished install does not expose database provisioning on the LAN forever.

  /// Connect with the candidate credentials and report whether the target
  /// already holds sessions, WITHOUT creating anything.
  testDatabase(db: any): Observable<DbTestResult> {
    return this.http.post<DbTestResult>('/api/setup/test-db', db);
  }

  /// Provision the database and its owner. `admin_user`/`admin_password` are
  /// request-scoped: the backend never persists, returns or logs them.
  createDatabase(db: any): Observable<DbTestResult> {
    return this.http.post<DbTestResult>('/api/setup/create-db', db);
  }

  /// Write the config, mark setup complete, and restart. Answers 202 BEFORE the
  /// restart, so this response arrives; the caller then polls /health.
  applySetup(payload: any): Observable<ApplyResult> {
    return this.http.post<ApplyResult>('/api/setup/apply', payload);
  }

  /// SDD-006 phase 4. Whether start-at-login is installed and whether we may
  /// manage it (the desktop installer owns it when there is one).
  getAutostart(): Observable<any> {
    return this.http.get('/api/setup/autostart');
  }

  setAutostart(enabled: boolean, scope: 'login' | 'boot' = 'login'): Observable<any> {
    return this.http.post('/api/setup/autostart', { enabled, scope });
  }

  health(): Observable<any> {
    return this.http.get('/health');
  }

  getSessionSignals(date: string): Observable<SignalData> {
    return this.http.get<SignalData>(`/api/sessions/${date}/signals`);
  }

  getSessionVitals(date: string, interval = 30): Observable<VitalsData> {
    const params = new HttpParams().set('interval', interval);
    return this.http.get<VitalsData>(`/api/sessions/${date}/vitals`, { params });
  }

  getSessionOximetry(date: string, interval = 4): Observable<OximetryData> {
    const params = new HttpParams().set('interval', interval);
    return this.http.get<OximetryData>(`/api/sessions/${date}/oximetry`, { params });
  }

  /** SDD-001 F3: the night's breaths, column-oriented. */
  getSessionBreaths(date: string): Observable<BreathData> {
    return this.http.get<BreathData>(`/api/sessions/${date}/breaths`);
  }

  getSessionEvents(date: string): Observable<SessionEvent[]> {
    return this.http.get<SessionEvent[]>(`/api/sessions/${date}/events`);
  }

  /** SDD-009: cross-night event search. Empty/zero filters are omitted. */
  getEvents(filters: { start?: string; end?: string; types?: string[];
                       minDuration?: number; limit?: number; offset?: number }):
      Observable<EventRow[]> {
    let params = new HttpParams()
      .set('limit', filters.limit ?? 100)
      .set('offset', filters.offset ?? 0);
    if (filters.start) params = params.set('start', filters.start);
    if (filters.end) params = params.set('end', filters.end);
    if (filters.types?.length) params = params.set('types', filters.types.join(','));
    if (filters.minDuration) params = params.set('min_duration', filters.minDuration);
    return this.http.get<EventRow[]>('/api/events', { params });
  }

  testEzshare(url: string): Observable<{ status: string; url: string; error?: string }> {
    return this.http.get<{ status: string; url: string; error?: string }>(
      `/api/config/test-ezshare?url=${encodeURIComponent(url)}`
    );
  }

  /**
   * SDD-005: browse the LAN for CpapDash Mule and Miner units over mDNS.
   * Blocks server-side for ~2.5s. An empty list is a successful scan that
   * found nothing, not an error.
   */
  discoverDevices(): Observable<{ devices: DiscoveredDevice[]; count: number }> {
    return this.http.get<{ devices: DiscoveredDevice[]; count: number }>(
      '/api/discover/devices'
    );
  }

  /** SDD-005: force one burst cycle now. Not the same as /api/backfill. */
  syncNow(): Observable<{ outcome: string; accepted: boolean }> {
    return this.http.post<{ outcome: string; accepted: boolean }>('/api/sync/now', {});
  }

  /** Settings, Database: every night's daily summary, recomputed from its sessions. */
  recomputeDailySummary(): Observable<{ accepted: boolean }> {
    return this.http.post<{ accepted: boolean }>('/api/daily-summary/recompute', {});
  }

  triggerMlTraining(): Observable<any> {
    return this.http.post<any>('/api/ml/train', {});
  }

  /** The AirSense 11's live figures (Settings: airsense11_ble.live_stats). */
  getAs11Live(): Observable<any> {
    return this.http.get<any>('/api/as11/live');
  }

  /** SDD-085: the prisma's live figures over this host's Bluetooth. */
  getPrismaLive(): Observable<any> {
    return this.http.get<any>('/api/prisma/live');
  }

  getMlStatus(): Observable<any> {
    return this.http.get<any>('/api/ml/status');
  }

  triggerBackfill(startDate?: string, endDate?: string): Observable<any> {
    const body: any = {};
    if (startDate) body.start_date = startDate;
    if (endDate) body.end_date = endDate;
    return this.http.post<any>('/api/backfill', body);
  }

  getBackfillStatus(): Observable<any> {
    return this.http.get<any>('/api/backfill/status');
  }

  /** SDD-103: whether ring recordings are saved as files, and the folder they go to. */
  getOximetryFiles(): Observable<{ enabled: boolean; folder: string }> {
    return this.http.get<{ enabled: boolean; folder: string }>('/api/oximetry/files');
  }

  /** SDD-103 D5: "Write past recordings", once, at the person's press. */
  writeOximetryPast(): Observable<{ written: number; enabled: boolean }> {
    return this.http.post<{ written: number; enabled: boolean }>('/api/oximetry/files/write-past', {});
  }

  uploadOximetryCsv(file: File): Observable<any> {
    const fd = new FormData();
    fd.append('file', file);
    return this.http.post<any>('/api/upload/oximetry', fd);
  }

  uploadCpapZip(file: File): Observable<any> {
    const fd = new FormData();
    fd.append('file', file);
    return this.http.post<any>('/api/upload/cpap', fd);
  }

  scanBackfillDates(): Observable<{folders: number; start_date?: string; end_date?: string; local_dir?: string; message?: string}> {
    return this.http.get<any>('/api/backfill/scan');
  }

  getLlmPrompt(): Observable<{prompt: string; path: string}> {
    return this.http.get<{prompt: string; path: string}>('/api/llm-prompt');
  }

  updateLlmPrompt(prompt: string): Observable<any> {
    return this.http.put<any>('/api/llm-prompt', { prompt });
  }

  testBle(): Observable<{compiled: boolean; available: boolean; status: string; adapter?: string; backend?: string}> {
    return this.http.get<any>('/api/config/test-ble');
  }

  getInsights(days = 90): Observable<any[]> {
    const params = new HttpParams().set('days', days);
    return this.http.get<any[]>('/api/insights', { params });
  }

  getLatestSummary(): Observable<any[]> {
    const params = new HttpParams().set('period', 'daily').set('limit', 1);
    return this.http.get<any[]>('/api/summaries', { params });
  }

  getDailySummaryForDate(date: string): Observable<any[]> {
    const params = new HttpParams().set('start', date).set('end', date);
    return this.http.get<any[]>('/api/daily-summary', { params });
  }

  forceCompleteSession(date: string): Observable<any> {
    return this.http.post<any>(`/api/sessions/${date}/force-complete`, {});
  }

  generateSessionSummary(date: string): Observable<any> {
    return this.http.post<any>(`/api/sessions/${date}/generate-summary`, {});
  }

  reparseSession(date: string): Observable<any> {
    return this.http.post<any>(`/api/sessions/${date}/reparse`, {});
  }

  /** SDD-029: remove the night from the database; a Reparse of it restores it. */
  removeNight(date: string): Observable<any> {
    return this.http.delete<any>(`/api/sessions/${date}`);
  }

  /** SDD-036: the removed nights (YYYY-MM-DD, newest first), to restore from the sessions page. */
  removedNights(): Observable<{ nights: string[] }> {
    return this.http.get<{ nights: string[] }>('/api/removed-nights');
  }

  /** SDD-041: what the last update check found. Never touches the network. */
  getUpdateStatus(): Observable<UpdateStatus> {
    return this.http.get<UpdateStatus>('/api/update');
  }

  /** SDD-041: "check now", which asks GitHub and answers with the result. */
  checkForUpdate(): Observable<UpdateStatus> {
    return this.http.post<UpdateStatus>('/api/update/check', {});
  }

  /** SDD-041 D1: the one click. 202 once started; 409 with the reason when refused. */
  applyUpdate(now: boolean): Observable<UpdateStatus> {
    return this.http.post<UpdateStatus>('/api/update/apply', { now });
  }

  collectOximetry(): Observable<any> {
    return this.http.post<any>('/api/oximetry/collect', {});
  }

  /** SDD-078: "Fetch from Garmin now" (an event, D2). 202 accepted, 409 when not set up. */
  garminFetch(): Observable<any> {
    return this.http.post<any>('/api/garmin/fetch', {});
  }

  // SDD-098: an Apple Watch's night, pushed from the iPhone.

  /** The watch's night as shown: its stages and its readings. */
  getWatchNight(date: string): Observable<WatchNight> {
    return this.http.get<WatchNight>(`/api/watch/night/${date}`);
  }

  /** The same for the newest night the watch has; `night` null when it has none. */
  getWatchLatest(): Observable<{ night: WatchNight | null }> {
    return this.http.get<{ night: WatchNight | null }>('/api/watch/latest');
  }

  /** The watch's figures per night, oldest first. */
  getWatchTrend(days = 30): Observable<{ days: number; nights: WatchNight[] }> {
    return this.http.get<{ days: number; nights: WatchNight[] }>('/api/watch/trend', {
      params: new HttpParams().set('days', days),
    });
  }

  /** The Apple Watch card: set up or not, what is stored, the last upload. */
  getAppleHealthSetup(): Observable<any> {
    return this.http.get<any>('/api/health/apple/setup');
  }

  /** The token, for the card's "show". 404 when none has been made. */
  getAppleHealthToken(): Observable<{ token: string }> {
    return this.http.get<{ token: string }>('/api/health/apple/token');
  }

  /** A new token; the one in use stops working at once. */
  newAppleHealthToken(): Observable<{ token: string }> {
    return this.http.post<{ token: string }>('/api/health/apple/token', {});
  }

  /** Remove the connection; `data` also deletes what the watch brought. */
  removeAppleHealth(data: boolean): Observable<any> {
    return this.http.delete<any>('/api/health/apple', {
      params: new HttpParams().set('data', data ? '1' : '0'),
    });
  }

  /** SDD-080 D7: the OSCAR fields, the program found, the last check, the reader. */
  getOscar(): Observable<any> {
    return this.http.get<any>('/api/oscar');
  }

  /** SDD-080 D7: the three fields saved, each checked; the answer carries the check. */
  saveOscar(s: { program: string; data_dir: string; profile: string }): Observable<any> {
    return this.http.put<any>('/api/oscar', s);
  }

  /** SDD-080 D7: "Read now", one OSCAR read of the card. 409 until an encrypted card was found. */
  oscarReadNow(): Observable<any> {
    return this.http.post<any>('/api/oscar/read', {});
  }

  /** SDD-081 D4: Forget the OSCAR helper; the next one to connect is remembered. */
  forgetOscarHelper(): Observable<any> {
    return this.http.delete<any>('/api/oscar/helper');
  }

  /** SDD-078 D4: the code Garmin asked for, entered on the Devices page. */
  garminMfa(code: string): Observable<any> {
    return this.http.post<any>('/api/garmin/mfa', { code });
  }

  /** SDD-013: the local sleep model's state, for its Settings section. */
  getLocalModelStatus(): Observable<any> {
    return this.http.get<any>('/api/local-model/status');
  }

  /** SDD-013: the switch on. 202 (on, or the download queued); 409 with the reason. */
  enableLocalModel(): Observable<any> {
    return this.http.post<any>('/api/local-model/enable', {});
  }

  disableLocalModel(): Observable<any> {
    return this.http.post<any>('/api/local-model/disable', {});
  }

  /** SDD-013: "Load model from file", for an install with no network. */
  loadLocalModelFile(file: File): Observable<any> {
    const fd = new FormData();
    fd.append('file', file, file.name);
    return this.http.post<any>('/api/local-model/file', fd);
  }

  exportSleepHq(date: string): Observable<any> {
    return this.http.post<any>(`/api/sleephq/export/${date}`, {});
  }

  /**
   * SDD-082: `extra` carries the kind (clinician, compliance; absent is the
   * standard report), a compliance report's rule and the PDF's language.
   */
  generateReport(start: string, end: string,
                 extra: { kind?: string; rule?: { hours: number; share: number }; language?: string } = {}):
      Observable<{ report_id: number; status: string }> {
    return this.http.post<any>('/api/reports/generate', { start, end, ...extra });
  }

  listReports(): Observable<any[]> {
    return this.http.get<any[]>('/api/reports');
  }

  getReportStatus(id: number): Observable<any> {
    return this.http.get<any>(`/api/reports/${id}/status`);
  }

  /**
   * SDD-021, issue #35: resolved against <base href>, not against the site root.
   *
   * This one is used as an <a href>, so it never passes through
   * apiBaseInterceptor, which only sees Angular HttpClient calls. Under Home
   * Assistant Ingress the UI is served at /api/hassio_ingress/<token>/, so a
   * root-absolute '/api/reports/1/download' asked Home Assistant itself and
   * came back 404 for every add-on user. Outside Ingress document.baseURI is
   * '<origin>/', so this is the same URL it always was.
   */
  downloadReportUrl(id: number): string {
    return new URL(`api/reports/${id}/download`, document.baseURI).toString();
  }

  /**
   * A Sleep Bridge's diagnostics file (a zip), as an <a href>: resolved
   * against <base href> for the same reason as downloadReportUrl.
   */
  sleepBridgeDiagnosticsUrl(sender: string): string {
    return new URL(`api/sleepbridge/${encodeURIComponent(sender)}/diagnostics`, document.baseURI).toString();
  }

  getEquipmentTypes(): Observable<{ types: EquipmentType[] }> {
    return this.http.get<{ types: EquipmentType[] }>('/api/equipment/types');
  }

  getEquipmentProfiles(): Observable<{ profiles: EquipmentProfile[] }> {
    return this.http.get<{ profiles: EquipmentProfile[] }>('/api/equipment/profiles');
  }

  createEquipmentProfile(name: string): Observable<EquipmentProfile> {
    return this.http.post<EquipmentProfile>('/api/equipment/profiles', { name });
  }

  renameEquipmentProfile(id: number, name: string): Observable<any> {
    return this.http.put<any>(`/api/equipment/profiles/${id}`, { name });
  }

  deleteEquipmentProfile(id: number): Observable<any> {
    return this.http.delete<any>(`/api/equipment/profiles/${id}`);
  }

  createEquipmentItem(payload: EquipmentItemPayload): Observable<EquipmentItem> {
    return this.http.post<EquipmentItem>('/api/equipment', payload);
  }

  updateEquipmentItem(id: number, payload: EquipmentItemPayload): Observable<EquipmentItem> {
    return this.http.put<EquipmentItem>(`/api/equipment/${id}`, payload);
  }

  deleteEquipmentItem(id: number): Observable<any> {
    return this.http.delete<any>(`/api/equipment/${id}`);
  }

  getSupplies(): Observable<{ items: EquipmentItem[] }> {
    return this.http.get<{ items: EquipmentItem[] }>('/api/supplies');
  }

  // ── SDD-007: cleaning schedules ────────────────────────────────────────────
  // The wash half of upkeep. `status` comes back computed on every read, so
  // callers never cache it.

  getCleaningTypes(): Observable<CleaningTaskType[]> {
    return this.http.get<CleaningTaskType[]>('/api/cleaning/types');
  }

  getCleaningTasks(profileId: number): Observable<CleaningTask[]> {
    return this.http.get<CleaningTask[]>(`/api/cleaning?profile_id=${profileId}`);
  }

  updateCleaningTask(id: number, patch: Partial<CleaningTask>): Observable<CleaningTask> {
    return this.http.put<CleaningTask>(`/api/cleaning/${id}`, patch);
  }

  deleteCleaningTask(id: number): Observable<any> {
    return this.http.delete<any>(`/api/cleaning/${id}`);
  }

  /** Stamps the completion, which is what advances the due clock. */
  markCleaningDone(id: number): Observable<CleaningTask> {
    return this.http.post<CleaningTask>(`/api/cleaning/${id}/done`, {});
  }

  /**
   * Seeds the suggested set for a setup, all disabled. Idempotent on
   * (profile, task_key), so pressing it twice is safe.
   */
  suggestCleaningTasks(profileId: number): Observable<CleaningSuggestResult> {
    return this.http.post<CleaningSuggestResult>('/api/cleaning/suggest',
                                                 { profile_id: profileId });
  }
}

/** SDD-090: one machine the Home Assistant integration owns (GET /api/ha/owner). */
export interface HaOwner {
  device_id: string;
  ha_id: string;
  name: string;
  since: number;
  connected: boolean;
  version: string;
  last_ping: number | null;
  age_s?: number;
  rtt_ms?: number;
}

export interface DbTestResult {
  ok: boolean;
  error: string;
  schema_present: boolean;
  session_count: number;
}

export interface ApplyResult {
  accepted: boolean;
  restarting: boolean;
  restart_mode: 'supervised' | 'reexec' | 'manual';
  message?: string;
}

/** platform SDD-059: GET /api/cpapdash/stream. */
export interface CpapDashStreamStatus {
  stream: boolean;
  /** off | no_token | connecting | connected | unreachable | refused | revoked | closed | unavailable */
  state: string;
  http_status?: number;
  reason?: string;
  since?: string;
  last_ack_at?: string;
  files_acked?: number;
  bytes_acked?: number;
  queued?: number;
}

/** hms-cpap SDD-105: POST /api/cpapdash/disconnect, when it answers 200. */
export interface CpapDashDisconnectAnswer {
  state: string;
  /** unlinked | not_linked | token_unknown | not_found */
  cloud: string;
}

/** hms-cpap SDD-100: GET /api/remote. */
export interface RemoteStatus {
  enabled: boolean;
  /** off | no_token | connecting | connected | token_refused | other_account | replaced | no_plan
   *  | not_available | install_limit */
  state: string;
  /** platform SDD-080 D10: the relay answered when the page last asked. */
  relay_available?: boolean;
  message?: string;
  name?: string;
  address?: string;
  channels?: number;
  install_id?: string;
  phones: { id: string; name: string; paired_at: string; last_used: string | null }[];
  pairing: { id: string; name: string; code: string }[];
}

/** SDD-041: GET /api/update and POST /api/update/check. */
export interface UpdateStatus {
  current: string;
  latest: string;
  available: boolean;
  containerised: boolean;
  checked: boolean;
  checked_at: string;
  notes: string;
  release_url: string;
  error: string;
  assets: { platform: string; kind: string; name: string; size: number }[];
  /** An update is available AND this install can apply it. */
  can_apply: boolean;
  /** supervisor, systemd, or '' when nothing here installs updates. */
  installer: string;
  applying: boolean;
  /** downloading, verifying, handing_off; '' when idle. */
  apply_step: string;
  auto_update: boolean;
  /** sqlite, postgresql, mysql: D6 says who owns a data rollback. */
  database: string;
  last_result: { present: boolean; ok: boolean; version: string; step: string; message: string; at: string };
}

export interface LogTail {
  path: string;
  active: boolean;
  size_bytes: number;
  lines: string[];
  total_lines?: number;
  truncated: boolean;
  error?: string;
  // SDD-059: the byte cursor around `lines`.
  start?: number;
  end?: number;
  file_id?: string;
  at_start?: boolean;
  rotated?: boolean;   // an `after` whose cursor was another file's: this is the tail
  more?: boolean;      // an `after` capped: ask again from `end`
}

/** One Mule & Miner as GET /api/mule lists it. */
export interface MuleUnit {
  serial: string;
  machine: string;
  online: boolean;
  streaming: boolean;
  night_landing: boolean;
  fw: string;
  miner_fw: string;
  ip: string;
  last_heard: number;
  last_block: number;
  blocks_stored: number;
  /** The unit's last state frame, as it sent it. */
  state?: MuleState;
  /** Its recent commands, newest first. */
  commands?: MuleCommand[];
}

/** What a unit reports of itself that the page shows. */
export interface MuleState {
  /** The O2 ring's Bluetooth, on the miner. */
  o2_enabled?: boolean;
  /** The machine's own Bluetooth mode, on the miner. */
  as11?: { enabled?: boolean; paired?: boolean; streaming?: boolean };
}

/** One command as GET /api/mule lists it. */
export interface MuleCommand {
  req_id: number;
  cmd: string;
  args: Record<string, any>;
  automatic: boolean;
  /** queued (unit offline or busy), sent, answered */
  state: string;
  queued_at: number;
  sent_at: number;
  answered_at: number;
  result: any;
}

/** An update as it runs on one unit (GET /api/mule/{serial}/update). */
export interface MuleUpdateJob {
  target: string;
  source: string;
  /** queued, downloading, sending, waiting, done, failed */
  phase: string;
  /** mule or miner: the image in hand */
  step: string;
  sent: number;
  total: number;
  error: string;
  fw_before: string;
  miner_fw_before: string;
  fw_after: string;
  miner_fw_after: string;
  started: number;
  finished: number;
  running: boolean;
  log: string[];
}

/** GET /api/mule/{serial}/firmware. */
export interface MuleFirmware {
  serial: string;
  known: boolean;
  online: boolean;
  ip: string;
  fw: string;
  miner_fw: string;
  /** streaming, or streamed and not landed here yet: no update now */
  night_open: boolean;
  manifest: { url: string; error: string; read_at: number };
  /** A pairing code is kept for the unit, so its releases can be read. */
  pairing_set: boolean;
  latest: { mule: string; miner: string };
  update_available: { mule: boolean; miner: boolean };
  job: MuleUpdateJob | null;
}

/** A firmware update to a Sleep Bridge, as it runs (GET /api/sleepbridge, `update`). */
export interface SleepBridgeUpdate {
  req_id: number;
  /** sending, waiting, restarting, done, failed */
  phase: string;
  running: boolean;
  total: number;
  sent: number;
  image_version: string;
  fw_before: string;
  fw_after: string;
  error: string;
}

export interface SleepBridge {
  sender: string;
  machine: string;
  online: boolean;
  last_heard: number;
  last_batch: number;
  /** What the bridge said it runs, in its last hello. */
  fw_version: string;
  /** The machine wrote to its card recently: no update now. */
  night_open: boolean;
  update: SleepBridgeUpdate | null;
  card_machine: string;
  card_format: string;
  /** The card learned on a computer this bridge holds (a .cpapcard), or null. */
  learned: SleepBridgeLearned | null;
  /** SDD-073: the bridge's folder, read as a Local folder source. */
  card_root?: string;
  /** SDD-073: the latest real hello in this run (epoch s), 0 none. */
  session_started_at?: number;
  /** SDD-073: the latest card statement in this run (epoch s), 0 none. */
  card_stated_at?: number;
}

/** SDD-073: POST /api/sleepbridge/{sender}/use. */
export interface SleepBridgeUse {
  ok: boolean;
  local_dir?: string;
  format?: string;
  format_known?: boolean;
  restarting?: boolean;
  restart_mode?: string;
  error?: string;
}

/** A learned card on one bridge, and whether the bridge latched it. */
export interface SleepBridgeLearned {
  volume_serial: string;
  boot_sha256: string;
  read_at: string;
  fat: string;
  /** "", fed, fat16, another_layout, session_zero, unreadable */
  state: string;
  sectors_fed: number;
  /** waiting, latched, mismatch, not_used */
  verdict: string;
  reason: string;
}

export interface SleepBridgeStatus {
  available: boolean;
  port: number;
  bridges: SleepBridge[];
}
