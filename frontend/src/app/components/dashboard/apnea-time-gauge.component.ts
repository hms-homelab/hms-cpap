import { Component, Input } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { ApneaTypeTime, apneaShort } from './apnea-time';

/**
 * CpapDash ticket 191 (Albin, 2026-12-01): the night's time in apnea as a
 * gauge. The whole gauge is the minutes spent in apnea; its segments are the
 * minutes of each type, each in its event colour, so they read as a split and
 * never as a verdict. The share of the night is a plain number under it.
 */
@Component({
  selector: 'app-apnea-time-gauge',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="atg" *ngIf="total > 0" data-testid="time-in-apnea">
      <div class="atg-head">
        <span>{{ 'dashboard.events.apneaTimeTitle' | translate }}</span>
        <span class="atg-total">{{ short(total) }}</span>
      </div>
      <div class="atg-track" role="img">
        <span class="atg-seg" *ngFor="let s of byType" [style.width.%]="(s.seconds / total) * 100" [style.background]="s.color"></span>
      </div>
      <div class="atg-legend">
        <span class="atg-item" *ngFor="let s of byType"><i [style.background]="s.color"></i>{{ s.label | translate }} {{ short(s.seconds) }}</span>
      </div>
      <div class="atg-share" *ngIf="sharePct !== null">{{ 'dashboard.events.apneaTimeOfNight' | translate:{ p: sharePct } }}</div>
    </div>
  `,
  styles: [`
    .atg { background: #1e1e2f; border: 1px solid #333; border-radius: 10px; padding: 0.75rem 1rem; margin-bottom: 1.5rem; }
    .atg-head { display: flex; justify-content: space-between; color: #888; font-size: 0.8rem; margin-bottom: 0.4rem; }
    .atg-total { color: #e0e0e0; font-weight: 700; font-variant-numeric: tabular-nums; }
    .atg-track { display: flex; height: 10px; border-radius: 5px; overflow: hidden; background: rgba(148,163,184,0.16); }
    .atg-seg { height: 100%; min-width: 2px; }
    .atg-legend { display: flex; flex-wrap: wrap; gap: 0.25rem 0.9rem; margin-top: 0.45rem; color: #ccc; font-size: 0.78rem; font-variant-numeric: tabular-nums; }
    .atg-item i { display: inline-block; width: 8px; height: 8px; border-radius: 2px; margin-right: 0.3rem; }
    .atg-share { color: #888; font-size: 0.75rem; margin-top: 0.3rem; font-variant-numeric: tabular-nums; }
  `],
})
export class ApneaTimeGaugeComponent {
  @Input() byType: ApneaTypeTime[] = [];
  /** The night's therapy time, hours; only for the share, a plain number. */
  @Input() hours: number | null | undefined = null;

  get total(): number { return this.byType.reduce((a, s) => a + s.seconds, 0); }

  get sharePct(): string | null {
    const h = this.hours ?? 0;
    return h > 0 && this.total > 0 ? Math.min(100, (this.total / (h * 3600)) * 100).toFixed(1) : null;
  }

  short(sec: number): string { return apneaShort(sec); }
}
