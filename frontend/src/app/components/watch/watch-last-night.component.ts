import { Component, Input } from '@angular/core';
import { CommonModule } from '@angular/common';
import { RouterLink } from '@angular/router';
import { TranslatePipe } from '@ngx-translate/core';
import {
  ASLEEP_SCALE, EFFICIENCY_SCALE, SHARE_SCALE, WatchNight, hasWatch, hoursMinutesShort, pct1,
} from '../../utils/watch-night';
import { SleepStagesStripComponent } from './sleep-stages-strip.component';
import { WatchGaugeComponent } from './watch-gauge.component';

/**
 * SDD-098 7.3: the dashboard's "Last night from your watch" row. Three banded
 * gauges (asleep, deep + REM share, efficiency), the watch's SpO2, heart rate
 * and breathing rate as plain figures labelled as spot readings, and the
 * hypnogram under them. Shown only when the watch's newest night has stages
 * or readings; a tap opens that night. No ODI, no desaturation figure.
 */
@Component({
  selector: 'app-watch-last-night',
  standalone: true,
  imports: [CommonModule, RouterLink, TranslatePipe, SleepStagesStripComponent, WatchGaugeComponent],
  template: `
    @if (show) {
      <a class="section" [routerLink]="['/sessions', night!.sleep_day]" data-testid="watch-last-night"
         [attr.aria-label]="'watch.lastNight.open' | translate">
        <div class="section-header">
          <div class="section-title"><i class="fa-regular fa-clock"></i> {{ 'watch.lastNight.title' | translate }}</div>
          <div class="section-subtitle">{{ 'watch.lastNight.subtitle' | translate:{ day: night!.sleep_day, source: source } }}</div>
        </div>
        <div class="body">
          @if (night!.stages?.staged) {
            <div class="gauges">
              <app-watch-gauge [value]="asleepHours" [scale]="asleepScale" [text]="hm(night!.stages!.asleep_min)"
                               [label]="'watch.lastNight.asleep' | translate" />
              <!-- No share when no sleep had its stage said (asleep, no stage only). -->
              @if (night!.stages!.deep_rem_share_pct != null) {
                <app-watch-gauge [value]="night!.stages!.deep_rem_share_pct" [scale]="shareScale"
                                 [text]="pct(night!.stages!.deep_rem_share_pct)"
                                 [label]="'watch.lastNight.share' | translate" />
              }
              <app-watch-gauge [value]="night!.stages!.efficiency_pct" [scale]="efficiencyScale"
                               [text]="pct(night!.stages!.efficiency_pct)"
                               [label]="'watch.lastNight.efficiency' | translate" />
            </div>
          }
          @if (readings) {
            <div class="figures" data-testid="watch-last-night-readings">
              <div class="spot">{{ 'watch.readings.spot' | translate }}</div>
              <dl>
                @if (readings.spo2_avg != null) {
                  <div><dt>{{ 'watch.readings.spo2Avg' | translate }}</dt><dd>{{ readings.spo2_avg.toFixed(1) }}%</dd></div>
                  <div><dt>{{ 'watch.readings.spo2Min' | translate }}</dt><dd>{{ readings.spo2_min }}%</dd></div>
                }
                @if (readings.hr_avg != null) {
                  <div><dt>{{ 'watch.readings.hrAvg' | translate }}</dt><dd>{{ readings.hr_avg.toFixed(0) }} {{ 'watch.readings.bpm' | translate }}</dd></div>
                }
                @if (readings.resp_avg != null) {
                  <div><dt>{{ 'watch.readings.respAvg' | translate }}</dt><dd>{{ readings.resp_avg.toFixed(1) }} {{ 'watch.readings.perMin' | translate }}</dd></div>
                }
              </dl>
            </div>
          }
        </div>
        @if (night!.stages) {
          <div class="hyp"><app-sleep-stages-strip [stages]="night!.stages" [bare]="true" /></div>
        }
      </a>
    }
  `,
  styles: [`
    .section {
      display: block; margin-bottom: 1.5rem; padding: 1rem; border-radius: 12px;
      background: #1e1e2f; border: 1px solid #333; color: inherit; text-decoration: none;
    }
    .section:hover { border-color: #4a4d6a; }
    .section-header { margin-bottom: 0.75rem; }
    .section-title { color: #e0e0e0; font-size: 1rem; font-weight: 600; }
    .section-subtitle { color: #888; font-size: 0.8rem; overflow-wrap: anywhere; }
    .body { display: flex; flex-wrap: wrap; gap: 1rem 2rem; align-items: center; }
    .gauges { display: flex; flex-wrap: wrap; gap: 0.75rem 1.5rem; }
    .figures { min-width: 200px; }
    .spot { color: #888; font-size: 0.75rem; margin-bottom: 0.4rem; }
    dl { margin: 0; display: grid; grid-template-columns: minmax(0, max-content) max-content; gap: 4px 16px; font-size: 0.9rem; }
    dl > div { display: contents; }
    dt { color: #888; }
    dd { margin: 0; color: #cfd2e6; font-weight: 600; white-space: nowrap; font-variant-numeric: tabular-nums; }
    .hyp { margin-top: 1rem; }
    @media (max-width: 768px) { .gauges { justify-content: space-around; width: 100%; } }
  `],
})
export class WatchLastNightComponent {
  /** GET /api/watch/latest's "night"; null while none. */
  @Input() night: WatchNight | null = null;

  readonly asleepScale = ASLEEP_SCALE;
  readonly efficiencyScale = EFFICIENCY_SCALE;
  readonly shareScale = SHARE_SCALE;
  readonly hm = hoursMinutesShort;
  readonly pct = pct1;

  get show(): boolean { return hasWatch(this.night); }

  /** The watch's readings, unless the night has an oximeter recording. */
  get readings() {
    const r = this.night?.readings;
    return r && !r.superseded ? r : null;
  }

  get source(): string { return this.night?.stages?.source ?? this.night?.readings?.source ?? ''; }

  get asleepHours(): number | null {
    const m = this.night?.stages?.asleep_min;
    return m == null ? null : m / 60;
  }
}
