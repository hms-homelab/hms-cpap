// SDD-085 through a Mule & Miner: the prisma controls on a unit's card,
// without a browser. Made-up units only.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  mulePrismaCanRead, mulePrismaErrorKey, mulePrismaLinkKey, mulePrismaModePayload, mulePrismaOn, mulePrismaPairing,
  mulePrismaReading, mulePrismaRefusalKey, mulePrismaSwitch,
} from './mule-prisma-model.ts';

const NOW = 2_000_000_000;

function unit(prisma: any, commands: any[] = []): any {
  return { state: prisma === null ? {} : { prisma }, commands };
}
function bond(action: string, state: string, result?: any, answered_at = NOW - 5): any {
  return { req_id: 1, cmd: 'prisma_bond', args: { action }, state, result, answered_at };
}

test('the mode is the unit\'s own report, and its switch follows the last config', () => {
  assert.equal(mulePrismaOn(unit(null)), false);
  assert.equal(mulePrismaOn(unit({ enabled: true })), true);
  assert.deepEqual(mulePrismaModePayload(true), { cmd: 'config', config: { ble_machine: 'prisma' } });
  assert.deepEqual(mulePrismaModePayload(false), { cmd: 'config', config: { ble_machine: '' } });
  const asked = (state: string, value: string, result?: any) =>
    ({ req_id: 2, cmd: 'config', args: { config: { ble_machine: value } }, state, result });
  assert.equal(mulePrismaSwitch(unit(null, [asked('queued', 'prisma')])).pending, 'devices.mule.switchQueued');
  assert.equal(mulePrismaSwitch(unit(null, [asked('answered', 'prisma', { ok: true })])).pending,
               'devices.mule.switchAnswered');
  assert.equal(mulePrismaSwitch(unit({ enabled: true }, [asked('answered', 'prisma', { ok: true })])).pending, '');
  // Turning the DreamStation 2 on says nothing pending about the prisma switch, which is off either way.
  assert.equal(mulePrismaSwitch(unit(null, [asked('answered', 'ds2', { ok: true })])).pending, '');
});

test('pairing: asking, the code the machine shows, sending it, paired', () => {
  assert.equal(mulePrismaPairing(unit({ enabled: true }), NOW).phase, 'idle');
  assert.equal(mulePrismaPairing(unit({ enabled: true }, [bond('start', 'sent')]), NOW).key, 'devices.mulePrisma.asking');
  // The machine shows its code: the person types it (the code is never sent here).
  const waiting = { ok: true, result: { prisma_bond: { ok: true, need_code: { expires_s: 120 }, paired: false } } };
  const p = mulePrismaPairing(unit({ enabled: true, need_code: { expires_s: 100 } }, [bond('start', 'answered', waiting)]), NOW);
  assert.equal(p.phase, 'code');
  assert.equal(p.secondsLeft, 100);
  assert.equal(p.key, 'devices.prisma.codeQuestion');
  // Without the state's countdown, the answer's own, from when it came.
  assert.equal(mulePrismaPairing(unit({ enabled: true }, [bond('start', 'answered', waiting, NOW - 30)]), NOW).secondsLeft, 90);
  // Too late.
  assert.equal(mulePrismaPairing(unit({ enabled: true }, [bond('start', 'answered', waiting, NOW - 200)]), NOW).key,
               'devices.mulePrisma.timeout');
  assert.equal(mulePrismaPairing(unit({ enabled: true }, [bond('code', 'sent')]), NOW).phase, 'sending');
  const paired = { ok: true, result: { prisma_bond: { ok: true, paired: true, machine: '00000001' } } };
  assert.equal(mulePrismaPairing(unit({ enabled: true, paired: true }, [bond('code', 'answered', paired)]), NOW).phase, 'paired');
  // A machine that still knew the unit: paired at once.
  assert.equal(mulePrismaPairing(unit({ enabled: true, paired: true }, [bond('start', 'answered', paired)]), NOW).phase, 'paired');
});

test('pairing refused says why', () => {
  const refused = (token: string) => ({ ok: false, error: token, result: { prisma_bond: { ok: false, error: token } } });
  const p = mulePrismaPairing(unit({ enabled: true }, [bond('code', 'answered', refused('code_refused'))]), NOW);
  assert.equal(p.phase, 'failed');
  assert.equal(p.key, 'devices.mulePrisma.err.code_refused');
  assert.equal(mulePrismaErrorKey('not_found'), 'devices.mulePrisma.err.not_found');
  assert.equal(mulePrismaErrorKey('something new'), 'devices.mulePrisma.err.other');
  assert.equal(mulePrismaPairing(unit({ enabled: true }, [bond('cancel', 'answered', { ok: true })]), NOW).key,
               'devices.prisma.cancelled');
});

test('the link line and Read now: never in therapy, one read at a time', () => {
  assert.equal(mulePrismaLinkKey(unit({ enabled: true, paired: false })), 'devices.prisma.notPaired');
  assert.equal(mulePrismaLinkKey(unit({ enabled: true, paired: true, linked: false })), 'devices.mulePrisma.linkAway');
  assert.equal(mulePrismaLinkKey(unit({ enabled: true, paired: true, linked: true, therapy: 'on' })),
               'devices.mulePrisma.linkTherapy');
  assert.equal(mulePrismaLinkKey(unit({ enabled: true, paired: true, linked: true, therapy: 'idle' })),
               'devices.mulePrisma.linkIdle');
  assert.equal(mulePrismaCanRead(unit({ enabled: true, paired: true, linked: true, therapy: 'on' })), false);
  assert.equal(mulePrismaCanRead(unit({ enabled: true, paired: true, linked: true, therapy: 'idle' })), true);
  const reading = { req_id: 4, cmd: 'prisma_read', args: {}, state: 'sent' };
  assert.equal(mulePrismaReading(unit({ enabled: true, paired: true }, [reading])), true);
  assert.equal(mulePrismaCanRead(unit({ enabled: true, paired: true, therapy: 'idle' }, [reading])), false);
  assert.equal(mulePrismaReading(unit({ enabled: true, paired: true, busy: true })), true);
  assert.equal(mulePrismaReading(unit({ enabled: true, busy: true, need_code: { expires_s: 9 } })), false);
  assert.equal(mulePrismaRefusalKey('therapy'), 'devices.mulePrisma.err.therapy');
  assert.equal(mulePrismaRefusalKey('busy'), 'devices.prisma.errBusy');
  assert.equal(mulePrismaRefusalKey('weird'), 'devices.mulePrisma.err.other');
});
