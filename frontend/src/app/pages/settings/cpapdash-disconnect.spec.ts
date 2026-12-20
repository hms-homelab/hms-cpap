// hms-cpap SDD-105: the Disconnect button's rule and the line each answer shows.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import { cpapdashTokenSaved, disconnectOutcome } from './cpapdash-disconnect.ts';

test('the button shows while a token is saved, masked or as just saved', () => {
  assert.equal(cpapdashTokenSaved({ cpapdash: { token: '********' } }), true);
  assert.equal(cpapdashTokenSaved({ cpapdash: { token: 'cpd_hms_real' } }), true);
});

test('the button is hidden when no token is saved', () => {
  assert.equal(cpapdashTokenSaved({ cpapdash: { token: '' } }), false);
  assert.equal(cpapdashTokenSaved({ cpapdash: {} }), false);
  assert.equal(cpapdashTokenSaved({}), false);
  assert.equal(cpapdashTokenSaved(null), false);
  assert.equal(cpapdashTokenSaved(undefined), false);
});

test('a 200 is done, and the page reads its config again', () => {
  assert.deepEqual(disconnectOutcome(200, { state: 'disconnected', cloud: 'unlinked' }), {
    line: { kind: 'done' },
    reloadConfig: true,
  });
});

test('every done case shows the same line, whichever cloud answer it was', () => {
  for (const cloud of ['unlinked', 'not_linked', 'token_unknown', 'not_found']) {
    assert.deepEqual(disconnectOutcome(200, { state: 'disconnected', cloud }).line, { kind: 'done' });
  }
});

test('a press from a paired phone says the disconnect works only at home', () => {
  assert.deepEqual(disconnectOutcome(403, { error: 'disconnect_at_home' }), {
    line: { kind: 'atHome' },
    reloadConfig: false,
  });
});

test('no answer from CpapDash says nothing was changed, and the config is not read again', () => {
  assert.deepEqual(disconnectOutcome(502, { error: 'unreachable', reason: 'Timeout was reached' }), {
    line: { kind: 'unreachable' },
    reloadConfig: false,
  });
});

test('a refusal from CpapDash says which HTTP status it answered', () => {
  assert.deepEqual(disconnectOutcome(502, { error: 'cloud_refused', http_status: 503 }), {
    line: { kind: 'refused', status: 503 },
    reloadConfig: false,
  });
});

test('CpapDash unlinked it but the save failed: that line, and nothing is read again', () => {
  assert.deepEqual(disconnectOutcome(500, { error: 'save_failed', cloud: 'unlinked' }), {
    line: { kind: 'saveFailed' },
    reloadConfig: false,
  });
});

test('busy or no token: no line of its own, and the page asks the server how things stand', () => {
  assert.deepEqual(disconnectOutcome(409, { error: 'busy' }), { line: null, reloadConfig: true });
  assert.deepEqual(disconnectOutcome(409, { error: 'no_token' }), { line: null, reloadConfig: true });
});

test('no answer from hms-cpap at all, or a 500 without the save error: nothing is shown as done', () => {
  assert.deepEqual(disconnectOutcome(0, null), { line: null, reloadConfig: false });
  assert.deepEqual(disconnectOutcome(500, { error: 'internal' }), { line: null, reloadConfig: false });
});
