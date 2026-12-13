import { Component, EventEmitter, Input, OnChanges, OnInit, Output, SimpleChanges } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { CpapApiService, RemoteStatus } from '../../services/cpap-api.service';
import { QrRect, qrRects } from '../../pages/setup/bridge-setup';

/**
 * hms-cpap SDD-100: under the "Let my paired phones reach this install from
 * anywhere" switch on Settings. Where the relay socket stands and this
 * install's address (R2), phones waiting to pair with the code to compare and
 * Confirm / Decline (R5), the paired phones with Remove (R10), and a QR of
 * this page's home address for the app. Read when the page opens, after a
 * save and after each button, then followed as it changes: the page hands
 * over each "remote" frame of the watch socket (a phone asking to pair, the
 * relay's state, a channel). Never on a timer.
 */
@Component({
  selector: 'app-remote-access',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    @if (status && notAvailable) {
      <!-- platform SDD-080 D10: the relay does not answer, or Remote is dark. -->
      <div class="remote-status warn" data-testid="remote-not-available">
        <span>{{ 'settings.remote.notAvailable' | translate }}</span>
      </div>
    }
    @if (status && !notAvailable) {
      @if (saved) {
        <div class="remote-status" data-testid="remote-state"
             [class.ok]="status.state === 'connected'"
             [class.warn]="status.state === 'connecting' || status.state === 'no_token' || status.state === 'off'"
             [class.err]="status.state === 'token_refused' || status.state === 'other_account' || status.state === 'replaced' || status.state === 'no_plan' || status.state === 'install_limit'">
          @switch (status.state) {
            @case ('connected') {
              <span>{{ 'settings.remote.state.connected' | translate }}</span>
              @if (status.address) {
                <span class="address" data-testid="remote-address">{{ status.address }}</span>
              }
            }
            @case ('off') { <span>{{ 'settings.remote.state.connecting' | translate }}</span> }
            @case ('connecting') { <span>{{ 'settings.remote.state.connecting' | translate }}</span> }
            @case ('no_token') { <span>{{ 'settings.remote.state.noToken' | translate }}</span> }
            @case ('token_refused') { <span>{{ 'settings.remote.state.tokenRefused' | translate }}</span> }
            @case ('other_account') {
              <span>{{ 'settings.remote.state.otherAccount' | translate:{ message: status.message || '' } }}</span>
            }
            @case ('replaced') { <span>{{ 'settings.remote.state.replaced' | translate }}</span> }
            <!-- 402: the relay's own words (the account has no Remote access). -->
            @case ('no_plan') {
              <span>{{ 'settings.remote.state.otherAccount' | translate:{ message: status.message || '' } }}</span>
            }
            <!-- identity SDD-004 D10: the account has its 3 hms-cpaps; the relay's words. -->
            @case ('install_limit') {
              <span>{{ 'settings.remote.state.otherAccount' | translate:{ message: status.message || '' } }}</span>
            }
          }
        </div>
      }

      @for (p of status.pairing; track p.id) {
        <div class="pairing" data-testid="remote-pairing">
          <div>{{ 'settings.remote.pairing' | translate:{ name: p.name } }}</div>
          <div class="code" data-testid="remote-pairing-code">{{ spaced(p.code) }}</div>
          <small class="hint">{{ 'settings.remote.pairingHint' | translate }}</small>
          <div class="actions">
            <button type="button" class="btn-primary" (click)="answer(p.id, true)" [disabled]="busy"
                    data-testid="remote-confirm">{{ 'settings.remote.confirm' | translate }}</button>
            <button type="button" class="btn-secondary" (click)="answer(p.id, false)" [disabled]="busy"
                    data-testid="remote-decline">{{ 'settings.remote.decline' | translate }}</button>
          </div>
        </div>
      }

      <div class="phones">
        <div class="phones-head">
          <strong>{{ 'settings.remote.phones' | translate }}</strong>
        </div>
        @for (p of status.phones; track p.id) {
          <div class="phone" data-testid="remote-phone">
            <div class="who">
              <span class="name">{{ p.name }}</span>
              <small class="hint">
                {{ 'settings.remote.pairedAt' | translate:{ at: (p.paired_at | date:'mediumDate') } }}
                @if (p.last_used) { · {{ 'settings.remote.lastUsed' | translate:{ at: (p.last_used | date:'medium') } }} }
              </small>
            </div>
            <button type="button" class="btn-secondary small" (click)="remove(p.id)" [disabled]="busy"
                    data-testid="remote-remove">{{ 'settings.remote.remove' | translate }}</button>
          </div>
        } @empty {
          <small class="hint" data-testid="remote-no-phones">{{ 'settings.remote.noPhones' | translate }}</small>
        }
      </div>

      @if (qr) {
        <div class="qr-row">
          <svg class="qr" [attr.viewBox]="'0 0 ' + qr.side + ' ' + qr.side" shape-rendering="crispEdges"
               role="img" [attr.aria-label]="'settings.remote.qrLabel' | translate" data-testid="remote-qr">
            <rect [attr.width]="qr.side" [attr.height]="qr.side" fill="#fff" />
            @for (r of qr.rects; track $index) { <rect [attr.x]="r.x" [attr.y]="r.y" width="1" height="1" fill="#000" /> }
          </svg>
          <small class="hint">{{ 'settings.remote.qrHint' | translate }}</small>
        </div>
      }

      @if (error) { <div class="remote-status err" data-testid="remote-error">{{ error }}</div> }
    }
  `,
  styles: [`
    :host { display: block; margin-top: 0.6rem; }
    .remote-status { border-radius: 6px; padding: 0.55rem 0.8rem; font-size: 0.8rem; border: 1px solid transparent;
                     margin-bottom: 0.6rem; display: flex; flex-wrap: wrap; gap: 0.4rem 0.8rem; align-items: center; }
    .remote-status.ok { background: rgba(74, 222, 128, 0.08); border-color: rgba(74, 222, 128, 0.4); }
    .remote-status.warn { background: rgba(251, 191, 36, 0.08); border-color: rgba(251, 191, 36, 0.4); }
    .remote-status.err { background: rgba(248, 113, 113, 0.08); border-color: rgba(248, 113, 113, 0.45); }
    .address { font-family: ui-monospace, monospace; }
    .pairing { border: 1px solid rgba(96, 165, 250, 0.5); background: rgba(96, 165, 250, 0.08);
               border-radius: 6px; padding: 0.7rem 0.8rem; margin-bottom: 0.6rem; }
    .code { font-family: ui-monospace, monospace; font-size: 1.6rem; letter-spacing: 0.15em; margin: 0.3rem 0; }
    .actions { display: flex; gap: 0.5rem; margin-top: 0.5rem; }
    .phones-head { display: flex; justify-content: space-between; align-items: center; margin: 0.4rem 0; }
    .phone { display: flex; justify-content: space-between; align-items: center; gap: 0.8rem;
             padding: 0.45rem 0; border-top: 1px solid rgba(255, 255, 255, 0.08); }
    .who { display: flex; flex-direction: column; }
    .qr-row { display: flex; gap: 0.9rem; align-items: center; margin-top: 0.8rem; }
    .qr { width: 120px; height: 120px; flex: none; border-radius: 4px; }
    .hint { font-size: 0.7rem; color: #888; font-style: italic; line-height: 1.5; }
    .pairing .hint { display: block; }
    .btn-primary, .btn-secondary { padding: 0.45rem 1rem; border-radius: 6px; font-size: 0.8rem; font-weight: 600;
                                   cursor: pointer; }
    .btn-secondary.small { padding: 0.3rem 0.75rem; font-size: 0.75rem; }
    .name { font-size: 0.9rem; }
  `],
})
export class RemoteAccessComponent implements OnInit, OnChanges {
  /** The switch as saved, which is the one the service runs with. */
  @Input() saved = false;
  /** Bumped by the page after a save, so the state is read again. */
  @Input() refresh = 0;
  /** The latest "remote" frame of the watch socket, as the page got it. */
  @Input() pushed: RemoteStatus | null = null;
  /** platform SDD-080 D10: whether Remote can be used now, for the page's switch. */
  @Output() available = new EventEmitter<boolean>();

  status: RemoteStatus | null = null;

  /** The relay does not answer (as last asked by the page), or Remote is dark. */
  get notAvailable(): boolean {
    return !!this.status && (this.status.relay_available === false || this.status.state === 'not_available');
  }
  qr: { side: number; rects: QrRect[] } | null = null;
  busy = false;
  error = '';

  constructor(private api: CpapApiService) {}

  ngOnInit(): void {
    this.load();
    this.makeQr();
  }

  ngOnChanges(changes: SimpleChanges): void {
    if (changes['pushed'] && this.pushed) {
      this.status = this.pushed;
      this.available.emit(!this.notAvailable);
      return;
    }
    if (changes['refresh'] && this.status) this.load();
  }

  load(): void {
    this.api.getRemote().subscribe({
      next: s => { this.status = s; this.error = ''; this.available.emit(!this.notAvailable); },
      error: e => { this.error = this.words(e); },
    });
  }

  answer(id: string, confirm: boolean): void {
    this.busy = true;
    this.api.answerRemotePairing(id, confirm).subscribe({
      next: () => { this.busy = false; this.load(); },
      error: e => { this.busy = false; this.error = this.words(e); this.load(); },
    });
  }

  remove(id: string): void {
    this.busy = true;
    this.api.removeRemotePhone(id).subscribe({
      next: () => { this.busy = false; this.load(); },
      error: e => { this.busy = false; this.error = this.words(e); this.load(); },
    });
  }

  /** "123456" as "123 456", easier to compare with the phone. */
  spaced(code: string): string {
    return code.length === 6 ? `${code.slice(0, 3)} ${code.slice(3)}` : code;
  }

  /**
   * A QR of this page's home address, for the app to pair with. Not shown
   * when the page was opened as localhost (a phone cannot reach that) or
   * through Home Assistant's Ingress: the app finds hms-cpap by name there.
   */
  private makeQr(): void {
    const base = new URL(document.baseURI);
    const local = ['localhost', '127.0.0.1', '::1', '[::1]'].includes(base.hostname);
    if (local || base.pathname.includes('/api/hassio_ingress/')) { this.qr = null; return; }
    this.api.getSleepBridgeQr(base.origin).subscribe({
      next: r => { this.qr = qrRects(r.rows); },
      error: () => { this.qr = null; },
    });
  }

  private words(e: any): string {
    return e?.error?.message || e?.error?.error || e?.message || String(e?.status || '');
  }
}
