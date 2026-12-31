# Draft: AirSense 11 SD-card activity evidence

This change is a native, transport-independent decoder/reducer for SD-card
activity history. It does **not** add a dashboard feature, HA entity, RPC,
background reader, notification, or automatic device control. It is intended as
a small foundation to review before wiring card evidence into the native or
HA-owned transport described in #111.

## Motivation and bench observation

An authenticated `Get ["SDCardSocketStatus"]` returned `CardNotPresent` with an
inserted, accepted card. Reinsertion and a reboot did not make that field a
validated physical-card reading. The public RPC catalog lists it among
manufacturing settings; the exact firmware producer has not been established.
Do not use that field as a physical-presence sensor on the strength of its name.

A separate controlled test through an HA-owned shared ESPHome proxy observed a
new `SDCardRemoved` activity event when the card was removed with therapy
stopped, followed by a newer `SDCardInserted` event after reinsertion and machine
acceptance. That validates this event path on **one machine**, not every firmware
or the native C++ transport. No patient captures, device identifiers, keys,
household configuration, or real event timestamps are included here.

## Interface

`inspectSdCardActivity(frequent, sporadic, from_ms, through_ms)` reads already
retrieved protobuf activity pages for these exact spools:

- `SystemActivityEvents-FrequentActivityEvents`
- `SystemActivityEvents-SporadicActivityEvents`

It returns **event-derived** `Inserted`, `Removed`, or `Unknown`, together with
the relevant event name/time and a reason. Inserted does not mean mounted,
writable, or currently recording. Removed does not assert an atomic physical
socket reading. Use wording such as "latest SD-card event is removal; check the
card", rather than promising a direct hardware sensor.

The reducer compares machine event timestamps across both spools, never host
notification arrival order. Later insertion/removal wins. Equal-time conflicts,
empty history, malformed records, unverified/incomplete history, card errors,
and newer power/reset/history-loss boundaries remain Unknown. An insertion after
a boot can establish new evidence; an old insertion before a newer boot cannot.
Duplicate pages or records do not change the outcome.

The input is bounded to eight pages and 256 KiB per spool, 20,000 records per
spool, and a 14-day observation window. A maximum five-minute machine-clock lead
is tolerated, without changing either clock. A stale or uncalibrated observation
must not be promoted by a caller to a fresh physical-card claim.

## Required retrieval contract — not implemented by this helper

Both `complete` and `integrity_verified` default to false. They are **caller
assertions**, not hash verification performed by the decoder. A future reader
must:

1. Establish a fresh connected Standby observation, serialize with ordinary
   collection, and cancel if therapy starts or the connection changes.
2. Follow every `SPOOL_COMPLETE_MORE_DATA_PENDING` cursor until the explicit
   `SPOOL_COMPLETE_NO_MORE_DATA` terminal state for **both** spools.
3. Verify fragment sequence and the terminal SHA-256 for every page. An
   unavailable/error response, cursor loop, deadline, partial round, or byte/page
   limit must leave the history untrusted and the result Unknown.
4. Pass one shared observation window on the machine event clock, account for
   freshness/clock changes, and avoid retaining a "removed" alarm across gaps
   where later events might have been missed.

Do not set `complete` merely because a legacy convenience spool method returned
bytes: the first completed round may still have more data pending. The helper
does not change `Session::subscribe()`, its replacement subscription semantics,
pairing, settings, clinical data, or the SD driver. It never calls `Set`,
`InsertSdCard`, `RemoveSdCard`, or a manufacturing card test.

## Validation and remaining work

The accompanying C++ tests use only synthetic protobuf records. They cover the
observed card-out/card-in ordering, continuation-page evidence, duplicates,
conflicts, all mapped SD errors, missing trust flags, malformed/truncated data,
overflow, time/byte/page limits, clock lead, and power/history boundaries.

The Python bench reader and this C++ helper are distinct implementations. A
successful hardware event observation is not an end-to-end test of this native
helper. Native transport retrieval, UI/API exposure, HA entity behavior, and
Windows/macOS execution remain follow-up work. This PR should stay draft until
the maintainer agrees on that integration boundary and the desired API shape.

Protocol and wire-code references:

- [Activity events](https://github.com/m-kozlowski/airbreak-plus/blob/ccd2a569a2edb27c7b64f545afcc1cfadd3bd3fc/docs/as11/rpc_events.md)
- [Event wire-code mapping](https://github.com/m-kozlowski/airbreak-plus/blob/ccd2a569a2edb27c7b64f545afcc1cfadd3bd3fc/python/lib/as11_spool.py)
- [Spool continuation/status contract](https://github.com/m-kozlowski/airbreak-plus/blob/ccd2a569a2edb27c7b64f545afcc1cfadd3bd3fc/docs/as11/rpc_protocol.md)
