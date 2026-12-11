import { Component, Input } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe, TranslateService } from '@ngx-translate/core';
import { TONE } from '../gauges/gauge.component';
import { EventRowKey, NightEventItem, ROW_LOOK, nightEventItems } from './night-event-items';

export interface EventsBreakdownData {
  obstructive: number;
  central: number;
  hypopneas: number;
  reras: number;
  /** Apneas the machine did not classify (ResMed's bare "Apnea", common on an
   *  ASV). They are in the AHI, so without this card the counts fell short
   *  of it (CpapDash ticket 191). */
  unclassified: number;
  totalEvents: number;
  maxEventDuration: number;
  avgEventDuration: number;

  /**
   * SDD-024. False when the machine counts events but does not say what they
   * were, which is the Sefam S.Box: it flags apneas and never marks a hypopnea
   * or splits obstructive from central.
   *
   * The rows below cannot be drawn for such a night. Drawing them from the
   * zeros the machine left is not a neutral fallback, it is an assertion:
   * "Hypopneas 0" tells the user their night was clean on the one axis
   * nobody measured.
   */
  classified: boolean;
}

/** A night's event as the API stores it. */
export interface NightEventInput { event_type: string; event_timestamp?: string | null; duration_seconds?: string | number | null; }

/** One row: its look, its count, and (when the night's events are known) the events its dots stand for. */
interface EventRow { label: string; count: number; color: string; hollow: boolean; items: NightEventItem[]; }

/** Past this many, a row's dots shrink; past BAR_AFTER, the row is a bar (the app's). */
const SHRINK_AFTER = 20;
const BAR_AFTER = 40;

/**
 * How one night's events divide up, as the CpapDash app draws it
 * (EventBreakdownCard): one row per type, one dot per event in its event
 * colour, so rows compare by length without reading a figure; the count at
 * the end. RERAs are hollow: they are not in the AHI. A night with none says
 * so. Under the rows, the event lengths on one 0 to 30 s strip: a tick at
 * 10 s (the length that makes a pause an apnea), one tick per timed event,
 * the average and the longest as markers.
 */
