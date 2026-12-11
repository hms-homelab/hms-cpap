import { Component, Input } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { ApneaTypeTime, apneaShort } from './apnea-time';

/**
 * CpapDash ticket 191 (Albin, 2026-12-01): the night's time in apnea as a
 * gauge. The whole gauge is the minutes spent in apnea; its segments are the
 * minutes of each type, each in its event colour, so they read as a split and
 * never as a verdict. The share of the night is a plain number under it.
 *
 * Laid out as the CpapDash app's card (parity, 2026-12-11): a small tag, the
 * total large, the split, the share under it. A night whose events carry no
 * lengths but whose sessions stored the percent still gets the card, as one
 * neutral segment: no split is claimed.
 */
@Component({
  selector: 'app-apnea-time-gauge',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="atg" *ngIf="total > 0" data-testid="time-in-apnea">
      <div class="atg-tag">{{ 'dashboard.events.apneaTimeTitle' | translate }}</div>
      <div class="atg-total">{{ short(total) }}</div>
      <div class="atg-track" role="img">
        <ng-container *ngIf="byType.length; else oneSegment">
          <span class="atg-seg" *ngFor="let s of byType" [style.width.%]="(s.seconds / total) * 100" [style.background]="s.color"></span>
        </ng-container>
        <ng-template #oneSegment><span class="atg-seg atg-whole"></span></ng-template>
      </div>
      <div class="atg-legend" *ngIf="byType.length">
        <span class="atg-item" *ngFor="let s of byType"><i [style.background]="s.color"></i>{{ s.label | translate }} {{ short(s.seconds) }}</span>
      </div>
      <div class="atg-share" *ngIf="sharePct !== null">{{ 'dashboard.events.apneaTimeOfNight' | translate:{ p: sharePct } }}</div>
    </div>
  `,
  styles: [`
    .atg { background: #1e1e2f; border: 1px solid #333; border-left: 3px solid #94a3b8; border-radius: 10px;
           padding: 0.85rem 1rem; margin-bottom: 1.5rem; }
    .atg-tag { color: #8792ab; font-size: 0.66rem; letter-spacing: 0.08em; text-transform: uppercase;
               font-family: ui-monospace, Menlo, monospace; }
    .atg-total { color: #e0e0e0; font-size: 1.45rem; font-weight: 700; margin: 0.2rem 0 0.5rem; font-variant-numeric: tabular-nums; }
    .atg-track { display: flex; height: 8px; border-radius: 3px; overflow: hidden; background: rgba(148,163,184,0.16); }
    .atg-seg { height: 100%; min-width: 2px; }
    .atg-whole { width: 100%; background: #94a3b8; }
    .atg-legend { display: flex; flex-wrap: wrap; gap: 0.25rem 0.75rem; margin-top: 0.4rem; color: #b4bdd0; font-size: 0.8rem; font-variant-numeric: tabular-nums; }
    .atg-item i { display: inline-block; width: 8px; height: 8px; border-radius: 2px; margin-right: 0.3rem; }
    .atg-share { color: #888; font-size: 0.78rem; margin-top: 0.5rem; font-variant-numeric: tabular-nums; }
  `],
})
export class ApneaTimeGaugeComponent {
  @Input() byType: ApneaTypeTime[] = [];
  /** The night's therapy time, hours; only for the share, a plain number. */
  @Input() hours: number | null | undefined = null;
  /** With no split: the night's stored time in apnea (storedApneaTime). */
  @Input() stored: { seconds: number; percent: number } | null = null;

  get total(): number {
    const split = this.byType.reduce((a, s) => a + s.seconds, 0);
    return split > 0 ? split : (this.stored?.seconds ?? 0);
  }

  get sharePct(): string | null {
    if (!this.byType.length && this.stored) return Math.min(100, this.stored.percent).toFixed(1);
    const h = this.hours ?? 0;
    return h > 0 && this.total > 0 ? Math.min(100, (this.total / (h * 3600)) * 100).toFixed(1) : null;
  }

  short(sec: number): string { return apneaShort(sec); }
}
