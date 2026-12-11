import { Component, OnInit, OnDestroy, ViewChild, ElementRef, AfterViewInit, NgZone, inject } from '@angular/core';
import { Subscription } from 'rxjs';
import { LiveService } from '../../services/live.service';
import { CommonModule } from '@angular/common';
import { RouterLink } from '@angular/router';
import { TranslatePipe, TranslateService } from '@ngx-translate/core';
import { CpapApiService } from '../../services/cpap-api.service';
import { formatIndex, formatNightDate, nightAgeInDays } from '../../utils/format';
import { isWatchOnly, oximetryDevices, originsOf } from '../../utils/oximetry-label';
import { WatchNight } from '../../utils/watch-night';
import { WatchLastNightComponent } from '../../components/watch/watch-last-night.component';
import { WatchTrendsComponent } from '../../components/watch/watch-trends.component';
import { LanguageService } from '../../services/language.service';
import { KeyMetricsComponent, KeyMetricsData } from '../../components/dashboard/key-metrics.component';
import { OximetryRowComponent, OximetryRowData } from '../../components/dashboard/oximetry-row.component';
import { AiSummaryComponent } from '../../components/dashboard/ai-summary.component';
import { TherapyInsightsComponent } from '../../components/dashboard/therapy-insights.component';
import { StrMetricsComponent, StrMetricsData } from '../../components/dashboard/str-metrics.component';
import { EventsBreakdownComponent, EventsBreakdownData, NightEventInput } from '../../components/dashboard/events-breakdown.component';
import { ApneaTimeGaugeComponent } from '../../components/dashboard/apnea-time-gauge.component';
import { GaugeComponent } from '../../components/gauges/gauge.component';
import { ApneaTypeTime, apneaTimeByType, storedApneaTime } from '../../components/dashboard/apnea-time';
import { PressureSectionComponent, PressureSectionData } from '../../components/dashboard/pressure-section.component';
import { nightPressure, pressureTrendPlan } from '../../components/dashboard/pressure-source';
import { RespiratoryMetricsComponent, RespiratoryMetricsData } from '../../components/dashboard/respiratory-metrics.component';
import { RealtimeStatusComponent, RealtimeStatusData } from '../../components/dashboard/realtime-status.component';
import { As11LiveComponent } from '../../components/dashboard/as11-live.component';
import { PrismaLiveComponent } from '../../components/dashboard/prisma-live.component';
import { MlIntelligenceComponent } from '../../components/dashboard/ml-intelligence.component';
import { DashboardData, TrendPoint, OximetryData, SessionListItem, SleepIndexBand, MyAirComparisonRow } from '../../models/session.model';
import { MyAirCompareComponent } from '../../components/dashboard/myair-compare.component';
import { UpdateBannerComponent } from '../../components/dashboard/update-banner.component';
import { detectDesaturations, odiPerHour, inferSampleSec } from '../../utils/signal-analysis';
import { isGradableAhi } from '../../utils/index-kind';
import { summaryRefreshOutcome } from './summary-refresh';
import { hasCardData, CARD_FIELDS, DEFAULT_USAGE_TARGET_HOURS, usageTargetHoursOf } from './card-data';
import { SleepBridgeWatch } from '../../services/sleepbridge-watch';
import { realtimeFrame } from '../setup/bridge-setup';
import Chart from 'chart.js/auto';
import '../../utils/chart-defaults';   // the app's chart hover and tooltips

const MODE_LABELS: Record<string, string> = {
  '0': 'CPAP', '1': 'APAP', '7': 'ASV', '8': 'ASVAuto',
};

