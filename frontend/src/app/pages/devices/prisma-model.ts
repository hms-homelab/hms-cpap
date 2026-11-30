// SDD-085: the prisma card's pairing panel and link line, pure, so `npm test`
// (Node's own runner) reads it without Angular.

export type PrismaPhase = 'idle' | 'working' | 'code' | 'paired' | 'failed';

/**
 * What the pairing panel shows for a status answer: the phase, and the i18n
 * key of its one line. `radio_off` is worded per OS, as the DreamStation 2's is.
 */
export function prismaPairView(status: any): { phase: PrismaPhase; key: string } {
  const p = status?.pairing ?? {};
  const state: string = p.state ?? 'idle';
  const backend: string = status?.backend ?? '';
  switch (state) {
    case 'idle': return { phase: 'idle', key: '' };
    case 'scanning': return { phase: 'working', key: 'devices.prisma.scanning' };
    case 'bonding': return { phase: 'working', key: 'devices.prisma.bonding' };
    case 'connecting': return { phase: 'working', key: 'devices.prisma.connecting' };
    case 'need_code': return { phase: 'code', key: 'devices.prisma.codeQuestion' };
    case 'registering': return { phase: 'working', key: 'devices.prisma.registering' };
    case 'paired': return { phase: 'paired', key: 'devices.prisma.done' };
    case 'radio_off':
      return { phase: 'failed', key: backend === 'corebluetooth' ? 'devices.prisma.errRadioOffMac'
                                   : backend === 'winrt' ? 'devices.prisma.errRadioOffWin' : 'devices.prisma.errRadioOff' };
    case 'not_found': return { phase: 'failed', key: 'devices.prisma.errNotFound' };
    case 'code_refused': return { phase: 'failed', key: 'devices.prisma.errCodeRefused' };
    case 'key_refused': return { phase: 'failed', key: 'devices.prisma.errKeyRefused' };
    case 'timeout': return { phase: 'failed', key: 'devices.prisma.errTimeout' };
    case 'unsupported': return { phase: 'failed', key: 'devices.prisma.errUnsupported' };
    case 'cancelled': return { phase: 'failed', key: 'devices.prisma.cancelled' };
    default: return { phase: 'failed', key: 'devices.prisma.errGeneric' };
  }
}

/** The pairing is still running: the page polls the status every second. */
export function prismaPairRunning(status: any): boolean {
  const ph = prismaPairView(status).phase;
  return ph === 'working' || ph === 'code';
}

/** A refusal of a prisma request (its 4xx result), as its i18n key. */
export function prismaRefusalKey(result: string | undefined): string {
  switch (result) {
    case 'busy': return 'devices.prisma.errBusy';
    case 'not_paired': return 'devices.prisma.notPaired';
    case 'disabled': return 'devices.prisma.errDisabled';
    case 'not_compiled': return 'devices.prisma.notCompiled';
    case 'needs_understood': return 'devices.prisma.errNeedsUnderstood';
    case 'bad_code': return 'devices.prisma.errBadCode';
    case 'no_code_asked': return 'devices.prisma.errNoCodeAsked';
    default: return 'devices.prisma.errGeneric';
  }
}

/** The link's line: connected (and in therapy or not), looking, away, pair again. */
export function prismaLinkKey(status: any): string {
  const link = status?.link ?? {};
  switch (link.state) {
    case 'connected':
      return link.therapy === 'therapy' ? 'devices.prisma.linkTherapy' : 'devices.prisma.linkConnected';
    case 'looking':
    case 'connecting': return 'devices.prisma.linkLooking';
    case 'away': return 'devices.prisma.linkAway';
    case 'radio_off': return 'devices.prisma.linkRadioOff';
    case 'pair_again': return 'devices.prisma.linkPairAgain';
    default: return status?.paired ? 'devices.prisma.linkOff' : 'devices.prisma.notPaired';
  }
}

/** Four digits, nothing else. */
export function isPrismaCode(code: string | null | undefined): boolean {
  return /^\d{4}$/.test((code ?? '').trim());
}

/** One summary-only night as a line: the day, the hours, the median pressure. */
export interface PrismaNightLine {
  day: string;
  hours: string;
  pressure: string | null;   // hPa, median
  leak: string | null;       // the machine's figure, median
  breath: string | null;     // per minute, median
}

export function prismaNightLines(status: any, limit = 7): PrismaNightLine[] {
  const nights: any[] = Array.isArray(status?.nights) ? status.nights : [];
  const fix = (v: any, places: number): string | null =>
    typeof v === 'number' && isFinite(v) ? v.toFixed(places) : null;
  return nights.slice(0, limit).filter((n) => n && n.summary_only).map((n) => ({
    day: String(n.sleep_day ?? ''),
    hours: fix(n.usage_hours, 1) ?? '0.0',
    pressure: fix(n.pressure_hpa?.median, 1),
    leak: fix(n.leak?.median, 0),
    breath: fix(n.breath_rate?.median, 0),
  }));
}
