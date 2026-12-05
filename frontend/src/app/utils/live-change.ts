// SDD-092: the pure half of LiveService, testable without Angular.

/** One change the server announces on /api/live (a hint, never the data). */
export interface LiveChange {
  // night, device, oximetry, report, upload, update, owner, settings;
  // and the stream's own: reconnected, dropped.
  kind: string;
  device_id?: string;
  date?: string;
  [id: string]: string | undefined;
}

/** The stream's URL, under <base href> (Home Assistant Ingress, SDD-021). */
export function liveUrl(baseUri: string): string {
  return new URL('api/live', baseUri).toString();
}

/** One frame's data, or null when it is not a change. */
export function parseChange(data: string): LiveChange | null {
  try {
    const v = JSON.parse(data);
    return v && typeof v === 'object' && typeof v.kind === 'string' ? (v as LiveChange) : null;
  } catch {
    return null;
  }
}