@Component({
  selector: 'app-dashboard',
  standalone: true,
  imports: [CommonModule, KeyMetricsComponent, OximetryRowComponent, AiSummaryComponent,
            TherapyInsightsComponent, StrMetricsComponent, EventsBreakdownComponent, ApneaTimeGaugeComponent,
            PressureSectionComponent, RespiratoryMetricsComponent, RealtimeStatusComponent,
            As11LiveComponent, PrismaLiveComponent, MlIntelligenceComponent, MyAirCompareComponent, UpdateBannerComponent, TranslatePipe,
            WatchLastNightComponent, WatchTrendsComponent,
            RouterLink, GaugeComponent],
  template: `
    <div class="dashboard">
      <app-update-banner></app-update-banner>
      <h2>{{ 'dashboard.page.heading' | translate:{ device: deviceName } }}</h2>
      <!-- The headline night is the NEWEST row, with no date bound on the query
           (unlike the 30-day trend below). A machine that stopped syncing three
           weeks ago shows a three-week-old AHI that looks identical to last
           night's, so the age is called out once it is no longer current. -->
      <div class="dash-subtitle" *ngIf="data?.latest_night?.date">
        {{ 'dashboard.page.latestNight' | translate:{ date: formatDate(data!.latest_night.date) } }}
        <span class="night-age" *ngIf="isStale">{{ 'dashboard.page.latestNightAge' | translate:{ count: nightAgeDays } }}</span>
      </div>

      <!-- A fresh install has no night yet: say so, and point at the two ways in. -->
      <div class="empty-state" *ngIf="isEmpty">
        <img src="empty/cpap-robot-sad.png" alt="" width="220" height="220" />
        <h3>{{ 'dashboard.empty.title' | translate }}</h3>
        <p>{{ 'dashboard.empty.body' | translate }}</p>
        <div class="empty-actions">
          <a class="btn-primary" routerLink="/upload">{{ 'dashboard.empty.upload' | translate }}</a>
          <a class="btn-secondary" routerLink="/settings">{{ 'dashboard.empty.settings' | translate }}</a>
        </div>
        <p class="empty-hardware">
          {{ 'dashboard.empty.hardware' | translate }}
          <a href="https://www.cpapdash.com/hardware" target="_blank" rel="noopener">cpapdash.com/hardware</a>
        </p>
      </div>

      <!-- SDD-019: the index. Hidden entirely when there is nothing to score,
           rather than shown as a zero, which would read as the worst possible
           week to anyone who has not read the spec. -->
      <div class="index-card" *ngIf="data?.sleep_index_7night !== null && data?.sleep_index_7night !== undefined">
        <!-- As the CpapDash app's score card: the 7-night index in a ring,
             last night's in a smaller one, in the app's band colours. -->
        <div class="index-headline">
          <app-gauge [value]="num(data!.sleep_index_7night)" [max]="100" mode="fill"
                     [color]="bandColor(data!.sleep_index_7night_band)"
                     [text]="'' + roundIndex(data!.sleep_index_7night)" [size]="76" [stroke]="7" [textScale]="0.32" />
          <div class="index-caption">
            <div class="index-title">{{ 'dashboard.page.cpapdashIndex' | translate }}</div>
            <div class="index-sub" [style.color]="bandColor(data!.sleep_index_7night_band)">
              {{ bandLabel(data!.sleep_index_7night_band) }} &middot; 7-night average
            </div>
          </div>
        </div>
        <div class="index-last" *ngIf="data!.latest_night.sleep_index !== null">
          <span class="index-last-label">{{ 'dashboard.page.lastNight' | translate }}</span>
          <app-gauge [value]="num(data!.latest_night.sleep_index)" [max]="100" mode="fill"
                     [color]="bandColor(data!.latest_night.sleep_index_band)"
                     [text]="'' + roundIndex(data!.latest_night.sleep_index)" [size]="46" [stroke]="5" [textScale]="0.32" />
        </div>
      </div>

      <!-- Live Session Banner -->
      <div class="live-banner" *ngIf="liveSession">
        <div class="live-indicator"><span class="live-dot"></span> LIVE SESSION</div>
        <div class="live-gauges">
          <div class="gauge-container">
            <canvas #ahiGauge width="140" height="140"></canvas>
            <div class="gauge-label">AHI</div>
          </div>
          <div class="gauge-container">
            <canvas #durationGauge width="140" height="140"></canvas>
            <div class="gauge-label">{{ 'dashboard.page.duration' | translate }}</div>
          </div>
          <div class="gauge-container" *ngIf="liveSpO2">
            <canvas #spo2Gauge width="140" height="140"></canvas>
            <div class="gauge-label">SpO2</div>
          </div>
          <div class="gauge-container" *ngIf="liveHR">
            <canvas #hrGauge width="140" height="140"></canvas>
            <div class="gauge-label">Heart Rate</div>
          </div>
          <div class="gauge-container">
            <canvas #eventsPie width="140" height="140"></canvas>
            <div class="gauge-label">Events ({{liveSession.total_events}})</div>
          </div>
        </div>
      </div>

      <!-- Every card below is shown only when hasCardData (card-data.ts) finds
           data for it: an empty card is better not shown. -->

      <!-- 1. Key Metrics -->
      <app-key-metrics [data]="keyMetrics" *ngIf="keyMetrics" />
      <app-apnea-time-gauge [byType]="apneaByType" [hours]="keyMetrics?.usageHours" [stored]="apneaStored"
                            *ngIf="apneaByType.length || apneaStored" />

      <!-- SDD-098: last night from the watch, when it has one. -->
      <app-watch-last-night [night]="watchNight" />

      <!-- 2. O2 Ring Oximetry -->
      <app-oximetry-row [data]="oximetryData" *ngIf="hasCardData(oximetryData)" />

      <!-- SDD-020: myAir users only, and only once there are nights to list. -->
      <app-myair-compare [rows]="myairRows" *ngIf="hasMyAir && hasCardData(myairRows)" />

      <!-- Two-column layout for Summary + Insights. The regenerate button is a
           control, not a card, so its row stays; with no insights it takes
           the full width. -->
      <div class="two-col" [class.single]="!insights.length" *ngIf="!isEmpty">
        <!-- 3. AI Session Summary -->
        <div class="ai-summary-wrapper">
          <app-ai-summary [summaryText]="aiSummaryText" *ngIf="hasCardData(aiSummaryText); else noSummary">
            <button header-action class="refresh-summary-btn btn-secondary"
              [disabled]="summaryRefreshing || !data?.latest_night?.date"
              (click)="refreshAiSummary()"
              [title]="'dashboard.page.regenerateTitle' | translate">
              {{ (summaryRefreshing ? 'dashboard.page.generating' : 'dashboard.page.refreshSummary') | translate }}
            </button>
            <span header-note class="refresh-msg" *ngIf="summaryRefreshMsg">{{ summaryRefreshMsg }}</span>
          </app-ai-summary>
          <!-- No summary for the night: the robot, and the button under it. -->
          <ng-template #noSummary>
            <div class="ai-summary-empty">
              <div class="ai-empty-title"><i class="fa-solid fa-wand-magic-sparkles"></i> {{ 'dashboard.title.aiSummary' | translate }}</div>
              <div class="ai-empty-body">
                <img src="empty/cpap-robot-sad.png" alt="" width="112" height="112" />
                <div class="ai-empty-text">{{ 'dashboard.aiSummary.empty' | translate }}</div>
                <button class="refresh-summary-btn btn-secondary"
                  [disabled]="summaryRefreshing || !data?.latest_night?.date"
                  (click)="refreshAiSummary()"
                  [title]="'dashboard.page.regenerateTitle' | translate">
                  {{ (summaryRefreshing ? 'dashboard.page.generating' : 'dashboard.page.refreshSummary') | translate }}
                </button>
                <span class="refresh-msg" *ngIf="summaryRefreshMsg">{{ summaryRefreshMsg }}</span>
              </div>
            </div>
          </ng-template>
        </div>
        <!-- 4. Therapy Insights -->
        <app-therapy-insights [insights]="insights" *ngIf="insights.length" />
      </div>

      <!-- 5. STR Daily Metrics -->
      <app-str-metrics [data]="strMetrics" *ngIf="hasCardData(strMetrics)" />

      <!-- 6. Sleep Events Breakdown -->
      <app-events-breakdown [data]="eventsData" [events]="nightEvents" *ngIf="hasCardData(eventsData)" />

      <!-- 7. Therapy Pressure -->
      <app-pressure-section [data]="pressureData" *ngIf="hasCardData(pressureData)" />

      <!-- 8. Respiratory Metrics -->
      <app-respiratory-metrics [data]="respiratoryData" *ngIf="hasCardData(respiratoryData)" />

      <!-- The AirSense 11's live figures (Settings option; draws nothing when off) -->
      <app-as11-live />

      <!-- SDD-085: the prisma's live figures over Bluetooth (draws nothing when off) -->
      <app-prisma-live />

      <!-- 9. Real-Time Status -->
      <app-realtime-status [data]="realtimeData" *ngIf="showRealtime" />

      <!-- 10. ML Intelligence -->
      <app-ml-intelligence [mlStatus]="mlStatus" [mlPredictions]="mlPredictions"
        (runInference)="runInference()" [inferring]="inferring" *ngIf="mlStatus?.models_loaded" />

      <!-- 11. Historical Charts -->
      <div class="charts">
        <!-- SDD-024: [hidden] rather than *ngIf. The canvas has to stay in the
             DOM for its ViewChild ref to resolve when the trend data arrives;
             what these flags remove is the empty bordered box, not the element.
             Every chart starts hidden and is shown once hasCardData finds a
             value in its trend, so a month with nothing never draws a frame. -->
        <div class="chart-container" [hidden]="!showAhiTrend">
          <canvas #ahiChart></canvas>
        </div>
        <div class="chart-container" [hidden]="!showUsageTrend">
          <canvas #usageChart></canvas>
        </div>
        <div class="chart-container" [hidden]="!showPressureTrend">
          <canvas #pressureChart></canvas>
        </div>
        <div class="chart-container" [hidden]="!showLeakTrend">
          <canvas #leakChart></canvas>
        </div>
        <div class="chart-container wide" [hidden]="!showEventsTrend">
          <canvas #eventsChart></canvas>
        </div>
        <div class="chart-container wide" [hidden]="!showRespiratoryTrend">
          <canvas #respiratoryChart></canvas>
        </div>
        <!-- CSR: hidden in CPAP mode (mode 0) -->
        <div class="chart-container" *ngIf="!isCpapMode" [hidden]="!showCsrTrend">
          <canvas #csrChart></canvas>
        </div>
        <!-- EPR: hidden in CPAP mode -->
        <div class="chart-container" *ngIf="!isCpapMode" [hidden]="!showEprTrend">
          <canvas #eprChart></canvas>
        </div>
      </div>

      <!-- SDD-098: the watch's nights, night by night. -->
      <app-watch-trends [nights]="watchTrend" />
    </div>
  `,
  styles: [`
    .dashboard { padding: 1.5rem; max-width: 1200px; margin: 0 auto; }
    h2 { color: #e0e0e0; margin-bottom: 0.25rem; font-size: 1.3rem; }
    .dash-subtitle { color: #888; font-size: 0.85rem; margin-bottom: 1.25rem; }
    /* Amber, not red: stale data is a "look at this" and not a fault. The
       numbers below it are still true, they are just not about last night. */
    .night-age { color: #f59e0b; font-weight: 600; }
    .live-banner { background: #1a2a1a; border: 1px solid #2d5a2d; border-radius: 10px; padding: 1rem 1.5rem; margin-bottom: 1.5rem; }
    .live-indicator { display: flex; align-items: center; gap: 0.5rem; color: #4ade80; font-weight: 700; font-size: 0.85rem; letter-spacing: 0.1em; margin-bottom: 0.75rem; }
    .live-dot { width: 10px; height: 10px; border-radius: 50%; background: #4ade80; animation: pulse-live 1.5s ease-in-out infinite; }
    @keyframes pulse-live { 0%, 100% { opacity: 1; } 50% { opacity: 0.3; } }
    .live-gauges { display: flex; gap: 1.5rem; flex-wrap: wrap; justify-content: center; }
    .gauge-container { display: flex; flex-direction: column; align-items: center; }
    .gauge-label { color: #888; font-size: 0.75rem; margin-top: 6px; text-transform: uppercase; letter-spacing: 0.05em; }
    .two-col { display: grid; grid-template-columns: 1fr 1fr; gap: 1rem; margin-bottom: 1.5rem; }
    .two-col.single { grid-template-columns: 1fr; }
    @media (max-width: 900px) { .two-col { grid-template-columns: 1fr; } }
    /* dense: when a chart drops out, the next half-width one moves up into
       its place instead of leaving a hole beside a lone chart. */
    .charts { display: grid; grid-template-columns: 1fr 1fr; gap: 1.5rem; grid-auto-flow: row dense; }
    .chart-container { background: #1e1e2f; border: 1px solid #333; border-radius: 8px; padding: 1rem; }
    .chart-container.wide { grid-column: 1 / -1; }
    @media (max-width: 768px) { .charts { grid-template-columns: 1fr; } }
    .ai-summary-wrapper { display: flex; flex-direction: column; }
    .ai-summary-wrapper app-ai-summary { display: block; flex: 1; min-height: 0; }
    .ai-summary-empty {
      flex: 1; display: flex; flex-direction: column;
      background: #1e1e2f; border: 1px solid #333; border-radius: 12px; padding: 1.25rem; box-sizing: border-box;
    }
    .ai-empty-title { color: #e0e0e0; font-size: 1rem; font-weight: 600; }
    .ai-empty-body { flex: 1; display: flex; flex-direction: column; align-items: center; justify-content: center;
                     gap: 0.6rem; text-align: center; padding: 0.75rem 0; }
    .ai-summary-empty img { opacity: 0.9; }
    .ai-empty-text { color: #888; font-size: 0.85rem; }
    /* Side by side, the row is as tall as Therapy Insights: the summary side
       adds no height of its own (contain: size) and scrolls inside it. */
    @media (min-width: 901px) {
      .two-col:not(.single) { grid-auto-rows: minmax(300px, auto); }
      .two-col:not(.single) .ai-summary-wrapper { contain: size; }
      .two-col:not(.single) app-ai-summary ::ng-deep .section-card { display: flex; flex-direction: column; }
      .two-col:not(.single) app-ai-summary ::ng-deep .summary-body { flex: 1; min-height: 0; max-height: none; }
    }
    .ai-summary-header { display: flex; align-items: center; gap: 0.75rem; margin-bottom: 0.5rem; flex-wrap: wrap; }
    .ai-summary-label { color: #888; font-size: 0.8rem; text-transform: uppercase; letter-spacing: 0.5px; }
    /* Colours: styles.scss (.btn-secondary); size here. */
    .refresh-summary-btn { font-size: 0.7rem; padding: 0.25rem 0.75rem; }
    .refresh-msg { color: #888; font-size: 0.7rem; font-style: italic; }
    .index-card {
      display: flex; align-items: center; justify-content: space-between; gap: 1rem;
      background: #1e1e2f; border: 1px solid #333; border-radius: 8px;
      padding: 0.9rem 1.25rem; margin-bottom: 1.25rem;
    }
    .index-headline { display: flex; align-items: center; gap: 1rem; }
    .index-title { color: #e0e0e0; font-size: 0.9rem; font-weight: 600; }
    .index-sub { font-size: 0.8rem; font-weight: 700; margin-top: 3px; }
    .index-last { display: flex; align-items: center; gap: 0.6rem; }
    .index-last-label { color: #888; font-size: 0.75rem; text-transform: uppercase; letter-spacing: 0.05em; }
    @media (max-width: 600px) { .index-card { flex-direction: column; align-items: flex-start; } }
    .empty-state { display: flex; flex-direction: column; align-items: center; text-align: center; padding: 2rem 1rem 3rem; }
    .empty-state img { width: 220px; height: 220px; }
    .empty-state h3 { color: #e0e0e0; font-size: 1.3rem; margin: 0.75rem 0 0.4rem; }
    .empty-state p { color: #9aa4b2; max-width: 30rem; line-height: 1.5; margin: 0 0 1.5rem; }
    .empty-actions { display: flex; gap: 0.75rem; flex-wrap: wrap; justify-content: center; }
    .empty-state p.empty-hardware { margin: 1.5rem 0 0; font-size: 0.9rem; }
    .empty-hardware a { color: #4fc3f7; text-decoration: none; white-space: nowrap; }
    .empty-hardware a:hover { text-decoration: underline; }
  `]
})
export class DashboardComponent implements OnInit, AfterViewInit, OnDestroy {
  @ViewChild('ahiChart') ahiChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('usageChart') usageChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('pressureChart') pressureChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('leakChart') leakChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('eventsChart') eventsChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('respiratoryChart') respiratoryChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('csrChart') csrChartRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('eprChart') eprChartRef!: ElementRef<HTMLCanvasElement>;

