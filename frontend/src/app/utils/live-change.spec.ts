// SDD-092: the change stream's URL and frames.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { liveUrl, parseChange } from './live-change.ts';

test('the stream is asked for under <base href>, so Ingress reaches it', () => {
  assert.equal(liveUrl('http://hms.local:8893/'), 'http://hms.local:8893/api/live');
  assert.equal(
    liveUrl('http://ha.local:8123/api/hassio_ingress/AbC123/'),
    'http://ha.local:8123/api/hassio_ingress/AbC123/api/live',
  );
});

test('a frame names its kind and the ids, nothing else is needed', () => {
  assert.deepEqual(parseChange('{"kind":"night","device_id":"23243570851","date":"20261204"}'),
    { kind: 'night', device_id: '23243570851', date: '20261204' });
  assert.deepEqual(parseChange('{"kind":"report","report_id":"7"}'), { kind: 'report', report_id: '7' });
});

test('anything that is not a change is ignored', () => {
  assert.equal(parseChange('not json'), null);
  assert.equal(parseChange('{"no":"kind"}'), null);
  assert.equal(parseChange('null'), null);
  assert.equal(parseChange('"night"'), null);
  assert.equal(parseChange('{"kind":3}'), null);
});
