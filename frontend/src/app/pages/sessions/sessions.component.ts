import { isGradable, indexLabelKey, isSummaryOnlyNight, isMachineSummaryNight } from '../../utils/index-kind';
import { Component, OnInit, OnDestroy, ChangeDetectorRef, HostListener, inject } from '@angular/core';
import { Subscription } from 'rxjs';
import { LiveService } from '../../services/live.service';
import { CommonModule } from '@angular/common';
import { Router } from '@angular/router';
import { TranslatePipe, TranslateService } from '@ngx-translate/core';
import { CpapApiService } from '../../services/cpap-api.service';
import { SessionListItem } from '../../models/session.model';
import { formatIndex } from '../../utils/format';

@Component({
  selector: 'app-sessions',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  templateUrl: './sessions.component.html',
  styleUrls: ['./sessions.component.css']
})
export class SessionsComponent implements OnInit, OnDestroy {
  sessions: SessionListItem[] = [];
  actionInProgress: Record<string, boolean> = {};
  actionMessage: Record<string, string> = {};
  /** Issue #212: this install reads an AirSense 11 over its own Bluetooth. */
  as11BleMode = false;
  /** Where the open row menu sits on the window (toggleMenu). */
  menuPos: { top: number | null; bottom: number | null; right: number } = { top: 0, bottom: null, right: 0 };
  private menuAnchor: HTMLElement | null = null;
  openMenu: string | null = null;
  sleephqEnabled = false;   // gates the per-session "Upload to SleepHQ" action
  // SDD-092: reload when a night is stored, not on a clock.
  private readonly live = inject(LiveService);
  private liveSub: Subscription | null = null;

  // Recency-based pagination: load the latest `pageSize` nights, then "Load more"
  // walks back through history a page at a time.
  readonly pageSize = 20;
  hasMore = true;
  loadingMore = false;
  /** False until the first answer (or failure) of the list: the heading says Loading, not (0). */
  loaded = false;

  // Compare-nights selection.
  compareMode = false;
  selectedDays: string[] = [];

  // SDD-036: removed nights, restorable from below the table. Removing a night
  // deletes its row, and with it the only Reparse that could bring it back.
  removedNights: string[] = [];
  showRemoved = false;

  constructor(private api: CpapApiService, private cdr: ChangeDetectorRef, private router: Router,
              private t: TranslateService) {}

  dayOf(s: SessionListItem): string {
    return s.sleep_day || this.sleepDay(s.session_start);
  }

  toggleCompareMode(): void {
    this.compareMode = !this.compareMode;
    this.selectedDays = [];
    this.openMenu = null;
  }

  isSelected(s: SessionListItem): boolean {
    return this.selectedDays.includes(this.dayOf(s));
  }

  toggleSelect(s: SessionListItem): void {
    const d = this.dayOf(s);
    const i = this.selectedDays.indexOf(d);
    if (i >= 0) this.selectedDays.splice(i, 1);
    else if (this.selectedDays.length < 2) this.selectedDays.push(d);
  }

  openCompare(): void {
    if (this.selectedDays.length === 2) {
      this.router.navigate(['/compare', this.selectedDays[0], this.selectedDays[1]]);
    }
  }

  onRow(s: SessionListItem): void {
    if (this.compareMode) this.toggleSelect(s);
    else this.router.navigate(['/sessions', this.dayOf(s)]);
  }

  ngOnInit() {
    this.loadSessions(true);
    this.liveSub = this.live.changes('night').subscribe(() => this.loadSessions());
    this.api.getConfig().subscribe({
      next: (cfg) => {
        this.sleephqEnabled = !!cfg.sleephq?.enabled;
        // Issue #212: recovery from the machine is a Bluetooth-mode action.
        this.as11BleMode = !!cfg.airsense11_ble?.enabled;
      },
      error: () => {},
    });
  }

  ngOnDestroy() {
    this.liveSub?.unsubscribe();
  }

  @HostListener('document:click')
  onDocumentClick() {
    this.openMenu = null;
  }

