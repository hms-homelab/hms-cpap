// CpapDash ticket 191: the time-in-apnea gauge's split by type.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { apneaTimeByType, apneaShort } from './apnea-time.ts';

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

test('says seconds under a minute, else whole minutes', () => {
  assert.equal(apneaShort(45), '45 s');
  assert.equal(apneaShort(720), '12 min');
});
