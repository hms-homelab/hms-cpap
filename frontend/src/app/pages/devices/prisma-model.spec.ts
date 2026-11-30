// SDD-085: the prisma card's pairing panel, link line and nights.
// `npm test` runs it with Node's own test runner.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  isPrismaCode, prismaLinkKey, prismaNightLines, prismaPairRunning, prismaPairView, prismaRefusalKey,
} from './prisma-model.ts';

test('each pairing state has its phase and line', () => {
  assert.deepEqual(prismaPairView({ pairing: { state: 'idle' } }), { phase: 'idle', key: '' });
  assert.equal(prismaPairView({ pairing: { state: 'scanning' } }).phase, 'working');
  assert.equal(prismaPairView({ pairing: { state: 'bonding' } }).phase, 'working');
  assert.deepEqual(prismaPairView({ pairing: { state: 'need_code' } }),
                   { phase: 'code', key: 'devices.prisma.codeQuestion' });
  assert.equal(prismaPairView({ pairing: { state: 'paired' } }).phase, 'paired');
  assert.equal(prismaPairView({ pairing: { state: 'key_refused' } }).key, 'devices.prisma.errKeyRefused');
  assert.equal(prismaPairView({ pairing: { state: 'code_refused' } }).key, 'devices.prisma.errCodeRefused');
  assert.equal(prismaPairView({ pairing: { state: 'something new' } }).key, 'devices.prisma.errGeneric');
  assert.equal(prismaPairView(null).phase, 'idle');
});

test('radio off is worded per computer', () => {
  assert.equal(prismaPairView({ backend: 'corebluetooth', pairing: { state: 'radio_off' } }).key,
               'devices.prisma.errRadioOffMac');
  assert.equal(prismaPairView({ backend: 'winrt', pairing: { state: 'radio_off' } }).key,
               'devices.prisma.errRadioOffWin');
  assert.equal(prismaPairView({ backend: 'bluez', pairing: { state: 'radio_off' } }).key,
               'devices.prisma.errRadioOff');
});

test('the page polls while a pairing runs, waiting for the code included', () => {
  assert.equal(prismaPairRunning({ pairing: { state: 'scanning' } }), true);
  assert.equal(prismaPairRunning({ pairing: { state: 'need_code' } }), true);
  assert.equal(prismaPairRunning({ pairing: { state: 'paired' } }), false);
  assert.equal(prismaPairRunning({ pairing: { state: 'not_found' } }), false);
});

test('refusals have their own lines', () => {
  assert.equal(prismaRefusalKey('needs_understood'), 'devices.prisma.errNeedsUnderstood');
  assert.equal(prismaRefusalKey('bad_code'), 'devices.prisma.errBadCode');
  assert.equal(prismaRefusalKey('busy'), 'devices.prisma.errBusy');
  assert.equal(prismaRefusalKey(undefined), 'devices.prisma.errGeneric');
});

test('the link line follows the link', () => {
  assert.equal(prismaLinkKey({ link: { state: 'connected', therapy: 'therapy' } }), 'devices.prisma.linkTherapy');
  assert.equal(prismaLinkKey({ link: { state: 'connected', therapy: 'idle' } }), 'devices.prisma.linkConnected');
  assert.equal(prismaLinkKey({ link: { state: 'away' } }), 'devices.prisma.linkAway');
  assert.equal(prismaLinkKey({ link: { state: 'pair_again' } }), 'devices.prisma.linkPairAgain');
  assert.equal(prismaLinkKey({ paired: false, link: { state: 'off' } }), 'devices.prisma.notPaired');
});

test('a code is four digits', () => {
  assert.equal(isPrismaCode('1234'), true);
  assert.equal(isPrismaCode(' 1234 '), true);
  assert.equal(isPrismaCode('123'), false);
  assert.equal(isPrismaCode('12a4'), false);
  assert.equal(isPrismaCode(null), false);
});

test('only summary-only nights are listed, newest first as the server gives them', () => {
  const lines = prismaNightLines({ nights: [
    { sleep_day: '2030-01-02', summary_only: true, usage_hours: 7.25, pressure_hpa: { median: 6.04 },
      leak: { median: 12.4 }, breath_rate: { median: 14 } },
    { sleep_day: '2030-01-01', summary_only: true, usage_hours: 6, pressure_hpa: null, leak: null, breath_rate: null },
    { sleep_day: '2029-12-31', summary_only: false },
  ] });
  assert.equal(lines.length, 2);
  assert.deepEqual(lines[0], { day: '2030-01-02', hours: '7.3', pressure: '6.0', leak: '12', breath: '14' });
  assert.equal(lines[1].pressure, null);
  assert.deepEqual(prismaNightLines(null), []);
});
