import { Component, OnInit, ViewChild, ElementRef, OnDestroy, inject } from '@angular/core';
import { Subscription } from 'rxjs';
import { LiveService } from '../../services/live.service';
import { CommonModule } from '@angular/common';
import { FormsModule } from '@angular/forms';
import { ActivatedRoute } from '@angular/router';
import { forkJoin, of } from 'rxjs';
import { catchError } from 'rxjs/operators';
import { TranslatePipe, TranslateService } from '@ngx-translate/core';
import { CpapApiService } from '../../services/cpap-api.service';
import { MetricCardComponent } from '../../components/metric-card/metric-card.component';
import { SessionDetail, SessionEvent, SignalData, VitalsData, OximetryData, BreathData } from '../../models/session.model';
import { formatTimestamps, eventAnnotations, eventLegend, isDesaturation, breathAnnotations, makeDataset, makeFillBand, EVENT_COLORS } from '../../utils/chart-helpers';
import { detectDesaturations, desatAnnotations, odiPerHour, inferSampleSec } from '../../utils/signal-analysis';
import { formatIndex, shiftedClock } from '../../utils/format';
import { isWatchOnly, oximetryDevices, originsOf } from '../../utils/oximetry-label';
import { WatchNight } from '../../utils/watch-night';
import { SleepStagesStripComponent } from '../../components/watch/sleep-stages-strip.component';
import { WatchReadingsComponent } from '../../components/watch/watch-readings.component';
import { isGradable, indexLabelKey, isSummaryOnlyNight, isMachineSummaryNight } from '../../utils/index-kind';
import { GaugeComponent, GaugeZone, TONE, lowerIsBetter } from '../../components/gauges/gauge.component';
import { NightEventCount, NightEventsCardComponent, nightEventCounts } from '../../components/night/night-events-card.component';
import { ApneaTypeTime, apneaTimeByType } from '../../components/dashboard/apnea-time';
import { DEFAULT_USAGE_TARGET_HOURS } from '../dashboard/card-data';
import { nightAhi, sessionSeconds } from './night-ahi';
import { hasLaterNight, shiftNight } from './night-nav';
import { nightDesaturations } from './night-odi';
import { hasAnyValue, hasReading, sessionPressurePlan, SessionPressurePlan } from './session-pressure';
import { signalStats, validFor, statsDigits, SignalStats } from './signal-stats';
import { Chart, ChartDataset, registerables } from 'chart.js';
import '../../utils/chart-defaults';   // the app's chart hover and tooltips
import annotationPlugin from 'chartjs-plugin-annotation';
import zoomPlugin from 'chartjs-plugin-zoom';

Chart.register(...registerables, annotationPlugin, zoomPlugin);

interface SignalDef {
  key: string;
  titleKey: string;
  unit: string;
  color: string;
  yMin?: number;
  yMax?: number;
  hasBand?: boolean;       // has min/max fill band
  bandMinKey?: string;
  bandMaxKey?: string;
  showEvents?: boolean;    // overlay event markers
  desat?: boolean;         // overlay SpO2 desaturation spans + ODI
  breaths?: boolean;       // SDD-001 F3: breath boundaries once zoomed to a minute
  source: 'signals' | 'vitals' | 'oximetry' | 'breaths';
  fill?: boolean;
  minMode?: number;        // only show if therapy_mode >= this (e.g., 1=not CPAP, 7=ASV only)
  // Issue #56: the pressure chart. Its series, title and lines are decided per
  // night by sessionPressurePlan (the delivered pressure, the mask's dashed).
  pressure?: boolean;
  pressurePlan?: SessionPressurePlan;
  noStats?: boolean;       // no min/med/max line: a minute's mean flow is near 0
}

// SDD-080: `titleKey` rather than `title`. The names come from core.signal so
// this page, the compare page and the dashboard cards cannot drift apart on
// what a signal is called.
//
// The `unit` field stays a literal on purpose. L/min, cmH2O, mL, bpm, br/min,
// %, ratio and the 0-1 / 0-5 scale hints are notation, not copy -- identical in
// every language this product ships.
const SIGNAL_DEFS: SignalDef[] = [
  { key: 'flow_avg', titleKey: 'signal.flow', unit: 'L/min', color: '#64b5f6', hasBand: true, bandMinKey: 'flow_min', bandMaxKey: 'flow_max', showEvents: true, breaths: true, source: 'signals', noStats: true },
  // Issue #56: resolved per night by withPressurePlan(); these are the mask
  // fallback's values, what the chart was before it showed the delivered pressure.
  { key: 'pressure_avg', titleKey: 'signal.maskPressure', unit: 'cmH2O', color: '#ce93d8', hasBand: true, bandMinKey: 'pressure_min', bandMaxKey: 'pressure_max', showEvents: true, source: 'signals', pressure: true },
  { key: 'mask_pressure', titleKey: 'signal.maskPressure', unit: 'cmH2O', color: '#ba68c8', source: 'signals' },
  { key: 'leak_rate', titleKey: 'signal.leak', unit: 'L/min', color: '#ffb74d', showEvents: true, source: 'signals', fill: true },
  { key: 'flow_limitation', titleKey: 'signal.flowLimitation', unit: '0-1', color: '#ef5350', yMin: 0, yMax: 1, source: 'signals', fill: true },
  { key: 'snore_index', titleKey: 'signal.snoreIndex', unit: '0-5', color: '#ff8a65', yMin: 0, source: 'signals', fill: true },
  { key: 'respiratory_rate', titleKey: 'signal.respRate', unit: 'br/min', color: '#81c784', source: 'signals' },
  { key: 'tidal_volume', titleKey: 'signal.tidalVolume', unit: 'mL', color: '#4dd0e1', source: 'signals' },
  { key: 'minute_ventilation', titleKey: 'signal.minuteVentilation', unit: 'L/min', color: '#aed581', source: 'signals' },
  { key: 'ie_ratio', titleKey: 'signal.ieRatio', unit: 'ratio', color: '#fff176', source: 'signals' },
  { key: 'epr_pressure', titleKey: 'signal.eprPressure', unit: 'cmH2O', color: '#9575cd', source: 'signals', minMode: 1 },
  { key: 'target_ventilation', titleKey: 'signal.targetVentilation', unit: 'L/min', color: '#4fc3f7', source: 'signals', minMode: 7 },
  // SDD-001 F2: the machine's SpO2 draws the Desaturation events stored with the
  // night (at the Settings threshold); the ring's below finds its own.
  { key: 'spo2', titleKey: 'signal.spo2', unit: '%', color: '#e57373', yMin: 85, yMax: 100, hasBand: true, bandMinKey: 'spo2_min', bandMaxKey: 'spo2', showEvents: true, source: 'vitals', desat: true },
  { key: 'heart_rate', titleKey: 'signal.heartRate', unit: 'bpm', color: '#f06292', hasBand: true, bandMinKey: 'hr_min', bandMaxKey: 'hr_max', source: 'vitals' },
  { key: 'spo2', titleKey: 'signal.o2ringSpo2', unit: '%', color: '#ef5350', yMin: 85, yMax: 100, source: 'oximetry', desat: true },
  { key: 'heart_rate', titleKey: 'signal.o2ringHeartRate', unit: 'bpm', color: '#ec407a', source: 'oximetry' },
  // The ring's movement level for each second (unitless, so no unit in the title); mostly 0, with a spike when the wearer moves.
  { key: 'motion', titleKey: 'signal.o2ringMotion', unit: '', color: '#ffa726', yMin: 0, source: 'oximetry', fill: true },
  // SDD-001 F3: one point per breath, from /breaths. Its own key, so its tile
  // and canvas never collide with the per-minute flow limitation above.
  { key: 'breath_flow_limitation', titleKey: 'sessionDetail.breathFlowLimitation', unit: '0-1', color: '#ef5350', yMin: 0, yMax: 1, source: 'breaths', fill: true },
];

/** SDD-001 F1: the stored event name's i18n key under sessionDetail.eventType. */
const EVENT_TYPE_KEYS: Record<string, string> = {
  'obstructive': 'obstructive', 'central': 'central', 'hypopnea': 'hypopnea',
  'apnea': 'apnea', 'clear airway': 'clearAirway', 'rera': 'rera', 'csr': 'csr',
  'flow limitation': 'flowLimitation', 'periodic breathing': 'periodicBreathing',
  'large leak': 'largeLeak', 'vibratory snore': 'vibratorySnore',
  'desaturation': 'desaturation', 'other': 'other',
};

