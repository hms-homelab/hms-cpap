import { Component, Input } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe, TranslateService } from '@ngx-translate/core';
import { formatIndex } from '../../utils/format';
import { usageColorFor, usageTargetHoursOf } from '../../pages/dashboard/card-data';
import { EVENT_COLOR, GaugeComponent, GaugeZone, TONE, lowerIsBetter } from '../gauges/gauge.component';
import { SubIndex, withShares } from './event-shares';

export interface KeyMetricsData {
  ahi: number;
  /** SDD-024: 'ahi' | 'ungraded'. Absent means a real AHI. */
  indexKind?: string;
  usageHours: number;
  leakP95: number;
  totalEvents: number;
  compliancePct: number;
  sessionActive: boolean;
  mode: string;
  /** Settings' usage target, hours (4 when unset): "Xh+ target met". */
  usageTargetHours?: number;
  /** SDD-085: the night is a prisma's Bluetooth summary: no AHI, no events. */
  summaryOnly?: boolean;
  /** The night's per-type indices (events/h), for the small arcs; absent on
   *  a machine that does not type its events. UAI only when it has some. */
  oai?: number; cai?: number; hi?: number; rin?: number; uai?: number;
}


@Component({
  selector: 'app-key-metrics',
  standalone: true,
  imports: [CommonModule, TranslatePipe, GaugeComponent],
  template: `
    <div class="section">
      <div class="section-header">
        <div class="section-title">{{ 'dashboard.keyMetrics.title' | translate }}</div>
        <div class="section-subtitle">{{ 'dashboard.keyMetrics.subtitle' | translate }}</div>
      </div>
      <!-- As the CpapDash app's night gauges: AHI on its bands with a tick,
           usage filling toward the target, leak on its bands with a tick, and
           the per-type indices as small arcs in their event colours, never
           graded. Events and the session stay plain figures. -->
      <div class="km-card" *ngIf="data">
        <div class="km-row km-main">
          <app-gauge [value]="data.summaryOnly ? null : data.ahi" [max]="30" [arc]="true" mode="marker"
                     [zones]="gradable ? ahiZones : []" [color]="gradable ? null : neutral"
                     [text]="data.summaryOnly ? '-' : fmtIndex(data.ahi)" [unit]="data.summaryOnly ? '' : '/hr'"
                     [label]="indexTitleKey | translate" />
          <app-gauge [value]="data.usageHours" [max]="usageTarget" mode="fill" [zones]="usageZones"
                     [text]="fmtDuration(data.usageHours)" [label]="'dashboard.keyMetrics.usage' | translate" />
          <!-- SDD-085: a prisma's Bluetooth leak figure has no confirmed unit, so no bands. -->
          <app-gauge [value]="data.leakP95" [max]="48" [arc]="true" mode="marker"
                     [zones]="data.summaryOnly ? [] : leakZones" [color]="data.summaryOnly ? neutral : null"
                     [text]="data.leakP95.toFixed(1)" [unit]="data.summaryOnly ? '' : 'L/min'"
                     [label]="'dashboard.keyMetrics.maskLeak' | translate" />
          <div class="km-side">
            <!-- Total events are in Sleep Events Breakdown, under its rows. -->
            <div class="km-stat">
              <div class="km-k">{{ 'dashboard.keyMetrics.session' | translate }}</div>
              <div class="km-v" [style.color]="data.sessionActive ? '#4ade80' : null">
                {{ (data.sessionActive ? 'dashboard.keyMetrics.running' : 'dashboard.keyMetrics.completed') | translate }}
              </div>
            </div>
          </div>
        </div>
        <!-- Each type's rate in its arc, and below it its share of the night's events. -->
        <div class="km-subs" *ngIf="subIndices.length">
          <div class="km-subs-title">{{ 'dashboard.keyMetrics.events' | translate }}</div>
          <div class="km-row km-spread">
            <div class="km-sub" *ngFor="let s of subIndices">
              <app-gauge [value]="s.value" [max]="5" [arc]="true" mode="fill"
                         [color]="s.color" [text]="s.value.toFixed(1)" [label]="s.label" [size]="70" [stroke]="7" />
              <div class="km-pct" [style.color]="s.pct ? s.color : '#8792ab'">{{ s.pct }}%</div>
            </div>
          </div>
        </div>
      </div>
    </div>
  `,
  styles: [`
    .section { margin-bottom: 1.5rem; }
    .section-header { margin-bottom: 0.75rem; }
    .section-title { color: #e0e0e0; font-size: 1rem; font-weight: 600; }
    .section-subtitle { color: #888; font-size: 0.8rem; }
    .km-card { background: #1e1e2f; border: 1px solid #333; border-radius: 12px; padding: 1rem 1.25rem; }
    .km-row { display: flex; flex-wrap: wrap; gap: 1.6rem; align-items: flex-start; }
    .km-subs { margin-top: 1.1rem; padding-top: 0.8rem; border-top: 1px solid #2a2a3c; }
    .km-sub { display: flex; flex-direction: column; align-items: center; }
    .km-pct { font-size: 0.85rem; font-weight: 700; margin-top: 2px; font-variant-numeric: tabular-nums; }
    .km-subs-title { color: #888; font-size: 0.72rem; text-transform: uppercase; letter-spacing: 0.05em; margin-bottom: 0.5rem; }
    .km-side { margin-left: auto; display: flex; gap: 1.4rem; align-self: center; }
    /* Desktop: the gauges and the status share the card's width evenly,
       instead of sitting together on its left half. */
    @media (min-width: 769px) {
      .km-main { display: grid; grid-template-columns: repeat(4, 1fr); justify-items: center; align-items: center; }
      .km-main .km-side { margin-left: 0; }
      .km-spread { justify-content: space-evenly; }
    }
    .km-k { color: #888; font-size: 0.72rem; text-transform: uppercase; letter-spacing: 0.05em; }
    .km-v { color: #e0e0e0; font-size: 1.15rem; font-weight: 700; margin-top: 2px; }
    @media (max-width: 768px) {
      .km-row { gap: 1rem; justify-content: center; }
      .km-side { margin-left: 0; width: 100%; justify-content: center; }
    }
  `]
})
export class KeyMetricsComponent {
  @Input() data: KeyMetricsData | null = null;