  toggleMenu(event: Event, day: string): void {
    event.stopPropagation();
    this.openMenu = this.openMenu === day ? null : day;
    this.menuAnchor = this.openMenu ? (event.currentTarget as HTMLElement) : null;
    this.placeMenu();
  }

  /**
   * The table scrolls sideways inside its own strip (phones), and that strip
   * clips anything that sticks out of it, so a row's menu in a short list was
   * cut off. The menu is placed on the window instead, under its button, or
   * above it when there is no room below, and follows the button when the
   * page or the strip scrolls.
   */
  @HostListener('window:scroll')
  @HostListener('window:resize')
  placeMenu(): void {
    if (!this.openMenu || !this.menuAnchor) return;
    const r = this.menuAnchor.getBoundingClientRect();
    const below = window.innerHeight - r.bottom;
    this.menuPos = below >= 260 || below >= r.top
      ? { top: r.bottom + 4, bottom: null, right: window.innerWidth - r.right }
      : { top: null, bottom: window.innerHeight - r.top + 4, right: window.innerWidth - r.right };
  }

  private loadSessions(opened = false) {
    // Refresh keeps however many pages are already loaded so the 30s poll
    // doesn't snap the list back to the first page.
    const limit = Math.max(this.pageSize, this.sessions.length);
    this.api.getSessions(limit, 0, opened).subscribe({
      next: s => {
        this.loaded = true;
        this.sessions = s;
        this.hasMore = s.length === limit;
        this.cdr.detectChanges();
      },
      error: e => { this.loaded = true; console.error('Sessions error:', e); }
    });
    this.loadRemovedNights();
  }

  private loadRemovedNights() {
    this.api.removedNights().subscribe({
      next: r => {
        this.removedNights = r?.nights ?? [];
        this.cdr.detectChanges();
      },
      error: () => {},
    });
  }

  /** SDD-036: Restore is the Reparse of that date, which clears the record first. */
  restoreNight(day: string): void {
    const key = day + '_restore';
    this.actionInProgress[key] = true;
    this.actionMessage[key] = '';
    this.api.reparseSession(day).subscribe({
      next: () => {
        this.actionInProgress[key] = false;
        this.removedNights = this.removedNights.filter(d => d !== day);
        this.cdr.detectChanges();
        setTimeout(() => this.loadSessions(), 2000);
      },
      error: () => {
        this.actionInProgress[key] = false;
        this.actionMessage[key] = 'Failed';
        this.cdr.detectChanges();
      }
    });
  }

  loadMore() {
    if (this.loadingMore || !this.hasMore) return;
    this.loadingMore = true;
    this.api.getSessions(this.pageSize, this.sessions.length).subscribe({
      next: s => {
        this.sessions = [...this.sessions, ...s];
        this.hasMore = s.length === this.pageSize;
        this.loadingMore = false;
        this.cdr.detectChanges();
      },
      error: e => {
        console.error('Load more error:', e);
        this.loadingMore = false;
      }
    });
  }

  isRowBusy(s: any): boolean {
    const day = s.sleep_day || this.sleepDay(s.session_start);
    return !!(this.actionInProgress[day] || this.actionInProgress[day + '_sum'] ||
              this.actionInProgress[day + '_rep'] || this.actionInProgress[day + '_oxi'] ||
              this.actionInProgress[day + '_pdf'] || this.actionInProgress[day + '_shq'] ||
              this.actionInProgress[day + '_del'] || this.actionInProgress[day + '_rec']);
  }

  /** Issue #212: a partial Bluetooth night that can be recovered from the machine. */
  canRecoverAs11(s: any): boolean {
    return this.as11BleMode && (s.as11_recover === true || s.as11_recover === 't');
  }

  /**
   * Issue #212: ask for the night to be read again from the machine's stored
   * pages. Done now if the machine answers, else the next time it does.
   */
  recoverAs11(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    const key = day + '_rec';
    this.actionInProgress[key] = true;
    this.actionMessage[key] = '';
    this.api.as11RecoverNight(day).subscribe({
      next: () => {
        this.actionInProgress[key] = false;
        this.actionMessage[key] = this.t.instant('sessions.actions.recoverAsked');
        this.cdr.detectChanges();
      },
      error: () => {
        this.actionInProgress[key] = false;
        this.actionMessage[key] = 'Failed';
        this.cdr.detectChanges();
      }
    });
  }

