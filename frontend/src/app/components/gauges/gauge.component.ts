import {
  AfterViewInit, Component, ElementRef, Input, NgZone, OnChanges, OnDestroy, ViewChild,
} from '@angular/core';
import { CommonModule } from '@angular/common';
import Chart from 'chart.js/auto';
import { figureTop } from './gauge-text';

/** One stretch of a gauge's scale, drawn faintly along the track. */
export interface GaugeZone { from: number; to: number; color: string; }

/** The CpapDash app's tones and event colours (cpapdash-app CPAPdashTheme). */
export const TONE = { good: '#4ADE80', watch: '#FBBF24', high: '#F87171', neutral: '#94A3B8' };
export const EVENT_COLOR = {
  obstructive: '#F87171', central: '#C084FC', hypopnea: '#FBBF24',
  unclassified: '#F472B6', rera: '#5BD6C4',
};

/** Lower is better: green to a, amber to b, red to max (the app's _lowerIsBetter). */
export function lowerIsBetter(a: number, b: number, max: number): GaugeZone[] {
  return [
    { from: 0, to: a, color: TONE.good },
    { from: a, to: b, color: TONE.watch },
    { from: b, to: max, color: TONE.high },
  ];
}

/** The zone a value falls in; past the last zone, the last one. */
export function zoneColor(zones: GaugeZone[], v: number, fallback = TONE.neutral): string {
  if (!zones.length) return fallback;
  return (zones.find(z => v >= z.from && v < z.to) ?? zones[zones.length - 1]).color;
}

export function tint(hex: string, alpha: number): string {
  const h = hex.replace('#', '');
  return `rgba(${parseInt(h.slice(0, 2), 16)},${parseInt(h.slice(2, 4), 16)},${parseInt(h.slice(4, 6), 16)},${alpha})`;
}

/** A tick across the band at the value: the app's marker on the AHI and leak arcs. */
const tickPlugin = {
  id: 'gaugeTick',
  afterDatasetsDraw(chart: any, _args: unknown, o: { at?: number | null; color?: string; card?: string }) {
    if (o?.at === null || o?.at === undefined) return;
    const arc = chart.getDatasetMeta(0)?.data?.[0];
    if (!arc) return;
    const { x, y, innerRadius, outerRadius } = arc.getProps(['x', 'y', 'innerRadius', 'outerRadius'], true);
    const start = (chart.options.rotation * Math.PI) / 180 - Math.PI / 2;
    const a = start + ((chart.options.circumference * Math.PI) / 180) * Math.min(1, Math.max(0, o.at));
    const p = (r: number): [number, number] => [x + Math.cos(a) * r, y + Math.sin(a) * r];
    const ctx = chart.ctx;
    ctx.save();
    ctx.lineCap = 'butt';
    for (const [w, c] of [[7, o.card ?? '#1e1e2f'], [4, o.color ?? '#e0e0e0']] as [number, string][]) {
      ctx.strokeStyle = c;
      ctx.lineWidth = w;
      ctx.beginPath();
      ctx.moveTo(...p(innerRadius - 3));
      ctx.lineTo(...p(outerRadius + 3));
      ctx.stroke();
    }
    ctx.restore();
  },
};

/**
 * A gauge drawn with Chart.js (a doughnut), on the CpapDash app's shapes:
 * a 240° arc open at the bottom, or a full ring from 12 o'clock. Square
 * ends, no grey track: zones are drawn faintly along the band, or, with
 * none, a faint tint of the gauge's own colour. "marker" puts a tick at the
 * value (AHI, leak); "fill" fills to it (usage, the index, sub-indices).
 * The figure sits in the middle in the value's colour.
 */
