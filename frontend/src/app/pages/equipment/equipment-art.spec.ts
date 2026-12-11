// What a piece of equipment looks like on the Equipment page.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { EQUIPMENT_ICONS, equipmentIcon, equipmentPicture } from './equipment-art.ts';

test('a known model has its picture, however it was typed', () => {
  assert.equal(equipmentPicture('ResMed', 'AirSense 11'), 'equipment/resmed_airsense_11.webp');
  assert.equal(equipmentPicture('ResMed', 'AirSense10 Auto Set'), 'equipment/resmed_airsense_10.webp');
  assert.equal(equipmentPicture('', 'AirFit F20'), 'equipment/resmed_airfit_f20.webp');
  assert.equal(equipmentPicture('Löwenstein', 'Prisma SMART'), 'equipment/lowenstein_prisma_smart.webp');
  assert.equal(equipmentPicture('Fisher & Paykel', 'Evora'), 'equipment/fisherpaykel_evora.webp');
});

test('an unknown or empty model has no picture', () => {
  assert.equal(equipmentPicture('ResMed', ''), null);
  assert.equal(equipmentPicture('Acme', 'Breather 3000'), null);
  assert.equal(equipmentPicture('Philips', 'AirSense 11'), null, 'the brand must match');
});

test('the icon is the variant\'s for a mask, else the type\'s', () => {
  assert.equal(equipmentIcon('mask', 'full_face'), EQUIPMENT_ICONS['maskFullFace']);
  assert.equal(equipmentIcon('mask', 'pillow'), EQUIPMENT_ICONS['maskPillow']);
  assert.equal(equipmentIcon('mask', ''), EQUIPMENT_ICONS['maskNasal']);
  assert.equal(equipmentIcon('tubing', ''), EQUIPMENT_ICONS['tubing']);
  assert.equal(equipmentIcon('something new', ''), EQUIPMENT_ICONS['machine']);
});
