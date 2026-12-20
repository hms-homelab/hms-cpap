/**
 * Is this night's index an apnea-HYPOPNEA index, or apneas only? (SDD-024)
 *
 * A Sefam S.Box scores apneas and does not mark hypopneas in any readable form,
 * so its events-per-hour is roughly two thirds of what the same night would
 * score on a ResMed -- hypopneas are 35% of a real AHI's numerator (534 of 1536
 * across 175 nights). It is a DIFFERENT MEASUREMENT, not a smaller one, and it
 * must never be graded against AHI thresholds.
 *
 * The value is still computed, stored and shown. Only the label and the grading
 * change. When there is eventually something to compare it against, the history
 * is already there.
 *
 * ONE helper, asked by every surface, rather than the same condition written
 * out per component. The label and the decision to grade are the same decision.
 */

/**
 * A row, night or session that may carry a kind. The field is typed as a plain
 * string rather than a union: the API sends 'ahi' or 'ungraded' today, and
 * anything unrecognised is deliberately treated as a real AHI (see isGradable).
 */
export interface HasIndexKind {
  index_kind?: string | null;
}

/**
 * True when the number may be called an AHI and graded against AHI thresholds.
 *
 * Absent means yes, deliberately: every row written before SDD-024 is ResMed,
 * and the API already COALESCEs to 'ahi'. Being wrong in this direction shows a
 * real AHI as one; being wrong the other way would grade an apnea-only number.
 */
export function isGradableAhi(row: HasIndexKind | null | undefined): boolean {
  return !row || row.index_kind !== 'ungraded';
}

/**
 * The i18n key for what this index should be CALLED.
 *
 * A key rather than a string: this renders in five languages and the parity
 * gate fails the build if any of them drifts.
 */
export function indexLabelKey(row: HasIndexKind | null | undefined): string {
  return isGradableAhi(row) ? 'metric.ahi' : 'metric.apneaIndex';
}

/**
 * Whether to apply severity colouring to this value.
 *
 * Identical to isGradableAhi today and deliberately its own function: "may I
 * call it an AHI" and "may I paint it red" are different questions, and when
 * an apnea-only index eventually gets bands of its own, only this one changes.
 */
export function isGradable(row: HasIndexKind | null | undefined): boolean {
  return isGradableAhi(row);
}

/**
 * SDD-085 D4: a night read over a prisma's Bluetooth. It has usage and the
 * machine's figures but no index of any kind and no events, so it is neither
 * an AHI nor an apnea index: every surface shows it as "summary only".
 */
export function isSummaryOnlyNight(row: { night_source?: string | null } | null | undefined): boolean {
  return !!row && (row.night_source === 'prisma_ble' || row.night_source === 'str');
}

/**
 * SDD-106: a summary-only night the machine's own STR holds (a new card
 * carries up to a year of the machine's daily records; the session files stay
 * on the card that was in it). Unlike a prisma's, it has the machine's AHI.
 */
export function isMachineSummaryNight(row: { night_source?: string | null } | null | undefined): boolean {
  return !!row && row.night_source === 'str';
}