@Component({
  selector: 'app-session-detail',
  standalone: true,
  imports: [CommonModule, MetricCardComponent, FormsModule, TranslatePipe, GaugeComponent, NightEventsCardComponent,
            SleepStagesStripComponent, WatchReadingsComponent],
  template: `
    <!-- The date and its arrows stay on a night with nothing recorded, so the
         page is never blank and there is a way back. -->
    <div class="detail-page">
      <div class="top-bar">
        <h2>Session: {{ date }}</h2>
        <div class="date-nav">
          <button class="nav-btn" (click)="prevDay()">&lt;</button>
          <input type="date" [value]="date" (change)="goToDate($event)" class="date-input" />
          <button class="nav-btn" (click)="nextDay()" [disabled]="!canGoNext">&gt;</button>
        </div>
      </div>

      <div class="no-night" role="status" *ngIf="noData">
        {{ (loadFailed ? 'sessionDetail.loadFailed' : 'sessionDetail.noData') | translate }}
      </div>

      <ng-container *ngIf="session">

      <div class="o2-only-note" *ngIf="signalData?.archive_note">{{ signalData?.archive_note }}</div>
      <!-- LIVE BANNER -->
      <div class="live-banner" *ngIf="isLive">
        <span class="live-dot"></span>
        <span class="live-text">{{ 'sessionDetail.live' | translate }}</span>
        <span class="live-info">Started {{ liveStartTime }} &mdash; {{ liveDuration }}</span>
        <span class="live-poll">{{ 'sessionDetail.refreshing' | translate }}</span>
      </div>
      <p class="live-note" *ngIf="isLive && isPhilips">{{ 'sessionDetail.pressureLive.flowOnly' | translate }}</p>

      <div class="o2-only-note" *ngIf="oximetryOnly">
        <i class="fa-solid fa-heart-pulse"></i>
        {{ 'sessionDetail.oximetryOnly' | translate:{ device: oximetryDevice || 'O2 Ring' } }}
      </div>
      <!-- SDD-078 D3: where the night's oximetry came from. -->
      <p class="oxi-source" *ngIf="oximetryDevice && !oximetryOnly">
        <i class="fa-solid fa-droplet"></i>
        {{ 'sessionDetail.oximetryFrom' | translate:{ device: oximetryDevice } }}
      </p>

      <!-- SDD-085 D4: a prisma night read over Bluetooth: no AHI, no events, no curves. -->
      <div class="o2-only-note" *ngIf="summaryOnly && !machineSummary">
        <i class="fa-brands fa-bluetooth-b"></i>
        {{ 'sessionDetail.summaryOnly' | translate }}
      </div>
      <!-- SDD-106 D2: a day only the machine's STR holds. -->
      <div class="o2-only-note" *ngIf="machineSummary">
        <i class="fa-solid fa-sd-card"></i>
        {{ 'sessionDetail.summaryOnlyStr' | translate }}
      </div>

      <!-- The night's AHI, duration and events as gauges, as the dashboard and
           the CpapDash app draw them. -->
      <div class="night-gauges" *ngIf="!oximetryOnly && !summaryOnly">
        <div class="ng-card">
          <!-- SDD-024: an apnea-only index is named for what it is and gets no bands. -->
          <app-gauge [value]="num(session.ahi)" [max]="30" [arc]="true" mode="marker" [size]="130" [stroke]="12"
                     [zones]="isGradable(session) ? ahiZones : []" [color]="isGradable(session) ? null : '#94A3B8'"
                     [text]="fmtIndex(session.ahi, '0.00')" unit="events/h" [label]="indexLabelKey(session) | translate" />
        </div>
        <div class="ng-card">
          <app-gauge [value]="hoursOf(session.duration_hours)" [max]="usageTarget" mode="fill" [zones]="usageZones"
                     [size]="130" [stroke]="12" [textScale]="0.19"
                     [text]="isLive ? liveDuration : fmtDuration(session.duration_hours)"
                     [label]="'sessionDetail.gauges.duration' | translate" />
        </div>
        <app-night-events-card class="ng-events" [counts]="eventCounts" [classified]="isGradable(session)"
                               [untypedTotal]="+(session.total_events || 0)" [apnea]="apneaTime"
                               [hours]="hoursOf(session.duration_hours)" />
      </div>

      <div class="cards">
        <app-metric-card *ngIf="oximetryOnly && !summaryOnly" label="Duration"
          [value]="isLive ? liveDuration : fmtDuration(session.duration_hours)" unit=""
          icon="fa-solid fa-clock-rotate-left" iconColor="#60a5fa" />
        <app-metric-card *ngIf="machineSummary && summaryValue('ahi', 2) as v"
          [label]="'sessionDetail.summaryAhi' | translate" [value]="v" unit="events/h"
          icon="fa-solid fa-lungs-virus" iconColor="#60a5fa" />
        <app-metric-card *ngIf="summaryOnly && summaryValue('mask_press_50') as v"
          [label]="'sessionDetail.summaryPressure' | translate" [value]="v" unit="cmH2O"
          icon="fa-solid fa-gauge" iconColor="#60a5fa" />
        <app-metric-card *ngIf="summaryOnly && !machineSummary && summaryValue('leak_raw_50', 0) as v"
          [label]="'sessionDetail.summaryLeak' | translate" [value]="v" unit=""
          icon="fa-solid fa-wind" iconColor="#60a5fa" />
        <app-metric-card *ngIf="machineSummary && summaryValue('leak_50') as v"
          [label]="'sessionDetail.summaryLeak' | translate" [value]="v" unit="L/min"
          icon="fa-solid fa-wind" iconColor="#60a5fa" />
        <app-metric-card *ngIf="summaryOnly && summaryValue('resp_rate_50', 0) as v"
          [label]="'sessionDetail.summaryBreath' | translate" [value]="v" unit="/min"
          icon="fa-solid fa-lungs" iconColor="#60a5fa" />
        <app-metric-card *ngIf="summaryOnly" label="Duration" [value]="isLive ? liveDuration : fmtDuration(session.duration_hours)" unit=""
          icon="fa-solid fa-clock-rotate-left" iconColor="#60a5fa" />
        <!-- SDD-098: a watch's spot readings are shown in their own muted
             block below, never as the night's oximetry cards. -->
        <app-metric-card *ngIf="hasSpo2 && !watchOnlyOximetry"
          label="SpO2" [value]="displaySpo2.toFixed(1)" unit="%"
          icon="fa-solid fa-droplet" [iconColor]="spo2Color"
          [sub]="nightOdi !== null ? 'ODI ' + nightOdi.toFixed(1) + '/h' : ''"
          [subColor]="odiColorFor(nightOdi)"
          [subTitle]="'sessionDetail.odiTitle' | translate: { pct: desatPct }" />
        <app-metric-card *ngIf="hasHr && !watchOnlyOximetry"
          label="Heart Rate" [value]="'' + displayHr" unit="bpm"
          icon="fa-solid fa-heart-pulse" iconColor="#f06292" />
      </div>

      <!-- SDD-024: four coloured badges reading OA 0 / CA 0 / H 0 / RERA 0 is
           what a machine that does not classify its events produces here, and
           it reads as a clean night rather than as an unanswered question. The
           night's own count is already on the Events card above, so there is
           nothing to replace them with; the sentence says why they are gone. -->
      <!-- The OA/CA/H/RERA counts are on the Events gauge above. -->
      <div class="event-summary" *ngIf="nightDesats > 0">
        <!-- SDD-001 F2: the SpO2 side of the breakdown. -->
        <span class="event-badge desat" *ngIf="nightDesats > 0"
          [title]="'sessionDetail.odiTitle' | translate: { pct: desatPct }">
          {{ 'sessionDetail.desatBadge' | translate }}: {{ nightDesats }}<ng-container *ngIf="nightOdi !== null"> (ODI {{ nightOdi.toFixed(1) }}/h)</ng-container>
        </span>
      </div>

      <!-- DETAIL VIEW -->
      <div class="detail-section" *ngIf="selectedSignal" [class.expanded]="isExpanded">
        <div class="detail-header">
          <h3>
            {{ selectedSignal.titleKey | translate }} <span class="detail-unit" *ngIf="selectedSignal.unit">({{ selectedSignal.unit }})</span>
            <span class="detail-unit" style="margin-right: 0.5rem" *ngIf="selectedSignal.source === 'oximetry' && oximetryDevice">&middot; {{ oximetryDevice }}</span>
            <span class="odi-badge" *ngIf="detailOdi !== null" [style.color]="odiColor"
              [title]="'sessionDetail.odiTitle' | translate: { pct: desatPct }">
              <i class="fa-solid fa-arrow-trend-down"></i> ODI {{ detailOdi.toFixed(1) }}/hr
            </span>
          </h3>
          <div class="detail-controls" *ngIf="!selectedSignal.pressurePlan?.pending">
            <!-- The ranges count points, one a minute; a per-breath chart has no minutes. -->
            <div class="range-buttons" *ngIf="selectedSignal.source !== 'breaths'">
              <button *ngFor="let r of rangeOptions" [class.active]="activeRange === r.value"
                (click)="setRange(r.value)">{{ r.label }}</button>
            </div>
            <button class="reset-btn" (click)="resetZoom()">{{ 'sessionDetail.resetZoom' | translate }}</button>
            <button class="reset-btn" (click)="toggleExpand()" [title]="(isExpanded ? 'sessionDetail.closeFullScreen' : 'sessionDetail.fullScreen') | translate">
              <i class="fa-solid" [class.fa-expand]="!isExpanded" [class.fa-compress]="isExpanded"></i>
              {{ (isExpanded ? 'sessionDetail.close' : 'sessionDetail.fullScreen') | translate }}
            </button>
          </div>
        </div>
        <!-- OSCAR's figures for a channel, for the whole night and, zoomed in,
             for the part in view. Min/Med and the percentiles are notation. -->
        <div class="signal-stats" *ngIf="nightStats && !selectedSignal.pressurePlan?.pending">
          <!-- The info button sits by the label, so it stays on the line however the figures wrap.
               A tap shows where the figures come from: a hover title never shows on a touch screen. -->
          <span class="stats-label">{{ 'sessionDetail.stats.night' | translate }}<button type="button" class="stats-info"
                  (click)="showStatsBasis = !showStatsBasis"
                  [class.active]="showStatsBasis" [attr.aria-expanded]="showStatsBasis"
                  [attr.aria-label]="'sessionDetail.stats.about' | translate"
                  [title]="'sessionDetail.stats.about' | translate"><i class="fa-solid fa-circle-info"></i></button></span>
          <span>Min {{ fmtStat(nightStats.min) }}</span>
          <span>Med {{ fmtStat(nightStats.med) }}</span>
          <span>95% {{ fmtStat(nightStats.p95) }}</span>
          <span>99.5% {{ fmtStat(nightStats.p995) }}</span>
        </div>
        <div class="signal-stats" *ngIf="viewStats && !selectedSignal.pressurePlan?.pending">
          <span class="stats-label">{{ 'sessionDetail.stats.view' | translate }}</span>
          <span>Min {{ fmtStat(viewStats.min) }}</span>
          <span>Med {{ fmtStat(viewStats.med) }}</span>
          <span>95% {{ fmtStat(viewStats.p95) }}</span>
          <span>99.5% {{ fmtStat(viewStats.p995) }}</span>
        </div>
        <p class="detail-note" *ngIf="showStatsBasis && nightStats && !selectedSignal.pressurePlan?.pending">
          {{ 'sessionDetail.stats.basis' | translate }}
        </p>
        <!-- Issue #56: which pressure is drawn, in one line. -->
        <p class="detail-note" *ngIf="selectedSignal.pressurePlan && !selectedSignal.pressurePlan.pending">
          {{ selectedSignal.pressurePlan.noteKey | translate }}
        </p>
        <!-- A Philips session still being recorded has no pressure on its card yet. -->
        <div class="pressure-pending" *ngIf="selectedSignal.pressurePlan?.pending">
          <i class="fa-regular fa-clock"></i>
          <div>
            <strong>{{ 'sessionDetail.pressureLive.pendingTitle' | translate }}</strong>
            <p>{{ selectedSignal.pressurePlan!.noteKey | translate }}</p>
          </div>
        </div>
        <!-- SDD-001 F1: the colour key for the spans drawn on this chart. -->
        <div class="event-legend" *ngIf="detailLegend.length">
          <span class="legend-item" *ngFor="let k of detailLegend">
            <span class="legend-swatch" [style.background]="k.color + '55'" [style.border-color]="k.color"></span>
            {{ eventTypeLabel(k.type) }}
          </span>
        </div>
        <div class="detail-chart-container" [hidden]="selectedSignal.pressurePlan?.pending">
          <canvas #detailCanvas></canvas>
        </div>
        <p class="detail-note" *ngIf="selectedSignal.breaths && breathOnsets.length">
          {{ 'sessionDetail.breathHint' | translate }}
        </p>
        <div class="slider-container" *ngIf="activeRange !== 'all'">
          <input type="range" class="time-slider" [min]="0" [max]="sliderMax"
            [(ngModel)]="sliderPos" (input)="onSliderChange()" />
          <div class="slider-labels">
            <span>{{ sliderStartLabel }}</span>
            <span>{{ sliderEndLabel }}</span>
          </div>
        </div>
      </div>

      <!-- OVERVIEW STRIP -->
      <div class="overview-section" *ngIf="availableSignals.length">
        <h3>{{ 'sessionDetail.overview' | translate }} <span class="hint">{{ 'sessionDetail.expandHint' | translate }}</span></h3>
        <div class="overview-grid">
          <div *ngFor="let sig of availableSignals; let i = index"
            class="overview-card" [class.selected]="selectedSignal?.key === sig.key"
            (click)="selectSignal(sig)">
            <div class="overview-header">
              <span class="ov-title">{{ sig.titleKey | translate }}</span>
              <span class="ov-unit">{{ sig.unit }}</span>
            </div>
            <canvas [id]="'ov-' + sig.key" *ngIf="!sig.pressurePlan?.pending"></canvas>
            <div class="ov-pending" *ngIf="sig.pressurePlan?.pending">
              <i class="fa-regular fa-clock"></i> {{ 'sessionDetail.pressureLive.chip' | translate }}
            </div>
          </div>
        </div>
      </div>

      <!-- SDD-098: what the watch recorded that night, beside the machine's
           own charts: its readings (when the night has no oximeter recording)
           and its sleep stages. Each shows nothing when the watch has none. -->
      <app-watch-readings [readings]="watch?.readings ?? null" />
      <app-sleep-stages-strip [stages]="watch?.stages ?? null" />

      <!-- Event Distribution.
           SDD-024: a doughnut of four zeros draws no ring at all, leaving a
           heading and a legend of four event types the machine never scored.
           The sentence above the charts already says there is no breakdown, so
           there is nothing for this section to add. -->
      <div class="doughnut-section" *ngIf="hasEvents && isGradable(session)">
        <h3>{{ 'sessionDetail.eventDistribution' | translate }}</h3>
        <div class="doughnut-container">
          <canvas #doughnutCanvas></canvas>
        </div>
      </div>

      <div class="loading" *ngIf="!hasChartData && !loadError">
        <p>{{ 'sessionDetail.loadingSignals' | translate }}</p>
      </div>
      <div class="loading" *ngIf="loadError">
        <p>{{ loadError }}</p>
      </div>
      </ng-container>
    </div>
  `,
  styles: [`
    .detail-page { padding: 1rem; max-width: 1200px; margin: 0 auto; }
    .top-bar { display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 0.5rem; margin-bottom: 0.75rem; }
    h2 { color: #e0e0e0; font-size: 1.1rem; margin: 0; }
    h3 { color: #ccc; font-size: 0.9rem; margin: 0.75rem 0 0.5rem; }
    .hint { color: #666; font-size: 0.7rem; font-weight: normal; }
    .date-nav { display: flex; gap: 0.25rem; align-items: center; }
    .nav-btn { background: #2a2a3a; border: 1px solid #444; color: #ccc; padding: 0.3rem 0.6rem; border-radius: 4px; cursor: pointer; font-size: 0.9rem; }
    .nav-btn:hover:not(:disabled) { background: #3a3a4a; }
    .nav-btn:disabled { opacity: 0.35; cursor: default; }
    .no-night { padding: 3rem 1rem; text-align: center; color: #999; }
    .date-input { background: #1e1e2f; border: 1px solid #444; color: #e0e0e0; padding: 0.3rem 0.5rem; border-radius: 4px; font-size: 0.8rem; }
    .cards { display: flex; gap: 0.75rem; flex-wrap: wrap; margin-bottom: 0.5rem; }
    .night-gauges { display: grid; grid-template-columns: 200px 200px 1fr; gap: 0.75rem; margin-bottom: 0.75rem; }
    .ng-card { background: #1e1e2f; border: 1px solid #333; border-radius: 10px; padding: 0.9rem 1rem;
               display: flex; justify-content: center; align-items: center; }
    @media (max-width: 760px) {
      .night-gauges { grid-template-columns: 1fr 1fr; }
      .ng-events { grid-column: 1 / -1; }
    }
    .o2-only-note { display: flex; align-items: center; gap: 0.5rem; background: #1e2430;
      border: 1px solid #3a4a63; border-radius: 8px; padding: 0.5rem 0.75rem;
      margin-bottom: 0.75rem; color: #93b4e0; font-size: 0.8rem; }
    .oxi-source { display: flex; align-items: center; gap: 0.4rem; margin: 0 0 0.75rem;
      color: #93b4e0; font-size: 0.8rem; }
    .event-summary { display: flex; gap: 0.5rem; flex-wrap: wrap; margin-bottom: 0.75rem; }
    .event-badge { color: #fff; padding: 0.2rem 0.5rem; border-radius: 12px; font-size: 0.7rem; font-weight: 600; }
    .event-unclassified { color: #888; font-size: 0.78rem; line-height: 1.5; max-width: 68ch; }
    .event-badge.desat { background: transparent; color: #fb923c; border: 1px solid #fb923c; }
    .event-legend { display: flex; gap: 0.75rem; flex-wrap: wrap; margin-top: 0.5rem; color: #aaa; font-size: 0.7rem; }
    .legend-item { display: inline-flex; align-items: center; gap: 0.3rem; }
    .legend-swatch { width: 14px; height: 10px; border: 1px solid; border-radius: 2px; }

    /* Detail view */
    .detail-section { background: #1e1e2f; border-radius: 8px; padding: 0.75rem; margin-bottom: 0.5rem; }
    .detail-header { display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 0.5rem; }
    .detail-header h3 { margin: 0; }
    .detail-unit { color: #888; font-size: 0.75rem; font-weight: normal; }
    .signal-stats { display: flex; flex-wrap: wrap; gap: 0.15rem 0.9rem; margin: 0.4rem 0 0;
      color: #aaa; font-size: 0.75rem; font-variant-numeric: tabular-nums; }
    .signal-stats .stats-label { color: #777; min-width: 3.5rem; }
    .stats-info { background: none; border: none; padding: 0 0.3rem; color: #777; cursor: pointer;
      font-size: 0.8rem; line-height: 1; }
    .stats-info:hover, .stats-info.active { color: #64b5f6; }
    .detail-note { color: #999; font-size: 0.75rem; line-height: 1.45; margin: 0.35rem 0 0; max-width: 80ch; }
    .detail-controls { display: flex; gap: 0.5rem; align-items: center; flex-wrap: wrap; }
    .range-buttons { display: flex; gap: 2px; }
    .range-buttons button { background: #2a2a3a; border: 1px solid #444; color: #aaa; padding: 0.2rem 0.5rem; font-size: 0.7rem; cursor: pointer; border-radius: 3px; }
    .range-buttons button.active { background: #64b5f6; color: #000; border-color: #64b5f6; }
    .reset-btn { background: #333; border: 1px solid #555; color: #ccc; padding: 0.2rem 0.5rem; font-size: 0.7rem; cursor: pointer; border-radius: 3px; }
    .detail-chart-container { margin-top: 0.5rem; height: 300px; position: relative; }
    .detail-chart-container canvas { width: 100% !important; height: 100% !important; }
    /* Full-screen chart */
    .detail-section.expanded { position: fixed; inset: 0; z-index: 1000; margin: 0;
      border-radius: 0; overflow: auto; box-shadow: 0 0 0 100vmax rgba(0,0,0,0.6); }
    .detail-section.expanded .detail-chart-container { height: calc(100vh - 170px); }

    /* Slider */
    .slider-container { margin-top: 0.5rem; }
    .time-slider { width: 100%; accent-color: #64b5f6; }
    .slider-labels { display: flex; justify-content: space-between; color: #888; font-size: 0.65rem; }

    /* Overview strip */
    .overview-section { margin-top: 0.5rem; }
    .overview-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(280px, 1fr)); gap: 4px; }
    .overview-card { background: #1e1e2f; border: 2px solid transparent; border-radius: 6px; padding: 0.4rem 0.5rem 0.2rem; cursor: pointer; transition: border-color 0.15s; }
    .overview-card:hover { border-color: #444; }
    .overview-card.selected { border-color: #64b5f6; }
    .overview-header { display: flex; justify-content: space-between; margin-bottom: 2px; }
    .ov-title { color: #ccc; font-size: 0.65rem; font-weight: 600; }
    .ov-unit { color: #666; font-size: 0.6rem; }
    .overview-card canvas { width: 100% !important; height: 60px !important; }

    /* Doughnut */
    .doughnut-section { margin-top: 0.75rem; }
    .doughnut-container { max-width: 300px; margin: 0 auto; }

    /* Live banner */
    .live-banner {
      display: flex; align-items: center; gap: 0.5rem; flex-wrap: wrap;
      background: linear-gradient(135deg, rgba(76,175,80,0.15), rgba(76,175,80,0.05));
      border: 1px solid rgba(76,175,80,0.4); border-radius: 8px;
      padding: 0.6rem 1rem; margin-bottom: 0.75rem;
    }
    .live-dot {
      width: 10px; height: 10px; border-radius: 50%; background: #4caf50;
      animation: pulse-dot 1.5s ease-in-out infinite;
    }
    .live-text { color: #4caf50; font-weight: 700; font-size: 0.85rem; letter-spacing: 1px; }
    .live-info { color: #ccc; font-size: 0.8rem; }
    .live-poll { color: #666; font-size: 0.7rem; margin-left: auto; }
    .live-note { color: #aaa; font-size: 0.8rem; margin: -0.4rem 0 1rem; max-width: 80ch; }
    .pressure-pending { display: flex; gap: 0.75rem; align-items: flex-start; padding: 1.5rem 1rem;
      margin-top: 0.75rem; border: 1px dashed #444; border-radius: 6px; color: #ccc; }
    .pressure-pending i { color: #ce93d8; font-size: 1.2rem; margin-top: 0.1rem; }
    .pressure-pending p { margin: 0.35rem 0 0; color: #999; font-size: 0.8rem; line-height: 1.45; max-width: 70ch; }
    .ov-pending { color: #999; font-size: 0.75rem; padding: 0.9rem 0.25rem; }
    .ov-pending i { color: #ce93d8; margin-right: 0.3rem; }
    @keyframes pulse-dot {
      0%, 100% { opacity: 1; box-shadow: 0 0 0 0 rgba(76,175,80,0.4); }
      50% { opacity: 0.6; box-shadow: 0 0 0 6px rgba(76,175,80,0); }
    }

    .loading { color: #666; padding: 2rem; text-align: center; }
    @media (max-width: 768px) {
      .cards { flex-direction: column; }
      .overview-grid { grid-template-columns: 1fr; }
      .detail-chart-container { height: 250px; }
    }
  `]
})
export class SessionDetailComponent implements OnInit, OnDestroy {
  @ViewChild('detailCanvas') detailCanvasRef!: ElementRef<HTMLCanvasElement>;
  @ViewChild('doughnutCanvas') doughnutRef!: ElementRef<HTMLCanvasElement>;

