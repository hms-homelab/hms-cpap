// SDD-085 through a Mule & Miner: a Löwenstein prisma read by the unit's
// miner, as the Devices page shows it on the unit's card. Plain data, tested
// in mule-prisma-model.spec.ts.
//
// What the unit reports is in its state (`state.prisma`: enabled, paired,
// machine, linked, therapy, busy, need_code {expires_s}, held, last_error);
// what this computer made of it is in `prisma_local` (the last read, the
// nights, the live figures); the pairing and the reads are the unit's
// commands (`commands`, newest first).

import type { DeviceCommand } from './devices-model';

/** The unit is in prisma mode (its miner reads one over Bluetooth). */
export function mulePrismaOn(unit: any): boolean {
  return unit?.state?.prisma?.enabled === true;
}

/** The prisma switch beside the AirSense 11, DreamStation 2 and ring switches. */
export function mulePrismaSwitch(unit: any): { on: boolean; pending: string } {
  const on = mulePrismaOn(unit);
  const asked = (unit?.commands ?? []).find(
    (c: DeviceCommand) => c.cmd === 'config' && c.args?.config && 'ble_machine' in c.args.config);
  let pending = '';
  if (asked) {
    const want = asked.args.config.ble_machine === 'prisma';
    if (asked.state === 'queued') pending = 'devices.mule.switchQueued';
    else if (asked.state === 'sent') pending = 'devices.mule.switchSent';
    else if (asked.result?.ok === false) pending = 'devices.mule.switchRefused';
    else if (on !== want) pending = 'devices.mule.switchAnswered';
  }
  return { on, pending };
}

/** The config that turns the mode on or off (the miner restarts with it). */
export function mulePrismaModePayload(on: boolean): any {
  return { cmd: 'config', config: { ble_machine: on ? 'prisma' : '' } };
}

const ERR_TOKENS = new Set([
  'offline', 'mode_off', 'busy', 'not_found', 'connect', 'not_paired', 'key_refused', 'protocol', 'aborted',
  'pair_failed', 'link_lost', 'therapy', 'code_refused', 'held_full', 'weak_link', 'no_answer', 'stream_broken',
  'no_bytes', 'too_large',
]);

/** A token from the unit or from this computer, as its i18n key. */
export function mulePrismaErrorKey(token: string | null | undefined): string {
  const t = token ?? '';
  return ERR_TOKENS.has(t) ? 'devices.mulePrisma.err.' + t : 'devices.mulePrisma.err.other';
}

export type MulePrismaPhase = 'idle' | 'working' | 'code' | 'sending' | 'paired' | 'failed';

export interface MulePrismaPairing {
  phase: MulePrismaPhase;
  key: string;           // the one line under the panel
  secondsLeft: number;   // while `code`
  error: string;         // the token, for the line's parameter
}

/**
 * The pairing as the unit answers it. `now` is epoch seconds. The newest
 * prisma_bond decides: still going, the machine showing its code, paired, or
 * why not. The code itself is never shown here: it is on the machine's
 * screen, and the person types it.
 */
export function mulePrismaPairing(unit: any, now: number): MulePrismaPairing {
  const idle: MulePrismaPairing = { phase: 'idle', key: '', secondsLeft: 0, error: '' };
  const asked = unit?.state?.prisma?.need_code;
  const last: DeviceCommand | undefined = (unit?.commands ?? []).find((c: DeviceCommand) => c.cmd === 'prisma_bond');
  if (!last) {
    if (asked) return { ...idle, phase: 'code', key: 'devices.prisma.codeQuestion', secondsLeft: Number(asked.expires_s ?? 0) };
    return idle;
  }
  const action: string = last.args?.action ?? '';
  if (last.state !== 'answered') {
    switch (action) {
      case 'start': return { ...idle, phase: 'working', key: 'devices.mulePrisma.asking' };
      case 'code': return { ...idle, phase: 'sending', key: 'devices.mulePrisma.sending' };
      case 'forget': return { ...idle, phase: 'working', key: 'devices.mulePrisma.forgetting' };
      default: return { ...idle, phase: 'working', key: 'devices.mulePrisma.cancelling' };
    }
  }
  const r = last.result ?? {};
  const b = r?.result?.prisma_bond ?? {};
  if (r.ok === false || b.ok === false) {
    const token = b.error || r.error || '';
    return { ...idle, phase: 'failed', key: mulePrismaErrorKey(token), error: token };
  }
  if (action === 'start') {
    if (b.paired && !b.need_code) return { ...idle, phase: 'paired', key: 'devices.mulePrisma.done' };
    const answeredAt = Number((last as any).answered_at ?? 0);
    const left = asked ? Number(asked.expires_s ?? 0)
                       : Math.max(0, answeredAt + Number(b.need_code?.expires_s ?? 0) - now);
    if (left > 0) return { ...idle, phase: 'code', key: 'devices.prisma.codeQuestion', secondsLeft: left };
    return { ...idle, phase: 'failed', key: 'devices.mulePrisma.timeout' };
  }
  if (action === 'code') {
    if (b.paired) return { ...idle, phase: 'paired', key: 'devices.mulePrisma.done' };
    return { ...idle, phase: 'failed', key: mulePrismaErrorKey('pair_failed'), error: 'pair_failed' };
  }
  if (action === 'cancel') return { ...idle, phase: 'failed', key: 'devices.prisma.cancelled' };
  return idle;   // forget, answered
}

/**
 * A read is under way: one asked and not answered, or the miner busy with no
 * pairing to explain it.
 */
export function mulePrismaReading(unit: any): boolean {
  const newest: DeviceCommand | undefined = (unit?.commands ?? []).find(
    (c: DeviceCommand) => c.cmd === 'prisma_read' || c.cmd === 'prisma_bond');
  if (newest?.cmd === 'prisma_read' && newest.state !== 'answered') return true;
  const p = unit?.state?.prisma;
  return p?.busy === true && !p?.need_code && newest?.cmd !== 'prisma_bond';
}

/** The link's line: connected in therapy, connected idle, or not in reach. */
export function mulePrismaLinkKey(unit: any): string {
  const p = unit?.state?.prisma;
  if (!p?.paired) return 'devices.prisma.notPaired';
  if (!p.linked) return 'devices.mulePrisma.linkAway';
  return p.therapy === 'on' ? 'devices.mulePrisma.linkTherapy' : 'devices.mulePrisma.linkIdle';
}

/** "Read now" can go: paired, linked or holding a night, never in therapy. */
export function mulePrismaCanRead(unit: any): boolean {
  const p = unit?.state?.prisma;
  return !!p?.paired && p.therapy !== 'on' && !mulePrismaReading(unit);
}

/** "Read now" refused (409 `result`), as its i18n key. */
export function mulePrismaRefusalKey(result: string | undefined): string {
  switch (result) {
    case 'offline': return 'devices.mulePrisma.err.offline';
    case 'mode_off': return 'devices.mulePrisma.err.mode_off';
    case 'not_paired': return 'devices.prisma.notPaired';
    case 'therapy': return 'devices.mulePrisma.err.therapy';
    case 'busy': return 'devices.prisma.errBusy';
    default: return 'devices.mulePrisma.err.other';
  }
}
