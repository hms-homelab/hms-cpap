// A tab from an older build reloads itself, once (stale-build.ts).

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  STALE_RELOAD_KEY,
  STALE_RELOAD_WINDOW_MS,
  claimStaleReload,
  isStaleBuildError,
  reloadUrl,
} from './stale-build.ts';

function memory(initial: Record<string, string> = {}) {
  const m = new Map(Object.entries(initial));
  return {
    getItem: (k: string) => (m.has(k) ? m.get(k)! : null),
    setItem: (k: string, v: string) => void m.set(k, v),
    map: m,
  };
}

test('each engine\'s failed script load reads as a stale build', () => {
  assert.ok(isStaleBuildError(new TypeError('Importing a module script failed.')));
  assert.ok(
    isStaleBuildError(
      new TypeError('Failed to fetch dynamically imported module: http://h:8893/chunk-ABC.js'),
    ),
  );
  assert.ok(isStaleBuildError(new TypeError('error loading dynamically imported module: x')));
  assert.ok(
    isStaleBuildError(
      "Failed to load module script: Expected a JavaScript module script but the server responded with a MIME type of \"application/json\". 'application/json' is not a valid JavaScript MIME type.",
    ),
  );
});

test('any other error is left alone', () => {
  assert.equal(isStaleBuildError(new Error('Http failure response for /api/config: 500')), false);
  assert.equal(isStaleBuildError(undefined), false);
  assert.equal(isStaleBuildError(null), false);
  assert.equal(isStaleBuildError({ message: 'Importing a module script failed' }), false);
});

test('the first failure reloads and is remembered', () => {
  const s = memory();
  assert.equal(claimStaleReload(s, 1_000_000), true);
  assert.equal(s.map.get(STALE_RELOAD_KEY), '1000000');
});

test('a second failure within the minute does not reload again', () => {
  const s = memory();
  assert.equal(claimStaleReload(s, 1_000_000), true);
  assert.equal(claimStaleReload(s, 1_000_000 + STALE_RELOAD_WINDOW_MS - 1), false);
});

test('a failure after the minute is a new old tab, and reloads', () => {
  const s = memory({ [STALE_RELOAD_KEY]: '1000000' });
  assert.equal(claimStaleReload(s, 1_000_000 + STALE_RELOAD_WINDOW_MS), true);
});

test('a garbled record does not block the reload', () => {
  assert.equal(claimStaleReload(memory({ [STALE_RELOAD_KEY]: 'x' }), 5), true);
});

test('no storage, or storage that throws, never reloads', () => {
  assert.equal(claimStaleReload(null, 1), false);
  const throwing = {
    getItem: () => {
      throw new Error('denied');
    },
    setItem: () => {},
  };
  assert.equal(claimStaleReload(throwing, 1), false);
});

test('the reload goes to the route that failed, under <base href>', () => {
  assert.equal(reloadUrl('http://hms.local:8893/', '/sessions/2026-12-07'), 'http://hms.local:8893/sessions/2026-12-07');
  assert.equal(
    reloadUrl('http://ha.local:8123/api/hassio_ingress/AbC/', '/oximetry?date=2026-12-07'),
    'http://ha.local:8123/api/hassio_ingress/AbC/oximetry?date=2026-12-07',
  );
  assert.equal(reloadUrl('http://hms.local:8893/', '/'), 'http://hms.local:8893/');
});