@Component({
  selector: 'app-gauge',
  standalone: true,
  imports: [CommonModule],
  template: `
    <div class="g" [style.width.px]="size">
      <div class="box" [style.width.px]="size" [style.height.px]="arc ? size * 0.84 : size">
        <canvas #cv [width]="size" [height]="size"></canvas>
        <div class="val" [class.alone]="!unit" [style.color]="shownColor"
             [style.font-size.px]="size * (arc ? 0.21 : textScale)" [style.top.px]="textTop">
          {{ text }}<span class="unit" *ngIf="unit">{{ unit }}</span>
        </div>
      </div>
      <div class="lab" *ngIf="label">{{ label }}</div>
    </div>
  `,
  styles: [`
    :host { display: inline-block; }
    .g { display: flex; flex-direction: column; align-items: center; }
    .box { position: relative; }
    canvas { display: block; }
    .val { position: absolute; left: 0; right: 0; text-align: center; font-weight: 700; line-height: 1.05;
           font-variant-numeric: tabular-nums; }
    /* Centred on the digits, not on their line: a font's own space above and
       below them is uneven. A browser without text-box centres the line. */
    .val.alone { transform: translateY(-50%); text-box: trim-both cap alphabetic; }
    .unit { display: block; color: #888; font-size: 0.68rem; font-weight: 500; }
    .lab { color: #aaa; font-size: 0.72rem; text-transform: uppercase; letter-spacing: 0.05em; margin-top: 2px;
           text-align: center; white-space: nowrap; }
  `],
})
export class GaugeComponent implements AfterViewInit, OnChanges, OnDestroy {
  /** null: nothing measured; the track and the text only. */
  @Input() value: number | null = null;
  @Input() max = 100;
  @Input() zones: GaugeZone[] = [];
  @Input() mode: 'marker' | 'fill' = 'fill';
  @Input() arc = false;
  /** The value's colour; by default its zone's. */
  @Input() color: string | null = null;
  @Input() text = '';
  @Input() unit = '';
  @Input() label = '';
  @Input() size = 96;
  @Input() stroke = 9;
  /** The figure's size, as a share of a ring's size. */
  @Input() textScale = 0.2;

  @ViewChild('cv') cv?: ElementRef<HTMLCanvasElement>;
  private chart: Chart | null = null;
  /** What the chart was last drawn from: a change check that changes nothing redraws nothing. */
  private drawn = '';

  constructor(private zone: NgZone) {}

  get shownColor(): string {
    if (this.color) return this.color;
    return this.value === null ? TONE.neutral : zoneColor(this.zones, this.value);
  }

  get textTop(): number { return figureTop(this.size, !!this.unit); }

  ngAfterViewInit(): void { this.draw(); }
  ngOnChanges(): void { if (this.cv) this.draw(); }
  ngOnDestroy(): void { this.chart?.destroy(); }

  private draw(): void {
    if (!this.cv) return;
    const sig = JSON.stringify([this.value, this.max, this.zones, this.mode, this.arc, this.color, this.size, this.stroke]);
    if (sig === this.drawn && this.chart) return;
    this.drawn = sig;
    // Outside Angular: the chart's animation frames are not change checks.
    this.zone.runOutsideAngular(() => this.render());
  }

  private render(): void {
    if (!this.cv) return;
    this.chart?.destroy();
    const max = this.max > 0 ? this.max : 1;
    const v = this.value === null ? null : Math.min(max, Math.max(0, this.value));
    const color = this.shownColor;
    const data: number[] = [];
    const colors: string[] = [];
    const faint = (from: number) => {
      if (this.zones.length) {
        for (const z of this.zones) {
          const lo = Math.max(z.from, from), hi = Math.min(z.to, max);
          if (hi > lo) { data.push(hi - lo); colors.push(tint(z.color, 0.3)); }
        }
      } else if (max > from) {
        data.push(max - from); colors.push(tint(color, 0.18));
      }
    };
    if (this.mode === 'fill' && v !== null && v > 0) {
      data.push(v); colors.push(color);
      faint(v);
    } else {
      faint(0);
    }
    this.chart = new Chart(this.cv.nativeElement, {
      type: 'doughnut',
      data: { datasets: [{ data, backgroundColor: colors, borderWidth: 0 }] },
      plugins: [tickPlugin as any],
      options: {
        responsive: false,
        rotation: this.arc ? -120 : 0,
        circumference: this.arc ? 240 : 360,
        cutout: `${((this.size / 2 - this.stroke) / (this.size / 2)) * 100}%`,
        events: [],
        animation: { duration: 800 },
        plugins: {
          legend: { display: false },
          tooltip: { enabled: false },
          gaugeTick: { at: this.mode === 'marker' && v !== null ? v / max : null, color },
        } as any,
      },
    });
  }
}
