// The Mule & Miner card's layout decisions, without a browser. Made-up units only.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  MULE_SOURCES, muleAs11NeedsPairing, muleMachineChip, muleMachineTitle, muleReadsFrom, muleReadsFromPayload,
  muleReadsFromPending, muleSendsTo, muleSendsToCanApply,
} from './mule-card-model.ts';

function unit(state: any, commands: any[] = [], extra: any = {}): any {
  return { state, commands, ...extra };
}
const card = () => unit({ as11: { enabled: false } });
const as11 = (a: any = {}) => unit({ as11: { enabled: true, ...a } });
const ds2 = (d: any = {}) => unit({ as11: { enabled: false }, ds2: { enabled: true, ...d } });
const prisma = (p: any = {}) => unit({ as11: { enabled: false }, prisma: { enabled: true, ...p } });

test('reads from: one machine, from the unit\'s own report', () => {
  assert.deepEqual([...MULE_SOURCES], ['card', 'as11', 'ds2', 'prisma']);
  assert.equal(muleReadsFrom(unit(undefined)), 'card');
  assert.equal(muleReadsFrom(card()), 'card');
  assert.equal(muleReadsFrom(as11()), 'as11');
  assert.equal(muleReadsFrom(ds2()), 'ds2');
  assert.equal(muleReadsFrom(prisma()), 'prisma');
});

test('reads from: the same commands the checkboxes sent', () => {
  assert.equal(muleReadsFromPayload(card(), 'card'), null);
  assert.deepEqual(muleReadsFromPayload(card(), 'as11'), { cmd: 'config', as11_enabled: true });
  assert.deepEqual(muleReadsFromPayload(as11(), 'card'), { cmd: 'config', as11_enabled: false });
  assert.deepEqual(muleReadsFromPayload(card(), 'ds2'), { cmd: 'config', config: { ble_machine: 'ds2' } });
  assert.deepEqual(muleReadsFromPayload(as11(), 'prisma'), { cmd: 'config', config: { ble_machine: 'prisma' } });
  assert.deepEqual(muleReadsFromPayload(ds2(), 'card'), { cmd: 'config', config: { ble_machine: '' } });
  assert.deepEqual(muleReadsFromPayload(prisma(), 'as11'), { cmd: 'config', config: { ble_machine: 'as11' } });
  assert.deepEqual(muleReadsFromPayload(prisma(), 'ds2'), { cmd: 'config', config: { ble_machine: 'ds2' } });
});

test('reads from: what the change waits on', () => {
  const asked = (cfg: any, state: string, result?: any) => ({ req_id: 1, cmd: 'config', args: { config: cfg }, state, result });
  assert.equal(muleReadsFromPending(card()), '');
  assert.equal(muleReadsFromPending(unit({}, [asked({ ble_machine: 'prisma' }, 'queued')])), 'devices.mule.switchQueued');
  assert.equal(muleReadsFromPending(unit({}, [asked({ as11_enabled: true }, 'sent')])), 'devices.mule.switchSent');
  assert.equal(muleReadsFromPending(unit({}, [asked({ ble_machine: 'ds2' }, 'answered', { ok: false })])),
               'devices.mule.switchRefused');
  // answered, the unit restarting into it
  assert.equal(muleReadsFromPending({ ...card(), commands: [asked({ ble_machine: 'prisma' }, 'answered', { ok: true })] }),
               'devices.mule.switchAnswered');
  // answered and there
  assert.equal(muleReadsFromPending({ ...prisma(), commands: [asked({ ble_machine: 'prisma' }, 'answered', { ok: true })] }), '');
  assert.equal(muleReadsFromPending({ ...card(), commands: [asked({ ble_machine: '' }, 'answered', { ok: true })] }), '');
  // the O2 ring is not a mode change
  assert.equal(muleReadsFromPending(unit({}, [asked({ o2_enabled: true }, 'queued')])), '');
});

test('the machine block is named after the machine', () => {
  assert.equal(muleMachineTitle('prisma', {}), 'Löwenstein prisma');
  assert.equal(muleMachineTitle('prisma', { model: 'prisma SMART max' }), 'Löwenstein prisma SMART max');
  assert.equal(muleMachineTitle('prisma', { model: 'Other' }), 'Other');
  assert.equal(muleMachineTitle('ds2', {}), 'DreamStation 2');
  assert.equal(muleMachineTitle('ds2', { model: 'DreamStation 2 Auto' }), 'DreamStation 2 Auto');
  assert.equal(muleMachineTitle('as11', {}), 'AirSense 11');
  assert.equal(muleMachineTitle('card', {}), '');
});

test('the status chip', () => {
  const k = (c: any) => c?.key.replace('devices.muleCard.chip.', '') ?? null;
  assert.equal(k(muleMachineChip(prisma({ paired: false }), {})), 'notPaired');
  assert.equal(k(muleMachineChip(prisma({ paired: true, linked: true, therapy: 'on' }), { last_read: { error: 'x' } })), 'therapy');
  assert.equal(k(muleMachineChip(prisma({ paired: true, linked: true, therapy: 'off' }), { last_read: { error: 'x' } })), 'readFailed');
  assert.equal(k(muleMachineChip(prisma({ paired: true, linked: false }), {})), 'away');
  assert.equal(k(muleMachineChip(prisma({ paired: true, linked: true, therapy: 'off' }), {})), 'idle');
  assert.equal(k(muleMachineChip(ds2({ bonded: false }), {})), 'notPaired');
  assert.equal(k(muleMachineChip(ds2({ bonded: true }), {}, true)), 'reading');
  assert.equal(k(muleMachineChip(ds2({ bonded: true }), { last_read: { error: 'connect' } })), 'readFailed');
  assert.equal(k(muleMachineChip(ds2({ bonded: true }), {})), 'paired');
  assert.equal(k(muleMachineChip(as11({ paired: true, pairing_lost: true }), {})), 'pairingLost');
  assert.equal(k(muleMachineChip(as11({ paired: true }), {})), 'paired');
  assert.equal(k(muleMachineChip(as11(), {})), 'notPaired');
  assert.equal(muleMachineChip(card(), {}), null);
  assert.equal(k(muleMachineChip({ ...card(), streaming: true }, {})), 'streaming');
});

test('the AirSense 11 pairing steps show until it is paired and kept', () => {
  assert.equal(muleAs11NeedsPairing(as11()), true);
  assert.equal(muleAs11NeedsPairing(as11({ paired: true })), false);
  assert.equal(muleAs11NeedsPairing(as11({ paired: true, pairing_lost: true })), true);
});

test('sends to: starts here, Apply only for the cloud', () => {
  assert.equal(muleSendsTo(undefined), 'here');
  assert.equal(muleSendsToCanApply(undefined), false);
  assert.equal(muleSendsToCanApply('here'), false);
  assert.equal(muleSendsToCanApply('cloud'), true);
});
