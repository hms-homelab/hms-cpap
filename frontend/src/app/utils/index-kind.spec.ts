// SDD-024 and SDD-085: what a night's index may be called, and whether a
// night is a prisma's summary-only one. `npm test` runs it with Node's runner.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { indexLabelKey, isGradable, isMachineSummaryNight, isSummaryOnlyNight } from './index-kind.ts';

test('a prisma Bluetooth night and an STR-only day are summary only, nothing else is', () => {
  assert.equal(isSummaryOnlyNight({ night_source: 'prisma_ble' }), true);
  assert.equal(isSummaryOnlyNight({ night_source: 'str' }), true);   // SDD-106
  assert.equal(isSummaryOnlyNight({ night_source: null }), false);
  assert.equal(isSummaryOnlyNight({}), false);
  assert.equal(isSummaryOnlyNight(null), false);
});

test('only the STR-only day is the machine\'s summary (it has its AHI)', () => {
  assert.equal(isMachineSummaryNight({ night_source: 'str' }), true);
  assert.equal(isMachineSummaryNight({ night_source: 'prisma_ble' }), false);
  assert.equal(isMachineSummaryNight({ night_source: null }), false);
  assert.equal(isMachineSummaryNight(null), false);
});

test('an ungraded row is an apnea index; a row with no kind is an AHI', () => {
  assert.equal(indexLabelKey({ index_kind: 'ungraded' }), 'metric.apneaIndex');
  assert.equal(indexLabelKey({}), 'metric.ahi');
  assert.equal(isGradable({ index_kind: 'ungraded' }), false);
  assert.equal(isGradable(null), true);
});
