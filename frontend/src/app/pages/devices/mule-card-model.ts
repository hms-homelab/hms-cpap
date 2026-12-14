// The Mule & Miner card's layout decisions, as plain data (tested in
// mule-card-model.spec.ts): which machine the unit reads from (one at a time),
// the one command that changes it, what the change is waiting on, the machine
// block's title and status chip, and where the unit sends to.
//
// The commands are the ones the per-machine checkboxes sent before: the older
// {as11_enabled} while the unit only moves between its card and an AirSense 11
// (every firmware takes it), and {ble_machine} once a DreamStation 2 or a
// prisma is involved (the firmware that reads those takes it).

// The payloads are the same as muleDs2ModePayload / mulePrismaModePayload;
// written out here because a model file imports only types (node --test runs
// these files as they are, without a bundler).

import type { DeviceCommand } from './devices-model';

export type MuleSource = 'card' | 'as11' | 'ds2' | 'prisma';

/** The choices, in the order the card shows them. */
export const MULE_SOURCES: readonly MuleSource[] = ['card', 'as11', 'ds2', 'prisma'];

/** The machine the unit reads from now, from its state. */
export function muleReadsFrom(unit: any): MuleSource {
  const s = unit?.state ?? {};
  if (s.prisma?.enabled === true) return 'prisma';
  if (s.ds2?.enabled === true) return 'ds2';
  if (s.as11?.enabled === true) return 'as11';
  return 'card';
}

/** The one command that moves the unit to `target`, or null when it is there. */
export function muleReadsFromPayload(unit: any, target: MuleSource): any | null {
  const now = muleReadsFrom(unit);
  if (now === target) return null;
  const viaMachine = now === 'ds2' || now === 'prisma';
  switch (target) {
    case 'ds2': return { cmd: 'config', config: { ble_machine: 'ds2' } };
    case 'prisma': return { cmd: 'config', config: { ble_machine: 'prisma' } };
    case 'as11': return viaMachine ? { cmd: 'config', config: { ble_machine: 'as11' } } : { cmd: 'config', as11_enabled: true };
    default: return viaMachine ? { cmd: 'config', config: { ble_machine: '' } } : { cmd: 'config', as11_enabled: false };
  }
}

/** The machine a config command asks for, or null when it is not a mode change. */
function askedSource(c: DeviceCommand): MuleSource | null {
  const cfg = c.cmd === 'config' ? c.args?.config : null;
  if (!cfg) return null;
  if ('ble_machine' in cfg) {
    const m = String(cfg.ble_machine ?? '');
    return m === 'as11' || m === 'ds2' || m === 'prisma' ? m : 'card';
  }
  if ('as11_enabled' in cfg) return cfg.as11_enabled ? 'as11' : 'card';
  return null;
}

/**
 * The newest mode change, as the unit answers it: queued, sent, refused, or
 * answered while the unit still reports the old machine (it restarts into the
 * new one). '' once the unit reads what was asked.
 */
export function muleReadsFromPending(unit: any): string {
  const list: DeviceCommand[] = unit?.commands ?? [];
  const c = list.find(x => askedSource(x) !== null);
  if (!c) return '';
  if (c.state === 'queued') return 'devices.mule.switchQueued';
  if (c.state === 'sent') return 'devices.mule.switchSent';
  if (c.result?.ok === false) return 'devices.mule.switchRefused';
  return muleReadsFrom(unit) !== askedSource(c) ? 'devices.mule.switchAnswered' : '';
}

/**
 * The machine block's title: the model the unit or this computer knows, else
 * the machine's own name. `local` is what this computer keeps for it
 * (ds2_local or prisma_local).
 */
export function muleMachineTitle(source: MuleSource, local: any): string {
  const model = String(local?.model ?? '').trim();
  switch (source) {
    case 'prisma':
      if (!model) return 'Löwenstein prisma';
      return /^prisma/i.test(model) ? 'Löwenstein ' + model : model;
    case 'ds2': return model || 'DreamStation 2';
    case 'as11': return 'AirSense 11';
    default: return '';
  }
}

export interface MuleChip { key: string; cls: '' | 'ok' | 'run' | 'warn' | 'bad'; }

/**
 * The machine block's status chip. `local` as for the title; `reading` is a
 * read in progress (DreamStation 2). A card has no chip unless it streams.
 */
export function muleMachineChip(unit: any, local: any, reading = false): MuleChip | null {
  const s = unit?.state ?? {};
  switch (muleReadsFrom(unit)) {
    case 'prisma': {
      const p = s.prisma ?? {};
      const therapy = p.linked === true && p.therapy === 'on';
      if (!p.paired) return { key: 'devices.muleCard.chip.notPaired', cls: '' };
      if (therapy) return { key: 'devices.muleCard.chip.therapy', cls: 'run' };
      if (local?.last_read?.error) return { key: 'devices.muleCard.chip.readFailed', cls: 'bad' };
      if (!p.linked) return { key: 'devices.muleCard.chip.away', cls: 'warn' };
      return { key: 'devices.muleCard.chip.idle', cls: 'ok' };
    }
    case 'ds2': {
      if (!s.ds2?.bonded) return { key: 'devices.muleCard.chip.notPaired', cls: '' };
      if (reading) return { key: 'devices.muleCard.chip.reading', cls: 'run' };
      if (local?.last_read?.error) return { key: 'devices.muleCard.chip.readFailed', cls: 'bad' };
      return { key: 'devices.muleCard.chip.paired', cls: 'ok' };
    }
    case 'as11': {
      const a = s.as11 ?? {};
      if (a.pairing_lost) return { key: 'devices.muleCard.chip.pairingLost', cls: 'warn' };
      if (a.paired) return { key: 'devices.muleCard.chip.paired', cls: 'ok' };
      return { key: 'devices.muleCard.chip.notPaired', cls: '' };
    }
    default:
      return unit?.streaming ? { key: 'devices.muleCard.chip.streaming', cls: 'ok' } : null;
  }
}

/** The AirSense 11 shows its pairing steps: not paired, or the machine dropped it. */
export function muleAs11NeedsPairing(unit: any): boolean {
  const a = unit?.state?.as11 ?? {};
  return !a.paired || a.pairing_lost === true;
}

export type MuleSendsTo = 'here' | 'cloud';

/**
 * "Sends to": a unit listed here sends here, so the radio starts on "this
 * hms-cpap"; Apply does something only once the person picked the cloud.
 */
export function muleSendsTo(draft: MuleSendsTo | undefined): MuleSendsTo {
  return draft ?? 'here';
}

export function muleSendsToCanApply(draft: MuleSendsTo | undefined): boolean {
  return muleSendsTo(draft) === 'cloud';
}