  @ViewChild('ahiGauge') ahiGaugeRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('durationGauge') durationGaugeRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('spo2Gauge') spo2GaugeRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('hrGauge') hrGaugeRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('eventsPie') eventsPieRef!: ElementRef<HTMLCanvasElement>;

  data: DashboardData | null = null;
  deviceName = 'CPAP'; // overridden from /api/config in ngOnInit
  private readonly live = inject(LiveService);   // SDD-092
  private liveSub: Subscription | null = null;

  /** Loaded, and there is no night and no live session: a fresh install. */
  get isEmpty(): boolean {
    return !!this.data && !this.data.latest_night?.date && !this.liveSession;
  }

  // SDD-020. hasMyAir comes from /api/capabilities, not from whether any rows
  // arrived: a configured user whose first poll has not run yet should see the
  // panel explain itself rather than see nothing and wonder.
  hasMyAir = false;
  myairRows: MyAirComparisonRow[] = [];
  liveSession: SessionListItem | null = null;
  liveSpO2 = '';
  liveHR = '';
  modeName = '';
  isCpapMode = true;
  private charts: Chart[] = [];
  private liveCharts: Chart[] = [];
  /** Settings' usage target, hours (config usage_target_hours). */
  usageTarget = DEFAULT_USAGE_TARGET_HOURS;
  /** Issue #96: the watch socket; a night frame re-reads /api/realtime. */
  private watch: SleepBridgeWatch | null = null;

  // Section data
  keyMetrics: KeyMetricsData | null = null;
  oximetryData: OximetryRowData | null = null;
  // SDD-098: the watch's newest night and its nights for the trend charts.
  watchNight: WatchNight | null = null;
  watchTrend: WatchNight[] = [];
  aiSummaryText = '';
  insights: any[] = [];
  strMetrics: StrMetricsData | null = null;
  eventsData: EventsBreakdownData | null = null;
  /** CpapDash ticket 191: the latest night's time in apnea, split by type. */
  apneaByType: ApneaTypeTime[] = [];
  /** The night's stored time in apnea, when its events carry no lengths. */
  apneaStored: { seconds: number; percent: number } | null = null;
  /** The night's events, for the Sleep events dots and length strip. */
  nightEvents: NightEventInput[] = [];
  pressureData: PressureSectionData | null = null;
  respiratoryData: RespiratoryMetricsData | null = null;
  realtimeData: RealtimeStatusData | null = null;

