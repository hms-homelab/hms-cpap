// Where a gauge's figure sits in its ring.
// `npm test` runs it with Node's own test runner; nothing is installed for it.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

import { figureTop } from './gauge-text.ts';

test('a figure on its own is placed at the middle of its ring', () => {
  for (const size of [46, 70, 76, 96, 130]) assert.equal(figureTop(size, false), size / 2);
});

test('and by its own middle, so its size does not move it', () => {
  const component = readFileSync(new URL('./gauge.component.ts', import.meta.url), 'utf8');
  assert.match(component, /\[class\.alone\]="!unit"/);
  assert.match(component, /\.val\.alone \{[^}]*translateY\(-50%\)/);
});

test('a figure with a unit under it stays where it was', () => {
  assert.equal(figureTop(100, true), 36);
});
