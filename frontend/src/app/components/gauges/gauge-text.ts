/**
 * Where a gauge's figure is placed, in px from the top of its ring. A figure
 * on its own is placed by its middle (.val.alone), so it is centred whatever
 * its size; one with a unit under it is placed by its top, a fixed share of
 * the ring above the middle.
 */
export function figureTop(size: number, hasUnit: boolean): number {
  return size / 2 - (hasUnit ? size * 0.14 : 0);
}
