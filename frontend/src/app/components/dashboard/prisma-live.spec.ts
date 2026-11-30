// The prisma's live card: which figures show and when to ask again.
// `npm test` runs it with Node's own test runner.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  PRISMA_LIVE_IDLE_MS, PRISMA_LIVE_STREAMING_MS,
  prismaLiveFigures, prismaLiveIsStale, prismaLiveNextPollMs,
} from './prisma-live.ts';

test('nothing shows until the blower runs', () => {
  assert.deepEqual(prismaLiveFigures({ enabled: true, streaming: false }), []);
  assert.deepEqual(prismaLiveFigures(null), []);
});

test('the figures show in the card order, rounded, pressure in hPa', () => {
  const f = prismaLiveFigures({ enabled: true, streaming: true, pressure_hpa: 6.04, leak: 12.4, breath_rate: 14,
                                mask_level: 2 });
  assert.deepEqual(f.map((x) => x.key), ['pressure_hpa', 'leak', 'breath_rate', 'mask_level']);
  assert.equal(f[0].value, '6.0');
  assert.equal(f[0].unit, 'hPa');
  assert.equal(f[1].value, '12');
  assert.equal(f[1].unit, '');   // the leak's unit is not confirmed: none is claimed
});

test('a figure the machine did not send is left out', () => {
  const f = prismaLiveFigures({ enabled: true, streaming: true, pressure_hpa: 6, leak: null });
  assert.deepEqual(f.map((x) => x.key), ['pressure_hpa']);
});

test('asks quickly while streaming, slowly otherwise, never without the prisma', () => {
  assert.equal(prismaLiveNextPollMs({ enabled: false, streaming: false }), null);
  assert.equal(prismaLiveNextPollMs({ enabled: true, streaming: true }), PRISMA_LIVE_STREAMING_MS);
  assert.equal(prismaLiveNextPollMs({ enabled: true, streaming: false }), PRISMA_LIVE_IDLE_MS);
  assert.equal(prismaLiveNextPollMs(null, { enabled: true, streaming: true }), PRISMA_LIVE_STREAMING_MS);
});

test('old figures go stale', () => {
  const t = 1_000_000;
  assert.equal(prismaLiveIsStale({ enabled: true, streaming: true, age_s: 1 }, t, t), false);
  assert.equal(prismaLiveIsStale({ enabled: true, streaming: true, age_s: 1 }, t, t + 12_000), true);
});