  /** The one rule every card's *ngIf uses (card-data.ts). */
  readonly hasCardData = hasCardData;

  /** The status alone ("Completed") is not data; a time or a pressure is. */
  get showRealtime(): boolean {
    return hasCardData(this.realtimeData, CARD_FIELDS.realtime, { zeroIsEmpty: true });
  }

  // ML state
  mlStatus: any = null;
  mlPredictions: any = null;
  inferring = false;

  // Summary refresh state
  summaryRefreshing = false;
  summaryRefreshMsg = '';

  constructor(private api: CpapApiService, private t: TranslateService,
              private lang: LanguageService, private zone: NgZone) {}

  fmtDuration(val: string | number | undefined): string {
    const hours = +(val || 0);
    if (hours <= 0) return '0m';
    const totalMins = Math.round(hours * 60);
    const h = Math.floor(totalMins / 60);
    const m = totalMins % 60;
    return h > 0 ? `${h}h ${String(m).padStart(2, '0')}m` : `${m}m`;
  }

  formatDate(dateStr: string): string {
    return formatNightDate(dateStr, this.lang.current());
  }

  /** Whole days between the headline night and today; null when unknown. */
  get nightAgeDays(): number | null {
    return nightAgeInDays(this.data?.latest_night?.date ?? '');
  }

  /**
   * Is the headline night old enough to say so?
   *
   * TWO DAYS, not one. A sleep day is a date LABEL for a night that mostly runs
   * after midnight, so this morning's therapy is normally filed under
   * yesterday's date and an age of 1 is the healthy steady state. Flagging at 1
   * would mark a perfectly current dashboard stale every single morning, and a
   * warning that fires every day is one nobody reads.
   */
  get isStale(): boolean {
    const age = this.nightAgeDays;
    return age !== null && age >= 2;
  }

  /// SDD-019. The band arrives as a stable key so the API stays language-free;
  /// the words belong here.
  /** The CpapDash app's band colours: Excellent cyan, Good green, Fair amber, Needs attention red. */
  bandColor(band: SleepIndexBand | null): string {
    switch (band) {
      case 'excellent': return '#5BD6C4';
      case 'good': return '#4ADE80';
      case 'fair': return '#FBBF24';
      case 'needs_attention': return '#F87171';
      default: return '#94A3B8';
    }
  }

  /** A number from the API, or null when there is none. */
  num(v: number | string | null | undefined): number | null {
    const n = parseFloat(String(v ?? ''));
    return Number.isFinite(n) ? n : null;
  }

  /** The index as a whole number, as the app shows it. */
  roundIndex(v: number | string | null): number { return Math.round(+(v ?? 0)); }

  bandLabel(band: SleepIndexBand | null): string {
    switch (band) {
      case 'excellent': return this.t.instant('dashboard.band.excellent');
      case 'good': return this.t.instant('dashboard.band.good');
      case 'fair': return this.t.instant('dashboard.band.fair');
      case 'needs_attention': return this.t.instant('dashboard.band.needsAttention');
      default: return '';
    }
  }

  ngOnInit() {
    // SDD-098: the watch's row and trend. An install with no watch gets a
    // null night and no nights, and shows neither.
    this.api.getWatchLatest().subscribe({ next: r => this.watchNight = r?.night ?? null, error: () => {} });
    this.api.getWatchTrend(30).subscribe({ next: r => this.watchTrend = r?.nights ?? [], error: () => {} });

    // SDD-020: only ask for the myAir comparison if this install has myAir at
    // all. Someone with no ResMed account never sees the panel and never makes
    // the request.
    this.api.getCapabilities().subscribe({
      next: (caps: any) => {
        this.hasMyAir = !!caps?.features?.myair;
        if (!this.hasMyAir) return;

        const end = new Date();
        const start = new Date(end.getTime() - 30 * 24 * 60 * 60 * 1000);
        const ymd = (d: Date) => d.toISOString().substring(0, 10);
        this.api.getMyAirComparison(ymd(start), ymd(end)).subscribe({
          next: (rows) => { this.myairRows = rows || []; },
          error: () => { this.myairRows = []; },
        });
      },
      error: () => { this.hasMyAir = false; },
    });

    // Load device name from config so the title reflects the actual machine
    // (e.g. "ResMed AirSense 11 AutoSet Sleep Therapy" instead of hardcoded model).
    // #94: machine_name is the machine's own model when no name was chosen;
    // device_name alone said "ResMed AirSense 10" on a desktop install.
    this.api.getConfig().subscribe({
      next: (cfg) => {
        const name = cfg?.machine_name || cfg?.device_name;
        if (name) {
          this.deviceName = name;
        }
        // Settings' usage target, the one the night summary states too.
        this.usageTarget = usageTargetHoursOf(cfg?.usage_target_hours);
        if (this.keyMetrics) this.keyMetrics = { ...this.keyMetrics, usageTargetHours: this.usageTarget };
        if (this.strMetrics) this.strMetrics = { ...this.strMetrics, usageTargetHours: this.usageTarget };
      },
      error: () => {},
    });

    // Check for live session + O2Ring data, now and (issue #96) again each
    // time the server says a night went live or settled: the first read can
    // come before the night is live (the service just started, the bridge's
    // first batch not read yet), and nothing asked again until a reload.
    this.loadRealtime();
    this.watch = new SleepBridgeWatch(this.zone, (f) => {
      if (realtimeFrame(f)) this.loadRealtime();
    }, () => { this.watch = null; });
    this.watch.connect();

    // SDD-092: the night's figures, now and each time the server stores a
    // night (a parse, an STR day, a summary) or the stream comes back.
    this.loadNightData();
    this.liveSub = this.live.changes('night', 'oximetry').subscribe(() => {
      this.loadNightData();
      this.loadRealtime();
    });
  }

