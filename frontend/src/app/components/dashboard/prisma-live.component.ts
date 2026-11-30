import { Component, OnDestroy, OnInit } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { CpapApiService } from '../../services/cpap-api.service';
import {
  PrismaLive, PrismaLiveFigure, prismaLiveAgeS, prismaLiveFigures, prismaLiveIsStale, prismaLiveNextPollMs,
} from './prisma-live';

/**
 * SDD-085 D1: the prisma's live figures (pressure, leak, breath rate, mask
 * fit) while its blower runs, from the line it sends about once a second over
 * this host's Bluetooth. Draws nothing unless the machine is in therapy; it
 * keeps asking only when the prisma over Bluetooth is set up.
 */
@Component({
  selector: 'app-prisma-live',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="section" *ngIf="figures.length">
      <div class="section-header">
        <div class="section-title"><i class="fa-solid fa-tower-broadcast"></i> {{ 'dashboard.prismaLive.title' | translate }}</div>
        <div class="section-subtitle" [class.stale]="stale">
          {{ stale ? ('dashboard.prismaLive.stale' | translate: { seconds: staleSeconds }) : ('dashboard.prismaLive.subtitle' | translate) }}
        </div>
      </div>
      <div class="metrics-row" [class.stale]="stale">
        <div class="rt-card" *ngFor="let f of figures">
          <div class="rt-label"><i class="fa-solid" [ngClass]="f.icon"></i>{{ 'dashboard.prismaLive.' + f.label | translate }}</div>
          <div class="rt-value">{{ f.value }}<span class="rt-unit" *ngIf="f.unit"> {{ f.unit }}</span></div>
        </div>
      </div>
      <div class="note">{{ 'dashboard.prismaLive.note' | translate }}</div>
    </div>
  `,
  styles: [`
    .section { margin-bottom: 1.5rem; }
    .section-header { margin-bottom: 0.75rem; }
    .section-title { font-size: 1.05rem; font-weight: 600; color: #e0e0e0; }
    .section-subtitle { font-size: 0.8rem; color: #888; margin-top: 0.2rem; }
    .section-subtitle.stale { color: #f0a050; }
    .metrics-row { display: grid; grid-template-columns: repeat(auto-fill, minmax(165px, 1fr)); gap: 0.75rem; }
    .metrics-row.stale { opacity: 0.5; }
    .rt-card { min-width: 0; background: #1e1e2f; border: 1px solid #333; border-radius: 8px; padding: 0.8rem 1rem; }
    .rt-label { display: flex; align-items: center; gap: 0.45rem; font-size: 0.78rem; color: #888;
      white-space: nowrap; overflow: hidden; text-overflow: ellipsis; margin-bottom: 0.3rem; }
    .rt-label i { color: #60a5fa; font-size: 0.9rem; flex: none; }
    .rt-value { font-size: 1.5rem; font-weight: 700; color: #e0e0e0; }
    .rt-unit { font-size: 0.8rem; font-weight: 400; color: #888; }
    .note { font-size: 0.75rem; color: #777; margin-top: 0.5rem; }
  `],
})
export class PrismaLiveComponent implements OnInit, OnDestroy {
  data: PrismaLive | null = null;
  figures: PrismaLiveFigure[] = [];
  private timer: ReturnType<typeof setTimeout> | null = null;
  private gone = false;
  private receivedAt = 0;
  private checkedAt = 0;

  constructor(private api: CpapApiService) {}

  get stale(): boolean {
    return prismaLiveIsStale(this.data, this.receivedAt, this.checkedAt);
  }

  get staleSeconds(): number {
    return Math.round(prismaLiveAgeS(this.data, this.receivedAt, this.checkedAt));
  }

  ngOnInit(): void {
    this.poll();
  }

  ngOnDestroy(): void {
    this.gone = true;
    if (this.timer) clearTimeout(this.timer);
  }

  private poll(): void {
    this.api.getPrismaLive().subscribe({
      next: (d) => this.landed(d),
      error: () => this.landed(null),
    });
  }

  private landed(d: PrismaLive | null): void {
    if (this.gone) return;
    this.checkedAt = Date.now();
    if (d) {
      this.data = d;
      this.receivedAt = this.checkedAt;
      this.figures = prismaLiveFigures(d);
    }
    const next = prismaLiveNextPollMs(d, this.data);
    if (next !== null) this.timer = setTimeout(() => this.poll(), next);
  }
}
