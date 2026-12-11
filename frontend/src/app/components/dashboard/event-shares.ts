// Key Metrics' Events row: each type's share of the night's events. Pure, so
// `npm test` (Node's own runner) can check it without Angular.

/** One small per-type arc: its index (events/h) and its share of all events, %. */
export interface SubIndex { label: string; value: number; color: string; pct: number; }

/**
 * Each type's share of the night's events, in whole percent that add up to
 * 100 (largest remainder), so the row never reads 101 % or 99 %. The indices
 * are over the same hours, so their shares are the counts' shares. All zero
 * when the night has no events.
 */
export function withShares(items: SubIndex[]): SubIndex[] {
  const total = items.reduce((a, s) => a + Math.max(0, s.value), 0);
  if (total <= 0) return items.map(s => ({ ...s, pct: 0 }));
  const exact = items.map(s => (Math.max(0, s.value) / total) * 100);
  const pct = exact.map(Math.floor);
  let left = 100 - pct.reduce((a, b) => a + b, 0);
  const order = exact.map((e, i) => [e - Math.floor(e), i] as [number, number]).sort((a, b) => b[0] - a[0]);
  for (const [, i] of order) { if (left <= 0) break; pct[i]++; left--; }
  return items.map((s, i) => ({ ...s, pct: pct[i] }));
}
