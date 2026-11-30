// The prisma's live card (SDD-085 D1): what to show and when to ask again.
// Pure, so `npm test` (Node's own runner) reads it without Angular.

/** GET /api/prisma/live: the prisma's figures while its blower runs. */
export interface PrismaLive {
  enabled: boolean;     // the prisma over this host's Bluetooth is set up
  connected?: boolean;
  therapy?: string;
  streaming: boolean;
  age_s?: number;
  mask_level?: number | null;    // 1..4, the machine's mask-fit bucket
  leak?: number | null;          // the machine's leak figure (unit not confirmed)
  pressure_hpa?: number | null;
  breath_rate?: number | null;
}

export const PRISMA_LIVE_STREAMING_MS = 2000;
export const PRISMA_LIVE_IDLE_MS = 15000;
export const PRISMA_LIVE_STALE_S = 10;

export interface PrismaLiveFigure {
  key: string;
  label: string;
  value: string;
  unit: string;
  icon: string;
}

const FIGURES: { key: keyof PrismaLive; label: string; unit: string; places: number; icon: string }[] = [
  { key: 'pressure_hpa', label: 'pressure',   unit: 'hPa',  places: 1, icon: 'fa-gauge' },
  { key: 'leak',         label: 'leak',       unit: '',     places: 0, icon: 'fa-wind' },
  { key: 'breath_rate',  label: 'breathRate', unit: '/min', places: 0, icon: 'fa-lungs' },
  { key: 'mask_level',   label: 'maskFit',    unit: '/ 4',  places: 0, icon: 'fa-mask-face' },
];

/** The figures the machine sent, in the card's order; the rest are left out. */
export function prismaLiveFigures(d: PrismaLive | null): PrismaLiveFigure[] {
  if (!d || !d.streaming) return [];
  const out: PrismaLiveFigure[] = [];
  for (const f of FIGURES) {
    const v = d[f.key];
    if (typeof v !== 'number' || !isFinite(v)) continue;
    out.push({ key: String(f.key), label: f.label, value: v.toFixed(f.places), unit: f.unit, icon: f.icon });
  }
  return out;
}

export function prismaLiveAgeS(d: PrismaLive | null, receivedAtMs: number, nowMs: number): number {
  if (!d) return 0;
  return (d.age_s ?? 0) + Math.max(0, nowMs - receivedAtMs) / 1000;
}

export function prismaLiveIsStale(d: PrismaLive | null, receivedAtMs: number, nowMs: number): boolean {
  return !!d && prismaLiveAgeS(d, receivedAtMs, nowMs) > PRISMA_LIVE_STALE_S;
}

/** Not at all without the prisma set up; soon while it streams. */
export function prismaLiveNextPollMs(d: PrismaLive | null, last: PrismaLive | null = null): number | null {
  if (!d) return last?.streaming ? PRISMA_LIVE_STREAMING_MS : PRISMA_LIVE_IDLE_MS;
  if (!d.enabled) return null;
  return d.streaming ? PRISMA_LIVE_STREAMING_MS : PRISMA_LIVE_IDLE_MS;
}
