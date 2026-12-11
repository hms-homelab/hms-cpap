// SDD-098 7.3: what the pages draw of a watch's night. The server works the
// figures out (GET /api/watch/night/{date}); this only lays them out. Kept
// free of Angular so `npm test` can run it.

/** `asleep`: asleep, the stage not said (Health's plain "Asleep"). */
export type Stage = 'in_bed' | 'awake' | 'asleep' | 'core' | 'deep' | 'rem';

export interface StageSegment {
  stage: Stage;
  /** On the machine's wall clock: "YYYY-MM-DD HH:MM:SS". */
  start: string;
  end: string;
}

export interface WatchStages {
  source: string;
  other_sources?: string[];
  staged: boolean;
  start: string;
  end: string;
  in_bed_min?: number;
  span_min?: number;
  awake_min?: number;
  core_min?: number;
  deep_min?: number;
  rem_min?: number;
  asleep_min?: number;
  /** Asleep with the stage not said; absent when there was none. */
  unstaged_min?: number;
  pct?: { awake: number; core: number; deep: number; rem: number; asleep?: number };
  efficiency_pct?: number;
  deep_rem_share_pct?: number;
  segments?: StageSegment[];
}

export interface WatchReadings {
  source: string;
  /** The night has an oximeter recording: that is shown, not the watch. */
  superseded: boolean;
  first?: string;
  last?: string;
  spo2_count?: number;
  spo2_avg?: number;
  spo2_min?: number;
  hr_count?: number;
  hr_avg?: number;
  hr_min?: number;
  hr_max?: number;
  resp_count?: number;
  resp_avg?: number;
  resp_min?: number;
  resp_max?: number;
  /** [wall clock, breaths a minute] */
  resp?: [string, number][];
}

export interface WatchNight {
  sleep_day: string;
  stages: WatchStages | null;
  readings: WatchReadings | null;
}

/** Top to bottom, as a hypnogram reads. */
export const STAGE_ROWS: Stage[] = ['awake', 'rem', 'core', 'deep'];

/** The rows of a night that has asleep with no stage: its own row, under awake. */
export const STAGE_ROWS_WITH_UNSTAGED: Stage[] = ['awake', 'asleep', 'rem', 'core', 'deep'];

/** One colour per stage (Albin, 2026-12-10: "add some color to the stages"). */
export const STAGE_COLORS: Record<Stage, string> = {
  awake: '#f59e0b',
  asleep: '#a78bfa',
  rem: '#38bdf8',
  core: '#6366f1',
  deep: '#4338ca',
  in_bed: '#94a3b8',
};

/** A stage's label key ("asleep" is "Asleep, no stage", not the night's total). */
export function stageLabelKey(stage: Stage): string {
  return stage === 'asleep' ? 'watch.stages.unstaged' : 'watch.stages.' + stage;
}

/** A wall-clock text as milliseconds on one fixed axis (read as if UTC). */
export function wallMs(text: string | null | undefined): number {
  if (!text) return NaN;
  return Date.parse(text.replace(' ', 'T') + 'Z');
}

/** "22:10" of a wall-clock text. */
export function wallClock(text: string | null | undefined): string {
  return text && text.length >= 16 ? text.substring(11, 16) : '';
}

/** A gap of more than a minute breaks the line. */
const BREAK_MS = 60_000;
export const HYPNO_ROW = 24;
export const HYPNO_WIDTH = 1000;

export interface Hypnogram {
  rows: Stage[];
  start: number;
  end: number;
  /** One SVG path: a stepped line, the thin thread between the stages. */
  path: string;
  /** Each segment as a bar on its row, in its stage's colour. */
  blocks: { stage: Stage; x: number; w: number; y: number; color: string }[];
  height: number;
}

/**
 * The hypnogram: rows Awake, REM, Core, Deep top to bottom (In bed alone for
 * a source with no stages), one stepped line between them.
 */
export function hypnogram(segments: StageSegment[] | null | undefined): Hypnogram | null {
  const segs = (segments ?? [])
    .map(s => ({ stage: s.stage, s: wallMs(s.start), e: wallMs(s.end) }))
    .filter(x => Number.isFinite(x.s) && Number.isFinite(x.e) && x.e > x.s)
    .sort((a, b) => a.s - b.s);
  if (!segs.length) return null;
  const inBedOnly = segs.every(x => x.stage === 'in_bed');
  const rows: Stage[] = inBedOnly ? ['in_bed']
    : segs.some(x => x.stage === 'asleep') ? STAGE_ROWS_WITH_UNSTAGED : STAGE_ROWS;
  const drawn = inBedOnly ? segs : segs.filter(x => x.stage !== 'in_bed');
  const start = Math.min(...drawn.map(x => x.s));
  const end = Math.max(...drawn.map(x => x.e));
  const span = Math.max(1, end - start);
  const x = (t: number) => Math.round(((t - start) / span) * HYPNO_WIDTH * 10) / 10;
  const y = (st: Stage) => (rows.indexOf(st) + 0.5) * HYPNO_ROW;
  let path = '';
  let prevEnd = -Infinity;
  for (const g of drawn) {
    const cmd = g.s - prevEnd > BREAK_MS ? 'M' : 'L';
    path += `${cmd}${x(g.s)} ${y(g.stage)} L${x(g.e)} ${y(g.stage)} `;
    prevEnd = Math.max(prevEnd, g.e);
  }
  const blocks = drawn.map(g => ({
    stage: g.stage,
    x: x(g.s),
    w: Math.max(1, Math.round((x(g.e) - x(g.s)) * 10) / 10),
    y: rows.indexOf(g.stage) * HYPNO_ROW,
    color: STAGE_COLORS[g.stage],
  }));
  return { rows, start, end, path: path.trim(), blocks, height: rows.length * HYPNO_ROW };
}