  rowMessage(s: any): string {
    const day = s.sleep_day || this.sleepDay(s.session_start);
    return this.actionMessage[day] || this.actionMessage[day + '_sum'] ||
           this.actionMessage[day + '_rep'] || this.actionMessage[day + '_oxi'] ||
           this.actionMessage[day + '_pdf'] || this.actionMessage[day + '_shq'] ||
           this.actionMessage[day + '_del'] || this.actionMessage[day + '_rec'] || '';
  }

  isLive(s: any): boolean {
    // SDD-008: prefer the state the API derived from the transfer ledger. A
    // partial night has session_end set but is NOT done, and the old test below
    // would have called it Done, which is the mislabel this exists to stop.
    if (s.night_state) return s.night_state === 'live';
    return s.has_live === 't' || s.has_live === '1' || s.has_live === true || !s.session_end;
  }

  /**
   * SDD-008: the transfer settled without the machine's own daily record. The
   * night is shown, not hidden, but marked, and it is left out of compliance
   * and trend aggregates because its usage hours are short rather than unknown.
   */
  isPartial(s: any): boolean {
    return s.night_state === 'partial' || s.partial === true || s.partial === 't';
  }

  /**
   * A night that exists only as an O2 ring recording (CSV upload or BLE pull);
   * there is no CPAP session behind the row, so the machine columns are blank.
   */
  isOximetryOnly(s: any): boolean {
    return +s.oximetry_only > 0 || s.oximetry_only === true || s.oximetry_only === 't';
  }

  /** SDD-085 D4: a prisma's Bluetooth summary: usage only here, no AHI, no events. */
  isSummaryOnly(s: any): boolean {
    return isSummaryOnlyNight(s);
  }

  /** SDD-106: a summary-only night from the machine's STR, which has its AHI. */
  isMachineSummary(s: any): boolean {
    return isMachineSummaryNight(s);
  }

  /** SDD-079: AHI, like the rest of the index group, renders at two decimals. */
  /// SDD-024: exposed to the template so each ROW answers for itself. A user
  /// who changed machines has both kinds in one list.
  isGradable = isGradable;
  indexLabelKey = indexLabelKey;

  /**
   * SDD-024: does any loaded row carry an apnea-only index?
   *
   * Gates the footnote that explains the asterisk. A getter over the loaded
   * rows rather than a flag set at load time, because "load more" appends and
   * the first ungraded night may arrive several pages in.
   */
  get hasUngraded(): boolean {
    return this.sessions.some(s => !isGradable(s) && !isSummaryOnlyNight(s));
  }

  fmtAhi(s: any): string {
    if (this.isOximetryOnly(s) || (this.isSummaryOnly(s) && !this.isMachineSummary(s))) return '-';
    return formatIndex(s.ahi);
  }

  fmtDuration(val: string | number | undefined): string {
    const hours = +(val || 0);
    if (hours <= 0) return '0m';
    const totalMins = Math.round(hours * 60);
    const h = Math.floor(totalMins / 60);
    const m = totalMins % 60;
    return h > 0 ? `${h}h ${String(m).padStart(2, '0')}m` : `${m}m`;
  }

  sleepDay(sessionStart: string): string {
    if (!sessionStart) return '';
    const d = new Date(sessionStart.replace(' ', 'T'));
    if (isNaN(d.getTime())) return sessionStart.slice(0, 10);
    d.setHours(d.getHours() - 12);
    return d.toISOString().slice(0, 10);
  }

  forceComplete(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    this.actionInProgress[day] = true;
    this.api.forceCompleteSession(day).subscribe({
      next: (r) => {
        this.actionMessage[day] = r.status === 'completed' ? 'Completed' : 'Already done';
        this.actionInProgress[day] = false;
        setTimeout(() => this.loadSessions(), 2000);
      },
      error: () => {
        this.actionMessage[day] = 'Failed';
        this.actionInProgress[day] = false;
      }
    });
  }

