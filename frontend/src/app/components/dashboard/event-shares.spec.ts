// Key Metrics' Events row: each type's share of the night's events.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { withShares } from './event-shares.ts';

const row = (...v: number[]) => v.map((value, i) => ({ label: `T${i}`, value, color: '#000', pct: 0 }));

test('each type is its share of all events', () => {
  assert.deepEqual(withShares(row(1, 1, 2)).map(s => s.pct), [25, 25, 50]);
});

test('the shares always add up to 100, never 99 or 101', () => {
  const thirds = withShares(row(1, 1, 1)).map(s => s.pct);
  assert.equal(thirds.reduce((a, b) => a + b, 0), 100);
  const night = withShares(row(0.53, 0.4, 1.2, 0.13, 0.13)).map(s => s.pct);
  assert.equal(night.reduce((a, b) => a + b, 0), 100);
  // 22.2, 16.7, 50.2, 5.4, 5.4: the two largest remainders get the missing 2.
  assert.deepEqual(night, [22, 17, 50, 6, 5]);
});

test('a night with no events is all zero, not a division by zero', () => {
  assert.deepEqual(withShares(row(0, 0, 0)).map(s => s.pct), [0, 0, 0]);
});
