// The session page's arrows. Run with `npm test` (Node's own test runner).

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { hasLaterNight, shiftNight } from './night-nav.ts';

test('a step is one calendar day, over a month and a year', () => {
  assert.equal(shiftNight('2026-11-30', 1), '2026-12-01');
  assert.equal(shiftNight('2027-01-01', -1), '2026-12-31');
  assert.equal(shiftNight('2028-02-28', 1), '2028-02-29');
});

test('a clock change does not leave the step where it was', () => {
  const was = process.env.TZ;
  try {
    for (const tz of ['America/Los_Angeles', 'Europe/Berlin', 'Pacific/Auckland', 'UTC']) {
      process.env.TZ = tz;
      for (const start of ['2026-03-01', '2026-10-20']) {
        let d = start;
        for (let i = 1; i <= 40; i++) {
          const next = shiftNight(d, 1);
          assert.ok(next > d, `${tz}: ${d} stepped to ${next}`);
          assert.equal(shiftNight(next, -1), d, tz);
          d = next;
        }
      }
    }
  } finally {
    if (was === undefined) delete process.env.TZ; else process.env.TZ = was;
  }
});

test('there is no step past the newest night', () => {
  assert.equal(hasLaterNight('2026-12-26', '2026-12-27'), true);
  assert.equal(hasLaterNight('2026-12-27', '2026-12-27'), false);
  assert.equal(hasLaterNight('2026-12-28', '2026-12-27'), false);
});

test('while the newest night is not known the step is allowed', () => {
  assert.equal(hasLaterNight('2026-12-27', ''), true);
});

test('a date that is not one stays as it is', () => {
  assert.equal(shiftNight('', 1), '');
});
