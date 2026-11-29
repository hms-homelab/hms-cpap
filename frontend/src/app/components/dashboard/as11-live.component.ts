import { Component, OnDestroy, OnInit } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { CpapApiService } from '../../services/cpap-api.service';
import { As11Live, As11LiveFigure, as11LiveAgeS, as11LiveFigures, as11LiveIsStale, as11LiveNextPollMs } from './as11-live';

/**
 * The AirSense 11's live figures (leak, mask pressure, respiratory rate...)
 * while it streams therapy over this host's Bluetooth. Draws nothing unless
 * the machine is streaming; it asks once, and keeps asking only when the
 * AirSense 11 over Bluetooth is set up. Not tied to the Settings option that
 * sends the figures to Home Assistant.
 */
@Component({
  selector: 'app-as11-live',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="section" *ngIf="figures.length">
      <div class="section-header">
        <div class="section-title"><i class="fa-solid fa-tower-broadcast"></i> {{ 'dashboard.as11Live.title' | translate }}</div>
        <div class="section-subtitle" [class.stale]="stale">
          {{ stale ? ('dashboard.as11Live.stale' | translate: { seconds: staleSeconds }) : ('dashboard.as11Live.subtitle' | translate) }}
        </div>
      </div>
      <div class="metrics-row" [class.stale]="stale">
        <div class="rt-card" *ngFor="let f of figures">
          <div class="rt-label"><i class="fa-solid" [ngClass]="f.icon"></i>{{ 'dashboard.as11Live.' + f.label | translate }}</div>
          <div class="rt-value">{{ f.value }}<span class="rt-unit" *ngIf="f.unit"> {{ f.unit }}</span></div>
        </div>
      </div>
    </div>
  `,
  styles: [`
    .section { margin-bottom: 1.5rem; }
    .section-header { margin-bottom: 0.75rem; }
    .section-title { font-size: 1.05rem; font-weight: 600; color: #e0e0e0; }
    .section-subtitle { font-size: 0.8rem; color: #888; margin-top: 0.2rem; }
    .section-subtitle.stale { color: #f0a050; }
    /* An even grid: every card the same width, whatever the last row holds. */
    .metrics-row { display: grid; grid-template-columns: repeat(auto-fill, minmax(165px, 1fr)); gap: 0.75rem; }
    .metrics-row.stale { opacity: 0.5; }
    .rt-card { min-width: 0; background: #1e1e2f; border: 1px solid #333; border-radius: 8px; padding: 0.8rem 1rem; }
    /* The icon beside the label, on one line, so every value sits at the same height. */
    .rt-label { display: flex; align-items: center; gap: 0.45rem; font-size: 0.78rem; color: #888;
      white-space: nowrap; overflow: hidden; text-overflow: ellipsis; margin-bottom: 0.3rem; }
    .rt-label i { color: #60a5fa; font-size: 0.9rem; flex: none; }
    .rt-value { font-size: 1.5rem; font-weight: 700; color: #e0e0e0; }
    .rt-unit { font-size: 0.8rem; font-weight: 400; color: #888; }
  `],
})
export class As11LiveComponent implements OnInit, OnDestroy {
  data: As11Live | null = null;
  figures: (As11LiveFigure & { icon: string })[] = [];
  private timer: ReturnType<typeof setTimeout> | null = null;
  private gone = false;
  /** When the last good reply arrived, and when the last request ended (good or failed). */
  private receivedAt = 0;
  private checkedAt = 0;

  constructor(private api: CpapApiService) {}

  /** Judged at the last request, so figures kept from a good reply go stale while later requests fail. */
  get stale(): boolean {
    return as11LiveIsStale(this.data, this.receivedAt, this.checkedAt);
  }

  get staleSeconds(): number {
    return Math.round(as11LiveAgeS(this.data, this.receivedAt, this.checkedAt));
  }

  ngOnInit(): void {
    this.poll();
  }

  ngOnDestroy(): void {
    this.gone = true;
    if (this.timer) clearTimeout(this.timer);
  }

  private poll(): void {
    this.api.getAs11Live().subscribe({
      next: (d) => this.landed(d),
      error: () => this.landed(null),
    });
  }

  private landed(d: As11Live | null): void {
    if (this.gone) return;
    this.checkedAt = Date.now();
    if (d) {
      this.data = d;
      this.receivedAt = this.checkedAt;
      this.figures = as11LiveFigures(d);
    }
    const next = as11LiveNextPollMs(d, this.data);
    if (next !== null) this.timer = setTimeout(() => this.poll(), next);
  }
}