  /** SDD-079: index group renders at two decimals. */
  readonly fmtIndex = formatIndex;

  date = '';
  session: SessionDetail | null = null;
  loadError = '';
  hasEvents = false;
  oximetryOnly = false;
  /** SDD-085 D4: the night is a prisma's Bluetooth summary (no sessions behind it). */
  summaryOnly = false;
  /** SDD-106: the summary-only night is the machine's STR record (has its AHI). */
  machineSummary = false;

  /** A summary-only night's figure, rounded, or '' when it has none. */
  summaryValue(key: string, places = 1): string {
    const v = Number((this.session as any)?.[key]);
    return (this.session as any)?.[key] != null && isFinite(v) ? v.toFixed(places) : '';
  }

  // Live session
  isLive = false;
  liveStartTime = '';
  liveDuration = '';
  // SDD-092: a live night reloads when the server stores a minute of it.
  private readonly live = inject(LiveService);
  private liveSub: Subscription | null = null;
  private loadSub: Subscription | null = null;
  /** The night was asked for and there is nothing to show of it. */
  noData = false;
  /** That is because the server did not answer, not because it has nothing. */
  loadFailed = false;
  /** The newest night with anything recorded, '' until known. */
  private latestNight = '';
  get canGoNext(): boolean { return hasLaterNight(this.date, this.latestNight); }
  // Ticks the shown duration on this screen; asks the server nothing.
  private durationTimer: any = null;
  private sessionStart: Date | null = null;
  /**
   * SDD-074 decision 2: seconds added to the machine's stored times to show
   * them on this computer's clock (the night's `clock_shift_s`; 0 on the
   * machine's clock). Applied to the start time and to every chart of the
   * night: the O2 ring's samples are stored on the machine's clock as well.
   */
  private clockShiftS = 0;

