import {
  AfterViewInit, Component, ElementRef, Input, NgZone, OnChanges, OnDestroy, ViewChild,
} from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import Chart from 'chart.js/auto';
import { EVENT_COLOR, TONE, tint } from '../gauges/gauge.component';
import { ApneaTypeTime, apneaShort } from '../dashboard/apnea-time';

/** One event type's count on the night. */
export interface NightEventCount { label: string; count: number; color: string; hollow: boolean; }

/**
 * The night page's Events gauge (Albin, 2026-12-11): a doughnut split by
 * type in the event colours with the total in the middle, each type's count
 * beside it, and the night's time in apnea under them (the dashboard's
 * split, ticket 191). RERAs are a paler slice and a hollow dot: they are not
 * in the AHI. A machine that does not type its events gets the total alone,
 * in grey, and no split is claimed.
 */
@Component({
  selector: 'app-night-events-card',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="ne">
      <div class="box">
        <canvas #cv width="130" height="130"></canvas>
        <div class="mid"><b>{{ total }}</b><span>{{ 'sessionDetail.gauges.events' | translate }}</span></div>
      </div>
      <div class="side">
        <div class="legend" *ngIf="classified">
          <div class="li" *ngFor="let c of shown">
            <i [style.background]="c.hollow ? 'transparent' : c.color" [style.border-color]="c.color"></i>
            {{ c.label | translate }}<b [style.color]="c.count ? c.color : '#8792ab'">{{ c.count }}</b>
          </div>
        </div>
        <div class="unclassified" *ngIf="!classified">{{ 'sessionDetail.notClassified' | translate }}</div>
        <div class="apnea" *ngIf="apneaTotal > 0">
          <div class="apnea-head"><span>{{ 'dashboard.events.apneaTimeTitle' | translate }}</span><b>{{ short(apneaTotal) }}</b></div>
          <div class="track"><span class="seg" *ngFor="let s of apnea" [style.width.%]="s.seconds / apneaTotal * 100" [style.background]="s.color"></span></div>
          <div class="share">
            <span *ngIf="sharePct !== null">{{ 'dashboard.events.apneaTimeOfNight' | translate:{ p: sharePct } }}</span>
            <span *ngFor="let s of apnea"> &middot; {{ s.label | translate }} {{ short(s.seconds) }}</span>
          </div>
        </div>
      </div>
    </div>
  `,
  styles: [`
    :host { display: block; }
    .ne { display: flex; align-items: center; gap: 1.2rem; background: #1e1e2f; border: 1px solid #333;
          border-radius: 10px; padding: 0.9rem 1rem; height: 100%; box-sizing: border-box; }
    .box { position: relative; width: 130px; height: 130px; flex-shrink: 0; }
    canvas { display: block; }
    .mid { position: absolute; inset: 0; display: flex; flex-direction: column; align-items: center; justify-content: center; }
    .mid b { font-size: 1.6rem; color: #e0e0e0; line-height: 1.05; font-variant-numeric: tabular-nums; }
    .mid span { color: #888; font-size: 0.68rem; }
    .side { flex: 1; min-width: 0; }
    .legend { display: grid; grid-template-columns: repeat(auto-fill, minmax(130px, 1fr)); gap: 6px 14px; }
    .li { display: flex; align-items: center; gap: 7px; font-size: 0.85rem; color: #ccc; }
    .li i { width: 10px; height: 10px; border-radius: 50%; flex-shrink: 0; box-sizing: border-box; border: 2px solid; }
    .li b { margin-left: auto; font-variant-numeric: tabular-nums; }
    .unclassified { color: #888; font-size: 0.8rem; line-height: 1.45; }
    .apnea { margin-top: 12px; padding-top: 10px; border-top: 1px solid #2a2a3c; }
    .apnea-head { display: flex; justify-content: space-between; color: #888; font-size: 0.78rem; margin-bottom: 5px; }
    .apnea-head b { color: #e0e0e0; }
    .track { display: flex; height: 10px; border-radius: 5px; overflow: hidden; background: rgba(148,163,184,0.16); }
    .seg { height: 100%; min-width: 2px; }
    .share { color: #888; font-size: 0.74rem; margin-top: 4px; }
    @media (max-width: 600px) { .ne { flex-direction: column; align-items: stretch; } .box { align-self: center; } }
  `],
})
export class NightEventsCardComponent implements AfterViewInit, OnChanges, OnDestroy {
  @Input() counts: NightEventCount[] = [];
  /** False: the machine counts events without typing them. */
  @Input() classified = true;
  /** The night's count when it is not typed. */
  @Input() untypedTotal = 0;
  /** The night's time in apnea by type (apneaTimeByType). */
  @Input() apnea: ApneaTypeTime[] = [];
  /** The night's therapy hours, for the share. */
  @Input() hours = 0;

  @ViewChild('cv') cv?: ElementRef<HTMLCanvasElement>;
  private chart: Chart | null = null;
  private drawn = '';

  constructor(private zone: NgZone) {}

  get shown(): NightEventCount[] { return this.counts.filter(c => c.count > 0 || !c.label.endsWith('unclassified')); }
  get total(): number { return this.classified ? this.counts.reduce((a, c) => a + c.count, 0) : this.untypedTotal; }
  get apneaTotal(): number { return this.apnea.reduce((a, s) => a + s.seconds, 0); }
  get sharePct(): string | null {
    return this.hours > 0 && this.apneaTotal > 0 ? Math.min(100, this.apneaTotal / (this.hours * 3600) * 100).toFixed(1) : null;
  }
  short(sec: number): string { return apneaShort(sec); }

  ngAfterViewInit(): void { this.draw(); }
  ngOnChanges(): void { if (this.cv) this.draw(); }
  ngOnDestroy(): void { this.chart?.destroy(); }

  private draw(): void {
    const sig = JSON.stringify([this.counts, this.classified, this.untypedTotal]);
    if (!this.cv || (sig === this.drawn && this.chart)) return;
    this.drawn = sig;
    const parts = this.classified ? this.counts.filter(c => c.count > 0) : [];
    const data = parts.length ? parts.map(c => c.count) : [1];
    const colors = parts.length
      ? parts.map(c => c.hollow ? tint(c.color, 0.45) : c.color)
      : [this.total > 0 ? TONE.neutral : tint(TONE.good, 0.3)];
    this.zone.runOutsideAngular(() => {
      this.chart?.destroy();
      this.chart = new Chart(this.cv!.nativeElement, {
        type: 'doughnut',
        data: { datasets: [{ data, backgroundColor: colors, borderWidth: parts.length > 1 ? 2 : 0, borderColor: '#1e1e2f' }] },
        options: {
          responsive: false, cutout: '78%', events: [], animation: { duration: 800 },
          plugins: { legend: { display: false }, tooltip: { enabled: false } },
        },
      });
    });
  }
}

/** The night's counts by type, in the order and colours the gauge draws them. */
export function nightEventCounts(s: {
  obstructive_apneas?: string | number | null; central_apneas?: string | number | null;
  hypopneas?: string | number | null; unclassified_apneas?: string | number | null; reras?: string | number | null;
} | null | undefined): NightEventCount[] {
  const n = (v: string | number | null | undefined) => parseInt(String(v ?? 0), 10) || 0;
  return [
    { label: 'dashboard.events.obstructive', count: n(s?.obstructive_apneas), color: EVENT_COLOR.obstructive, hollow: false },
    { label: 'dashboard.events.central', count: n(s?.central_apneas), color: EVENT_COLOR.central, hollow: false },
    { label: 'dashboard.events.hypopneas', count: n(s?.hypopneas), color: EVENT_COLOR.hypopnea, hollow: false },
    { label: 'dashboard.events.unclassified', count: n(s?.unclassified_apneas), color: EVENT_COLOR.unclassified, hollow: false },
    { label: 'dashboard.events.reras', count: n(s?.reras), color: EVENT_COLOR.rera, hollow: true },
  ];
}
