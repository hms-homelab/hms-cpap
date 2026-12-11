import { Component, Input, OnChanges } from '@angular/core';
import { CommonModule } from '@angular/common';
import { TranslatePipe } from '@ngx-translate/core';
import {
  HYPNO_WIDTH, Hypnogram, STAGE_COLORS, Stage, stageLabelKey, WatchStages, hoursMinutes, hypnogram, pct1, stageRows, wallClock,
} from '../../utils/watch-night';

/**
 * SDD-098 7.3: the night's sleep stages as a chart. A hypnogram (one stepped
 * line over the rows Awake, REM, Core, Deep, on the machine's clock), the
 * minutes and percent per stage, the efficiency and the deep and REM share,
 * and who recorded them. The server works the figures out; a night with
 * nothing to draw shows nothing at all.
 */
@Component({
  selector: 'app-sleep-stages-strip',
  standalone: true,
  imports: [CommonModule, TranslatePipe],
  template: `
    @if (hyp) {
      <section class="stages" [class.bare]="bare" data-testid="sleep-stages-strip">
        @if (!bare) {
          <h3>{{ 'watch.stages.title' | translate }}</h3>
          <p class="source" data-testid="sleep-stages-source">{{ 'watch.stages.source' | translate:{ source: stages!.source } }}</p>
        }
        <div class="hyp" [style.--rows]="hyp.rows.length">
          <div class="labels">
            @for (row of hyp.rows; track row) {
              <div class="label"><span class="dot" [style.background]="colors[row]"></span>{{ labelKey(row) | translate }}</div>
            }
          </div>
          <svg class="plot" [attr.viewBox]="'0 0 ' + width + ' ' + hyp.height" preserveAspectRatio="none"
               role="img" [attr.aria-label]="'watch.stages.hypnogram' | translate">
            @for (row of hyp.rows; track row; let i = $index) {
              <rect x="0" [attr.y]="i * 24 + 3" [attr.width]="width" height="18" class="lane" />
            }
            <path [attr.d]="hyp.path" class="line" data-testid="hypnogram-line" />
            @for (b of hyp.blocks; track $index) {
              <rect [attr.x]="b.x" [attr.y]="b.y + 5" [attr.width]="b.w" height="14" rx="2"
                    [attr.fill]="b.color" class="block" [attr.data-stage]="b.stage" />
            }
          </svg>
          <div></div>
          <div class="axis">
            <span>{{ startClock }}</span>
            <span>{{ endClock }}</span>
          </div>
        </div>

        @if (stages?.staged && !bare) {
          <div class="figs" data-testid="sleep-stages-figures">
            <table>
              <thead>
                <tr>
                  <th>{{ 'watch.stages.stage' | translate }}</th>
                  <th>{{ 'watch.stages.duration' | translate }}</th>
                  <th>{{ 'watch.stages.share' | translate }}</th>
                </tr>
              </thead>
              <tbody>
                @for (r of rows; track r.stage) {
                  <tr [attr.data-stage]="r.stage">
                    <td><span class="dot" [style.background]="colors[r.stage]"></span>{{ labelKey(r.stage) | translate }}</td>
                    <td>{{ hm(r.min) }}</td>
                    <td>{{ pct(r.pct) }}</td>
                  </tr>
                }
              </tbody>
            </table>
            <dl>
              <div><dt>{{ 'watch.stages.asleep' | translate }}</dt><dd>{{ hm(stages!.asleep_min) }}</dd></div>
              <div><dt>{{ 'watch.stages.span' | translate }}</dt><dd>{{ hm(stages!.span_min) }}</dd></div>
              <div data-testid="sleep-stages-efficiency"><dt>{{ 'watch.stages.efficiency' | translate }}</dt><dd>{{ pct(stages!.efficiency_pct) }}</dd></div>
              @if (stages!.deep_rem_share_pct != null) {
                <div><dt>{{ 'watch.stages.deepRemShare' | translate }}</dt><dd>{{ pct(stages!.deep_rem_share_pct) }}</dd></div>
              }
            </dl>
          </div>
        }
        @if (!bare) {
          <p class="note" data-testid="sleep-stages-note">{{ 'watch.stages.note' | translate }}</p>
        }
      </section>
    }
  `,
  styles: [`
    .stages { margin: 16px 0; padding: 16px; border-radius: 12px; background: #1e1e2f; border: 1px solid #333; }
    .stages.bare { margin: 0; padding: 0; background: none; border: 0; }
    h3 { margin: 0 0 4px; font-size: 1rem; color: #e0e0e0; }
    .source { margin: 0 0 12px; font-size: 0.8rem; color: #888; overflow-wrap: anywhere; }
    .hyp { display: grid; grid-template-columns: max-content minmax(0, 1fr); gap: 6px 10px; }
    .labels { display: grid; grid-template-rows: repeat(var(--rows), 24px); align-items: center; }
    .label { font-size: 0.8rem; color: #aaa; }
    .plot { width: 100%; height: calc(var(--rows) * 24px); display: block; }
    .lane { fill: rgba(148,163,184,0.10); }
    /* The thin thread from one stage to the next; the stages themselves are the coloured bars. */
    .line { fill: none; stroke: #6b6f8f; stroke-width: 1.25; stroke-linejoin: round; vector-effect: non-scaling-stroke; }
    .dot { display: inline-block; width: 9px; height: 9px; border-radius: 50%; margin-right: 6px; }
    .axis { display: flex; justify-content: space-between; font-size: 0.75rem; color: #888; }
    .figs { display: flex; flex-wrap: wrap; gap: 12px 32px; margin-top: 14px; color: #e0e0e0; }
    table { border-collapse: collapse; font-size: 0.85rem; }
    th { text-align: left; font-weight: 500; color: #888; padding: 2px 16px 4px 0; }
    td { padding: 3px 16px 3px 0; font-variant-numeric: tabular-nums; }
    .figs > * { min-width: 0; }
    dl { margin: 0; display: grid; grid-template-columns: minmax(0, max-content) max-content; gap: 4px 16px; font-size: 0.85rem; align-content: start; }
    dl > div { display: contents; }
    dt { color: #888; }
    dd { margin: 0; white-space: nowrap; font-variant-numeric: tabular-nums; }
    .note { margin: 12px 0 0; font-size: 0.75rem; color: #777; }
    @media (max-width: 480px) {
      .stages { padding: 12px; }
      .figs { flex-direction: column; }
    }
  `],
})
export class SleepStagesStripComponent implements OnChanges {
  /** GET /api/watch/night/{date}'s "stages"; null while none. */
  @Input() stages: WatchStages | null = null;
  /** The line and its axis alone (the dashboard row has its own heading and figures). */
  @Input() bare = false;

  readonly width = HYPNO_WIDTH;
  readonly colors = STAGE_COLORS;
  readonly labelKey = stageLabelKey;
  readonly hm = hoursMinutes;
  readonly pct = pct1;
  hyp: Hypnogram | null = null;
  rows: { stage: Stage; min: number; pct: number }[] = [];
  startClock = '';
  endClock = '';

  ngOnChanges(): void {
    this.hyp = hypnogram(this.stages?.segments);
    this.rows = stageRows(this.stages);
    this.startClock = wallClock(this.stages?.start);
    this.endClock = wallClock(this.stages?.end);
  }
}
