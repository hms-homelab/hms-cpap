// SDD-107 D4, D6: the Settings line for the O2 ring's source, and the D4 offer.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { muleRingToSwitchOff, o2RingSourceLine } from './o2-ring-source.ts';

test('a Mule & Miner source names its serial', () => {
  assert.deepEqual(o2RingSourceLine({ source: 'mule', serial: 'FE-C3-00000105' }),
    { key: 'settings.o2ring.sourceMule', params: { serial: 'FE-C3-00000105' } });
});

test('direct Bluetooth and an address each have their line', () => {
  assert.equal(o2RingSourceLine({ source: 'ble' })?.key, 'settings.o2ring.sourceBle');
  assert.deepEqual(o2RingSourceLine({ source: 'url', url: 'http://192.168.2.20' }),
    { key: 'settings.o2ring.sourceUrl', params: { address: 'http://192.168.2.20' } });
});

test('nothing set and no Mule & Miner: the none line; no view: no line', () => {
  assert.equal(o2RingSourceLine({ source: 'none' })?.key, 'settings.o2ring.sourceNone');
  assert.equal(o2RingSourceLine(null), null);
});

test('D7: a source switched off in Settings says so, rather than that nothing is set', () => {
  assert.equal(o2RingSourceLine({ source: 'none', policy: 'off' })?.key, 'settings.o2ring.sourceOffHint');
  assert.equal(o2RingSourceLine({ source: 'none', policy: 'set' })?.key, 'settings.o2ring.sourceNone');
});

test('D4: the offer appears only when this host reads over Bluetooth and a Mule ring is on', () => {
  assert.equal(muleRingToSwitchOff({ source: 'ble', mule_ring_on: ['FE-C3-00000105'] }), 'FE-C3-00000105');
  assert.equal(muleRingToSwitchOff({ source: 'ble', mule_ring_on: [] }), '');
  assert.equal(muleRingToSwitchOff({ source: 'mule', serial: 'FE-C3-00000105', mule_ring_on: ['FE-C3-00000105'] }), '');
  assert.equal(muleRingToSwitchOff({ source: 'url', url: 'http://x' }), '');
  assert.equal(muleRingToSwitchOff(null), '');
});