  constructor(private t: TranslateService) {}

  /** SDD-079: index group renders at two decimals. */
  readonly fmtIndex = formatIndex;

  /// SDD-024: may this number be called an AHI and graded like one?
  get gradable(): boolean {
    return !this.data || this.data.indexKind !== 'ungraded';
  }

  /// The label above the number. An apnea-only index is not an AHI and must not
  /// be presented as one.
  get indexTitleKey(): string {
    if (this.data?.summaryOnly) return 'dashboard.keyMetrics.ahiScore';
    return this.gradable ? 'dashboard.keyMetrics.ahiScore' : 'metric.apneaIndex';
  }

  get ahiColor(): string {
    if (!this.data) return '#888';
    // Neutral for an ungraded index. The colour IS the clinical claim: green
    // at <5 says "this is a good AHI", which cannot be said of a number that
    // counts apneas and ignores hypopneas.
    if (!this.gradable) return '#888';
    return this.data.ahi < 5 ? '#4ade80' : this.data.ahi < 15 ? '#fb923c' : '#ef4444';
  }
  // SDD-080: the band thresholds are clinical and stay here; only the words
  // move to the catalog. Note "Severe" is "grave" in es/pt and NOT "severo",
  // which is a false friend meaning strict rather than clinically severe.
  get ahiLabel(): string {
    if (!this.data) return '';
    // No band words for an ungraded index. "Excellent" on two thirds of a
    // measurement is the exact misreading this whole change exists to stop.
    if (!this.gradable) return '';
    if (this.data.ahi < 5) return this.t.instant('dashboard.keyMetrics.ahiExcellent');
    if (this.data.ahi < 15) return this.t.instant('dashboard.keyMetrics.ahiMild');
    if (this.data.ahi < 30) return this.t.instant('dashboard.keyMetrics.ahiModerate');
    return this.t.instant('dashboard.keyMetrics.ahiSevere');
  }
  get usageTarget(): number { return usageTargetHoursOf(this.data?.usageTargetHours); }
  get usageColor(): string {
    if (!this.data) return '#888';
    return usageColorFor(this.data.usageHours, this.usageTarget);
  }
  get leakColor(): string {
    // SDD-085: the prisma's Bluetooth leak figure has no confirmed unit, so
    // the L/min bands are not applied to it.
    if (!this.data || this.data.summaryOnly) return '#888';
    return this.data.leakP95 < 10 ? '#4ade80' : this.data.leakP95 < 24 ? '#fb923c' : '#ef4444';
  }
  get leakLabel(): string {
    if (!this.data || this.data.summaryOnly) return '';
    if (this.data.leakP95 < 10) return this.t.instant('dashboard.keyMetrics.leakExcellent');
    if (this.data.leakP95 < 24) return this.t.instant('dashboard.keyMetrics.leakAcceptable');
    return this.t.instant('dashboard.keyMetrics.leakHigh');
  }
  get eventsColor(): string {
    if (!this.data) return '#888';
    return this.data.totalEvents < 10 ? '#4ade80' : this.data.totalEvents < 30 ? '#fb923c' : '#ef4444';
  }
  get sessionColor(): string {
    if (!this.data) return '#888';
    return this.data.sessionActive ? '#4ade80' : '#888';
  }
  readonly neutral = TONE.neutral;
  /** The app's AHI bands (5, 15, 30) and leak bands (10, 24, then to 48). */
  readonly ahiZones: GaugeZone[] = lowerIsBetter(5, 15, 30);
  readonly leakZones: GaugeZone[] = lowerIsBetter(10, 24, 48);
  /** Usage toward the target: red under half, amber to it, green at or past it. */
  // Kept between change checks (a new array each time would redraw every gauge).
  private zonesFor = -1;
  private zonesCache: GaugeZone[] = [];
  private subsKey = '';
  private subsCache: SubIndex[] = [];

