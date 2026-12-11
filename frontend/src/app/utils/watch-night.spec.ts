// SDD-098 7.3: the watch's night as the pages lay it out.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  ASLEEP_SCALE, EFFICIENCY_SCALE, SHARE_SCALE, bandOf, gaugeFraction, hasWatch, hoursMinutes,
  hoursMinutesShort, hypnogram, meanOf, pct1, readingSeries, stageLabelKey, stageRows, trendSeries, wallClock,
  type StageSegment, type WatchNight,
} from './watch-night.ts';

const seg = (stage: StageSegment['stage'], start: string, end: string): StageSegment =>
  ({ stage, start: `2026-12-08 ${start}:00`, end: `2026-12-08 ${end}:00` });

test('the hypnogram is one stepped line over four rows', () => {
  const h = hypnogram([seg('core', '22:00', '22:30'), seg('deep', '22:30', '23:00'), seg('awake', '23:00', '23:10')])!;
  assert.deepEqual(h.rows, ['awake', 'rem', 'core', 'deep']);
  assert.equal(h.height, 96);
  // Core is the third row (y 60), deep the fourth (84), awake the first (12).
  assert.equal(h.path, 'M0 60 L428.6 60 L428.6 84 L857.1 84 L857.1 12 L1000 12');
  // Each stage is a bar on its own row, in its own colour.
  assert.deepEqual(h.blocks.map(b => [b.stage, b.x, b.w, b.y]),
    [['core', 0, 428.6, 48], ['deep', 428.6, 428.5, 72], ['awake', 857.1, 142.9, 0]]);
  assert.equal(new Set(h.blocks.map(b => b.color)).size, 3);
});

test('asleep with no stage gets its own row, under awake, only when the night has it', () => {
  const h = hypnogram([seg('asleep', '22:00', '23:00'), seg('core', '23:00', '23:30')])!;
  assert.deepEqual(h.rows, ['awake', 'asleep', 'rem', 'core', 'deep']);
  assert.equal(h.blocks[0].color, '#a78bfa');
  assert.equal(stageLabelKey('asleep'), 'watch.stages.unstaged');
  assert.equal(stageLabelKey('rem'), 'watch.stages.rem');
  const rows = stageRows({ source: 'W', staged: true, start: '', end: '', unstaged_min: 60, core_min: 30,
                           pct: { awake: 0, core: 33.3, deep: 0, rem: 0, asleep: 66.7 } });
  assert.deepEqual(rows.map(r => r.stage), ['awake', 'asleep', 'rem', 'core', 'deep']);
  assert.deepEqual(rows[1], { stage: 'asleep', min: 60, pct: 66.7 });
  assert.deepEqual(stageRows({ source: 'W', staged: true, start: '', end: '', core_min: 30 }).map(r => r.stage),
                   ['awake', 'rem', 'core', 'deep']);
});

test('a gap of more than a minute starts a new line', () => {
  const h = hypnogram([seg('core', '22:00', '22:30'), seg('rem', '22:40', '23:00')])!;
  assert.equal(h.path.match(/M/g)!.length, 2);
});

test('a source with stages is not drawn by its in-bed rows; in bed alone is one row', () => {
  const both = hypnogram([seg('in_bed', '21:00', '23:30'), seg('core', '22:00', '23:00')])!;
  assert.deepEqual(both.rows, ['awake', 'rem', 'core', 'deep']);
  assert.equal(both.path, 'M0 60 L1000 60');
  const alone = hypnogram([seg('in_bed', '21:00', '23:30')])!;
  assert.deepEqual(alone.rows, ['in_bed']);
  assert.equal(hypnogram([]), null);
  assert.equal(hypnogram(null), null);
});

test('durations, percents and clocks print as the page shows them', () => {
  assert.equal(hoursMinutes(185), '3 h 05 min');
  assert.equal(hoursMinutes(45), '45 min');
  assert.equal(hoursMinutesShort(434), '7h 14m');
  assert.equal(pct1(96.44), '96.4%');
  assert.equal(pct1(undefined), '-');
  assert.equal(wallClock('2026-12-08 22:10:00'), '22:10');
  assert.equal(wallClock(''), '');
});

test('the four staged rows carry minutes and percent; in bed only has none', () => {
  const rows = stageRows({
    source: 'W', staged: true, start: '', end: '', awake_min: 16, rem_min: 130, core_min: 234, deep_min: 70,
    pct: { awake: 3.6, rem: 28.9, core: 52, deep: 15.6 },
  });
  assert.deepEqual(rows.map(r => r.stage), ['awake', 'rem', 'core', 'deep']);
  assert.deepEqual(rows[1], { stage: 'rem', min: 130, pct: 28.9 });
  assert.deepEqual(stageRows({ source: 'P', staged: false, start: '', end: '' }), []);
});

test('the gauges band as decided: asleep 6 and 7 h, efficiency 80 and 85, share 30 and 40', () => {
  assert.equal(bandOf(5.9, ASLEEP_SCALE), 'low');
  assert.equal(bandOf(6, ASLEEP_SCALE), 'middle');
  assert.equal(bandOf(7, ASLEEP_SCALE), 'high');
  assert.equal(bandOf(79.9, EFFICIENCY_SCALE), 'low');
  assert.equal(bandOf(80, EFFICIENCY_SCALE), 'middle');
  assert.equal(bandOf(85, EFFICIENCY_SCALE), 'high');
  assert.equal(bandOf(29.9, SHARE_SCALE), 'low');
  assert.equal(bandOf(30, SHARE_SCALE), 'middle');
  assert.equal(bandOf(40, SHARE_SCALE), 'high');
});

test('a value past the scale pins at its end', () => {
  assert.equal(gaugeFraction(12, ASLEEP_SCALE), 1);
  assert.equal(gaugeFraction(-1, ASLEEP_SCALE), 0);
  assert.equal(gaugeFraction(75, EFFICIENCY_SCALE), 0.5);
});

const night = (day: string, staged: boolean, superseded: boolean): WatchNight => ({
  sleep_day: day,
  stages: { source: 'W', staged, start: '', end: '', deep_min: 60, efficiency_pct: 90, deep_rem_share_pct: 40 },
  readings: { source: 'W', superseded, spo2_avg: 95, hr_avg: 58, resp_avg: 14.2 },
});

test('the stage trend leaves out in-bed-only nights; the readings trend a night with a ring', () => {
  const nights = [night('2026-12-06', true, false), night('2026-12-07', false, false), night('2026-12-08', true, true)];
  assert.deepEqual(trendSeries(nights, 'deep').map(p => p.day), ['2026-12-06', '2026-12-08']);
  assert.equal(trendSeries(nights, 'efficiency')[0].value, 90);
  assert.deepEqual(readingSeries(nights, 'spo2').map(p => p.day), ['2026-12-06', '2026-12-07']);
  assert.equal(readingSeries(nights, 'resp')[0].value, 14.2);
  assert.equal(meanOf([{ value: 1 }, { value: null }, { value: 2 }]), 1.5);
  assert.equal(meanOf([{ value: null }]), null);
});

test('a night has something of the watch to show with stages, or readings no ring replaced', () => {
  assert.equal(hasWatch(null), false);
  assert.equal(hasWatch({ sleep_day: 'd', stages: null, readings: null }), false);
  assert.equal(hasWatch({ sleep_day: 'd', stages: null, readings: { source: 'W', superseded: true } }), false);
  assert.equal(hasWatch({ sleep_day: 'd', stages: null, readings: { source: 'W', superseded: false } }), true);
  assert.equal(hasWatch(night('d', true, true)), true);
});