  // Raw data
  signalData: SignalData | null = null;
  private vitalsData: VitalsData | null = null;
  private oximetryData: OximetryData | null = null;
  private events: SessionEvent[] = [];

  // Labels
  signalLabels: string[] = [];
  private signalTimestamps: string[] = [];
  private vitalsLabels: string[] = [];
  private vitalsTimestamps: string[] = [];
  private oximetryLabels: string[] = [];
  private oximetryTimestamps: string[] = [];

  // Overview charts
  availableSignals: SignalDef[] = [];
  private overviewCharts: Chart[] = [];

  // Detail chart
  selectedSignal: SignalDef | null = null;
  private detailChart: Chart | null = null;
  isExpanded = false;
  detailOdi: number | null = null;   // ODI for the selected SpO2 chart (F2)
  /** SDD-001 F1: the colour key for the selected chart's spans. */
  detailLegend: { type: string; color: string }[] = [];
  /** The selected chart's figures: the whole night, and the part in view when zoomed. */
  nightStats: SignalStats | null = null;
  viewStats: SignalStats | null = null;
  private statsPlaces = 1;
  showStatsBasis = false;   // the note under the figures, opened by its info button

  // SDD-001 F2: the night's desaturations (machine SpO2 from the stored
  // sessions, else the ring's own, found here at the Settings threshold).
  desatPct = 3;
  nightOdi: number | null = null;
  nightDesats = 0;