  /** The dashboard, its summary, insights and predictions (SDD-092: reloadable). */
  private loadNightData() {
    this.api.getDashboard().subscribe(d => {
      this.data = d;
      const mode = d.latest_night.therapy_mode || '0';
      // MODE_LABELS holds device modes (CPAP, APAP, ASVAuto) which are ResMed's
      // own names and stay untranslated; only the fallback is copy.
      this.modeName = MODE_LABELS[mode] || this.t.instant('dashboard.page.unknown');
      this.isCpapMode = mode === '0';

      // Populate key metrics (initial from STR, overridden by sessions below).
      // Not built without a night: a myAir-only install has no daily summary,
      // and the zeros below read "AHI 0.00 Excellent" for a night we never saw.
      this.keyMetrics = !hasCardData(d.latest_night, CARD_FIELDS.keyMetrics) ? null : {
        ahi: parseFloat(d.latest_night.ahi) || 0,
        indexKind: d.latest_night.index_kind,   // SDD-024
        usageHours: parseFloat(d.latest_night.usage_hours) || 0,
        // SDD-085: a prisma night's leak is its own figure, unit not confirmed.
        leakP95: parseFloat((d.latest_night.index_source === 'prisma_ble'
                               ? d.latest_night.leak_raw_95 : d.latest_night.leak_avg) ?? '') || 0,
        totalEvents: 0,
        compliancePct: parseFloat(d.latest_night.compliance_pct) || 0,
        sessionActive: !!this.liveSession,
        mode: this.modeName,
        usageTargetHours: this.usageTarget,
        summaryOnly: d.latest_night.index_source === 'prisma_ble',   // SDD-085 D4
      };

      // The newest session, for its event count. SDD-026: the AHI and the
      // hours above already come from our sessions (the daily summary row is
      // ours wherever a night has sessions), so they are no longer patched
      // over from here. That patch was a second source for the same two
      // numbers and raced the daily-summary request below.
      this.api.getSessions(1, 0).subscribe({
        next: (sessions) => {
          if (sessions?.length && this.keyMetrics) {
            const s = sessions[0];
            this.keyMetrics.totalEvents = parseInt(s.total_events) || 0;

            // SDD-024. This request and the daily-summary one below race, and
            // on an unclassified night the breakdown's count comes from HERE
            // (the type sums it would otherwise use are all zero). Whichever
            // lands second has to complete the other, or the answer depends on
            // the network.
            if (this.eventsData && !this.eventsData.classified) {
              this.eventsData.totalEvents = this.keyMetrics.totalEvents;
            }
          }
        },
        error: () => {},
      });

      // Fetch STR daily summary for latest night
      if (d.latest_night.date) {
        // CpapDash ticket 191: the time-in-apnea gauge comes from the night's
        // own events (their lengths, by type).
        const night = d.latest_night.date;
        this.apneaStored = null;
        this.api.getSessionEvents(night).subscribe({
          next: (events) => {
            this.apneaByType = apneaTimeByType(events);
            this.nightEvents = events ?? [];
            // As the CpapDash app: with no event lengths, the sessions' stored
            // percent still gives the night's time in apnea, without a split.
            if (!this.apneaByType.length)
              this.api.getSessionDetail(night).subscribe({
                next: (rows) => { this.apneaStored = storedApneaTime(rows as any[]); },
                error: () => { this.apneaStored = null; },
              });
          },
          error: () => { this.apneaByType = []; },
        });
        this.api.getDailySummaryForDate(d.latest_night.date).subscribe({
          next: (rows) => {
            if (rows?.length) {
              const r = rows[0];

              // SDD-024. Everything below this line reads the per-TYPE indices
              // (oai/cai/hi/rin), and a machine that does not classify its
              // events leaves all four at zero. Deriving from them anyway is
              // what put "Total Events 0" directly above "4.73 events/hr" on a
              // Sefam night, and painted a green "Hypopneas 0" for a channel
              // the machine has never had.
              const classified = isGradableAhi(r);

              // The panel is titled "Official ResMed indices from STR.edf".
              // A Sefam card has no STR.edf and no ResMed index, so there is
              // nothing here to relabel -- the panel simply does not apply and
              // is left unbuilt. *ngIf on strMetrics hides it.
              // SDD-026: the panel shows the MACHINE's figures, which now live
              // in their own columns. The shared ahi/duration_minutes are ours
              // and drive the headline. No STR read yet for this night means
              // no official figure to show, so the panel stays unbuilt.
              const hasStr = r.ahi_str !== null && r.ahi_str !== undefined && r.ahi_str !== '';
              this.strMetrics = classified && hasStr ? {
                ahi: parseFloat(r.ahi_str) || 0,
                usageHours: (parseFloat(r.duration_minutes_str) || 0) / 60,
                leakP95: parseFloat(r.leak_95) || 0,
                oai: parseFloat(r.oai_str) || 0,
                cai: parseFloat(r.cai_str) || 0,
                hi: parseFloat(r.hi_str) || 0,
                rin: parseFloat(r.rin_str) || 0,
                usageTargetHours: this.usageTarget,
              } : null;

              const oa = Math.round((parseFloat(r.oai) || 0) * (parseFloat(r.duration_minutes) || 0) / 60);
              const ca = Math.round((parseFloat(r.cai) || 0) * (parseFloat(r.duration_minutes) || 0) / 60);
              const hy = Math.round((parseFloat(r.hi) || 0) * (parseFloat(r.duration_minutes) || 0) / 60);
              const re = Math.round((parseFloat(r.rin) || 0) * (parseFloat(r.duration_minutes) || 0) / 60);
              // CpapDash ticket 191: ResMed's unclassified apneas (uai). In the
              // AHI, so they belong in the counts too.
              const ua = Math.round((parseFloat(r.uai) || 0) * (parseFloat(r.duration_minutes) || 0) / 60);
              this.eventsData = !hasCardData(r, CARD_FIELDS.events) ? null : {
                classified,
                obstructive: oa, central: ca, hypopneas: hy, reras: re, unclassified: ua,
                // Unclassified: the real count is the one the sessions request
                // already put on keyMetrics. The type sums are zero and would
                // erase it.
                totalEvents: classified ? oa + ca + hy + re + ua
                                        : (this.keyMetrics?.totalEvents ?? 0),
                maxEventDuration: 0, avgEventDuration: 0,
              };
              if (this.keyMetrics) {
                if (classified) this.keyMetrics.totalEvents = oa + ca + hy + re + ua;
                this.keyMetrics.leakP95 = parseFloat(r.leak_95) || 0;
                // The small per-type arcs, on a machine that types its events.
                if (classified) {
                  this.keyMetrics.oai = parseFloat(r.oai) || 0;
                  this.keyMetrics.cai = parseFloat(r.cai) || 0;
                  this.keyMetrics.hi = parseFloat(r.hi) || 0;
                  this.keyMetrics.rin = parseFloat(r.rin) || 0;
                  this.keyMetrics.uai = parseFloat(r.uai) || 0;
                }
              }
              // Both panels below are built from columns a machine may never
              // fill. Rendering them from the zeros left behind prints
              // "0.0 cmH2O" and "0.0 br/min", which read as measurements of
              // nothing rather than as the absence of a measurement -- a Sefam
              // and a Löwenstein have no mask-pressure or respiratory-rate
              // column at all (issue 15). No values, no panel.
              //
              // Issue #56: the panel is "Therapy Pressure", so it shows what
              // the machine delivered, not the mask pressure (which EPR pulls
              // ~2 under the minimum on every breath out). A night without
              // the therapy pressure shows the mask's, titled as the mask's.
              const press = nightPressure(r);
              this.pressureData = press ? {
                source: press.source,
                p50Pressure: press.p50,
                p95Pressure: press.p95,
                maxPressure: press.max,
                maskP50: press.maskP50,
                leakP95: parseFloat(r.leak_95) || 0,
                currentPressure: 0,
              } : null;

              const respRate = parseFloat(r.resp_rate_50) || 0;
              const tidalVol = parseFloat(r.tid_vol_50) || 0;
              const minuteVent = parseFloat(r.min_vent_50) || 0;
              this.respiratoryData = (respRate || tidalVol || minuteVent) ? {
                respRate,
                tidalVolume: tidalVol * 1000,
                minuteVent,
                inspiratoryTime: 0, expiratoryTime: 0, ieRatio: 0,
                flowLimitation: 0, avgFlowRate: 0, currentFlowRate: 0,
              } : null;
              if (this.realtimeData) {
                this.realtimeData.lastSessionTime = d.latest_night.date;
              }
            }
          },
          error: () => {},
        });

        // Fetch O2Ring oximetry for latest night
        this.api.getSessionOximetry(d.latest_night.date).subscribe({
          next: (oxi) => {
            if (oxi?.spo2?.length) {
              const validSpo2 = oxi.spo2.map(v => Number(v)).filter(v => !isNaN(v) && v > 0 && v < 255);
              const validHr = oxi.heart_rate.map(v => Number(v)).filter(v => !isNaN(v) && v > 0 && v < 255);
              if (validSpo2.length) {
                const avg = validSpo2.reduce((a, b) => a + b, 0) / validSpo2.length;
                // Reuse the shared desaturation detector (O2Ring is 4s/sample).
                const sampleSec = inferSampleSec(oxi.timestamps || [], 4);
                const desats = detectDesaturations(validSpo2, { sampleSec });
                const odi = odiPerHour(desats.length, validSpo2.length, sampleSec);
                const avgHr = validHr.length
                  ? validHr.reduce((a, b) => a + b, 0) / validHr.length : 0;
                // SDD-078 D3: say where it came from.
                const origins = originsOf(oxi);
                // SDD-098: a watch's spot readings are not an oximeter
                // recording: no ODI is worked out of them, and they show in
                // the watch's own row, not here.
                this.oximetryData = isWatchOnly(origins) ? null : {
                  spo2: avg, heartRate: Math.round(avgHr), odi,
                  active: false,
                  device: oximetryDevices(origins, this.t.instant('sessionDetail.oximetryUpload')),
                  ring: !origins.length || origins.some(o => o.source === 'o2ring'),
                };
              }
            }
          },
          error: () => {},
        });
      }

      setTimeout(() => {
        if (this.ahiChartRef) this.renderCharts();
      }, 50);
    });

    // Load AI summary
    this.api.getLatestSummary().subscribe({
      next: (rows) => {
        if (rows?.length && rows[0].summary_text) {
          this.aiSummaryText = rows[0].summary_text;
        }
      },
      error: () => {},
    });

    // Load therapy insights
    this.api.getInsights().subscribe({
      // "Not enough data" is a placeholder, not an insight: it names no metric.
      next: (items) => {
        this.insights = (items || []).filter(i => hasCardData(i, CARD_FIELDS.insight));
      },
      error: () => {},
    });

    // Load ML status + predictions
    this.api.getMlStatus().subscribe({
      next: (s) => {
        this.mlStatus = s;
        if (s.models_loaded) {
          this.mlPredictions = s.predictions || null;
        }
      },
      error: () => {},
    });
  }

