// The AirSense 11's live card: which figures show and when to ask again.
// `npm test` runs it with Node's own test runner.

import { test } from 'node:test';
import assert from 'node:assert/strict';

import {
  as11LiveAgeS, as11LiveFigures, as11LiveIsStale, as11LiveNextPollMs,
  AS11_LIVE_IDLE_MS, AS11_LIVE_STREAMING_MS,
} from './as11-live.ts';

test('a stream that has not started shows nothing', () => {
  assert.deepEqual(as11LiveFigures({ enabled: true, streaming: false }), []);
  assert.deepEqual(as11LiveFigures(null), []);
});

test('the figures the machine sent show, in the card order, rounded', () => {
  const f = as11LiveFigures({
    enabled: true, streaming: true,
    leak_lpm: 3.04, pressure_cmh2o: 9.06, therapy_pressure_cmh2o: 12.04, expiratory_pressure_cmh2o: 9.02, resp_rate: 14.5, tidal_ml: 449.6,
    minute_vent_lpm: 6.5, snore: 0.2, flow_limitation: 0.05,
  });
  assert.deepEqual(f.map((x) => `${x.label}=${x.value}${x.unit ? ' ' + x.unit : ''}`), [
    'leak=3.0 L/min', 'pressure=9.1 cmH₂O', 'therapyPressure=12.0 cmH₂O', 'expiratoryPressure=9.0 cmH₂O', 'respRate=14.5 /min', 'tidalVolume=450 mL',
    'minuteVent=6.5 L/min', 'snore=0.20', 'flowLimitation=0.05',
  ]);
});

test('a figure the machine lacks is left out, not shown as zero', () => {
  const f = as11LiveFigures({ enabled: true, streaming: true, leak_lpm: 3, spo2: null, heart_rate: null });
  assert.deepEqual(f.map((x) => x.label), ['leak']);
});

test('a real zero still shows', () => {
  const f = as11LiveFigures({ enabled: true, streaming: true, leak_lpm: 0 });
  assert.equal(f[0].value, '0.0');
});

test('SpO2 and heart rate show when the machine sends them', () => {
  const f = as11LiveFigures({ enabled: true, streaming: true, spo2: 95.5, heart_rate: 62 });
  assert.deepEqual(f.map((x) => `${x.label}=${x.value}`), ['spo2=95.5', 'heartRate=62']);
});

test('without the AirSense 11 over Bluetooth nothing is asked again', () => {
  assert.equal(as11LiveNextPollMs({ enabled: false, streaming: false }), null);
});

test('it asks quickly while streaming and slowly while the machine waits', () => {
  assert.equal(as11LiveNextPollMs({ enabled: true, streaming: true }), AS11_LIVE_STREAMING_MS);
  assert.equal(as11LiveNextPollMs({ enabled: true, streaming: false }), AS11_LIVE_IDLE_MS);
});

test('a failed request is tried again later', () => {
  assert.equal(as11LiveNextPollMs(null), AS11_LIVE_IDLE_MS);
});

test('a request that fails while the machine streamed is tried again at the streaming rate', () => {
  assert.equal(as11LiveNextPollMs(null, { enabled: true, streaming: true }), AS11_LIVE_STREAMING_MS);
});

test('a request that fails while the machine waited, or before any good reply, is tried again at the idle rate', () => {
  assert.equal(as11LiveNextPollMs(null, { enabled: true, streaming: false }), AS11_LIVE_IDLE_MS);
  assert.equal(as11LiveNextPollMs(null, null), AS11_LIVE_IDLE_MS);
});

test('fresh figures are live, figures older than 10 s are stalled', () => {
  const t = 1_000_000;
  assert.equal(as11LiveIsStale({ enabled: true, streaming: true, age_s: 1 }, t, t), false);
  assert.equal(as11LiveIsStale({ enabled: true, streaming: true, age_s: 11 }, t, t), true);
  assert.equal(as11LiveIsStale(null, t, t + 60_000), false);
});

test('figures kept from the last good reply age while later requests fail', () => {
  const good = { enabled: true, streaming: true, age_s: 1, leak_lpm: 3 };
  const t0 = 1_000_000;
  // The card as the component runs it: data and receivedAt change only on a
  // good reply, the check time on every request, good or failed.
  let data: typeof good | null = null;
  let receivedAt = 0;
  let checkedAt = 0;
  const landed = (d: typeof good | null, now: number) => {
    checkedAt = now;
    if (d) { data = d; receivedAt = now; }
  };

  landed(good, t0);
  assert.equal(as11LiveIsStale(data, receivedAt, checkedAt), false);
  let now = t0 + as11LiveNextPollMs(good, data)!;

  // Polls fail, each one asking again when the card says: same figures, no new reply.
  const live: number[] = [];
  while (true) {
    landed(null, now);
    if (as11LiveIsStale(data, receivedAt, checkedAt)) break;
    live.push((now - t0) / 1000);
    now += as11LiveNextPollMs(null, data)!;
  }
  assert.deepEqual(live, [2, 4, 6, 8], 'live while 1 s old + under 10 s of failures');
  assert.equal(now - t0, 10_000, 'stalled at the first poll after 10 s');
  assert.equal(Math.round(as11LiveAgeS(data, receivedAt, checkedAt)), 11);

  // A good reply again: live again.
  now += as11LiveNextPollMs(null, data)!;
  landed({ ...good, age_s: 0 }, now);
  assert.equal(as11LiveIsStale(data, receivedAt, checkedAt), false);
  assert.equal(as11LiveAgeS(data, receivedAt, checkedAt), 0);
});