  generateSummary(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    this.actionInProgress[day + '_sum'] = true;
    this.api.generateSessionSummary(day).subscribe({
      next: () => {
        this.actionMessage[day + '_sum'] = 'Queued';
        this.actionInProgress[day + '_sum'] = false;
      },
      error: () => {
        this.actionMessage[day + '_sum'] = 'Failed';
        this.actionInProgress[day + '_sum'] = false;
      }
    });
  }

  reparse(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    this.actionInProgress[day + '_rep'] = true;
    this.api.reparseSession(day).subscribe({
      next: () => {
        this.actionInProgress[day + '_rep'] = false;
        setTimeout(() => this.loadSessions(), 2000);
      },
      error: () => {
        this.actionInProgress[day + '_rep'] = false;
      }
    });
  }

  /**
   * SDD-029 (#31): remove the whole night from the database. It stays removed
   * (the collector, backfill and ring pulls skip it) until a Reparse of the
   * same date brings it back from the archive.
   */
  removeNight(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    if (!window.confirm(this.t.instant('sessions.actions.removeConfirm', { date: day }))) return;
    const key = day + '_del';
    this.actionInProgress[key] = true;
    this.api.removeNight(day).subscribe({
      next: () => {
        this.actionInProgress[key] = false;
        this.sessions = this.sessions.filter(r => this.dayOf(r) !== day);
        this.selectedDays = this.selectedDays.filter(d => d !== day);
        this.loadRemovedNights();
        this.cdr.detectChanges();
      },
      error: () => {
        this.actionMessage[key] = 'Failed';
        this.actionInProgress[key] = false;
      }
    });
  }

  downloadDayPdf(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    const key = day + '_pdf';
    this.actionInProgress[key] = true;
    this.api.generateReport(day, day).subscribe({
      next: (r) => {
        this.pollAndDownload(r.report_id, key);
      },
      error: () => {
        this.actionMessage[key] = 'Failed';
        this.actionInProgress[key] = false;
      }
    });
  }

  private pollAndDownload(reportId: number, key: string, attempts = 0): void {
    this.api.getReportStatus(reportId).subscribe({
      next: (r) => {
        if (r.status === 'ready') {
          this.actionInProgress[key] = false;
          const a = document.createElement('a');
          a.href = this.api.downloadReportUrl(reportId);
          a.download = r.filename || `cpap_report_${reportId}.pdf`;
          a.click();
        } else if (r.status === 'error') {
          this.actionMessage[key] = 'Failed';
          this.actionInProgress[key] = false;
        } else if (attempts < 30) {
          setTimeout(() => this.pollAndDownload(reportId, key, attempts + 1), 2000);
        } else {
          this.actionMessage[key] = 'Timeout';
          this.actionInProgress[key] = false;
        }
      },
      error: () => {
        this.actionMessage[key] = 'Failed';
        this.actionInProgress[key] = false;
      }
    });
  }

  fetchOximetry(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    this.actionInProgress[day + '_oxi'] = true;
    this.api.collectOximetry().subscribe({
      next: () => {
        this.actionInProgress[day + '_oxi'] = false;
        // The list carries each night's SpO2 and heart rate, so reloading it is enough.
        this.loadSessions();
      },
      error: () => {
        this.actionInProgress[day + '_oxi'] = false;
      }
    });
  }

  uploadToSleepHq(event: Event, s: any): void {
    event.stopPropagation();
    const day = s.sleep_day || this.sleepDay(s.session_start);
    this.openMenu = null;
    const key = day + '_shq';
    this.actionInProgress[key] = true;
    // hms-cpap stores DATALOG folders as YYYYMMDD; the API takes that form.
    const folder = day.replace(/-/g, '');
    this.api.exportSleepHq(folder).subscribe({
      next: () => {
        this.actionMessage[key] = 'Queued';
        this.actionInProgress[key] = false;
      },
      error: () => {
        this.actionMessage[key] = 'Failed';
        this.actionInProgress[key] = false;
      }
    });
  }
}
