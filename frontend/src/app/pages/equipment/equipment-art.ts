// What a piece of equipment looks like on the Equipment page, as the CpapDash
// app shows it: the model's picture when there is one, else a line icon for
// its kind (a mask's own variant first). Pure, so `npm test` can check it.
//
// The icons are stroke paths on a 24x24 viewBox. The pictures are small
// renders (public/equipment/*.webp, 128 px), not manufacturer photos.

/** Line icons, the inside of a 24x24 SVG drawn with a stroke. */
export const EQUIPMENT_ICONS: Record<string, string> = {
  machine:
    '<rect x="3" y="8" width="18" height="11" rx="3"/><rect x="6.5" y="11" width="7" height="5" rx="1"/>' +
    '<circle cx="17.5" cy="13.5" r="1.8"/><path d="M7 8V6.5A1.5 1.5 0 0 1 8.5 5h7A1.5 1.5 0 0 1 17 6.5V8"/>',
  maskPillow:
    '<path d="M9.5 10.5a1.8 2.2 0 1 1 1.8 2.2"/><path d="M12.7 10.5a1.8 2.2 0 1 1 1.8 2.2"/>' +
    '<path d="M7 13.5c0 2.2 2.2 3.5 5 3.5s5-1.3 5-3.5"/><path d="M7 13.5 3.5 11M17 13.5l3.5-2.5"/>',
  maskNasal:
    '<path d="M8 12.5c0-2.5 1.6-4.5 4-4.5s4 2 4 4.5-1.6 4-4 4-4-1.5-4-4Z"/><path d="M12 8V4.5"/>' +
    '<path d="M8 13.5 4 11.5M16 13.5l4-2"/>',
  maskFullFace:
    '<path d="M7.5 10.5C7.5 7 9.5 4.5 12 4.5s4.5 2.5 4.5 6c0 4-1.8 7-4.5 7s-4.5-3-4.5-7Z"/>' +
    '<path d="M10 14.5c.6.7 1.3 1 2 1s1.4-.3 2-1"/><path d="M7.5 11 3.5 9M16.5 11l4-2M7.8 14.5 4.5 16M16.2 14.5l3.3 1.5"/>',
  tubing:
    '<rect x="2.5" y="4" width="4" height="3.4" rx="1.2"/><rect x="17.5" y="16.6" width="4" height="3.4" rx="1.2"/>' +
    '<path d="M6.5 5.7h6a4.5 4.5 0 0 1 0 9h-5a3.6 3.6 0 0 0 0 7.2"/><path d="M17.5 18.3h-6"/>',
  filter: '<rect x="6" y="4" width="12" height="16" rx="2"/><path d="M9 8h6M9 12h6M9 16h6"/>',
  humidifier:
    '<path d="M5 8h14v8a3 3 0 0 1-3 3H8a3 3 0 0 1-3-3V8Z"/><path d="M5 8l2-3h10l2 3"/>' +
    '<path d="M7.5 14c1.5-1.2 3-1.2 4.5 0s3 1.2 4.5 0"/>',
  headgear:
    '<path d="M8 20c-2.5-1.5-4-4.2-4-7.2C4 8 7.5 4.5 12 4.5s8 3.5 8 8.3c0 3-1.5 5.7-4 7.2"/>' +
    '<path d="M4.5 10.5c4.5 1.5 10.5 1.5 15 0M8 20c2.5-4.5 5.5-4.5 8 0"/>',
};

/** A type's icon; a mask by its variant (nasal when it has none). */
const BY_TYPE: Record<string, string> = {
  machine: 'machine', mask: 'maskNasal', tubing: 'tubing', filter: 'filter',
  humidifier: 'humidifier', headgear: 'headgear',
};
const BY_VARIANT: Record<string, string> = { pillow: 'maskPillow', nasal: 'maskNasal', full_face: 'maskFullFace' };

/** Each model's picture, by "brand|model" (the names as the catalog writes them). */
const MODEL_PICTURES: Record<string, string> = {
  'resmed|airsense 10': 'resmed_airsense_10', 'resmed|airsense 11': 'resmed_airsense_11',
  'resmed|aircurve 10': 'resmed_aircurve_10',
  'lowenstein|prisma smart': 'lowenstein_prisma_smart', 'lowenstein|prisma soft': 'lowenstein_prisma_soft',
  'lowenstein|prisma 20a': 'lowenstein_prisma_20a', 'lowenstein|prisma 25s': 'lowenstein_prisma_25s',
  'resmed|airfit p10': 'resmed_airfit_p10', 'resmed|airfit n20': 'resmed_airfit_n20',
  'resmed|airfit n30i': 'resmed_airfit_n30i', 'resmed|airfit f20': 'resmed_airfit_f20',
  'resmed|airfit f30i': 'resmed_airfit_f30i',
  'philips|dreamwear': 'philips_dreamwear', 'philips|amara': 'philips_amara',
  'fisher & paykel|evora': 'fisherpaykel_evora', 'fisher & paykel|eson': 'fisherpaykel_eson',
  'fisher & paykel|vitera': 'fisherpaykel_vitera',
  'resmed|climatelineair': 'resmed_climatelineair', 'resmed|slimline': 'resmed_slimline',
  'lowenstein|heated tube': 'lowenstein_heated_tube', 'lowenstein|standard tube': 'lowenstein_standard_tube',
  'resmed|standard filter': 'resmed_standard_filter', 'lowenstein|standard filter': 'lowenstein_standard_filter',
  'resmed|humidair': 'resmed_humidair', 'resmed|humidair (built-in)': 'resmed_humidair',
  'lowenstein|prisma aqua': 'lowenstein_prisma_aqua',
  'resmed|airfit headgear': 'resmed_airfit_headgear', 'philips|dreamwear headgear': 'philips_dreamwear_headgear',
  'fisher & paykel|evora headgear': 'fisherpaykel_evora_headgear',
};

/** A brand or model as the lookup keys write it: lower case, Löwenstein as Lowenstein, single spaces. */
function norm(s: string | null | undefined): string {
  return String(s ?? '').toLowerCase().replace(/ö/g, 'o').replace(/\s+/g, ' ').trim();
}

/**
 * The model's picture path ("equipment/<file>.webp"), or null. A model typed
 * with the brand in front ("ResMed AirSense10 AutoSet") or without the space
 * ("AirSense10") still finds it.
 */
export function equipmentPicture(brand: string | null | undefined, model: string | null | undefined): string | null {
  const b = norm(brand), m = norm(model);
  if (!m) return null;
  const squash = (s: string) => s.replace(/[\s-]/g, '');
  for (const [key, file] of Object.entries(MODEL_PICTURES)) {
    const [kb, km] = key.split('|');
    if (b && b !== kb && !b.startsWith(kb.split(' ')[0])) continue;
    if (m === km || squash(m).startsWith(squash(km)) || squash(m).includes(squash(km)))
      return `equipment/${file}.webp`;
  }
  return null;
}

/** The icon's SVG body for a piece of equipment: its variant's, else its type's. */
export function equipmentIcon(typeKey: string | null | undefined, variant?: string | null): string {
  const v = BY_VARIANT[norm(variant)];
  return EQUIPMENT_ICONS[v ?? BY_TYPE[norm(typeKey)] ?? 'machine'];
}
