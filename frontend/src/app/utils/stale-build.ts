// A page whose script is gone is from an older build: load it again, once.

/** What each engine says when a lazily loaded script cannot be loaded. */
const STALE_BUILD_MESSAGES = [
  'Importing a module script failed',          // WebKit (Safari, Chrome on iOS)
  'Failed to fetch dynamically imported module', // Chromium
  'error loading dynamically imported module',   // Firefox
  'is not a valid JavaScript MIME type',         // a script answered with JSON or HTML
];

/** True for an error that means "this tab's build is not the server's". */
export function isStaleBuildError(err: unknown): boolean {
  const text =
    err instanceof Error ? `${err.name}: ${err.message}` : typeof err === 'string' ? err : '';
  if (!text) return false;
  return STALE_BUILD_MESSAGES.some(m => text.includes(m));
}

/** Where the last reload for a stale build is remembered, per tab. */
export const STALE_RELOAD_KEY = 'hms_cpap_stale_reload_at';

/** A second failure inside this window is a real fault, not an old tab. */
export const STALE_RELOAD_WINDOW_MS = 60_000;

/** Whether to reload now, recording it: never twice a minute, never without storage. */
export function claimStaleReload(
  storage: Pick<Storage, 'getItem' | 'setItem'> | null,
  now: number,
): boolean {
  if (!storage) return false;
  try {
    const last = Number(storage.getItem(STALE_RELOAD_KEY));
    if (Number.isFinite(last) && last > 0 && now - last < STALE_RELOAD_WINDOW_MS) return false;
    storage.setItem(STALE_RELOAD_KEY, String(now));
    return true;
  } catch {
    return false;
  }
}

/**
 * The page to load: the route the user was going to, under <base href> so a
 * Home Assistant Ingress prefix (SDD-021) is kept.
 */
export function reloadUrl(baseURI: string, routerUrl: string): string {
  return new URL(routerUrl.replace(/^\/+/, ''), baseURI).toString();
}