  refreshAiSummary(): void {
    if (!this.data?.latest_night?.date) return;
    this.summaryRefreshing = true;
    this.summaryRefreshMsg = '';
    this.api.generateSessionSummary(this.data.latest_night.date).subscribe({
      next: (reply) => {
        this.summaryRefreshing = false;
        // Issue #74: the server answers 200 with status "failed" when it will
        // not write one (a myAir-only night has no session to summarise).
        const outcome = summaryRefreshOutcome(reply);
        if (!outcome.queued) {
          this.summaryRefreshMsg = outcome.reason
            ? this.t.instant('dashboard.page.summaryFailedReason', { reason: outcome.reason })
            : this.t.instant('dashboard.page.summaryFailed');
          return;
        }
        this.summaryRefreshMsg = 'Summary queued — check back in ~30s';
        setTimeout(() => {
          this.api.getLatestSummary().subscribe({
            next: (rows) => {
              if (rows?.length && rows[0].summary_text) {
                this.aiSummaryText = rows[0].summary_text;
              }
            },
            error: () => {},
          });
        }, 35000);
      },
      error: () => {
        this.summaryRefreshMsg = this.t.instant('dashboard.page.queueFailed');
        this.summaryRefreshing = false;
      }
    });
  }

  runInference(): void {
    this.inferring = true;
    // Trigger training (which also runs inference after)
    // For pure inference, we use the same train trigger — it will just predict if models exist
    this.api.triggerMlTraining().subscribe({
      next: () => {
        // Poll for updated predictions
        setTimeout(() => {
          this.api.getMlStatus().subscribe({
            next: (s) => {
              this.mlStatus = s;
              this.mlPredictions = s.predictions || this.mlPredictions;
              this.inferring = false;
            },
            error: () => { this.inferring = false; },
          });
        }, 5000);
      },
      error: () => { this.inferring = false; },
    });
  }

  ngAfterViewInit() {
    if (this.data) this.renderCharts();
  }

  ngOnDestroy() {
    this.liveSub?.unsubscribe();
    this.watch?.close();
    this.watch = null;
    this.liveCharts.forEach(c => c.destroy());
  }

  /** GET /api/realtime into the LIVE SESSION panel and the status card. */
  private loadRealtime() {
    this.api.getRealtime().subscribe({
      next: (answer) => {
        // An answer with nothing in it is an answer: nothing is live. A null
        // (an older server with no session and no ring) used to return here,
        // and the banner of a session that had just ended stayed up until
        // the page was reloaded.
        const rt = answer || {};
        this.liveSession = rt.session || null;
        if (this.keyMetrics) this.keyMetrics = { ...this.keyMetrics, sessionActive: !!this.liveSession };
        if (rt.oximetry?.active) {
          this.liveSpO2 = rt.oximetry.spo2 > 0 ? String(rt.oximetry.spo2) : '';
          this.liveHR = rt.oximetry.hr > 0 ? String(rt.oximetry.hr) : '';
        }
        this.realtimeData = {
          sessionStatus: rt.session ? 'active' : 'completed',
          sessionDuration: rt.session?.duration_hours || '',
          lastSessionTime: '',
          currentPressure: rt.session?.current_pressure || 0,
          minPressure: rt.session?.min_pressure || 0,
          maxPressure: rt.session?.max_pressure || 0,
        };
        if (!this.liveSession) {
          this.liveCharts.forEach(c => c.destroy());
          this.liveCharts = [];
        }
        setTimeout(() => this.renderLiveCharts(), 50);
      },
      error: () => {},
    });
  }

  private renderLiveCharts() {
    if (!this.liveSession) return;
    this.liveCharts.forEach(c => c.destroy());
    this.liveCharts = [];

    // SDD-079: `format` overrides the centre readout. Only the index group (AHI here) gets
    // two decimals; duration, SpO2 and heart rate keep the default one-decimal rendering.
    const makeGauge = (ref: ElementRef<HTMLCanvasElement> | undefined, value: number, max: number, color: string, unit: string, format?: (v: number) => string) => {
      if (!ref) return;
      const pct = Math.min(value / max, 1);
      const chart = new Chart(ref.nativeElement, {
        type: 'doughnut',
        data: {
          datasets: [{
            data: [pct * 100, 100 - pct * 100],
            backgroundColor: [color, '#2a2a3a'],
            borderWidth: 0,
          }]
        },
        options: {
          cutout: '75%',
          rotation: -90,
          circumference: 180,
          responsive: false,
          plugins: { legend: { display: false }, tooltip: { enabled: false } },
        },
        plugins: [{
          id: 'gaugeText',
          afterDraw: (chart: any) => {
            const ctx = chart.ctx;
            ctx.save();
            ctx.font = 'bold 22px system-ui';
            ctx.fillStyle = color;
            ctx.textAlign = 'center';
            ctx.fillText(format ? format(value) : (value % 1 === 0 ? String(value) : value.toFixed(1)), chart.width / 2, chart.height - 30);
            ctx.font = '11px system-ui';
            ctx.fillStyle = '#888';
            ctx.fillText(unit, chart.width / 2, chart.height - 15);
            ctx.restore();
          }
        }]
      });
      this.liveCharts.push(chart);
    };

    const ahi = parseFloat(this.liveSession.ahi || '0');
    const hours = parseFloat(this.liveSession.duration_hours || '0');
    const ahiColor = ahi < 5 ? '#4ade80' : ahi < 15 ? '#fb923c' : '#ef4444';
    // Duration thresholds: <4h red (below insurance compliance min),
    // 4–6h yellow (compliant but short), >=6h green.
    const durationColor = hours < 4 ? '#ef4444' : hours < 6 ? '#fbbf24' : '#4ade80';
    makeGauge(this.ahiGaugeRef, ahi, 10, ahiColor, 'events/h', (v) => formatIndex(v));
    makeGauge(this.durationGaugeRef, hours, 10, durationColor, this.fmtDuration(hours));

    if (this.liveSpO2) {
      const spo2 = parseInt(this.liveSpO2);
      const spo2Color = spo2 >= 95 ? '#4ade80' : spo2 >= 90 ? '#fb923c' : '#ef4444';
      makeGauge(this.spo2GaugeRef, spo2, 100, spo2Color, '%');
    }
    if (this.liveHR) {
      makeGauge(this.hrGaugeRef, parseInt(this.liveHR), 120, '#667eea', 'bpm');
    }

    // Events pie
    if (this.eventsPieRef) {
      const oa = parseInt(this.liveSession.obstructive_apneas || '0');
      const ca = parseInt(this.liveSession.central_apneas || '0');
      const h = parseInt(this.liveSession.hypopneas || '0');
      const r = parseInt(this.liveSession.reras || '0');
      const total = oa + ca + h + r;
      if (total > 0) {
        const chart = new Chart(this.eventsPieRef.nativeElement, {
          type: 'doughnut',
          data: {
            labels: ['OA', 'CA', 'Hypopnea', 'RERA'],
            datasets: [{
              data: [oa, ca, h, r],
              backgroundColor: ['#dc6b6b', '#c9966b', '#c9b96b', '#6b8dc9'],
              borderWidth: 0,
            }]
          },
          options: {
            responsive: false,
            plugins: {
              legend: { display: false },
              tooltip: { enabled: true },
            },
          },
          plugins: [{
            id: 'pieCenter',
            afterDraw: (chart: any) => {
              const ctx = chart.ctx;
              ctx.save();
              ctx.font = 'bold 20px system-ui';
              ctx.fillStyle = '#e0e0e0';
              ctx.textAlign = 'center';
              ctx.fillText(String(total), chart.width / 2, chart.height / 2 + 6);
              ctx.restore();
            }
          }]
        });
        this.liveCharts.push(chart);
      } else {
        // No events - show a "clean" indicator
        const chart = new Chart(this.eventsPieRef.nativeElement, {
          type: 'doughnut',
          data: {
            datasets: [{
              data: [1],
              backgroundColor: ['#4ade80'],
              borderWidth: 0,
            }]
          },
          options: {
            responsive: false,
            plugins: { legend: { display: false }, tooltip: { enabled: false } },
          },
          plugins: [{
            id: 'cleanText',
            afterDraw: (chart: any) => {
              const ctx = chart.ctx;
              ctx.save();
              ctx.font = 'bold 16px system-ui';
              ctx.fillStyle = '#4ade80';
              ctx.textAlign = 'center';
              ctx.fillText('0', chart.width / 2, chart.height / 2 + 6);
              ctx.restore();
            }
          }]
        });
        this.liveCharts.push(chart);
      }
    }
  }