  // SDD-001 F3: the night's breaths.
  breathOnsets: string[] = [];
  private breathSeries: { breath_flow_limitation: (number | null)[] } | null = null;
  private breathLabels: string[] = [];

  get odiColor(): string {
    return this.odiColorFor(this.detailOdi);
  }

  odiColorFor(odi: number | null): string {
    const o = odi ?? 0;
    return o < 5 ? '#4ade80' : o < 15 ? '#fb923c' : '#ef4444';
  }

  /** SDD-001 F1: a stored event name in the page's language. */
  eventTypeLabel(type: string): string {
    const key = EVENT_TYPE_KEYS[(type || '').toLowerCase()];
    return key ? this.t.instant('sessionDetail.eventType.' + key) : type;
  }

  toggleExpand(): void {
    this.isExpanded = !this.isExpanded;
    // Let the container resize, then tell Chart.js to repaint at the new size.
    setTimeout(() => this.detailChart?.resize(), 60);
  }

  // Time range
  rangeOptions = [
    { label: '30m', value: 30 },
    { label: '1h', value: 60 },
    { label: '2h', value: 120 },
    { label: 'All', value: 'all' as const },
  ];
  activeRange: number | 'all' = 'all';
  sliderPos = 0;
  sliderMax = 100;
  sliderStartLabel = '';
  sliderEndLabel = '';

  // Visible window (indices)
  private viewStart = 0;
  private viewEnd = 0;

  constructor(private route: ActivatedRoute, private api: CpapApiService,
              private t: TranslateService) {}

  /** SDD-078 D3: the device(s) the night's oximetry came from, '' when none. */
  get oximetryDevice(): string {
    if (!this.oximetryData?.timestamps?.length) return '';
    return oximetryDevices(originsOf(this.oximetryData), this.t.instant('sessionDetail.oximetryUpload'));
  }

  ngOnInit() {
    this.date = this.route.snapshot.paramMap.get('date') || '';
    this.loadSession();
  }

  ngOnDestroy() {
    this.loadSub?.unsubscribe();
    this.destroyCharts();
    this.stopPolling();
  }

  private destroyCharts() {
    this.overviewCharts.forEach(c => c.destroy());
    this.overviewCharts = [];
    this.detailChart?.destroy();
    this.detailChart = null;
  }

  private stopPolling() {
    this.liveSub?.unsubscribe();
    this.liveSub = null;
    if (this.durationTimer) { clearInterval(this.durationTimer); this.durationTimer = null; }
  }

  private updateLiveDuration() {
    if (!this.session) return;
    // Use actual parsed BRP data duration (not wall clock).
    // Wall clock (now - session_start) overestimates because it includes
    // the delay before the card starts serving files and any downtime gaps.
    this.liveDuration = this.fmtDuration(this.session.duration_hours);
  }

  fmtDuration(val: string | number | undefined): string {
    const hours = +(val || 0);
    if (hours <= 0) return '0m';
    const totalMins = Math.round(hours * 60);
    const h = Math.floor(totalMins / 60);
    const m = totalMins % 60;
    return h > 0 ? `${h}h ${String(m).padStart(2, '0')}m` : `${m}m`;
  }

  /**
   * SDD-024: the severity colour, withheld for an apnea-only index.
   *
   * The 5/15 cutoffs are the AHI severity bands. Painting an apnea index green
   * below 5 asserts the comparison those bands stand for, and it is the one
   * comparison that is invalid here: the same night on a ResMed would score
   * higher, because a third of a real AHI's numerator is hypopneas this machine
   * never marks. Neutral blue, the same as Duration, says the number is shown
   * and not judged.
   */
  /// SDD-024: exposed to the template. This page shows ONE night, but it is
  /// reached from a list that may hold both kinds.
  isGradable = isGradable;
  indexLabelKey = indexLabelKey;

  // The night's gauges, kept between change checks: a new array each time
  // would redraw them on every check.
  readonly ahiZones: GaugeZone[] = lowerIsBetter(5, 15, 30);
  readonly usageTarget = DEFAULT_USAGE_TARGET_HOURS;
  readonly usageZones: GaugeZone[] = [
    { from: 0, to: DEFAULT_USAGE_TARGET_HOURS / 2, color: TONE.high },
    { from: DEFAULT_USAGE_TARGET_HOURS / 2, to: DEFAULT_USAGE_TARGET_HOURS, color: TONE.watch },
    { from: DEFAULT_USAGE_TARGET_HOURS, to: Number.POSITIVE_INFINITY, color: TONE.good },
  ];
  private countsKey = '';
  private countsCache: NightEventCount[] = [];
  get eventCounts(): NightEventCount[] {
    const s = this.session;
    const key = JSON.stringify([s?.obstructive_apneas, s?.central_apneas, s?.hypopneas, (s as any)?.unclassified_apneas, s?.reras]);
    if (key !== this.countsKey) { this.countsKey = key; this.countsCache = nightEventCounts(s as any); }
    return this.countsCache;
  }
  /** The night's time in apnea by type, from its events (ticket 191). */
  apneaTime: ApneaTypeTime[] = [];

  num(v: string | number | null | undefined): number | null {
    const n = parseFloat(String(v ?? ''));
    return Number.isFinite(n) ? n : null;
  }
  hoursOf(v: string | number | null | undefined): number { return +(v || 0); }

  get ahiColor(): string {
    if (!isGradable(this.session)) return '#60a5fa';
    const ahi = +(this.session?.ahi || 0);
    return ahi < 5 ? '#4ade80' : ahi < 15 ? '#fb923c' : '#ef4444';
  }
  get eventsColor(): string {
    const e = +(this.session?.total_events || 0);
    return e < 10 ? '#4ade80' : e < 30 ? '#fb923c' : '#ef4444';
  }
  get spo2Color(): string {
    const v = this.displaySpo2;
    return v >= 95 ? '#4ade80' : v >= 90 ? '#fb923c' : v > 0 ? '#ef4444' : '#888';
  }

  get displaySpo2(): number {
    const machine = +(this.session?.avg_spo2 || 0);
    if (machine > 0) return machine;
    if (!this.oximetryData?.spo2?.length) return 0;
    const valid = this.oximetryData.spo2
      .map(v => Number(v)).filter(v => !isNaN(v) && v > 0 && v < 255);
    return valid.length ? valid.reduce((a, b) => a + b, 0) / valid.length : 0;
  }

  get displayHr(): number {
    const machine = +(this.session?.avg_heart_rate || 0);
    if (machine > 0) return machine;
    if (!this.oximetryData?.heart_rate?.length) return 0;
    const valid = (this.oximetryData.heart_rate as any[])
      .map(v => Number(v)).filter(v => !isNaN(v) && v > 0 && v < 255);
    return valid.length ? Math.round(valid.reduce((a, b) => a + b, 0) / valid.length) : 0;
  }

  get hasSpo2(): boolean { return this.displaySpo2 > 0; }

  /** SDD-098: the watch's night (GET /api/watch/night/{date}); null while none. */
  watch: WatchNight | null = null;

  /**
   * SDD-098: the night's only oximetry is a watch's spot readings. No ODI is
   * worked out of them, no desaturation is drawn on them, and they are not
   * the night's SpO2 and heart rate cards.
   */
  get watchOnlyOximetry(): boolean { return isWatchOnly(originsOf(this.oximetryData)); }
  get hasHr(): boolean { return this.displayHr > 0; }
  /** A Philips DreamStation card: flow only until a session ends. */
  get isPhilips(): boolean {
    return (this.signalData as any)?.machine_format === 'philips';
  }
  get hasChartData(): boolean {
    return !!(this.signalLabels.length || this.vitalsLabels.length ||
              this.oximetryLabels.length);
  }

