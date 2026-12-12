import { Component, OnInit } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import { CpapApiService } from '../../services/cpap-api.service';
import { QrRect, qrRects } from '../../pages/setup/bridge-setup';

/**
 * SDD-098 7.1: the Apple Watch card of the Devices page. Before set-up: what
 * it is, and "Set up" (which makes the token). After: the address and the
 * header to paste into the iPhone app, the token (masked until shown), the
 * settings the automation needs, what is stored, the last upload, and Remove.
 * Everything inline: no dialog over the page. What the watch sends stays in
 * the install, and the card says so.
 */
@Component({
  selector: 'app-apple-watch-card',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  host: { class: 'card', 'data-kind': 'apple_watch' },
  template: `
    <div class="card-head">
      <i class="fa-regular fa-clock" aria-hidden="true"></i>
      <div class="titles">
        <div class="name"><strong>{{ 'watch.card.title' | translate }}</strong></div>
        <div class="kind">{{ 'watch.card.kind' | translate }}</div>
      </div>
      @if (setup) {
        <span class="pill" [class.yes]="setup.set_up" [class.no]="!setup.set_up" data-testid="apple-watch-state">
          {{ (setup.set_up ? 'watch.card.ready' : 'watch.card.notSetUp') | translate }}</span>
      }
    </div>

    <p class="intro">{{ 'watch.card.intro' | translate }}</p>

    @if (setup && !setup.set_up) {
      <div class="actions">
        <button type="button" class="btn primary" (click)="makeToken()" [disabled]="busy" data-testid="apple-watch-setup">
          {{ 'watch.card.setUp' | translate }}</button>
      </div>
    }

    @if (setup?.set_up) {
      @if (needsPublishedPort) {
      <!-- Issue #225: behind Ingress with 8893 unpublished, the phone has no
           address to open; say how to publish it instead of a dead code. -->
      <div class="amber" data-testid="apple-watch-publish-port">{{ 'watch.card.publishPort' | translate }}</div>
      } @else {
      <!-- SDD-098 4.4: the Shortcut first. The QR opens a page on the phone
           that adds it and connects it: nothing to type. -->
      <div class="shortcut" data-testid="apple-watch-shortcut">
        <div class="sc-text">
          <strong>{{ 'watch.card.scTitle' | translate }}</strong>
          <ol>
            <li>{{ 'watch.card.sc1' | translate }}</li>
            <li>{{ 'watch.card.sc2' | translate }}</li>
            <li>{{ 'watch.card.sc3' | translate }}</li>
          </ol>
          <div class="hint">{{ 'watch.card.scHint' | translate }}</div>
          <div class="hint"><code>{{ phoneUrl }}</code></div>
        </div>
        @if (qr) {
          <svg class="qr" [attr.viewBox]="'0 0 ' + qr.side + ' ' + qr.side" shape-rendering="crispEdges"
               role="img" [attr.aria-label]="'watch.card.scTitle' | translate">
            <rect [attr.width]="qr.side" [attr.height]="qr.side" fill="#fff" />
            @for (r of qr.rects; track $index) { <rect [attr.x]="r.x" [attr.y]="r.y" width="1" height="1" fill="#000" /> }
          </svg>
        } @else if (qrError) {
          <div class="hint" data-testid="apple-watch-qr-error">{{ 'watch.card.qrError' | translate }}</div>
        }
      </div>
      }
      <div class="or">{{ 'watch.card.orHae' | translate }}</div>
      <dl class="facts">
        @if (!needsPublishedPort) {
        <div>
          <dt>{{ 'watch.card.address' | translate }}</dt>
          <dd><code data-testid="apple-watch-url">{{ url }}</code>
            <button type="button" class="link" (click)="copy(url, 'url')">{{ (copied === 'url' ? 'watch.card.copied' : 'watch.card.copy') | translate }}</button>
            <div class="hint">{{ 'watch.card.addressHint' | translate }}</div></dd>
        </div>
        }
        <div>
          <dt>{{ 'watch.card.token' | translate }}</dt>
          <dd><code data-testid="apple-watch-token">{{ token ? token : mask }}</code>
            <button type="button" class="link" (click)="toggleToken()">{{ (token ? 'watch.card.hide' : 'watch.card.show') | translate }}</button>
            @if (token) {
              <button type="button" class="link" (click)="copy(token, 'token')">{{ (copied === 'token' ? 'watch.card.copied' : 'watch.card.copy') | translate }}</button>
            }
          </dd>
        </div>
        <div>
          <dt>{{ 'watch.card.haeTitle' | translate }}</dt>
          <dd>
            <ul class="steps">
              <li>{{ 'watch.card.hae1' | translate }}</li>
              <li>{{ 'watch.card.hae2' | translate }}</li>
              <li>{{ 'watch.card.hae3' | translate }}</li>
              <li>{{ 'watch.card.hae4' | translate }}</li>
              <li>{{ 'watch.card.hae5' | translate }}</li>
            </ul>
          </dd>
        </div>
        <div>
          <dt></dt>
          <dd data-testid="apple-watch-stored">{{ 'watch.card.stored' | translate:{ nights: setup.nights, stages: setup.stages, readings: setup.readings } }}</dd>
        </div>
        <div>
          <dt></dt>
          <dd>
            @if (setup.last_upload; as u) {
              <div>{{ 'watch.card.lastUpload' | translate:{ when: (u.at * 1000 | date:'short') } }}</div>
              <div class="quiet">{{ 'watch.card.lastCounts' | translate:{ sleep: u.sleep?.new ?? 0, spo2: u.spo2?.new ?? 0, hr: u.heart_rate?.new ?? 0, resp: u.resp_rate?.new ?? 0 } }}</div>
            } @else {
              <span class="quiet">{{ 'watch.card.noUpload' | translate }}</span>
            }
            <!-- An upload turned away since, and why (the token, a summarized export). -->
            @if (setup.last_refused; as r) {
              @if (!setup.last_upload || r.at > setup.last_upload.at) {
                <div class="amber" data-testid="apple-watch-refused">{{ 'watch.card.lastRefused' | translate:{ when: (r.at * 1000 | date:'short'), error: r.error } }}</div>
              }
            }
          </dd>
        </div>
      </dl>

      <div class="actions">
        @if (!asking) {
          <button type="button" class="btn" (click)="asking = 'token'" [disabled]="busy">{{ 'watch.card.newToken' | translate }}</button>
          <button type="button" class="btn danger" (click)="asking = 'remove'" [disabled]="busy">{{ 'watch.card.remove' | translate }}</button>
        }
        @if (asking === 'token') {
          <div class="ask">
            <span>{{ 'watch.card.newTokenHint' | translate }}</span>
            <button type="button" class="btn" (click)="asking = ''">{{ 'watch.card.cancel' | translate }}</button>
            <button type="button" class="btn primary" (click)="makeToken()" [disabled]="busy">{{ 'watch.card.newToken' | translate }}</button>
          </div>
        }
        @if (asking === 'remove') {
          <div class="ask">
            <button type="button" class="btn" (click)="asking = ''">{{ 'watch.card.cancel' | translate }}</button>
            <button type="button" class="btn" (click)="remove(false)" [disabled]="busy">{{ 'watch.card.removeKeep' | translate }}</button>
            <button type="button" class="btn danger" (click)="remove(true)" [disabled]="busy">{{ 'watch.card.removeAll' | translate }}</button>
          </div>
        }
      </div>
    }

    @if (error) { <div class="err">{{ 'watch.card.error' | translate:{ error: error } }}</div> }
    <p class="stays">{{ 'watch.card.stays' | translate }}</p>
  `,
  styles: [`
    :host { display: flex; flex-direction: column; gap: 0.75rem; min-width: 0;
      border: 1px solid #2c2f45; border-radius: 8px; padding: 0.9rem 1rem; background: #17192a; color: #e0e0e0; }
    .card-head { display: flex; align-items: flex-start; gap: 0.7rem; }
    .card-head > i { font-size: 1.1rem; color: #64b5f6; width: 1.5rem; text-align: center; margin-top: 0.2rem; }
    .titles { flex: 1; min-width: 0; }
    .name strong { font-size: 1rem; }
    .kind { color: #888; font-size: 0.78rem; margin-top: 0.1rem; }
    .pill { flex: none; padding: 0.12rem 0.55rem; border-radius: 999px; font-size: 0.72rem; white-space: nowrap; border: 1px solid currentColor; }
    .pill.yes { color: #86c79a; }
    .pill.no { color: #888; }
    .intro, .stays { margin: 0; font-size: 0.85rem; color: #aaa; }
    .stays { font-size: 0.78rem; color: #888; }
    dl.facts { margin: 0; display: grid; gap: 0.55rem; font-size: 0.85rem; }
    dl.facts > div { display: grid; grid-template-columns: minmax(7.5rem, 22%) 1fr; gap: 0.75rem; }
    dt { color: #888; }
    dd { margin: 0; min-width: 0; overflow-wrap: anywhere; }
    code { background: #0f1120; border: 1px solid #2c2f45; border-radius: 4px; padding: 0.1rem 0.35rem; font-size: 0.8rem; }
    .hint, .quiet { color: #888; font-size: 0.78rem; }
    .amber { color: #f59e0b; font-size: 0.8rem; }
    ul.steps { margin: 0; padding-left: 1.1rem; color: #cfd2e6; }
    ul.steps li { margin: 0.1rem 0; }
    .actions { display: flex; flex-wrap: wrap; gap: 0.5rem; }
    .ask { display: flex; flex-wrap: wrap; align-items: center; gap: 0.5rem 0.9rem; font-size: 0.82rem; color: #aaa; }
    .btn { padding: 0.38rem 0.85rem; border-radius: 6px; cursor: pointer; font-size: 0.82rem; line-height: 1.3;
      font-family: inherit; background: transparent; border: 1px solid #3a3d58; color: #cfd2e6; }
    .btn.primary { background: #1976d2; border-color: #1976d2; color: #fff; }
    .btn.danger { border-color: rgba(248, 113, 113, 0.7); color: #f87171; }
    .btn:disabled { opacity: 0.45; cursor: not-allowed; }
    .link { background: none; border: none; padding: 0; margin-left: 0.5rem; color: #64b5f6; cursor: pointer;
      font: inherit; text-decoration: underline; text-underline-offset: 2px; }
    .err { color: #f87171; font-size: 0.82rem; }
    .shortcut { display: flex; flex-wrap: wrap; gap: 1rem 1.5rem; align-items: center;
      border: 1px solid #2c2f45; border-radius: 8px; padding: 0.8rem; background: #1b1d30; }
    .sc-text { flex: 1 1 260px; min-width: 0; font-size: 0.85rem; }
    .sc-text ol { margin: 0.4rem 0; padding-left: 1.2rem; color: #cfd2e6; }
    .qr { width: 150px; height: 150px; flex: none; border-radius: 4px; }
    .or { color: #888; font-size: 0.8rem; margin: 0.25rem 0 -0.25rem; }
    @media (max-width: 560px) { dl.facts > div { grid-template-columns: 1fr; gap: 0.15rem; } }
  `],
})
export class AppleWatchCardComponent implements OnInit {
  setup: any = null;
  token = '';
  busy = false;
  asking: '' | 'token' | 'remove' = '';
  copied: '' | 'url' | 'token' = '';
  error = '';
  readonly mask = '••••••••';

