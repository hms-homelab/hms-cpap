// CpapDash ticket 191: the time-in-apnea gauge's split by type.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { apneaTimeByType, apneaShort, storedApneaTime } from './apnea-time.ts';

const ev = (event_type: string, duration_seconds: number | string) => ({ event_type, duration_seconds });

test('splits the apnea time by type, OA, CA, UA, clear airway, never hypopneas', () => {
  const r = apneaTimeByType([
    ev('Apnea', 30), ev('Obstructive', 20), ev('Obstructive', '40'),
    ev('Hypopnea', 30), ev('Clear Airway', 10),
  ]);
  assert.deepEqual(r.map(s => [s.type, s.seconds]), [
    ['Obstructive', 60], ['Apnea', 30], ['Clear Airway', 10],
  ]);
});

test('a length of -1 (not known) counts as nothing', () => {
  assert.deepEqual(apneaTimeByType([ev('Central', -1)]), []);
  assert.deepEqual(apneaTimeByType(null), []);
});

test('says it as the CpapDash app: seconds, minutes, then hours and minutes', () => {
  assert.equal(apneaShort(45), '45 s');
  assert.equal(apneaShort(720), '12 min');
  assert.equal(apneaShort(3540), '59 min');
  assert.equal(apneaShort(3860), '1 h 4 min');
  assert.equal(apneaShort(7200), '2 h 0 min');
});

test('with no event lengths, the sessions stored percent gives the night, weighted by hours', () => {
  const r = storedApneaTime([
    { time_in_apnea_percent: '2', duration_hours: '6' },
    { time_in_apnea_percent: 5, duration_hours: 2 },
  ]);
  assert.ok(r);
  assert.equal(Math.round(r!.seconds), Math.round((0.12 + 0.1) * 3600));   // 0.22 h
  assert.equal(r!.percent.toFixed(2), '2.75');                             // 0.22 of 8 h
});

test('no stored percent, no hours, or no apnea at all is nothing', () => {
  assert.equal(storedApneaTime(null), null);
  assert.equal(storedApneaTime([{ time_in_apnea_percent: null, duration_hours: 7 }]), null);
  assert.equal(storedApneaTime([{ time_in_apnea_percent: 3, duration_hours: 0 }]), null);
  assert.equal(storedApneaTime([{ time_in_apnea_percent: 0, duration_hours: 7 }]), null);
});
