import { Component, EventEmitter, Input, OnDestroy, OnInit, Output, inject } from '@angular/core';
import { Subscription } from 'rxjs';
import { LiveService } from '../../services/live.service';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { CpapApiService, HaOwner } from '../../services/cpap-api.service';

/**
 * SDD-090: shown while the CpapDash Home Assistant integration owns a machine.
 * Says so, shows whether the integration is there (presence is information
 * only: a quiet integration still owns the machine), and offers the one way
 * back that does not need Home Assistant: "Send over MQTT again".
 *
 * Renders nothing when no machine is owned. Settings uses `ownedChange` to
 * lock its MQTT fields; Devices shows it above the cards.
 */
@Component({
  selector: 'app-ha-owner-notice',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="ha-owner" *ngIf="owners.length">
      <div class="ha-text">
        <strong>{{ 'haOwner.title' | translate:{ name: ownerName } }}</strong>
        <p>{{ 'haOwner.body' | translate }}</p>
        <p *ngIf="context === 'settings'">{{ 'haOwner.settingsNote' | translate }}</p>
        <small [class.ok]="owners[0].connected">
          <ng-container *ngIf="owners[0].connected">{{ 'haOwner.connected' | translate }}</ng-container>
          <ng-container *ngIf="!owners[0].connected && seen as s">{{ ('haOwner.lastSeen.' + s.unit) | translate:{ n: s.n } }}</ng-container>
          <ng-container *ngIf="!owners[0].connected && !seen">{{ 'haOwner.never' | translate }}</ng-container>
        </small>
        <small class="err" *ngIf="error">{{ 'haOwner.releaseFailed' | translate:{ error: error } }}</small>
      </div>
      <button type="button" class="btn btn-secondary" (click)="release()" [disabled]="busy">
        {{ (busy ? 'haOwner.releasing' : 'haOwner.release') | translate }}
      </button>
    </div>
  `,
  styles: [`
    .ha-owner { display: flex; gap: 1rem; align-items: center; flex-wrap: wrap;
                padding: 0.9rem 1rem; margin: 0 0 1rem; border-radius: 8px;
                border: 1px solid rgba(79, 195, 247, 0.45); background: rgba(79, 195, 247, 0.07); }
    .ha-text { flex: 1 1 20rem; min-width: 0; display: flex; flex-direction: column; gap: 0.3rem; }
    .ha-text strong { color: #e0e0e0; }
    .ha-text p { margin: 0; color: #9aa4b2; line-height: 1.45; }
    .ha-text small { color: #f3d9a8; }
    .ha-text small.ok { color: #66bb6a; }
    .ha-text small.err { color: #f87171; }
    .btn { flex: none; }
  `],
})
export class HaOwnerNoticeComponent implements OnInit, OnDestroy {
  /** 'settings' adds the line about the saved MQTT values. */
  @Input() context: 'settings' | 'devices' = 'devices';
  /** True while any machine is owned. */
  @Output() ownedChange = new EventEmitter<boolean>();

  owners: HaOwner[] = [];
  busy = false;
  error = '';
  // SDD-092: reload on a claim, a release, a Home Assistant arriving or leaving.
  private readonly live = inject(LiveService);
  private liveSub: Subscription | null = null;

  constructor(private api: CpapApiService) {}

  ngOnInit(): void {
    this.load();
    this.liveSub = this.live.changes('owner').subscribe(() => this.load());
  }

  ngOnDestroy(): void {
    this.liveSub?.unsubscribe();
  }

  get ownerName(): string {
    const o = this.owners[0];
    return o ? (o.name || o.ha_id) : '';
  }

  /** "last seen" in the largest whole unit; null when never seen. */
  get seen(): { unit: 'min' | 'hours' | 'days'; n: number } | null {
    const o = this.owners[0];
    if (!o || !o.last_ping || o.age_s === undefined) return null;
    const m = Math.max(1, Math.round(o.age_s / 60));
    if (m < 60) return { unit: 'min', n: m };
    const h = Math.round(m / 60);
    if (h < 48) return { unit: 'hours', n: h };
    return { unit: 'days', n: Math.round(h / 24) };
  }

  load(): void {
    this.api.getHaOwners().subscribe({
      next: (r) => {
        const before = this.owners.length > 0;
        this.owners = r?.owners ?? [];
        if (before !== this.owners.length > 0) this.ownedChange.emit(this.owners.length > 0);
      },
      error: () => {},
    });
  }

  release(): void {
    if (!this.owners.length || this.busy) return;
    this.busy = true;
    this.error = '';
    const ids = this.owners.map((o) => o.device_id);
    let left = ids.length;
    for (const id of ids) {
      this.api.releaseHaOwner(id).subscribe({
        next: () => { if (--left === 0) { this.busy = false; this.load(); } },
        error: (e) => {
          this.busy = false;
          this.error = e?.error?.error || 'HTTP ' + (e?.status ?? '?');
        },
      });
    }
  }
}
