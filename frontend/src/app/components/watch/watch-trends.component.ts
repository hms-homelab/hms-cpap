import { Component, Input, OnChanges } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import {
  READING_FIGURES, ReadingFigure, STAGE_COLORS, TREND_FIGURES, TrendFigure, WatchNight, hoursMinutes,
  meanOf, readingSeries, trendSeries,
} from '../../utils/watch-night';

interface Bar { day: string; x: number; w: number; y: number; h: number; text: string; }

/**
 * SDD-098 7.3: the watch's nights, night by night. Two charts, one thing per
 * chart, the figure picked with chips: the stage trend (deep, core, REM,
 * awake in minutes; efficiency and the deep and REM share in percent) and the
 * watch's readings (nightly SpO2, heart rate and breathing rate averages).
 * Nights with nothing for the picked figure are left out. Each chart shows
 * nothing at all when no night has it.
 */
@Component({
  selector: 'app-watch-trends',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    @if (stageBars.length) {
      <section class="trend" data-testid="watch-stage-trend">
        <div class="head">
          <h3>{{ 'watch.trends.stagesTitle' | translate }}</h3>
          <span class="mean">{{ 'watch.trends.mean' | translate:{ value: stageMean } }} · {{ 'watch.trends.nights' | translate:{ n: stageBars.length } }}</span>
        </div>
        <div class="chips">
          @for (f of stageFigures; track f) {
            <button type="button" class="chip" [class.on]="f === stageFigure" (click)="pickStage(f)">{{ ('watch.trends.figure.' + f) | translate }}</button>
          }
        </div>
        <svg class="plot" viewBox="0 0 1000 160" preserveAspectRatio="none" role="img"
             [attr.aria-label]="('watch.trends.figure.' + stageFigure) | translate">
          @for (b of stageBars; track b.day) {
            <rect [attr.x]="b.x" [attr.y]="b.y" [attr.width]="b.w" [attr.height]="b.h" [attr.fill]="stageColor" rx="2">
              <title>{{ b.day }}: {{ b.text }}</title>
            </rect>
          }
        </svg>
        <div class="axis"><span>{{ stageBars[0].day }}</span><span>{{ stageBars[stageBars.length - 1].day }}</span></div>
      </section>
    }
    @if (readingBars.length) {
      <section class="trend" data-testid="watch-reading-trend">
        <div class="head">
          <h3>{{ 'watch.trends.readingsTitle' | translate }}</h3>
          <span class="mean">{{ 'watch.trends.mean' | translate:{ value: readingMean } }} · {{ 'watch.trends.nights' | translate:{ n: readingBars.length } }}</span>
        </div>
        <div class="chips">
          @for (f of readingFigures; track f) {
            <button type="button" class="chip" [class.on]="f === readingFigure" (click)="pickReading(f)">{{ ('watch.trends.reading.' + f) | translate }}</button>
          }
        </div>
        <svg class="plot" viewBox="0 0 1000 160" preserveAspectRatio="none" role="img"
             [attr.aria-label]="('watch.trends.reading.' + readingFigure) | translate">
          @for (b of readingBars; track b.day) {
            <rect [attr.x]="b.x" [attr.y]="b.y" [attr.width]="b.w" [attr.height]="b.h" fill="#8B8CFF" rx="2">
              <title>{{ b.day }}: {{ b.text }}</title>
            </rect>
          }
        </svg>
        <div class="axis"><span>{{ readingBars[0].day }}</span><span>{{ readingBars[readingBars.length - 1].day }}</span></div>
        <p class="note">{{ 'watch.readings.spot' | translate }}</p>
      </section>
    }
  `,
  styles: [`
    .trend { margin-bottom: 1.5rem; padding: 1rem; border-radius: 12px; background: #1e1e2f; border: 1px solid #333; }
    .head { display: flex; flex-wrap: wrap; align-items: baseline; justify-content: space-between; gap: 4px 16px; }
    h3 { margin: 0; font-size: 1rem; color: #e0e0e0; }
    .mean { font-size: 0.8rem; color: #888; }
    .chips { display: flex; flex-wrap: wrap; gap: 6px; margin: 10px 0; }
    .chip {
      background: #26283d; border: 1px solid #3a3d58; color: #aaa; border-radius: 999px;
      padding: 3px 12px; font-size: 0.8rem; cursor: pointer;
    }
    .chip.on { background: #3b3e8f; border-color: #8B8CFF; color: #fff; }
    .plot { width: 100%; height: 160px; display: block; }
    .axis { display: flex; justify-content: space-between; font-size: 0.75rem; color: #888; margin-top: 4px; }
    .note { margin: 8px 0 0; font-size: 0.75rem; color: #777; }
  `],
})
export class WatchTrendsComponent implements OnChanges {
  /** GET /api/watch/trend's "nights", oldest first. */
  @Input() nights: WatchNight[] | null = null;

  readonly stageFigures = TREND_FIGURES;
  readonly readingFigures = READING_FIGURES;
  stageFigure: TrendFigure = 'deep';
  readingFigure: ReadingFigure = 'spo2';
  stageBars: Bar[] = [];
  readingBars: Bar[] = [];
  stageMean = '';
  readingMean = '';

  get stageColor(): string {
    const f = this.stageFigure;
    return f === 'efficiency' || f === 'share' ? '#8B8CFF' : STAGE_COLORS[f];
  }

  ngOnChanges(): void { this.layout(); }

  pickStage(f: TrendFigure): void { this.stageFigure = f; this.layout(); }
  pickReading(f: ReadingFigure): void { this.readingFigure = f; this.layout(); }

  private layout(): void {
    const percent = this.stageFigure === 'efficiency' || this.stageFigure === 'share';
    const stageText = (v: number) => percent ? `${v.toFixed(1)}%` : hoursMinutes(v);
    const stage = trendSeries(this.nights, this.stageFigure);
    this.stageBars = bars(stage, percent ? 0 : 0, stageText);
    const sm = meanOf(stage);
    this.stageMean = sm == null ? '-' : stageText(sm);

    const unit = this.readingFigure === 'spo2' ? '%' : this.readingFigure === 'hr' ? ' bpm' : ' /min';
    const readingText = (v: number) => `${v.toFixed(1)}${unit}`;
    const reading = readingSeries(this.nights, this.readingFigure);
    // SpO2 sits in a narrow band near the top: start its axis at 85.
    this.readingBars = bars(reading, this.readingFigure === 'spo2' ? 85 : 0, readingText);
    const rm = meanOf(reading);
    this.readingMean = rm == null ? '-' : readingText(rm);
  }
}

/** One bar per night that states the figure, on a 1000 x 160 box. */
function bars(series: { day: string; value: number | null }[], floor: number,
              text: (v: number) => string): Bar[] {
  const pts = series.filter((p): p is { day: string; value: number } => p.value != null);
  if (!pts.length) return [];
  const top = Math.max(...pts.map(p => p.value), floor + 1);
  const slot = 1000 / pts.length;
  const w = Math.max(2, Math.min(40, slot * 0.7));
  return pts.map((p, i) => {
    const h = Math.max(2, ((Math.max(p.value, floor) - floor) / (top - floor)) * 150);
    return { day: p.day, x: i * slot + (slot - w) / 2, w, y: 160 - h, h, text: text(p.value) };
  });
}