  get usageZones(): GaugeZone[] {
    const t = this.usageTarget;
    if (t !== this.zonesFor) {
      this.zonesFor = t;
      this.zonesCache = [
        { from: 0, to: t / 2, color: TONE.high },
        { from: t / 2, to: t, color: TONE.watch },
        { from: t, to: Number.POSITIVE_INFINITY, color: TONE.good },
      ];
    }
    return this.zonesCache;
  }
  /** The small arcs, 0 to 5, in event colours; only on a machine that types its events. */
  get subIndices(): SubIndex[] {
    const d = this.data;
    const key = d ? JSON.stringify([d.summaryOnly, this.gradable, d.oai, d.cai, d.hi, d.rin, d.uai]) : '';
    if (key === this.subsKey) return this.subsCache;
    this.subsKey = key;
    this.subsCache = this.buildSubIndices();
    return this.subsCache;
  }

  private buildSubIndices(): SubIndex[] {
    const d = this.data;
    if (!d || d.summaryOnly || !this.gradable || d.oai === undefined) return [];
    const out: SubIndex[] = [
      { label: 'OAI', value: d.oai ?? 0, color: EVENT_COLOR.obstructive, pct: 0 },
      { label: 'CAI', value: d.cai ?? 0, color: EVENT_COLOR.central, pct: 0 },
      { label: 'HI', value: d.hi ?? 0, color: EVENT_COLOR.hypopnea, pct: 0 },
    ];
    if ((d.uai ?? 0) > 0) out.push({ label: 'UAI', value: d.uai!, color: EVENT_COLOR.unclassified, pct: 0 });
    out.push({ label: 'RERA', value: d.rin ?? 0, color: EVENT_COLOR.rera, pct: 0 });
    // The share of all events: the indices are over the same hours, so their
    // shares are the counts' shares. Rounded so the row adds up to 100.
    return withShares(out);
  }

  fmtDuration(hours: number): string {
    if (hours <= 0) return '0m';
    const totalMins = Math.round(hours * 60);
    const h = Math.floor(totalMins / 60);
    const m = totalMins % 60;
    return h > 0 ? `${h}h ${String(m).padStart(2, '0')}m` : `${m}m`;
  }
}
