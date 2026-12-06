import { Injectable, NgZone, OnDestroy } from '@angular/core';
import { Observable, Subject, merge } from 'rxjs';
import { auditTime, filter } from 'rxjs/operators';
import { LiveChange, liveUrl, parseChange } from '../utils/live-change';

/**
 * SDD-092: the server says when something changed; pages reload then, not on
 * a clock.
 *
 * One EventSource per tab on GET /api/live. Each frame is a hint
 * (`{kind, device_id?, date?, ...}`), never the data: a page that cares
 * reloads through the endpoint it already uses. After a dropped stream
 * comes back, every listener gets one `reconnected` change and reloads once
 * (frames missed while away are not replayed; the state is in the REST
 * endpoints anyway).
 */
export type { LiveChange };

@Injectable({ providedIn: 'root' })
export class LiveService implements OnDestroy {
  private source: EventSource | null = null;
  private readonly changes$ = new Subject<LiveChange>();
  private dropped = false;

  constructor(private zone: NgZone) {}

  /**
   * Changes of these kinds, plus `reconnected`. A burst (a night of sessions
   * stored one after another) arrives as one, so a page reloads once for it.
   */
  changes(...kinds: string[]): Observable<LiveChange> {
    this.start();
    const control = (k: string) => k === 'reconnected' || k === 'dropped';
    // The stream's own signals are never coalesced (a quick drop and return
    // must both arrive); the server's changes are.
    return merge(
      this.changes$.pipe(filter(c => c.kind === 'reconnected' || (c.kind === 'dropped' && kinds.includes('dropped')))),
      this.changes$.pipe(filter(c => !control(c.kind) && kinds.includes(c.kind)), auditTime(300)),
    );
  }

  /** Opens the stream once per tab; EventSource reconnects by itself. */
  start(): void {
    if (this.source || typeof EventSource === 'undefined') return;
    // Outside Angular: an open stream must not keep change detection busy.
    this.zone.runOutsideAngular(() => {
      const es = new EventSource(liveUrl(document.baseURI));
      es.addEventListener('changed', (e: MessageEvent) => {
        const c = parseChange(e.data);
        if (c) this.zone.run(() => this.changes$.next(c));
      });
      es.onopen = () => {
        if (!this.dropped) return;
        this.dropped = false;
        this.zone.run(() => this.changes$.next({ kind: 'reconnected' }));
      };
      es.onerror = () => {
        // `dropped` reaches only the pages that ask for it (the update flow:
        // the server going away is how a hand-off shows).
        if (!this.dropped) this.zone.run(() => this.changes$.next({ kind: 'dropped' }));
        this.dropped = true;
        // A refused connection is retried by EventSource itself, but an error
        // response (Home Assistant Ingress answers 502 while hms-cpap
        // restarts) closes it for good. Open a new one, a little later.
        if (es.readyState === EventSource.CLOSED) {
          es.close();
          if (this.source === es) this.source = null;
          setTimeout(() => this.start(), LiveService.REOPEN_MS);
        }
      };
      this.source = es;
    });
  }

  /** How soon a stream closed by an error response is opened again. */
  static readonly REOPEN_MS = 3000;

  ngOnDestroy(): void {
    this.source?.close();
    this.source = null;
  }
}
