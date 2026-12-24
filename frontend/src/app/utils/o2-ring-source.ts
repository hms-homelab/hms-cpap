// SDD-107 D4, D6: where the O2 ring is read from, as the Settings page says it.
// GET /api/o2ring/source answers the view; these functions choose the words.

export interface O2RingSourceView {
  /** "ble": this computer, direct Bluetooth; "url": an address set in Settings;
   *  "mule": a connected Mule & Miner, by default; "none": nothing reads it. */
  source: 'ble' | 'url' | 'mule' | 'none';
  serial?: string;
  url?: string;
  reason?: string;
  enabled?: boolean;
  mode?: string;
  /** SDD-107 D7: the source Settings asks for: 'auto', 'off' or 'set'. */
  policy?: 'auto' | 'off' | 'set';
  /** The connected Mule & Miners whose O2 ring is on. */
  mule_ring_on?: string[];
}

/** The translation key and its parameters for the source line; null when unknown. */
export function o2RingSourceLine(
  v: O2RingSourceView | null,
): { key: string; params: Record<string, string> } | null {
  if (!v) return null;
  switch (v.source) {
    case 'mule':
      return { key: 'settings.o2ring.sourceMule', params: { serial: v.serial ?? '' } };
    case 'ble':
      return { key: 'settings.o2ring.sourceBle', params: {} };
    case 'url':
      return { key: 'settings.o2ring.sourceUrl', params: { address: v.url ?? '' } };
    default:
      // SDD-107 D7: "off" reads nothing by choice, not for want of a source.
      if (v.policy === 'off') return { key: 'settings.o2ring.sourceOffHint', params: {} };
      return { key: 'settings.o2ring.sourceNone', params: {} };
  }
}

/** D4: the Mule & Miner to offer switching its ring off. Only when this host
 *  reads the ring over its own Bluetooth and a connected Mule & Miner has its
 *  ring on; "" otherwise. The host never switches it off by itself. */
export function muleRingToSwitchOff(v: O2RingSourceView | null): string {
  if (!v || v.source !== 'ble') return '';
  const on = v.mule_ring_on ?? [];
  return on.length ? on[0] : '';
}