  private renderCharts() {
    if (!this.data) return;
    this.charts.forEach(c => c.destroy());
    this.charts = [];

    const labels = this.data.ahi_trend.map(p => p.date.slice(5));
    const darkScales = (beginAtZero = true) => ({
      x: { ticks: { color: '#888' }, grid: { color: '#333' } },
      y: { ticks: { color: '#888' }, grid: { color: '#333' }, beginAtZero },
    });

    // The event-index trend.
    //
    // SDD-024: named for what it plots. Every point carries its own kind, and
    // any ungraded night in the window makes the whole SERIES ungraded -- one
    // line cannot be an AHI for part of its length and an apnea index for the
    // rest, and the weaker claim is the true one.
    const trendGradable = this.data.ahi_trend.every(p => isGradableAhi(p));
    const trendTitleKey = trendGradable
      ? 'dashboard.chart.ahiTrend'
      : 'dashboard.chart.apneaIndexTrend';

    this.showAhiTrend = hasCardData(this.data.ahi_trend, CARD_FIELDS.ahiTrend);
    this.showUsageTrend = hasCardData(this.data.usage_trend, CARD_FIELDS.usageTrend);

    if (this.showAhiTrend) this.charts.push(new Chart(this.ahiChartRef.nativeElement, {
      type: 'line',
      data: {
        labels,
        datasets: [{
          label: this.t.instant(trendGradable ? 'metric.ahi' : 'metric.apneaIndex'),
          data: this.data.ahi_trend.map(p => +p.value),
          borderColor: '#64b5f6', backgroundColor: 'rgba(100,181,246,0.1)',
          fill: true, tension: 0.3, pointRadius: 3,
        }]
      },
      options: {
        responsive: true,
        plugins: { legend: { display: false }, title: { display: true, text: this.t.instant(trendTitleKey), color: '#e0e0e0' } },
        scales: darkScales(),
      }
    }));

    // Usage Hours
    if (this.showUsageTrend) this.charts.push(new Chart(this.usageChartRef.nativeElement, {
      type: 'bar',
      data: {
        labels,
        datasets: [{
          label: this.t.instant('dashboard.chart.usageAxis'), data: this.data.usage_trend.map(p => +p.value),
          backgroundColor: this.data.usage_trend.map(p => +p.value >= this.usageTarget ? 'rgba(76,175,80,0.7)' : 'rgba(255,152,0,0.7)'),
          borderRadius: 4,
        }]
      },
      options: {
        responsive: true,
        plugins: { legend: { display: false }, title: { display: true, text: this.t.instant('dashboard.chart.usageHours'), color: '#e0e0e0' } },
        scales: darkScales(),
      }
    }));

    // Fetch additional trends
    this.api.getTrend('pressure', 30).subscribe(d => {
      // A Sefam or a Löwenstein has no pressure column (issue 15), so every
      // night here is 0 and the chart drew a flat purple line along the axis
      // for the whole month. Issue #56: the therapy pressure where the month
      // has it, with the mask's median as its own line; the mask's alone,
      // titled as the mask's, where it does not.
      const plan = pressureTrendPlan(d);
      this.showPressureTrend = !!plan;
      if (!plan) return;
      this.renderTrendChart(d, this.pressureChartRef, this.t.instant(plan.titleKey),
        plan.series.map(s => ({
          key: s.key, label: this.t.instant(s.labelKey), color: s.color,
          fill: s.fill, dashed: s.dashed, zeroIsGap: s.zeroIsGap,
        })));
    });

    this.api.getTrend('leak', 30).subscribe(d => {
      this.showLeakTrend = hasCardData(d, CARD_FIELDS.leakTrend);
      if (!this.showLeakTrend) return;
      this.renderTrendChart(d, this.leakChartRef, this.t.instant('dashboard.chart.leakTrend'), [
        { key: 'leak_50', label: 'L50', color: '#ffb74d' },
        { key: 'leak_95', label: 'L95', color: '#ff9800', fill: '-1' },
      ]);
    });

    this.api.getTrend('events', 30).subscribe(d => this.renderEventsChart(d));

    this.api.getTrend('respiratory', 30).subscribe(d => this.renderRespiratoryChart(d));

    if (!this.isCpapMode) {
      this.api.getTrend('csr', 30).subscribe(d => this.renderCsrChart(d));
      this.api.getTrend('epr', 30).subscribe(d => this.renderEprChart(d));
    }
  }

  /**
   * A night with no value is a gap in the line, not a point at zero (issue
   * #38: three nights with no respiratory figures plotted as a drop to 0).
   */
  private orGap(p: TrendPoint, key: string, scale = 1): number | null {
    const v = p[key];
    return v === null || v === undefined || v === '' ? null : +v * scale;
  }

  // All false until their trend arrives with a value in it (card-data.ts).
  showAhiTrend = false;
  showUsageTrend = false;
  showPressureTrend = false;
  showLeakTrend = false;
  showEventsTrend = false;
  showRespiratoryTrend = false;
  showCsrTrend = false;
  showEprTrend = false;