  private loadSession() {
    this.destroyCharts();
    this.stopPolling();
    this.selectedSignal = null;
    this.signalLabels = [];
    this.loadError = '';
    this.noData = false;
    this.loadFailed = false;
    this.session = null;
    this.isLive = false;
    this.oximetryOnly = false;
    this.summaryOnly = false;
    this.machineSummary = false;

    // SDD-098: the watch's night, beside the rest. An install with no watch
    // answers with nothing to show.
    this.watch = null;
    // The arrows stay up while a night loads: an answer for a night already
    // left must not land on the one now shown.
    this.loadSub?.unsubscribe();
    this.loadSub = new Subscription();
    this.loadSub.add(this.api.getWatchNight(this.date).subscribe({ next: w => this.watch = w, error: () => {} }));
    this.loadSub.add(this.api.getSessions(1).subscribe({
      next: l => this.latestNight = l[0]?.sleep_day || '',
      error: () => {},
    }));

    this.loadSub.add(forkJoin({
      detail: this.api.getSessionDetail(this.date).pipe(catchError(() => { this.loadFailed = true; return of([]); })),
      signals: this.api.getSessionSignals(this.date).pipe(catchError(() => of(null))),
      vitals: this.api.getSessionVitals(this.date).pipe(catchError(() => of(null))),
      oximetry: this.api.getSessionOximetry(this.date).pipe(catchError(() => of(null))),
      events: this.api.getSessionEvents(this.date).pipe(catchError(() => of([]))),
      breaths: this.api.getSessionBreaths(this.date).pipe(catchError(() => of(null))),
      config: this.api.getConfig().pipe(catchError(() => of(null))),
    }).subscribe(({ detail, signals, vitals, oximetry, events, breaths, config }) => {
      this.desatPct = config?.desat_drop_pct ?? 3;
      this.setBreaths(breaths);
      // Merge all sessions for the night into one combined view
      if (detail.length > 0) {
        this.session = this.mergeSessions(detail);
        this.summaryOnly = isSummaryOnlyNight(detail[0] as any);
        this.machineSummary = isMachineSummaryNight(detail[0] as any);
      } else if (oximetry?.timestamps?.length) {
        // A night with only an O2 recording (CSV upload or BLE pull, no CPAP
        // data): render the page from the oximetry charts alone.
        this.oximetryOnly = true;
        const first = new Date(oximetry.timestamps[0].replace(' ', 'T'));
        const last = new Date(oximetry.timestamps[oximetry.timestamps.length - 1].replace(' ', 'T'));
        const hours = (last.getTime() - first.getTime()) / 3600000;
        this.session = { duration_hours: hours > 0 ? hours.toFixed(2) : '0' } as SessionDetail;
      }
      this.noData = !this.session;

      // SDD-008: the ledger's night_state is the authority when present, so
      // this banner agrees with the sessions list; the open-session test is
      // the fallback for nights the ledger never tracked.
      this.clockShiftS = detail.length
        ? Number(detail.reduce((a, b) => (a.session_start < b.session_start ? a : b)).clock_shift_s) || 0
        : 0;
      const nightState = detail.find(s => s.night_state)?.night_state;
      this.isLive = nightState
        ? nightState === 'live'
        : detail.some(s => !s.session_end);
      if (this.isLive && this.session) {
        // Use earliest session start for live duration
        const earliest = detail.reduce((a, b) =>
          a.session_start < b.session_start ? a : b);
        this.sessionStart = new Date(earliest.session_start.replace(' ', 'T'));
        this.liveStartTime = this.clockShiftS
          ? shiftedClock(earliest.session_start, this.clockShiftS)
          : this.sessionStart.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
        this.updateLiveDuration();
        this.durationTimer = setInterval(() => this.updateLiveDuration(), 10000);
        this.liveSub?.unsubscribe();
        this.liveSub = this.live.changes('night', 'oximetry').subscribe(() => this.refreshLiveData());
      }

      this.signalData = signals;
      this.vitalsData = vitals;
      this.oximetryData = oximetry;
      this.events = events as SessionEvent[];
      this.apneaTime = apneaTimeByType(this.events as any[]);

      if (signals?.timestamps?.length) {
        this.signalTimestamps = signals.timestamps;
        this.signalLabels = this.machineLabels(signals.timestamps);
      }
      if (vitals?.timestamps?.length) {
        this.vitalsTimestamps = vitals.timestamps;
        this.vitalsLabels = this.machineLabels(vitals.timestamps);
      }
      if (oximetry?.timestamps?.length) {
        this.oximetryTimestamps = oximetry.timestamps;
        this.oximetryLabels = this.machineLabels(oximetry.timestamps);
      }

      // Determine available signals (skip those with no data or wrong mode)
      const therapyMode = +(this.session?.therapy_mode || '0');
      const machineSpo2 = ((vitals as any)?.spo2 || []).some((v: any) => Number(v) > 0 && Number(v) <= 100);
      this.setNightDesaturations(detail, machineSpo2);
      this.availableSignals = SIGNAL_DEFS.filter(s => {
        if (s.source === 'breaths') {
          return !!this.breathSeries?.breath_flow_limitation.some(v => v !== null);
        }
        if (s.source === 'oximetry') {
          if (!oximetry?.timestamps?.length) return false;
          // Without the ring's own movement the chart would show only the few
          // live readings, so leave it out until the night has some.
          return s.key === 'motion' ? !!oximetry.motion_available : true;
        }
        if (s.source === 'vitals') {
          // Machine SpO2 only if the EDF actually carried it; otherwise fall
          // back to the O2Ring SpO2 chart (which keeps its own desat overlay).
          if (s.key === 'spo2') return machineSpo2;
          return vitals?.timestamps?.length;
        }
        if (!signals?.timestamps?.length) return false;
        if (s.minMode !== undefined && therapyMode < s.minMode) return false;
        // The mask pressure is a ResMed PLD channel. A machine that has none
        // (a BMC / React Health Luna) gets no empty tile titled as the mask's.
        if (s.key === 'mask_pressure') return hasReading(signals as any, 'mask_pressure');
        // A Philips card's epr_pressure is the pressure it delivered, and the
        // pressure chart already plots it.
        if (s.key === 'epr_pressure' && this.isPhilips) return false;
        // A channel the machine does not record is empty in every minute and
        // gets no tile (a Luna has no flow limitation or snore index). The
        // pressure chart is decided by its plan below.
        if (!s.pressure) return hasAnyValue(signals as any, s.key);
        return true;
      });
      this.availableSignals = this.withPressurePlan(this.availableSignals);

      if (!this.signalLabels.length && !this.vitalsLabels.length &&
          !this.oximetryLabels.length && !this.breathLabels.length) {
        this.loadError = this.t.instant('sessionDetail.noSignalData');
        return;
      }

      // Event doughnut
      if (this.session && +(this.session.total_events || 0) > 0) {
        this.hasEvents = true;
      }

      // Render after DOM update
      setTimeout(() => {
        this.renderOverviewCharts();
        if (this.hasEvents) this.renderDoughnut();
        // Auto-select first signal
        if (this.availableSignals.length) {
          this.selectSignal(this.availableSignals[0]);
        }
      }, 50);
    }));
  }

  selectSignal(sig: SignalDef) {
    this.selectedSignal = sig;
    this.activeRange = 'all';
    setTimeout(() => this.renderDetailChart(), 50);
  }

  setRange(range: number | 'all') {
    this.activeRange = range;
    if (range === 'all') {
      this.renderDetailChart();
      return;
    }
    const ts = this.getTimestamps();
    this.sliderMax = Math.max(0, ts.length - range);
    this.sliderPos = 0;
    this.updateSliderWindow();
    this.renderDetailChart();
  }

  onSliderChange() {
    this.updateSliderWindow();
    this.renderDetailChart();
  }

  resetZoom() {
    this.activeRange = 'all';
    this.renderDetailChart();
  }

  prevDay() {
    this.date = shiftNight(this.date, -1);
    this.loadSession();
  }

  nextDay() {
    if (!this.canGoNext) return;
    this.date = shiftNight(this.date, 1);
    this.loadSession();
  }

  goToDate(event: Event) {
    const input = event.target as HTMLInputElement;
    if (input.value) {
      this.date = input.value;
      this.loadSession();
    }
  }

  private refreshLiveData() {
    // Re-fetch signals and events without full page reload
    const currentSignal = this.selectedSignal;
    forkJoin({
      detail: this.api.getSessionDetail(this.date).pipe(catchError(() => of([]))),
      signals: this.api.getSessionSignals(this.date).pipe(catchError(() => of(null))),
      vitals: this.api.getSessionVitals(this.date).pipe(catchError(() => of(null))),
      oximetry: this.api.getSessionOximetry(this.date).pipe(catchError(() => of(null))),
      events: this.api.getSessionEvents(this.date).pipe(catchError(() => of([]))),
      breaths: this.api.getSessionBreaths(this.date).pipe(catchError(() => of(null))),
    }).subscribe(({ detail, signals, vitals, oximetry, events, breaths }) => {
      if (detail.length > 0) this.session = this.mergeSessions(detail);
      this.signalData = signals;
      this.vitalsData = vitals;
      this.oximetryData = oximetry;
      this.events = events as SessionEvent[];
      this.apneaTime = apneaTimeByType(this.events as any[]);
      this.setBreaths(breaths);
      this.setNightDesaturations(detail,
        ((vitals as any)?.spo2 || []).some((v: any) => Number(v) > 0 && Number(v) <= 100));

      if (signals?.timestamps?.length) {
        this.signalTimestamps = signals.timestamps;
        this.signalLabels = this.machineLabels(signals.timestamps);
      }
      if (vitals?.timestamps?.length) {
        this.vitalsTimestamps = vitals.timestamps;
        this.vitalsLabels = this.machineLabels(vitals.timestamps);
      }
      if (oximetry?.timestamps?.length) {
        this.oximetryTimestamps = oximetry.timestamps;
        this.oximetryLabels = this.machineLabels(oximetry.timestamps);
      }

      // Session completed while we were watching
      if (!detail.some(s => !s.session_end)) {
        this.isLive = false;
        this.stopPolling();
      }

      // Issue #56: a live night's delivered pressure can start arriving after
      // the page opened, so the pressure chart is decided again.
      if (signals?.timestamps?.length) {
        this.availableSignals = this.withPressurePlan(
          this.availableSignals.map(s => s.pressure ? SIGNAL_DEFS.find(d => d.pressure)! : s));
      }
      const current = currentSignal?.pressure
        ? this.availableSignals.find(s => s.pressure) ?? currentSignal
        : currentSignal;

      // Re-render charts
      this.destroyCharts();
      setTimeout(() => {
        this.renderOverviewCharts();
        if (current) {
          this.selectedSignal = current;
          this.renderDetailChart();
        }
      }, 50);
    });
  }