/** Minutes as "3 h 05 min" or "45 min". */
export function hoursMinutes(min: number | null | undefined): string {
  const m = Math.max(0, Math.round(Number(min) || 0));
  if (m < 60) return `${m} min`;
  return `${Math.floor(m / 60)} h ${String(m % 60).padStart(2, '0')} min`;
}

/** Minutes as "7h 14m", the gauge's short form. */
export function hoursMinutesShort(min: number | null | undefined): string {
  const m = Math.max(0, Math.round(Number(min) || 0));
  return `${Math.floor(m / 60)}h ${String(m % 60).padStart(2, '0')}m`;
}

/** A percent with one decimal, '-' when there is none. */
export function pct1(v: number | null | undefined): string {
  return v == null || !(v >= 0) ? '-' : `${(Math.round(v * 10) / 10).toFixed(1)}%`;
}

/** The staged rows of a night, with minutes and percent; asleep with no stage
 *  gets its row only when the night has it. */
export function stageRows(f: WatchStages | null | undefined): { stage: Stage; min: number; pct: number }[] {
  if (!f?.staged) return [];
  const rows = (f.unstaged_min ?? 0) > 0 ? STAGE_ROWS_WITH_UNSTAGED : STAGE_ROWS;
  return rows.map(stage => ({
    stage,
    min: Number(stage === 'asleep' ? f.unstaged_min : (f as any)[`${stage}_min`]) || 0,
    pct: Number(f.pct?.[stage as 'awake' | 'core' | 'deep' | 'rem' | 'asleep']) || 0,
  }));
}

// ── The dashboard's three gauges ────────────────────────────────────────────

export type Band = 'low' | 'middle' | 'high';

/** A gauge's scale: its ends, and where low ends and high begins. */
export interface GaugeScale {
  min: number;
  max: number;
  lowBelow: number;
  highFrom: number;
}

/** Asleep, in hours: under 6 low, 6 to 7 middle, 7 and over high. */
export const ASLEEP_SCALE: GaugeScale = { min: 0, max: 10, lowBelow: 6, highFrom: 7 };
/** Efficiency, percent: under 80 low, 80 to 85 middle, 85 and over high. */
export const EFFICIENCY_SCALE: GaugeScale = { min: 50, max: 100, lowBelow: 80, highFrom: 85 };
/** Deep + REM share, percent: under 30 low, 30 to 40 middle, 40 and over high. */
export const SHARE_SCALE: GaugeScale = { min: 0, max: 70, lowBelow: 30, highFrom: 40 };

export const BAND_COLORS: Record<Band, string> = { low: '#f59e0b', middle: '#94a3b8', high: '#4ade80' };

export function bandOf(value: number, scale: GaugeScale): Band {
  if (value < scale.lowBelow) return 'low';
  return value >= scale.highFrom ? 'high' : 'middle';
}

/** Where a value sits on the scale, 0 to 1; past an end it pins there. */
export function gaugeFraction(value: number, scale: GaugeScale): number {
  const f = (value - scale.min) / (scale.max - scale.min);
  return Math.max(0, Math.min(1, f));
}

// ── Trends ──────────────────────────────────────────────────────────────────

export type TrendFigure = 'deep' | 'core' | 'rem' | 'awake' | 'efficiency' | 'share';
export const TREND_FIGURES: TrendFigure[] = ['deep', 'core', 'rem', 'awake', 'efficiency', 'share'];

/** One figure per night with stages (in-bed-only nights left out). */
export function trendSeries(nights: WatchNight[] | null | undefined, fig: TrendFigure):
    { day: string; value: number | null }[] {
  return (nights ?? []).filter(n => n.stages?.staged).map(n => {
    const s = n.stages!;
    let v: number | undefined;
    if (fig === 'efficiency') v = s.efficiency_pct;
    else if (fig === 'share') v = s.deep_rem_share_pct;
    else v = (s as any)[`${fig}_min`];
    return { day: n.sleep_day, value: v == null || !(v >= 0) ? null : Number(v) };
  });
}

export type ReadingFigure = 'spo2' | 'hr' | 'resp';
export const READING_FIGURES: ReadingFigure[] = ['spo2', 'hr', 'resp'];

/** A nightly average per night that has the watch's readings to show. */
export function readingSeries(nights: WatchNight[] | null | undefined, fig: ReadingFigure):
    { day: string; value: number | null }[] {
  return (nights ?? []).filter(n => n.readings && !n.readings.superseded).map(n => {
    const v = (n.readings as any)[`${fig}_avg`];
    return { day: n.sleep_day, value: v == null || !(v > 0) ? null : Number(v) };
  });
}

/** The simple mean of a series over the nights that state it, one decimal. */
export function meanOf(series: { value: number | null }[]): number | null {
  const v = series.map(s => s.value).filter((x): x is number => x != null);
  if (!v.length) return null;
  return Math.round((v.reduce((a, b) => a + b, 0) / v.length) * 10) / 10;
}

/** True when the night has anything of the watch's to show. */
export function hasWatch(n: WatchNight | null | undefined): boolean {
  return !!n && (!!n.stages || (!!n.readings && !n.readings.superseded));
}
