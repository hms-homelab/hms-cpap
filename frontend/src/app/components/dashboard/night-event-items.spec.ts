// The Sleep events card's dots as the night's own events.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { nightEventItems } from './night-event-items.ts';

const ev = (event_type: string, event_timestamp: string, duration_seconds: number | string = 0) =>
  ({ event_type, event_timestamp, duration_seconds });

test('dot k of a row is the k-th event of its type, in the night\'s order', () => {
  const items = nightEventItems([
    ev('Hypopnea', '2026-12-10 01:10:00'), ev('Obstructive', '2026-12-09 23:40:00', '14'),
    ev('Obstructive', '2026-12-10 02:05:30', 22.5), ev('RERA', '2026-12-10 00:15:00'),
  ]);
  assert.deepEqual(items.map(i => [i.row, i.time]), [
    ['obstructive', '23:40'], ['reras', '00:15'], ['hypopneas', '01:10'], ['obstructive', '02:05'],
  ]);
  assert.deepEqual(items.map(i => i.idx), [0, 1, 2, 3]);
  assert.equal(items.filter(i => i.row === 'obstructive')[1].seconds, 22.5);
});

test('an untimed event has no length; a RERA is hollow; clear airway is drawn as central', () => {
  const items = nightEventItems([
    ev('Hypopnea', '2026-12-10 01:00:00', 0), ev('RERA', '2026-12-10 01:01:00', -1),
    ev('Clear Airway', '2026-12-10 01:02:00', 12), ev('Apnea', '2026-12-10 01:03:00', 11),
  ]);
  assert.equal(items[0].seconds, 0);
  assert.equal(items[1].hollow, true);
  assert.equal(items[2].row, 'central');
  assert.equal(items[3].row, 'unclassified');
});

test('types the card does not draw are left out; no events is nothing', () => {
  assert.deepEqual(nightEventItems([ev('Large Leak', '2026-12-10 01:00:00', 60)]), []);
  assert.deepEqual(nightEventItems(null), []);
});
