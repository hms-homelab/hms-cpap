// CpapDash ticket 191: the night's time in apnea, split by type. Pure, so
// `npm test` (Node's own runner) can check it without Angular.

/** One apnea type's share of the night's time in apnea. */
export interface ApneaTypeTime { type: string; label: string; color: string; seconds: number; }

/** The types whose lengths count as time in apnea, in the gauge's order. */
const APNEA_TYPES: { type: string; label: string; color: string }[] = [
  { type: 'Obstructive', label: 'dashboard.events.obstructive', color: '#f87171' },
  { type: 'Central', label: 'dashboard.events.central', color: '#c084fc' },
  { type: 'Apnea', label: 'dashboard.events.unclassified', color: '#f472b6' },
  { type: 'Clear Airway', label: 'dashboard.events.clearAirway', color: '#60a5fa' },
];

/** The night's time in apnea split by type, from its events; a length of -1
 *  ("not known") counts as nothing. Types with no time are left out. */
export function apneaTimeByType(
  events: { event_type: string; duration_seconds: string | number }[] | null | undefined,
): ApneaTypeTime[] {
  const sec = new Map<string, number>();
  for (const e of events ?? []) {
    const d = parseFloat(String(e.duration_seconds));
    if (APNEA_TYPES.some(t => t.type === e.event_type) && d > 0)
      sec.set(e.event_type, (sec.get(e.event_type) ?? 0) + d);
  }
  return APNEA_TYPES.filter(t => (sec.get(t.type) ?? 0) > 0)
    .map(t => ({ ...t, seconds: sec.get(t.type)! }));
}

/** "45 s" under a minute, else whole minutes: "23 min". */
export function apneaShort(sec: number): string {
  return sec < 60 ? `${Math.round(sec)} s` : `${Math.round(sec / 60)} min`;
}
