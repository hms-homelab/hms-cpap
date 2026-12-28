/**
 * Stepping from night to night on the session page.
 *
 * A night is a calendar date, "YYYY-MM-DD", with no time of day: the sums are
 * done in UTC, so a clock change cannot shorten a day and leave the step on
 * the date it started from.
 */
export function shiftNight(date: string, days: number): string {
  const d = new Date(`${date}T00:00:00Z`);
  if (Number.isNaN(d.getTime())) return date;
  d.setUTCDate(d.getUTCDate() + days);
  return d.toISOString().slice(0, 10);
}

/**
 * Whether there is a later night to step to. `latest` is the newest night with
 * anything recorded; '' while it is not known, which holds nobody back.
 */
export function hasLaterNight(date: string, latest: string): boolean {
  return !latest || date < latest;
}
