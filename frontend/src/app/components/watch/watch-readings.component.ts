import { Component, Input, OnChanges } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { WatchReadings, wallClock, wallMs } from '../../utils/watch-night';

/**
 * SDD-098 7.3: the watch's readings on the night's page. Muted figures (SpO2
 * average and lowest, heart rate average and range, breathing rate average
 * and range) with the line that says what they are, and the breathing rate
 * as its own small line chart. No ODI, no desaturation count, no time below
 * a level: a watch reads SpO2 a handful of times a night. Shown only when the
 * night has no oximeter recording; then that is what the page shows.
 */
@Component({
  selector: 'app-watch-readings',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    @if (readings && !readings.superseded) {
      <section class="readings" data-testid="watch-readings">
        <h3>{{ 'watch.readings.title' | translate }}</h3>
        <p class="note" data-testid="watch-readings-note">{{ 'watch.readings.note' | translate }} {{ readings.source }}</p>
        <div class="figs">
          @if (readings.spo2_avg != null) {
            <div class="fig">
              <div class="k">{{ 'watch.readings.spo2Avg' | translate }}</div>
              <div class="v">{{ readings.spo2_avg.toFixed(1) }}%</div>
              <div class="s">{{ 'watch.readings.spo2Min' | translate }}: {{ readings.spo2_min }}% · {{ 'watch.readings.count' | translate:{ n: readings.spo2_count } }}</div>
            </div>
          }
          @if (readings.hr_avg != null) {
            <div class="fig">
              <div class="k">{{ 'watch.readings.hrAvg' | translate }}</div>
              <div class="v">{{ readings.hr_avg.toFixed(0) }} {{ 'watch.readings.bpm' | translate }}</div>
              <div class="s">{{ 'watch.readings.hrRange' | translate }}: {{ readings.hr_min }} - {{ readings.hr_max }}</div>
            </div>
          }
          @if (readings.resp_avg != null) {
            <div class="fig">
              <div class="k">{{ 'watch.readings.respAvg' | translate }}</div>
              <div class="v">{{ readings.resp_avg.toFixed(1) }} {{ 'watch.readings.perMin' | translate }}</div>
              <div class="s">{{ 'watch.readings.respRange' | translate }}: {{ readings.resp_min }} - {{ readings.resp_max }}</div>
            </div>
          }
        </div>
        @if (path) {
          <div class="chart" data-testid="watch-resp-chart">
            <div class="chart-title">{{ 'watch.readings.resp' | translate }} ({{ 'watch.readings.perMin' | translate }})</div>
            <div class="plot-row">
              <div class="scale"><span>{{ hi }}</span><span>{{ lo }}</span></div>
              <svg class="plot" viewBox="0 0 1000 100" preserveAspectRatio="none" role="img"
                   [attr.aria-label]="'watch.readings.resp' | translate">
                <path [attr.d]="path" class="line" />
              </svg>
            </div>
            <div class="axis"><span>{{ startClock }}</span><span>{{ endClock }}</span></div>
          </div>
        }
      </section>
    }
  `,
  styles: [`
    .readings { margin: 16px 0; padding: 16px; border-radius: 12px; background: #1e1e2f; border: 1px solid #333; }
    h3 { margin: 0 0 4px; font-size: 1rem; color: #e0e0e0; }
    .note { margin: 0 0 12px; font-size: 0.8rem; color: #888; overflow-wrap: anywhere; }
    .figs { display: flex; flex-wrap: wrap; gap: 12px 32px; }
    .fig { min-width: 150px; }
    .k { color: #888; font-size: 0.8rem; }
    /* Muted on purpose: these are spot readings beside the night, not the night's oximetry. */
    .v { color: #b9bccd; font-size: 1.2rem; font-weight: 600; font-variant-numeric: tabular-nums; }
    .s { color: #777; font-size: 0.75rem; font-variant-numeric: tabular-nums; }
    .chart { margin-top: 16px; }
    .chart-title { color: #aaa; font-size: 0.8rem; margin-bottom: 4px; }
    .plot-row { display: grid; grid-template-columns: max-content minmax(0, 1fr); gap: 8px; }
    .scale { display: flex; flex-direction: column; justify-content: space-between; font-size: 0.7rem; color: #777; font-variant-numeric: tabular-nums; }
    .plot { width: 100%; height: 100px; display: block; background: rgba(148,163,184,0.06); border-radius: 6px; }
    .line { fill: none; stroke: #94a3b8; stroke-width: 2; vector-effect: non-scaling-stroke; stroke-linejoin: round; }
    .axis { display: flex; justify-content: space-between; font-size: 0.75rem; color: #888; margin-top: 4px; padding-left: 28px; }
  `],
})
export class WatchReadingsComponent implements OnChanges {
  /** GET /api/watch/night/{date}'s "readings"; null while none. */
  @Input() readings: WatchReadings | null = null;

  path = '';
  lo = '';
  hi = '';
  startClock = '';
  endClock = '';

  ngOnChanges(): void {
    this.path = '';
    const pts = (this.readings?.resp ?? [])
      .map(p => ({ t: wallMs(p[0]), v: Number(p[1]) }))
      .filter(p => Number.isFinite(p.t) && Number.isFinite(p.v));
    if (pts.length < 2) return;
    const t0 = pts[0].t, t1 = pts[pts.length - 1].t;
    const lo = Math.floor(Math.min(...pts.map(p => p.v)) - 1);
    const hi = Math.ceil(Math.max(...pts.map(p => p.v)) + 1);
    const x = (t: number) => Math.round(((t - t0) / Math.max(1, t1 - t0)) * 10000) / 10;
    const y = (v: number) => Math.round((1 - (v - lo) / Math.max(1, hi - lo)) * 1000) / 10;
    this.path = pts.map((p, i) => `${i ? 'L' : 'M'}${x(p.t)} ${y(p.v)}`).join(' ');
    this.lo = String(lo);
    this.hi = String(hi);
    this.startClock = wallClock(this.readings!.resp![0][0]);
    this.endClock = wallClock(this.readings!.resp![pts.length - 1][0]);
  }
}
