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

/** As the CpapDash app says it: "45 s" under a minute, "23 min" under an
 *  hour, else "1 h 4 min". */
export function apneaShort(sec: number): string {
  const s = Math.round(sec);
  if (s < 60) return `${s} s`;
  const m = Math.round(sec / 60);
  return m < 60 ? `${m} min` : `${Math.floor(m / 60)} h ${m % 60} min`;
}

/**
 * The night's time in apnea from its sessions' stored percent, for a night
 * whose events carry no lengths (as the CpapDash app falls back to it): the
 * percent weighted by each session's hours, and the seconds it makes. Null
 * when no session has one.
 */
export function storedApneaTime(
  sessions: { time_in_apnea_percent?: string | number | null; duration_hours?: string | number | null }[] | null | undefined,
): { seconds: number; percent: number } | null {
  let hours = 0, apneaHours = 0;
  for (const s of sessions ?? []) {
    const p = parseFloat(String(s.time_in_apnea_percent ?? ''));
    const h = parseFloat(String(s.duration_hours ?? ''));
    if (!(p >= 0) || !(h > 0)) continue;
    hours += h;
    apneaHours += (p / 100) * h;
  }
  if (hours <= 0 || apneaHours <= 0) return null;
  return { seconds: apneaHours * 3600, percent: (apneaHours / hours) * 100 };
}