@Component({
  selector: 'app-events-breakdown',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    <div class="section" *ngIf="data">
      <div class="section-header">
        <div class="section-title"><i class="fa-solid fa-chart-pie"></i> {{ 'dashboard.title.events' | translate }}</div>
        <div class="section-subtitle">{{ (data.classified ? 'dashboard.subtitle.events' : 'dashboard.subtitle.eventsUnclassified') | translate }}</div>
      </div>

      <!-- Machines that count apneas without classifying them. One honest card
           and the reason, instead of rows of zeros. -->
      <div class="metrics-row" *ngIf="!data.classified">
        <div class="evt-card">
          <div class="evt-icon" style="color: #60a5fa;">
            <i class="fa-solid fa-ban"></i>
          </div>
          <div class="evt-content">
            <div class="evt-label">{{ 'dashboard.events.apneas' | translate }}</div>
            <div class="evt-value">{{ data.totalEvents }}</div>
          </div>
        </div>
      </div>
      <div class="evt-note" *ngIf="!data.classified">{{ 'dashboard.events.unclassifiedNote' | translate }}</div>

      <div class="ev-card" *ngIf="data.classified">
        <div class="clean" *ngIf="total === 0">
          <span class="check"><i class="fa-solid fa-check"></i></span>{{ 'dashboard.events.noneLastNight' | translate }}
        </div>
        <ng-container *ngIf="total > 0">
          <div class="ev-row" *ngFor="let r of rows; let ri = index" [attr.aria-label]="(r.label | translate) + ' ' + r.count">
            <div class="ev-lab">{{ r.label | translate }}</div>
            <div class="ev-marks" [class.small]="r.count > shrinkAfter && r.count <= barAfter">
              <span class="none" *ngIf="r.count === 0">{{ 'dashboard.events.noneRow' | translate }}</span>
              <span class="bar" *ngIf="r.count > barAfter" [style.background]="r.color"
                    [style.animation-delay.ms]="ri * 120"></span>
              <!-- Each dot is the night's k-th event of its type: hover or tap
                   lights it, and its tick on the length strip, as CpapDash does. -->
              <ng-container *ngIf="r.count > 0 && r.count <= barAfter">
                <ng-container *ngIf="r.items.length; else countOnly">
                  <span class="dot pick" *ngFor="let it of r.items; let i = index"
                        [class.on]="shown === it.idx"
                        [style.border-color]="r.color" [style.background]="r.hollow ? 'transparent' : r.color"
                        [style.animation-delay.ms]="ri * 120 + i * 40"
                        (mouseenter)="hover = it.idx" (mouseleave)="hover = null" (click)="pick(it.idx)"
                        role="button" tabindex="0" (keydown.enter)="pick(it.idx)"
                        [attr.aria-label]="describe(it)"></span>
                </ng-container>
                <ng-template #countOnly>
                  <span class="dot" *ngFor="let _ of dots(r.count); let i = index"
                        [style.border-color]="r.color" [style.background]="r.hollow ? 'transparent' : r.color"
                        [style.animation-delay.ms]="ri * 120 + i * 40"></span>
                </ng-template>
              </ng-container>
            </div>
            <div class="ev-n" [style.color]="r.count ? r.color : '#8792ab'">{{ r.count }}</div>
          </div>
          <div class="ev-total">
            <span>{{ 'dashboard.keyMetrics.totalEvents' | translate }}</span>
            <b>{{ total }}</b>
          </div>
          <div class="ev-pick" *ngIf="items.length">
            <ng-container *ngIf="shownItem as it; else hint">
              <i [style.background]="it.hollow ? 'transparent' : it.color" [style.border-color]="it.color"></i>
              {{ describe(it) }}
            </ng-container>
            <ng-template #hint><span class="ev-hint">{{ 'dashboard.events.pickHint' | translate }}</span></ng-template>
          </div>

          <div class="len" *ngIf="maxLen > 0">
            <div class="len-k">{{ 'dashboard.events.eventLength' | translate }}</div>
            <div class="strip">
              <div class="track"></div>
              <div class="ten" [style.left.%]="pos(10)"></div>
              <div class="ten-lab" [style.left.%]="pos(10)">10 s</div>
              <div class="tick pick" *ngFor="let it of timedItems" [class.on]="shown === it.idx"
                   [style.left.%]="pos(it.seconds)" [style.background]="it.color"
                   (mouseenter)="hover = it.idx" (mouseleave)="hover = null" (click)="pick(it.idx)"></div>
              <div class="mark" [style.left.%]="pos(avgLen)" style="background:#94A3B8"></div>
              <div class="mark" [style.left.%]="pos(maxLen)" [style.background]="lenColor(maxLen)"></div>
            </div>
            <div class="keys">
              <span><i style="background:#94A3B8"></i>{{ 'dashboard.events.avgEvent' | translate }} <b>{{ avgLen.toFixed(1) }}s</b></span>
              <span><i [style.background]="lenColor(maxLen)"></i>{{ 'dashboard.events.maxEvent' | translate }}
                <b [style.color]="lenColor(maxLen)">{{ maxLen.toFixed(1) }}s</b></span>
            </div>
          </div>
        </ng-container>
      </div>
    </div>
  `,
  styles: [`
    .section { margin-bottom: 1.5rem; }
    .section-header { margin-bottom: 0.75rem; }
    .section-title { color: #e0e0e0; font-size: 1rem; font-weight: 600; }
    .section-subtitle { color: #888; font-size: 0.8rem; }
    .metrics-row { display: flex; gap: 0.75rem; flex-wrap: wrap; }
    .evt-card {
      display: flex; align-items: center; gap: 0.6rem;
      background: #1e1e2f; border: 1px solid #333; border-radius: 10px;
      padding: 0.75rem 1rem; flex: 1; min-width: 140px;
    }
    .evt-icon { font-size: 1.1rem; width: 24px; text-align: center; }
    .evt-label { color: #888; font-size: 0.8rem; }
    .evt-value { color: #e0e0e0; font-size: 1.2rem; font-weight: 700; }
    .evt-note { color: #888; font-size: 0.78rem; line-height: 1.45; margin-top: 0.6rem; max-width: 60ch; }

    .ev-card { background: #1e1e2f; border: 1px solid #333; border-radius: 10px; padding: 0.9rem 1.1rem; }
    .ev-row { display: flex; align-items: center; gap: 8px; min-height: 22px; margin: 6px 0; }
    .ev-lab { width: 110px; flex-shrink: 0; color: #b4bdd0; font-size: 0.85rem; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
    .ev-marks { flex: 1; min-width: 0; display: flex; flex-wrap: wrap; gap: 5px; align-items: center; }
    .ev-marks.small { gap: 3px; }
    .none { color: #8792ab; font-size: 0.78rem; font-style: italic; }
    .dot { width: 11px; height: 11px; border-radius: 50%; box-sizing: border-box; border: 2px solid;
           transform: scale(0); animation: pop 320ms cubic-bezier(.34,1.56,.64,1) forwards; }
    .small .dot { width: 7px; height: 7px; border-width: 1.5px; }
    .bar { height: 9px; border-radius: 5px; width: 0; animation: grow 600ms ease-out forwards; }
    .pick { cursor: pointer; }
    .dot.on { box-shadow: 0 0 0 2px #1e1e2f, 0 0 0 4px #ffffff; transform: scale(1.25) !important; }
    .tick { transition: height 0.12s, top 0.12s; }
    .tick.pick { padding: 0 2px; background-clip: content-box; }
    .tick.on { top: 11px; height: 24px; outline: 1.5px solid #ffffff; z-index: 2; }
    .ev-pick { display: flex; align-items: center; gap: 8px; min-height: 22px; margin-top: 6px; color: #e0e0e0; font-size: 0.85rem; }
    .ev-pick i { width: 10px; height: 10px; border-radius: 50%; border: 2px solid; box-sizing: border-box; }
    .ev-hint { color: #8792ab; font-size: 0.78rem; }
    .ev-total { display: flex; justify-content: space-between; align-items: baseline; margin-top: 8px; padding-top: 8px;
                border-top: 1px solid #2a2a3c; color: #b4bdd0; font-size: 0.85rem; }
    .ev-total b { color: #e0e0e0; font-size: 1.05rem; font-variant-numeric: tabular-nums; }
    .ev-n { width: 36px; text-align: right; font-weight: 700; font-size: 0.95rem; font-variant-numeric: tabular-nums; }
    @keyframes pop { to { transform: scale(1); } }
    @keyframes grow { to { width: 100%; } }
    @media (prefers-reduced-motion: reduce) { .dot, .bar { animation-duration: 1ms; animation-delay: 0ms !important; } }
    .clean { display: flex; align-items: center; gap: 10px; color: #4ADE80; font-weight: 600; padding: 8px 0; }
    .check { width: 26px; height: 26px; border-radius: 50%; background: rgba(74,222,128,.15);
             display: flex; align-items: center; justify-content: center; font-size: 0.8rem; }

    .len { margin-top: 14px; padding-top: 12px; border-top: 1px solid #2a2a3c; }
    .len-k { color: #888; font-size: 0.66rem; letter-spacing: 0.08em; text-transform: uppercase; font-family: ui-monospace, Menlo, monospace; }
    .strip { position: relative; height: 34px; margin: 8px 7px 0; }
    .track { position: absolute; left: 0; right: 0; top: 21px; height: 6px; border-radius: 3px; background: #222b3c; }
    .ten { position: absolute; top: 16px; width: 1px; height: 16px; background: #8792ab; transform: translateX(-0.5px); }
    .ten-lab { position: absolute; top: 0; width: 48px; text-align: center; color: #8792ab; font-size: 0.62rem; transform: translateX(-24px); }
    .tick { position: absolute; top: 16px; width: 3px; height: 16px; border-radius: 1.5px; transform: translateX(-1.5px); }
    .mark { position: absolute; top: 17px; width: 14px; height: 14px; border-radius: 50%; border: 2px solid #1e1e2f;
            box-sizing: border-box; transform: translateX(-7px); }
    .keys { display: flex; gap: 18px; margin-top: 8px; font-size: 0.78rem; color: #b4bdd0; flex-wrap: wrap; }
    .keys b { margin-left: 4px; color: #eef2fb; }
    .keys i { display: inline-block; width: 9px; height: 9px; border-radius: 50%; margin-right: 5px; }
  `]
})
export class EventsBreakdownComponent {
  @Input() data: EventsBreakdownData | null = null;
  /** The night's events, in any order: they make the dots and the length ticks. */
  @Input() set events(v: NightEventInput[] | null | undefined) {
    this.items = nightEventItems(v);
    this.timedItems = this.items.filter(i => i.seconds > 0);
    this.rowsKey = '';   // the rows carry their events
    this.hover = null;
    this.pinned = null;
  }

  readonly shrinkAfter = SHRINK_AFTER;
  readonly barAfter = BAR_AFTER;

  /** Every drawable event of the night, in time order. */
  items: NightEventItem[] = [];
  /** Those with a length, for the strip. */
  timedItems: NightEventItem[] = [];

  /** The event under the pointer, and the one a tap or click pinned. */
  hover: number | null = null;
  pinned: number | null = null;
  get shown(): number | null { return this.hover ?? this.pinned; }
  get shownItem(): NightEventItem | null { const s = this.shown; return s === null ? null : this.items[s] ?? null; }

  /** A tap or click pins an event; the same one again lets it go. */
  pick(idx: number): void { this.pinned = this.pinned === idx ? null : idx; }

  constructor(private t: TranslateService) {}

  /** "Obstructive · 23:40 · 14.0 s"; no length for a type the machine does not time. */
  describe(it: NightEventItem): string {
    const parts = [this.t.instant(it.label)];
    if (it.time) parts.push(it.time);
    if (it.seconds > 0) parts.push(`${it.seconds.toFixed(1)} s`);
    return parts.join(' · ');
  }

  // Kept between change checks: new rows each time would pop the dots in again.
  private rowsKey = '';
  private rowsCache: EventRow[] = [];

  get rows(): EventRow[] {
    const d = this.data;
    const key = d ? JSON.stringify([d.obstructive, d.central, d.hypopneas, d.unclassified, d.reras]) : '';
    if (key !== this.rowsKey) { this.rowsKey = key; this.rowsCache = this.buildRows(); }
    return this.rowsCache;
  }

  private dotsCache = new Map<number, number[]>();

  private buildRows(): EventRow[] {
    const d = this.data;
    if (!d) return [];
    const of = (k: EventRowKey) => this.items.filter(i => i.row === k);
    const row = (k: EventRowKey, count: number): EventRow => ({ ...ROW_LOOK[k], count, items: of(k) });
    const rows: EventRow[] = [row('obstructive', d.obstructive), row('central', d.central), row('hypopneas', d.hypopneas)];
    if (d.unclassified > 0) rows.push(row('unclassified', d.unclassified));
    rows.push(row('reras', d.reras));
    return rows;
  }

  get total(): number { return this.rows.reduce((a, r) => a + r.count, 0); }

  /** The night's own lengths when its events carry them, else the stored figures. */
  get avgLen(): number {
    const t = this.timedItems;
    return t.length ? t.reduce((a, l) => a + l.seconds, 0) / t.length : (this.data?.avgEventDuration ?? 0);
  }
  get maxLen(): number {
    const t = this.timedItems;
    return t.length ? Math.max(...t.map(l => l.seconds)) : (this.data?.maxEventDuration ?? 0);
  }

  dots(n: number): number[] {
    let d = this.dotsCache.get(n);
    if (!d) { d = Array.from({ length: n }, (_, i) => i); this.dotsCache.set(n, d); }
    return d;
  }

  /** Along the 0 to 30 s strip, as a percent; past 30 s at the end. */
  pos(seconds: number): number { return Math.min(100, Math.max(0, (seconds / 30) * 100)); }

  /** The longest event's colour: green under 10 s, amber to 20 s, red past it (the app's). */
  lenColor(seconds: number): string {
    return seconds < 10 ? TONE.good : seconds < 20 ? TONE.watch : TONE.high;
  }
}
