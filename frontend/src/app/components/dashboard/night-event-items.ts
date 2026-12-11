// The Sleep events card's dots as the night's own events: dot k of a row is
// the k-th event of that type, in the night's order, so hovering or tapping a
// dot can name it. Pure, so `npm test` (Node's own runner) can check it.

/** Which row of the card an event is drawn in. */
export type EventRowKey = 'obstructive' | 'central' | 'hypopneas' | 'unclassified' | 'reras';

/** One event on the card: where it is drawn, when it began, how long it lasted. */
export interface NightEventItem {
  idx: number;            // its place in the night, 0-based
  row: EventRowKey;
  label: string;          // the row's i18n key
  color: string;
  hollow: boolean;        // a RERA: not in the AHI
  time: string;           // "HH:MM" on the machine's clock, as stored
  seconds: number;        // its length; 0 when the machine does not time it
}

/** The stored event types, by the row they are drawn in. Clear airway is central. */
const ROW_OF: Record<string, EventRowKey> = {
  'Obstructive': 'obstructive', 'Central': 'central', 'Clear Airway': 'central',
  'Hypopnea': 'hypopneas', 'Apnea': 'unclassified', 'RERA': 'reras',
};

export const ROW_LOOK: Record<EventRowKey, { label: string; color: string; hollow: boolean }> = {
  obstructive: { label: 'dashboard.events.obstructive', color: '#F87171', hollow: false },
  central: { label: 'dashboard.events.central', color: '#C084FC', hollow: false },
  hypopneas: { label: 'dashboard.events.hypopneas', color: '#FBBF24', hollow: false },
  unclassified: { label: 'dashboard.events.unclassified', color: '#F472B6', hollow: false },
  reras: { label: 'dashboard.events.reras', color: '#5BD6C4', hollow: true },
};

/** The night's events as the card draws them, in time order; other types left out. */
export function nightEventItems(
  events: { event_type: string; event_timestamp?: string | null; duration_seconds?: string | number | null }[] | null | undefined,
): NightEventItem[] {
  const kept = (events ?? [])
    .filter(e => ROW_OF[e.event_type])
    .map(e => ({ e, t: String(e.event_timestamp ?? '') }))
    .sort((a, b) => a.t.localeCompare(b.t));
  return kept.map(({ e, t }, idx) => {
    const row = ROW_OF[e.event_type];
    const d = parseFloat(String(e.duration_seconds ?? ''));
    const m = /(\d{2}):(\d{2})/.exec(t.includes('T') ? t.split('T')[1] : t.split(' ')[1] ?? '');
    return { idx, row, ...ROW_LOOK[row], time: m ? `${m[1]}:${m[2]}` : '', seconds: d > 0 ? d : 0 };
  });
}