  constructor(private api: CpapApiService) {}

  ngOnInit(): void { this.load(); }

  /** This install's address as this browser reached it, with the route's path. */
  get url(): string {
    return this.reachable((this.setup?.path || '/api/health/apple').replace(/^\//, ''));
  }

  /**
   * [path] on this install, as a phone can reach it: this page's own address,
   * unless this page was opened on the machine itself (localhost), when one
   * of the machine's network addresses is put in its place.
   */
  private reachable(path: string): string {
    // Issue #225: behind Home Assistant's Ingress (the add-on), this page's
    // address is a Home Assistant session a phone cannot use. The phone goes
    // to the host port the web port is published on, at the route's root.
    if (this.behindIngress() && this.setup?.published_port) {
      const host = new URL(document.baseURI);
      return `http://${host.hostname}:${this.setup.published_port}/${path.replace(/^\//, '')}`;
    }
    const url = new URL(path, document.baseURI);
    const local = ['localhost', '127.0.0.1', '::1', '[::1]'].includes(url.hostname);
    const lan: string[] = this.setup?.lan_addresses || [];
    if (local && lan.length) url.hostname = lan[0];
    return url.toString();
  }

  /**
   * Issue #225: behind Ingress with the web port not published, no address
   * the phone can open exists. The card says how to publish it instead of
   * showing an address and a code that cannot work.
   */
  get needsPublishedPort(): boolean {
    return this.behindIngress() && !!this.setup?.addon && !this.setup?.published_port;
  }

  /** This page is served through Home Assistant's Ingress. */
  private behindIngress(): boolean {
    return new URL(document.baseURI).pathname.includes('/api/hassio_ingress/');
  }

  qr: { side: number; rects: QrRect[] } | null = null;
  qrError = false;
  phoneUrl = '';

  load(): void {
    this.api.getAppleHealthSetup().subscribe({
      next: s => { this.setup = s; this.makeQr(); },
      error: e => { this.error = this.words(e); },
    });
  }

  /** The QR code of the phone page's address, as the phone can reach it. */
  private makeQr(): void {
    if (!this.setup?.set_up || this.needsPublishedPort) { this.qr = null; return; }
    this.phoneUrl = this.reachable('api/health/apple/phone');
    this.qrError = false;
    this.api.getSleepBridgeQr(this.phoneUrl).subscribe({
      next: r => { this.qr = qrRects(r.rows); },
      // Issue #225: said, never an empty space where the code should be.
      error: () => { this.qr = null; this.qrError = true; },
    });
  }

  makeToken(): void {
    this.busy = true;
    this.error = '';
    this.api.newAppleHealthToken().subscribe({
      // A token just made is shown, so it can be copied to the phone at once.
      next: r => { this.busy = false; this.asking = ''; this.token = r.token; this.load(); },
      error: e => { this.busy = false; this.error = this.words(e); },
    });
  }

  toggleToken(): void {
    if (this.token) { this.token = ''; return; }
    this.api.getAppleHealthToken().subscribe({
      next: r => { this.token = r.token; },
      error: e => { this.error = this.words(e); },
    });
  }

  remove(data: boolean): void {
    this.busy = true;
    this.error = '';
    this.api.removeAppleHealth(data).subscribe({
      next: () => { this.busy = false; this.asking = ''; this.token = ''; this.load(); },
      error: e => { this.busy = false; this.error = this.words(e); },
    });
  }

  copy(text: string, what: 'url' | 'token'): void {
    navigator.clipboard?.writeText(text).then(() => {
      this.copied = what;
      setTimeout(() => { if (this.copied === what) this.copied = ''; }, 2000);
    }).catch(() => {});
  }

  private words(e: any): string {
    return e?.error?.error || e?.message || String(e?.status || '');
  }
}