  private renderTrendChart(data: TrendPoint[], ref: ElementRef<HTMLCanvasElement>, title: string, series: { key: string; label: string; color: string; fill?: string; dashed?: boolean; zeroIsGap?: boolean }[]) {
    if (!data?.length || !ref?.nativeElement) return;
    const labels = data.map(p => (p['record_date'] || '').slice(5));
    this.charts.push(new Chart(ref.nativeElement, {
      type: 'line',
      data: {
        labels,
        datasets: series.map(s => ({
          label: s.label,
          data: data.map(p => {
            const v = this.orGap(p, s.key);
            return s.zeroIsGap && v === 0 ? null : v;
          }),
          borderColor: s.color, backgroundColor: s.color + '1a',
          fill: s.fill || false, tension: 0.3, pointRadius: 2, borderWidth: 1.5,
          borderDash: s.dashed ? [5, 4] : [],
        })),
      },
      options: {
        responsive: true,
        plugins: {
          legend: { labels: { color: '#ccc', font: { size: 10 } } },
          title: { display: true, text: title, color: '#e0e0e0' },
        },
        scales: {
          x: { ticks: { color: '#888' }, grid: { color: '#333' } },
          y: { ticks: { color: '#888' }, grid: { color: '#333' } },
        },
      },
    }));
  }

  private renderEventsChart(data: TrendPoint[]) {
    // SDD-024. This is a stacked bar of OA/CA/H/RERA, and a machine that does
    // not classify its events leaves all four at zero for every night: an empty
    // plot area under a legend naming four event types, which reads as a month
    // without a single event. The Sleep Events Breakdown panel above already
    // carries the real count and says why there is no split.
    this.showEventsTrend = hasCardData(data, CARD_FIELDS.eventsTrend, { zeroIsEmpty: true });
    if (!this.showEventsTrend || !this.eventsChartRef?.nativeElement) return;
    const labels = data.map(p => (p['record_date'] || '').slice(5));
    this.charts.push(new Chart(this.eventsChartRef.nativeElement, {
      type: 'bar',
      data: {
        labels,
        datasets: [
          { label: 'OA', data: data.map(p => +(p['oai'] || 0)), backgroundColor: 'rgba(248,113,113,0.7)', stack: 'e' },
          { label: 'CA', data: data.map(p => +(p['cai'] || 0)), backgroundColor: 'rgba(251,146,60,0.7)', stack: 'e' },
          { label: 'H', data: data.map(p => +(p['hi'] || 0)), backgroundColor: 'rgba(251,191,36,0.7)', stack: 'e' },
          { label: 'RERA', data: data.map(p => +(p['rin'] || 0)), backgroundColor: 'rgba(74,222,128,0.7)', stack: 'e' },
        ],
      },
      options: {
        responsive: true,
        plugins: {
          legend: { labels: { color: '#ccc', font: { size: 10 } } },
          title: { display: true, text: this.t.instant('dashboard.chart.eventBreakdown'), color: '#e0e0e0' },
        },
        scales: {
          x: { stacked: true, ticks: { color: '#888' }, grid: { color: '#333' } },
          y: { stacked: true, ticks: { color: '#888' }, grid: { color: '#333' }, beginAtZero: true },
        },
      },
    }));
  }

  private renderRespiratoryChart(data: TrendPoint[]) {
    // Same as the pressure trend: no respiratory-rate, tidal-volume or
    // minute-ventilation channel means three flat lines at zero on two axes.
    this.showRespiratoryTrend =
      hasCardData(data, CARD_FIELDS.respiratoryTrend, { zeroIsEmpty: true });
    if (!this.showRespiratoryTrend || !this.respiratoryChartRef?.nativeElement) return;
    const labels = data.map(p => (p['record_date'] || '').slice(5));
    this.charts.push(new Chart(this.respiratoryChartRef.nativeElement, {
      type: 'line',
      data: {
        labels,
        datasets: [
          {
            label: this.t.instant('dashboard.chart.respRate'), data: data.map(p => this.orGap(p, 'resp_rate_50')),
            borderColor: '#81c784', tension: 0.3, pointRadius: 2, borderWidth: 1.5, yAxisID: 'y',
          },
          {
            label: this.t.instant('dashboard.chart.tidalVol'), data: data.map(p => this.orGap(p, 'tid_vol_50', 1000)),
            borderColor: '#4dd0e1', tension: 0.3, pointRadius: 2, borderWidth: 1.5, yAxisID: 'y1',
          },
          {
            label: this.t.instant('dashboard.chart.minVent'), data: data.map(p => this.orGap(p, 'min_vent_50')),
            borderColor: '#aed581', tension: 0.3, pointRadius: 2, borderWidth: 1.5, yAxisID: 'y',
          },
        ],
      },
      options: {
        responsive: true,
        plugins: {
          legend: { labels: { color: '#ccc', font: { size: 10 } } },
          title: { display: true, text: this.t.instant('dashboard.chart.respiratoryTrends'), color: '#e0e0e0' },
        },
        scales: {
          x: { ticks: { color: '#888' }, grid: { color: '#333' } },
          y: { position: 'left', ticks: { color: '#888' }, grid: { color: '#333' }, title: { display: true, text: this.t.instant('dashboard.chart.rateVentAxis'), color: '#888' } },
          y1: { position: 'right', ticks: { color: '#4dd0e1' }, grid: { drawOnChartArea: false }, title: { display: true, text: 'Tidal Vol (mL)', color: '#4dd0e1' } },
        },
      },
    }));
  }

  private renderCsrChart(data: TrendPoint[]) {
    // A month of zero CSR minutes is an empty axis, the same as no rows.
    this.showCsrTrend = hasCardData(data, CARD_FIELDS.csrTrend, { zeroIsEmpty: true });
    if (!this.showCsrTrend || !this.csrChartRef?.nativeElement) return;
    const labels = data.map(p => (p['record_date'] || '').slice(5));
    this.charts.push(new Chart(this.csrChartRef.nativeElement, {
      type: 'bar',
      data: {
        labels,
        datasets: [{
          label: this.t.instant('dashboard.chart.csrLabel'), data: data.map(p => +(p['csr'] || 0)),
          backgroundColor: 'rgba(239,83,80,0.6)', borderRadius: 3,
        }],
      },
      options: {
        responsive: true,
        plugins: {
          legend: { display: false },
          title: { display: true, text: this.t.instant('dashboard.chart.csr'), color: '#e0e0e0' },
        },
        scales: {
          x: { ticks: { color: '#888' }, grid: { color: '#333' } },
          y: { ticks: { color: '#888' }, grid: { color: '#333' }, beginAtZero: true, title: { display: true, text: this.t.instant('dashboard.chart.minutes'), color: '#888' } },
        },
      },
    }));
  }

  private renderEprChart(data: TrendPoint[]) {
    // Level 0 is "EPR off", a real setting, so a zero counts here.
    this.showEprTrend = hasCardData(data, CARD_FIELDS.eprTrend);
    if (!this.showEprTrend || !this.eprChartRef?.nativeElement) return;
    const labels = data.map(p => (p['record_date'] || '').slice(5));
    this.charts.push(new Chart(this.eprChartRef.nativeElement, {
      type: 'line',
      data: {
        labels,
        datasets: [{
          label: this.t.instant('dashboard.chart.eprLabel'), data: data.map(p => +(p['epr_level'] || 0)),
          borderColor: '#9575cd', backgroundColor: 'rgba(149,117,205,0.15)',
          fill: true, tension: 0, pointRadius: 3, borderWidth: 2, stepped: true,
        }],
      },
      options: {
        responsive: true,
        plugins: {
          legend: { display: false },
          title: { display: true, text: this.t.instant('dashboard.chart.eprLevel'), color: '#e0e0e0' },
        },
        scales: {
          x: { ticks: { color: '#888' }, grid: { color: '#333' } },
          y: { ticks: { color: '#888', stepSize: 1 }, grid: { color: '#333' }, min: 0, max: 3, title: { display: true, text: this.t.instant('dashboard.chart.level'), color: '#888' } },
        },
      },
    }));
  }
}