  /** The machine's chart axis, on the display clock (SDD-074 decision 2). */
  private machineLabels(timestamps: string[]): string[] {
    const shift = this.clockShiftS;
    return shift ? timestamps.map(ts => shiftedClock(ts, shift)) : formatTimestamps(timestamps);
  }

  private mergeSessions(sessions: SessionDetail[]): SessionDetail {
    if (sessions.length === 1) return sessions[0];
    const first = sessions[0];
    const totalSeconds = sessions.reduce((sum, s) => sum + sessionSeconds(s), 0);
    const totalEvents = sessions.reduce((sum, s) => sum + +(s.total_events || 0), 0);
    const totalHours = totalSeconds / 3600;
    const allEvents = sessions.flatMap(s => s.events || []);

    return {
      ...first,
      // SDD-024: ungraded wins, the same rule the night aggregate uses in SQL.
      // ...first would otherwise take the kind from whichever session started
      // earliest, and a night spanning a machine swap would be labelled by the
      // wrong half.
      index_kind: sessions.some(s => !isGradable(s)) ? 'ungraded' : 'ahi',
      duration_hours: totalHours.toFixed(2),
      // Issue #54: apneas and hypopneas only, as the list and dashboard count
      // the same night; total_events also holds RERA, snore, flow limitation.
      ahi: totalHours > 0 ? formatIndex(nightAhi(sessions), '0') : '0',
      total_events: totalEvents.toString(),
      obstructive_apneas: sessions.reduce((sum, s) => sum + +(s.obstructive_apneas || 0), 0).toString(),
      central_apneas: sessions.reduce((sum, s) => sum + +(s.central_apneas || 0), 0).toString(),
      hypopneas: sessions.reduce((sum, s) => sum + +(s.hypopneas || 0), 0).toString(),
      reras: sessions.reduce((sum, s) => sum + +(s.reras || 0), 0).toString(),
      session_end: sessions.some(s => !s.session_end) ? null : sessions[sessions.length - 1].session_end,
      events: allEvents,
    } as SessionDetail;
  }

  /**
   * Issue #56: the pressure chart for this night. The delivered (therapy)
   * pressure with the mask's dashed beside it, or the mask's alone, titled as
   * the mask's, for a night without one; no chart for a night with neither.
   */
  private withPressurePlan(defs: SignalDef[]): SignalDef[] {
    const plan = sessionPressurePlan(this.signalData as unknown as Record<string, unknown>,
                                     this.isLive);
    return defs.flatMap(d => {
      if (!d.pressure) return [d];
      if (!plan) return [];
      return [{
        ...d,
        key: plan.mainKey,
        titleKey: plan.titleKey,
        color: plan.lines[0]?.color ?? d.color,   // a pending plan draws no line
        hasBand: !!plan.band,
        bandMinKey: plan.band?.minKey,
        bandMaxKey: plan.band?.maxKey,
        pressurePlan: plan,
      }];
    });
  }

  /** SDD-001 F3: the night's breaths, as a per-breath series for its tile. */
  private setBreaths(b: BreathData | null) {
    const onsets = (b?.onset || []).filter(o => !!o);
    this.breathOnsets = onsets;
    if (!onsets.length) {
      this.breathSeries = null;
      this.breathLabels = [];
      return;
    }
    const num = (v: unknown) => (v === null || v === undefined || v === '' ? null : Number(v));
    this.breathSeries = { breath_flow_limitation: (b!.flow_limitation || []).map(num) };
    this.breathLabels = formatTimestamps(onsets);
  }

  /**
   * SDD-001 F2: the night's desaturation count and ODI. The machine's SpO2
   * reads the stored sessions (saved at the Settings threshold); a night with
   * only the ring's SpO2 finds them here, at the same threshold.
   */
  private setNightDesaturations(detail: SessionDetail[], machineSpo2: boolean) {
    this.nightOdi = null;
    this.nightDesats = 0;
    if (machineSpo2) {
      const night = nightDesaturations(detail);
      if (night) {
        this.nightOdi = night.odi;
        this.nightDesats = night.drops;
      }
      return;
    }
    const spo2 = (this.oximetryData?.spo2 || []) as (number | null)[];
    if (!spo2.length) return;
    if (this.watchOnlyOximetry) return;   // SDD-098: spot readings have no ODI
    const sampleSec = inferSampleSec(this.oximetryData?.timestamps || [], 4);
    const spans = detectDesaturations(spo2, { sampleSec, dropPct: this.desatPct });
    this.nightDesats = spans.length;
    this.nightOdi = odiPerHour(spans.length, spo2.length, sampleSec);
  }

  private sourceTimestamps(src: SignalDef['source']): string[] {
    if (src === 'breaths') return this.breathOnsets;
    if (src === 'oximetry') return this.oximetryTimestamps;
    return src === 'vitals' ? this.vitalsTimestamps : this.signalTimestamps;
  }

  private sourceLabels(src: SignalDef['source']): string[] {
    if (src === 'breaths') return this.breathLabels;
    if (src === 'oximetry') return this.oximetryLabels;
    return src === 'vitals' ? this.vitalsLabels : this.signalLabels;
  }

  private sourceData(src: SignalDef['source']): unknown {
    if (src === 'breaths') return this.breathSeries;
    if (src === 'oximetry') return this.oximetryData;
    return src === 'vitals' ? this.vitalsData : this.signalData;
  }

  private getTimestamps(): string[] {
    return this.selectedSignal ? this.sourceTimestamps(this.selectedSignal.source) : [];
  }

  private getLabels(): string[] {
    return this.selectedSignal ? this.sourceLabels(this.selectedSignal.source) : [];
  }

  private getData(key: string): (number | null)[] {
    if (!this.selectedSignal) return [];
    return (this.sourceData(this.selectedSignal.source) as any)?.[key] || [];
  }

  private updateSliderWindow() {
    if (this.activeRange === 'all') return;
    const labels = this.getLabels();
    const range = this.activeRange as number;
    this.viewStart = this.sliderPos;
    this.viewEnd = Math.min(this.sliderPos + range, labels.length);
    this.sliderStartLabel = labels[this.viewStart] || '';
    this.sliderEndLabel = labels[this.viewEnd - 1] || '';
  }

  fmtStat(v: number): string {
    return v.toFixed(this.statsPlaces);
  }

  /** The night's figures for [sig], and the window's when it is not the whole night. */
  private setStats(sig: SignalDef, window: unknown[] | null) {
    const valid = validFor(sig.key);
    const night = this.getData(sig.key);
    this.statsPlaces = statsDigits(sig.unit);
    this.nightStats = sig.noStats ? null : signalStats(night, valid);
    this.viewStats = this.nightStats && window && window.length < night.length
      ? signalStats(window, valid) : null;
  }

