import { Component, Input, OnChanges } from '@angular/core';
import { CommonModule } from '@angular/common';
import { BAND_COLORS, Band, GaugeScale, bandOf, gaugeFraction } from '../../utils/watch-night';

/**
 * SDD-098 7.3: one banded gauge of the dashboard's watch row. A 240 degree
 * arc; its three bands (low, middle, high) are drawn faintly on the track and
 * a tick marks the value, coloured by the band it is in. A value past the
 * scale pins at the end and the number still prints the truth; a missing
 * value draws the empty track and "--".
 */
@Component({
  selector: 'app-watch-gauge',
  standalone: true,
  imports: [CommonModule],
  template: `
    <div class="gauge" role="img" [attr.aria-label]="label + ': ' + (has ? text : '--')">
      <svg viewBox="0 0 120 120" aria-hidden="true" focusable="false">
        <path [attr.d]="track" class="track"></path>
        @for (z of zones; track $index) {
          <path [attr.d]="z.d" class="zone" [attr.stroke]="z.color"></path>
        }
        @if (has) {
          <g [attr.transform]="'rotate(' + markerDeg + ' 60 60)'">
            <rect x="51" y="10.5" width="18" height="5" class="marker" [attr.fill]="color"></rect>
          </g>
        }
      </svg>
      <div class="center">
        <div class="value" [style.color]="has ? color : '#888'">{{ has ? text : '--' }}</div>
        @if (unit) { <div class="unit">{{ unit }}</div> }
      </div>
    </div>
    <div class="label">{{ label }}</div>
  `,
  styles: [`
    :host { display: flex; flex-direction: column; align-items: center; gap: 4px; }
    .gauge { position: relative; width: 128px; height: 128px; }
    svg { width: 100%; height: 100%; display: block; overflow: visible; }
    path { fill: none; stroke-linecap: butt; stroke-width: 12; }
    .track { stroke: #2A2D45; }
    .zone { opacity: .32; }
    .marker { stroke: #0F1120; stroke-width: 1.5; }
    .center {
      position: absolute; inset: 0; display: flex; flex-direction: column;
      align-items: center; justify-content: center; pointer-events: none; padding-top: 6%;
    }
    .value { font-size: 1.35rem; font-weight: 700; line-height: 1; font-variant-numeric: tabular-nums; white-space: nowrap; }
    .unit { margin-top: 4px; font-size: 0.7rem; color: #888; }
    .label { font-size: 0.8rem; color: #aaa; text-align: center; }
  `],
})
export class WatchGaugeComponent implements OnChanges {
  @Input() value: number | null | undefined = null;
  @Input() scale: GaugeScale = { min: 0, max: 1, lowBelow: 0, highFrom: 1 };
  /** The figure as the page prints it ("7h 14m", "96.4%"). */
  @Input() text = '';
  @Input() unit = '';
  @Input() label = '';

  // The arc: 240 degrees, from 7 o'clock round the top to 5 o'clock.
  private static readonly START = -120;
  private static readonly SWEEP = 240;
  private static readonly R = 47;

  has = false;
  color = '#888';
  markerDeg = 0;
  track = '';
  zones: { d: string; color: string }[] = [];

  ngOnChanges(): void {
    const v = this.value;
    this.has = v != null && Number.isFinite(v);
    this.track = this.arc(0, 1);
    const s = this.scale;
    const lowEnd = gaugeFraction(s.lowBelow, s);
    const highStart = gaugeFraction(s.highFrom, s);
    const bands: [number, number, Band][] = [[0, lowEnd, 'low'], [lowEnd, highStart, 'middle'], [highStart, 1, 'high']];
    this.zones = bands.filter(b => b[1] > b[0]).map(b => ({ d: this.arc(b[0], b[1]), color: BAND_COLORS[b[2]] }));
    if (this.has) {
      this.color = BAND_COLORS[bandOf(v as number, s)];
      this.markerDeg = WatchGaugeComponent.START + WatchGaugeComponent.SWEEP * gaugeFraction(v as number, s);
    }
  }

  /** The arc from fraction a to fraction b of the sweep. */
  private arc(a: number, b: number): string {
    const p = (f: number) => {
      const deg = WatchGaugeComponent.START + WatchGaugeComponent.SWEEP * f;
      const rad = (deg - 90) * Math.PI / 180;
      return { x: 60 + WatchGaugeComponent.R * Math.cos(rad), y: 60 + WatchGaugeComponent.R * Math.sin(rad) };
    };
    const from = p(a), to = p(b);
    const large = (b - a) * WatchGaugeComponent.SWEEP > 180 ? 1 : 0;
    const n = (x: number) => Math.round(x * 100) / 100;
    return `M${n(from.x)} ${n(from.y)} A${WatchGaugeComponent.R} ${WatchGaugeComponent.R} 0 ${large} 1 ${n(to.x)} ${n(to.y)}`;
  }
}
