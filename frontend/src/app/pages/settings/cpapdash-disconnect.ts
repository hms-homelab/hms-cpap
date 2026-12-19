// hms-cpap SDD-105: "Disconnect from CpapDash" in Settings. Pure, so it is
// tested with node --test and no Angular.

/** The line shown under the button, for the answer the route gave. `status` is set for `refused` only. */
export interface DisconnectLine {
  kind: 'done' | 'unreachable' | 'refused' | 'atHome' | 'saveFailed';
  status?: number;
}

export interface DisconnectOutcome {
  /** The line to show, or null when the answer has none of its own. */
  line: DisconnectLine | null;
  /** Whether the page reads its config again, because the server's state may have moved. */
  reloadConfig: boolean;
}

/**
 * The button shows while the server's copy of the config holds a token. The
 * server sends the token masked when one is saved, and a save of this page
 * leaves the saved value in place, so either counts. A token only typed here
 * does not: the server has never seen it.
 */
export function cpapdashTokenSaved(cfg: { cpapdash?: { token?: string } } | null | undefined): boolean {
  return !!cfg?.cpapdash?.token;
}

/** What POST /api/cpapdash/disconnect answered, from its HTTP status and body. */
export function disconnectOutcome(status: number, body: any): DisconnectOutcome {
  const error = body?.error;
  if (status === 200) return { line: { kind: 'done' }, reloadConfig: true };
  if (status === 403 && error === 'disconnect_at_home') return { line: { kind: 'atHome' }, reloadConfig: false };
  // The token is still saved on disk: the button stays, so the next press can retry the save.
  if (status === 500 && error === 'save_failed') return { line: { kind: 'saveFailed' }, reloadConfig: false };
  if (status === 502 && error === 'unreachable') return { line: { kind: 'unreachable' }, reloadConfig: false };
  if (status === 502 && error === 'cloud_refused') {
    return { line: { kind: 'refused', status: Number(body?.http_status) || 0 }, reloadConfig: false };
  }
  // 409 (busy, or no token any more): the page asks the server how things stand.
  if (status === 409) return { line: null, reloadConfig: true };
  // Anything else: the page could not get an answer from hms-cpap. Nothing is shown as done.
  return { line: null, reloadConfig: false };
}