  private renderDetailChart() {
    this.nightStats = null;
    this.viewStats = null;
    if (!this.selectedSignal || !this.detailCanvasRef?.nativeElement) return;
    this.detailChart?.destroy();
    this.detailChart = null;

    const sig = this.selectedSignal;
    if (sig.pressurePlan?.pending) return;   // the panel says when it arrives
    let labels = this.getLabels();
    let mainData = this.getData(sig.key);
    let timestamps = this.getTimestamps();
    let evtAnns: any[] = [];

    // Slice for range
    if (this.activeRange !== 'all') {
      const s = this.viewStart;
      const e = this.viewEnd;
      labels = labels.slice(s, e);
      mainData = mainData.slice(s, e);
      timestamps = timestamps.slice(s, e);
    }
    this.setStats(sig, this.activeRange !== 'all' ? mainData : null);

    // Build datasets
    const sigTitle = this.t.instant(sig.titleKey);
    // SDD-098: a watch's readings are a handful of points a night with nothing
    // between them: each is drawn as a dot, joined across the gaps.
    const spot = sig.source === 'oximetry' && this.watchOnlyOximetry;
    const datasets: ChartDataset<'line'>[] = [makeDataset(sigTitle, mainData, sig.color,
      { fill: sig.fill, spanGaps: spot || !!sig.pressurePlan?.spanGaps,
        ...(spot ? { pointRadius: 3, tension: 0 } : {}) })];

    // Issue #56: the pressure chart's other lines (the mask's, dashed), each
    // with its own legend label. The first line is the main dataset above.
    const plan = sig.pressurePlan;
    const showLegend = !!plan && plan.lines.length > 1;
    if (plan) {
      datasets[0].label = this.t.instant(plan.lines[0].labelKey);
      for (const line of plan.lines.slice(1)) {
        let d = this.getData(line.key);
        if (this.activeRange !== 'all') d = d.slice(this.viewStart, this.viewEnd);
        datasets.push(makeDataset(this.t.instant(line.labelKey), d, line.color,
          line.dashed ? { borderDash: [6, 4], borderWidth: 1.25 } : {}));
      }
    }

    if (sig.hasBand && sig.bandMinKey && sig.bandMaxKey) {
      let minD = this.getData(sig.bandMinKey);
      let maxD = this.getData(sig.bandMaxKey);
      if (this.activeRange !== 'all') {
        minD = minD.slice(this.viewStart, this.viewEnd);
        maxD = maxD.slice(this.viewStart, this.viewEnd);
      }
      datasets.push(...makeFillBand(sigTitle, minD, maxD, sig.color));
    }

    // Event annotations. SDD-001: the machine's SpO2 chart draws the stored
    // desaturations and nothing else; every other chart draws everything but.
    this.detailLegend = [];
    if (sig.showEvents && this.events.length) {
      const shown = this.events.filter(e =>
        sig.desat ? isDesaturation(e) : !isDesaturation(e));
      evtAnns = eventAnnotations(shown, labels, timestamps);
      this.detailLegend = eventLegend(shown);
    }

    // F2: SpO2 desaturation spans + ODI. The machine's SpO2 uses the night's
    // stored desaturations above and their ODI; the ring's SpO2 has none
    // stored, so they are found here at the Settings threshold.
    this.detailOdi = null;
    if (sig.desat && sig.source === 'vitals') {
      this.detailOdi = this.nightOdi;
    } else if (sig.desat && !this.watchOnlyOximetry) {   // SDD-098: not on a watch's spot readings
      const fullData = this.getData(sig.key);
      const sampleSec = inferSampleSec(this.getTimestamps(), 4);
      const opts = { sampleSec, dropPct: this.desatPct };
      // ODI over the whole recording; spans drawn for the visible window.
      const allSpans = detectDesaturations(fullData as (number | null)[], opts);
      this.detailOdi = odiPerHour(allSpans.length, fullData.length, sampleSec);
      const viewSpans = detectDesaturations(mainData as (number | null)[], opts);
      evtAnns = evtAnns.concat(desatAnnotations(viewSpans));
      if (allSpans.length) {
        this.detailLegend = [{ type: 'Desaturation', color: EVENT_COLORS['desaturation'] }];
      }
    }

    // F3: the breath overlay, added and removed as the flow chart is zoomed.
    const baseAnns: Record<string, any> = evtAnns.reduce((acc: any, a: any, i: number) => {
      acc['evt' + i] = a;
      return acc;
    }, {});
    const withBreaths = sig.breaths && this.breathOnsets.length > 0;
    const onZoomed = ({ chart }: { chart: Chart }) => {
      const x = chart.scales['x'];
      // The figures for what is in view: the category indices into this window.
      const lo = Math.max(0, Math.ceil(x.min));
      const hi = Math.min(mainData.length - 1, Math.floor(x.max));
      this.setStats(sig, hi >= lo ? mainData.slice(lo, hi + 1) : []);
      if (!withBreaths) return;
      const anns = { ...baseAnns };
      breathAnnotations(this.breathOnsets, timestamps, x.min, x.max)
        .forEach((a, i) => anns['br' + i] = a);
      (chart.options.plugins as any).annotation.annotations = anns;
      chart.update('none');
    };

    const canvas = this.detailCanvasRef.nativeElement;

    this.detailChart = new Chart(canvas, {
      type: 'line',
      data: { labels, datasets },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: false,
        interaction: { mode: 'index', intersect: false },
        plugins: {
          legend: {
            display: showLegend,
            // A line swatch in each line's colour; the labels name which is which.
            labels: { color: '#ccc', font: { size: 11 }, usePointStyle: true, pointStyle: 'line', pointStyleWidth: 28,
              // The min/max band datasets are not lines anyone reads by name.
              filter: (item) => !!item.text && !/ (min|max)$/.test(item.text) },
          },
          tooltip: {
            backgroundColor: '#1e1e2f',
            titleColor: '#e0e0e0',
            bodyColor: '#ccc',
            borderColor: '#444',
            borderWidth: 1,
            callbacks: {
              title: (items) => {
                const idx = items[0]?.dataIndex;
                if (idx === undefined) return '';
                const ts = timestamps[idx];
                if (!ts) return labels[idx] || '';
                // The ring's samples are stored on the machine's clock too
                // (its Ring clock is applied when they are read in).
                const shift = this.clockShiftS;
                if (shift) return shiftedClock(ts, shift, true);
                const d = new Date(ts.replace(' ', 'T'));
                return d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
              }
            }
          },
          annotation: {
            annotations: baseAnns,
          },
          zoom: {
            // A mouse drag zooms to the part dragged across, as OSCAR's does;
            // Shift and drag pans. The plugin asks for Shift from a mouse
            // only, so a finger still pans and two pinch.
            pan: { enabled: true, mode: 'x', modifierKey: 'shift', onPanComplete: onZoomed },
            zoom: {
              wheel: { enabled: true },
              pinch: { enabled: true },
              drag: {
                enabled: true,
                threshold: 5,   // a click is not a zoom
                backgroundColor: 'rgba(100, 181, 246, 0.15)',
                borderColor: '#64b5f6',
                borderWidth: 1,
              },
              mode: 'x',
              onZoomComplete: onZoomed,
            },
            // SDD-001 F3: the flow chart's minutes zoom no closer than two
            // adjacent ones, the 60 s at which its breaths are drawn.
            limits: withBreaths ? { x: { minRange: 1 } } : undefined,
          },
        },
        scales: {
          x: {
            ticks: {
              color: '#888',
              font: { size: 10 },
              maxRotation: 0,
              autoSkip: true,
              maxTicksLimit: 20,
            },
            grid: { color: '#2a2a3a' },
          },
          y: {
            min: sig.yMin,
            max: sig.yMax,
            ticks: { color: '#888', font: { size: 10 } },
            grid: { color: '#2a2a3a' },
          },
        },
      },
    });
  }

  private renderOverviewCharts() {
    this.overviewCharts.forEach(c => c.destroy());
    this.overviewCharts = [];

    for (const sig of this.availableSignals) {
      const canvas = document.getElementById('ov-' + sig.key) as HTMLCanvasElement;
      if (!canvas) continue;

      const labels = this.sourceLabels(sig.source);
      const data = (this.sourceData(sig.source) as any)?.[sig.key] || [];

      const chart = new Chart(canvas, {
        type: 'line',
        data: {
          labels,
          datasets: [{
            data: data as number[],
            borderColor: sig.color,
            backgroundColor: sig.color + '22',
            borderWidth: 1,
            // SDD-098: a watch's spot readings, as dots joined across the gaps.
            pointRadius: sig.source === 'oximetry' && this.watchOnlyOximetry ? 1.5 : 0,
            tension: 0.3,
            fill: true,
            spanGaps: (sig.source === 'oximetry' && this.watchOnlyOximetry) || !!sig.pressurePlan?.spanGaps,
          }],
        },
        options: {
          responsive: true,
          maintainAspectRatio: false,
          animation: false,
          plugins: { legend: { display: false }, tooltip: { enabled: false } },
          scales: {
            x: { display: false },
            y: { display: false, min: sig.yMin, max: sig.yMax },
          },
        },
      });
      this.overviewCharts.push(chart);
    }
  }

  private renderDoughnut() {
    if (!this.doughnutRef?.nativeElement || !this.session) return;
    const el = this.doughnutRef.nativeElement;

    const labels = ['Obstructive', 'Central', 'Hypopnea', 'RERA'];
    const data = [
      +(this.session.obstructive_apneas || 0),
      +(this.session.central_apneas || 0),
      +(this.session.hypopneas || 0),
      +(this.session.reras || 0),
    ];
    const colors = ['#f87171', '#fb923c', '#fbbf24', '#4ade80'];

    new Chart(el, {
      type: 'doughnut',
      data: {
        labels,
        datasets: [{ data, backgroundColor: colors, borderColor: '#1e1e2f', borderWidth: 2 }],
      },
      options: {
        responsive: true,
        plugins: {
          legend: { position: 'right', labels: { color: '#ccc', font: { size: 11 } } },
        },
      },
    });
  }
}
