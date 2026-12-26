# The Sleep Bridge local stream

A Sleep Bridge Lite sits between the CPAP machine and its SD card and reads
the SD bus. It sees every sector the machine writes, and the sectors the
machine reads around a mount. Pointed at hms-cpap instead of the cloud, it
streams those sectors over one WebSocket on your local network, and hms-cpap
rebuilds the card's files from them into a folder it reads like any card.

This page is the wire protocol, so the receiver can be checked, tested and
reimplemented. Rebuilding files from the sectors is done by the Sleep Bridge
component, a prebuilt library that hms-cpap links when it is built with
`BUILD_WITH_SLEEPBRIDGE=ON` (see [Licence](#licence)); that part is not
described here.

The stream is the same for every machine. The rebuilt folder is in that
machine's own card layout, and hms-cpap reads it with the matching card format:

| Machine | Card format | On the Sleep Bridge Lite |
|---|---|---|
| ResMed AirSense 10, AirSense 11, AirCurve 10, AirCurve 11 | `resmed` | live |
| BMC / React Health Luna | `bmc` | live |
| Löwenstein Prisma SMART max | `lowenstein` | live (SDD-086) |
| Philips DreamStation 2 | `philips` | after each session ends, through your own OSCAR (its files are encrypted) |
| Löwenstein prisma20A and other Prisma models | `lowenstein` | not tested yet |
| Resvent iBreeze 20A | `resvent` | after the night (the machine writes the card once the session is over) |
| Sefam S.Box, SleepBox | `sefam` | not tested yet |

"Not tested yet": the code reads that card, but it has not been shown on a
real machine. The format is recognised from the rebuilt card's own files, so
there is nothing to pick for any of them.

## Setting it up

1. On the bridge's setup page (hold its button 10 s to reopen it), choose
   **My hms-cpap** and type this computer's IP address or hostname, e.g.
   `192.168.1.20`, and nothing else: no port, no `ws://`. The port is its own
   field, prefilled 8894: leave it unless you changed `sleep_bridge.port` in
   hms-cpap. The bridge tests the address before it keeps it.
2. Power the machine off and on once, outside therapy. The machine reads the
   card when it starts, and that read is what lets the rebuild trust the
   card's layout. Until then hms-cpap holds what it receives and writes no
   file.
3. Each bridge's files land in `<data_dir>/sleepbridge/<bridge>/`. Point a
   Local folder source at it, with the card format of the machine. `GET
   /api/sleepbridge` lists every bridge with its folder (`card_root`), the
   machine it recognised (`card_machine`) and the format to read it with
   (`card_format`). Every rebuild that writes card files wakes the source's
   sync, so the night is read seconds after the bridge streamed it, not at
   the next interval; a file still being written counts as changed by its
   exact size.

### From the installer, step by step

The desktop app (Windows, macOS) and the web wizard (Linux, Docker, Pi) walk
through all of the above when the Sleep Bridge is chosen at first run, one
step a screen with a picture of the hardware: the card read in this computer,
the bridge put together, this computer's address (with Copy and a QR code),
the bridge's first real hello (which sets the source by itself), the
machine's mount (its card statement), and the optional CpapDash token. Each
wait is for an event, never a clock. The Devices page and Settings > Source
list every bridge with its folder and a **Use this bridge as my source**
button that sets the same thing. What they use:

| | |
|---|---|
| `ws://<host>:<web port>/api/sleepbridge/watch` | On connect, `{"t":"sleepbridge","event":"snapshot","sender":"","status":<GET /api/sleepbridge>}` and `{"t":"cpapdash","event":"snapshot","stream":<GET /api/cpapdash/stream>}`; then one frame per event: `hello` (a bridge's own hello, never a test hello), `card` (a card statement stored), `closed`, `rebuilt` (files written or the machine recognised), and each change of the CpapDash stream's state (`"event":"state"`). Nothing on a clock; a 30 s ping keeps it open. |
| `POST /api/sleepbridge/<bridge>/use` | `{"restart": true}` (the default) or `false`. Sets the Local folder source at the bridge's folder, with its card format (`card_format`; before the rebuild recognised it, the learned card's brand; else `resmed`), saves it, and restarts unless asked not to (the upload and the re-parse are wired at start from the card folder). `{"ok":true,"local_dir":...,"format":...,"format_known":bool,"restarting":bool}`; 404 for a bridge not heard here or with no folder yet. |
| `GET /api/sleepbridge/qr?text=<1 to 64 chars>` | `{"size":N,"rows":["0101...",...]}`: the QR code's modules (byte mode, level M), no quiet zone. |
| `GET /api/sleepbridge` | each bridge also has `session_started_at` and `card_stated_at`: when this run heard its own hello and its card statement last (epoch seconds, 0 for not yet), and `learned.brand`. |

The desktop app reads the card itself, once, with the computer's permission
(the administrator prompt on macOS, UAC on Windows), the only step that asks
for it: `hms_cpap --read-card <device> --card-root <mount> --out <file>
[--progress <file>]` opens the card's disk read-only and writes the same
`.cpapcard` Export for HMS CPAP writes (below). Its nights go in through the
Upload route right after the bridge's folder became the source. Declined,
the step offers the `.cpapcard` file instead. The web wizard takes the
`.cpapcard` file.

## The live night

While a bridge streams, the rebuilt card says what is happening before any
sync reads it, and hms-cpap pushes that to its MQTT broker on the live topics
every source shares (the README's "The night, live, on MQTT"), with `source`
`sleep_bridge` and the bridge as `source_id`:

| Topic | Payload | |
|---|---|---|
| `cpap/<device_id>/realtime/mask` | `ON` / `OFF` | retained. ON when a session's BRP, PLD or oximetry file grows; OFF when the STR is written after therapy (a ResMed writes it at mask-off), or nothing was written for five minutes while the bridge kept delivering (fifteen when it delivered nothing at all). |
| `cpap/<device_id>/realtime/mask_changed` | `{"state":"on","source":"sleep_bridge","source_id":"TAP-S3-00000123","session":"20261031_003049","occurred_at":"2026-10-31T04:30:49Z","detected_at":"2026-10-31T04:31:52Z","delay_s":63}` | retained; the change that set the mask, the Mask entity's attributes. On: the session's start (its file's name, read in the host's zone). Off: the end of its last record. |
| `cpap/<device_id>/realtime/event` | `{"type":"OA","description":"Obstructive apnea","at":"2026-10-31T00:42:10-04:00","epoch":…,"duration_s":14,"source":"sleep_bridge","source_id":"TAP-S3-00000123","bridge":"TAP-S3-00000123","file":"DATALOG/…_EVE.edf","occurred_at":"2026-10-31T04:42:10Z","detected_at":"…","delay_s":41}` | one per new annotation in a growing EVE or CSL, QoS 1, not retained. `type` is OA, CA, H, UA, RERA, CSR, FL or OTHER. |
| `cpap/<device_id>/realtime/live_events` | `{"total":3,"OA":1,"H":2}` | retained; the counts since the mask went on, per type. |

Home Assistant discovers **Mask** (`homeassistant/binary_sensor/<device_id>/mask/config`,
unique id `<device_id>_mask`, device class `running`) and **Live events**
(`homeassistant/sensor/<device_id>/live_events/config`, unique id
`<device_id>_live_events`), retained, on the same device as the rest of
hms-cpap's sensors. The configs are published when hms-cpap starts and again
the first time each bridge's live night begins in that run.

How fast: ON goes out on the rebuild that carries the first therapy write,
two seconds after the batch lands (at most a minute while batches keep
arriving), and the machine writes therapy once a minute. OFF goes out on the
rebuild that carries the STR written at mask-off, or five minutes after the
last therapy write once a later batch has shown the bridge is still
delivering and brought no therapy. A bridge that has delivered nothing at all
since the last therapy write may be a stalled link holding the night, so the
mask is held until fifteen minutes; a late backlog that carries the same
session on keeps it on, and a session that grows again after an OFF says ON
again with its counts kept. After hms-cpap restarts, the retained state may be one
from before the restart: a night still running says ON again at its next
therapy write, and if no source says the mask for five minutes, OFF is
published (`source` `startup`).

The night's record (its nights, sessions and counts in the database and the
web UI) still comes from the burst cycle parsing the files; this is the live
view only.

There is no login on the stream. Keep the port on your local network.

## Configuration

`config.json`:

```json
"sleep_bridge": { "enabled": true, "port": 8894 }
```

Leave the port at 8894 unless you have to: a bridge reaches another port only
with that port typed in its own Port field (hms-cpap says so at start when the
port is not 8894). In Docker, publish it as `8894:8894`. Only the stream answers on it: the
web UI and the API are not served there, and the stream is not served on the
web port.

A build without the Sleep Bridge component still listens, and refuses every
bridge with HTTP 501 `{"ok":false,"error":"The Sleep Bridge is not in this
build"}`. The bridge's setup test then fails, so it is never left pointing at
a receiver that cannot use what it sends.

## Connection

```
GET ws://<host>:8894/sleepbridge/v1/device
X-Coyote-Sender:  <the bridge's name, e.g. TAP-S3-00000123>
X-Coyote-Machine: <optional label, e.g. airsense-bench>
X-Chip-Id:        <the bridge's WiFi MAC, 12 hex digits>
```

- `X-Coyote-Sender` is required: 1 to 64 of `[A-Za-z0-9._-]`, not starting
  with `.`. It names the bridge and its folder. Anything else is refused with
  HTTP 400.
- `X-Coyote-Machine` is optional, the same shape. `X-Chip-Id` is shown only.
- There is no authentication. An `Authorization` header is never read, stored
  or logged; a Sleep Bridge pointed at a local address sends none.
- Plain `ws://`. The bridge reconnects 5 s after a drop.
- Pings every 30 s from both ends. A connection silent for 90 s is closed, and
  the bridge shows offline until it reconnects.

## Frames

Text frames are one JSON object with a string `t`. Binary frames start with
a 12-byte header. All integers are little-endian.

### Up (bridge to hms-cpap)

| Frame | Meaning |
|---|---|
| `{"t":"hello","state":{...}}` | First frame on every connection. Nothing else flows until it is answered. |
| `{"t":"state","state":{...}}` | Every 30 s. Kept for the status page, never answered. |
| `{"t":"result","req_id":N,"result":{...}}` | The answer to a command (below). |
| binary, kind 7 | One batch (below). |
| binary, kind 4 | A command's log text, ahead of its result (below). |

`state` is the bridge's own report (firmware version, counters); hms-cpap
shows it and acts on none of it.

A hello whose state carries `"probe": true` or `"portal_test": true` is a
test of this address: the setup page's test, or a bridge testing hms-cpap
before it switches here. It is answered with `{"t":"ack"}` and nothing
else; its state is not kept, it is not the bridge's session, no command is
sent on it, and a bridge never seen before does not appear because of it.
The bridge closes it within seconds.

### Down (hms-cpap to bridge)

| Frame | Meaning |
|---|---|
| `{"t":"ack"}` | The answer to `hello`. |
| `{"t":"ack_sectors","seq":N,"status":S,...}` | The answer to one batch (below). |
| `{"t":"cmd","cmd":"<name>","req_id":N,...}` | A command (below). |
| `{"t":"error","error":"..."}` | A frame that could not be read. |
| binary, kind 8 | One chunk of a firmware image, after an `ota` command ([Updating the bridge](#updating-the-bridge)). |

A file (binary kind 5) is ignored.

## Commands

A bridge takes these commands from a local hms-cpap:

| Command | Arguments | What the bridge does |
|---|---|---|
| `stream` | `url`: an IP address or hostname only (the bridge adds `ws://` and the path), or `""` for the cloud; `port`: 1 to 65535, optional, 8894 when left out | To another hms-cpap: tests the new target with a probe hello, answers, and only then keeps the address and port and moves; on a failed test nothing changes. To the cloud (`""`): nothing is tested; the bridge answers on this connection, keeps the cloud, and restarts. |
| `reboot` | | Restarts. Never answered. |
| `logs` | `n`: lines, 1 to 5000 (200 when left out) | Sends its log as kind 4 frames, then the result. |
| `restate` | | Sends its card statement again. |
| `config_reset` | | Forgets its network and stream address and restarts into setup. Keeps its name and pairing. Answered first. |
| `config` | `get`: `true`; or `set`: an object of 1 to 16 settings (strings of at most 64 characters, booleans, whole numbers), never `stream_url` or `stream_port` (those are `stream`'s). Firmware 1.0.1 and later. | Answers its settings as `values` (the WiFi password as `***`, the pairing secret and token left out) and `pending_reboot`, the settings written that apply at its next start. A `set` checks every key first and writes all or nothing; a new network (`ssid`, `pass`) is joined and tested first and the old one kept when the test fails. Never restarts by itself. The answer names `risks` for a lowered sequence counter or a changed identity. |
| `ota` | `target`: `"tapper"`, `size`: the image's bytes, `sha256`: its digest, 64 hex digits; no `url` | Takes the image that follows as kind 8 frames, checks it, answers, and restarts into it only on `ok`. Sent by the update route below, never by `POST /api/sleepbridge/command`. |

The answer is `{"t":"result","req_id":N,"result":{"ok":bool,...}}`, with
`error` when `ok` is false; `stream` adds `url`, `changed` (and `switched`,
the same value) and, on a switch to the cloud, `restarting: true`. It can
come on a later connection than the command went on: a `stream` to another
hms-cpap closes the connection to test the new target, then answers on the
one it comes back on. A `stream` to the cloud answers on this connection and
then leaves: expect the disconnect, and no return. A log pull's text comes as
binary kind 4 frames whose header `req_id` is the command's, `seq` counting
the pieces and flags bit 0 on the last.

No command is refused while the machine records: the card keeps the night,
and when to act is the owner's call. But the commands that can cost the
night are **warned** first. The machine counts as recording while the
bridge's sector writes land (a batch with records in the last 15 minutes),
and as "maybe" for a bridge not heard from since hms-cpap started. Then
`reboot`, `config_reset`, `stream`, a `config` `set` that carries `ssid` or
`pass`, and a firmware update answer

```
409 {"ok":false,"warning":"recording","reason":"the machine wrote to its card 2 min ago",
     "recording":"yes","confirm":true,"error":"..."}
```

and nothing is sent. The same request with `"confirm": true` goes at once;
nothing is ever held. `logs`, `restate` and `config` `get` are never warned.
A script that relied on the old behaviour adds `"confirm": true`. A `config`
sent with `confirm` carries `"confirm": true` to the bridge too.

**The WiFi password never stays here.** A `config` `set` with `pass` (or the
pairing secret `pair`, or the token `jwt`) puts it in the frame sent to the
bridge and nowhere else: the command kept and listed here shows `"***"`, the
frame is scrubbed once sent, the log never prints it, and the bridge's answer
is kept without them.

A `stream` or `ota` that arrives while the bridge is in the middle of a
switch or an update is answered `{"ok":false,"error":"busy"}`.

A command still waiting for the bridge (`"state":"queued"`) is taken back
with `DELETE /api/sleepbridge/command?req_id=N`; one already sent cannot be
(409).

From the web port:

```
POST /api/sleepbridge/command
{"sender":"TAP-S3-00000123","cmd":"stream","url":""}

{"ok":true,"req_id":815000123,"command":{"state":"sent",...}}
```

It is sent at once when the bridge is online, or on its next hello when it is
not (`"state":"queued"`). 400 for a command or argument a bridge does not
take, 404 for a bridge never seen. `GET /api/sleepbridge` lists each bridge's
last 20 commands, newest first, with `state` (`queued`, `sent`, `answered`),
`result` and, for `logs`, the text.

### Binary frame header

| Offset | Size | Field |
|---|---|---|
| 0 | u32 | `req_id`: 0 for a batch; the command's for a log text or a firmware chunk |
| 4 | u32 | `seq`: counts batches on this connection from 0, echoed in the ack; counts the pieces of a log text or the chunks of an image from 0 |
| 8 | u16 | `flags`: bit 0 set on the last frame of an item (always 1 for a batch) |
| 10 | u16 | `kind`: 7 a batch (up), 4 a log text (up), 8 a firmware chunk (down) |
| 12 | | the body |

## Batches

Every record carries a 64-bit sequence number. The bridge numbers its
records in one increasing space; the high 32 bits are the bridge's boot
count, so a reboot moves the sequence on, never back.

### Batch header (18 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic: `CYS1`, `CYS2` or `CYR1` |
| 4 | u16 | `count`, the number of records, at most 512 |
| 6 | u64 | `first_sequence`, the first record's sequence; the rest follow by one |
| 14 | u32 | `geometry_epoch` |

### CYS1: sector writes

`count` records of `lba` (u32) and the 512 bytes the machine wrote there.
The body is exactly `18 + count * 516` bytes, or it is refused.

### CYS2: sector writes, fills folded

The same header with magic `CYS2`. Each record is `lba` (u32), a kind byte,
then:

- kind 0: the 512 bytes;
- kind 1: one byte, meaning that byte 512 times (a fresh FAT, a zeroed block).

hms-cpap expands a CYS2 to the CYS1 it stands for before anything else reads
it, and keeps only the CYS1. A record of another kind, or a body that is not
exactly its records, refuses the whole batch.

### CYR1: sector reads

The same layout as CYS1, magic `CYR1`: sectors the machine READ, around a
mount (the boot sector, the FAT, the root directory), in the same sequence
space as the writes.

### Heartbeat

A CYS1 header with `count` 0 and nothing after it. Answered with the mark;
stores nothing.

### Card statement

A CYS1 header with `count` 0 followed by a JSON object, sent when the
machine mounts a card:

```json
{"cid":"<32 hex>","csd":"<32 hex>","capacity_blocks":15523840,"mount":3,"seq":1288490188800}
```

`cid` is required, and either `csd` or a layout (`sectors_per_cluster`, a
power of two up to 128, and `data_begin_lba`). `mount` is the boot the mount
was seen in, and `seq` the sequence of the first record after it. A
statement saying neither is refused. It is stored at its place in the stream
and moves no mark.

## The ack

For each bridge hms-cpap holds a high-water mark: the last sequence stored.
The ack carries it, and the bridge drops every record at or below it and
sends the rest again. So:

- A batch wholly at or below the mark is a re-send: acked with
  `duplicate: true`, not stored again.
- A batch overlapping the mark is stored; `accepted` counts its new part.
- A batch starting past `mark + 1` is a gap: stored, acked with `gap: true`,
  and the missing range recorded. A gap is records the bridge lost (its queue
  overflowed, or it rebooted while hms-cpap was away).
- A bridge's first batch is never a gap, however high it starts.
- The mark never moves backwards.

```json
{"t":"ack_sectors","seq":17,"status":200,"ok":true,"ack":1288490188863,"accepted":64,"gap":false,"duplicate":false}
{"t":"ack_sectors","seq":18,"status":200,"ok":true,"ack":1288490188863,"heartbeat":true}
{"t":"ack_sectors","seq":19,"status":200,"ok":true,"ack":1288490188863,"card":true,"cid":"..."}
{"t":"ack_sectors","seq":20,"status":400,"ok":false,"error":"record count disagrees with body length","ack":1288490188863}
```

`status` is 200 when the batch was taken. A 400 is a batch that can never be
taken as sent and still carries the mark, so the bridge can move past it. A
500 means it was not stored; the bridge sends it again.

**Stored before acked.** A batch is written to a temporary file, flushed to
disk and renamed into place; the mark is saved the same way after it; only
then is the ack sent. If hms-cpap stops anywhere in between, the mark is
where it was, the bridge sends the batch again, and it lands on the same file:
stored once.

## When hms-cpap is away

The bridge keeps unacknowledged records in its own memory (more than a
night's writes) and sends them when hms-cpap answers again, from the last ack. If it
is away longer than the bridge can hold, or the bridge restarts meanwhile,
the records in between are lost and show as a gap. The bridge does not fall
back to the cloud.

## On disk

```
<data_dir>/sleepbridge/<bridge>/          the rebuilt card, read as a local folder
<data_dir>/sleepbridge/<bridge>/batches/  what the stream sent:
    <first>-<last>.cys                    a batch as received (CYS2 expanded)
    cards/<next>-<ms>-<n>.json            a card statement, before sequence <next>
    cursor.json                           the high-water mark
    gaps.jsonl                            one line per gap
    held.json                             files seen in part, never written
    geometry.json                         the card's layout, across restarts
    bridge.json                           the bridge's name, label and chip id
    learned.cbl1, learned.json            a card learned on a computer, below
    diag/states-<YYYYMMDD>.jsonl          what the bridge said, a day (UTC) per file
    diag/export/                          the last diagnostics file made
<data_dir>/sleepbridge/learned/           the latest card learned on a computer:
    card.cbl1, card.json                  its layout, and when and from which file
```

## Diagnostics

A bridge states its own counters with its hello and every 30 s after it: what
its capture lost and why, the blocks it decoded per write command, its
uplink, its uptime. hms-cpap keeps each one as a line, with every disconnect
and every rebuild that wrote files, for 7 days. There is nothing to switch
on.

```
GET /api/sleepbridge/<bridge>/diagnostics            a zip, as a download
GET /api/sleepbridge/<bridge>/diagnostics?days=2     batches of the last 2 days (1 to 31, default 7)
GET /api/sleepbridge/<bridge>/diagnostics?sectors=1  with the batches themselves
```

The Devices page has it as "Download diagnostics" under the bridge's logs.

| In the zip | What |
|------------|------|
| `README.txt` | What is in the file, in plain words. |
| `bridge.json` | The bridge as `GET /api/sleepbridge` lists it, the hms-cpap version, when the file was made. |
| `states/states-<YYYYMMDD>.jsonl` | One line per hello, state, disconnect and rebuild: `{"at": seconds, "t": "hello" \| "state" \| "closed" \| "rebuilt", "body": {...}}`. |
| `batches.jsonl` | One line per stored batch: `{"file", "at_ms", "kind": "writes" \| "reads", "first", "n", "epoch", "runs": [[first lba, count], ...]}`. Addresses, no contents. |
| `held.json`, `gaps.jsonl`, `cursor.json`, `geometry.json`, `forgotten.json`, `first-seen.json`, `cards/` | The receiver's own notes from the folder above (`first-seen.json` is its `bridge.json`). |
| `hms-cpap.log` | The last 2 MB of hms-cpap's log, when it keeps one. |
| `sectors/*.cys` | Only with `sectors=1`: the batches as received. |

Without `sectors=1` the file carries no therapy data: counters, sector
addresses, the card's id and file names. With it, the file holds what the
machine wrote to its card.

## A card learned on a computer (.cpapcard)

A bridge put on a card the machine has used for months never saw that card's
layout or its folders being written. CpapDash Desktop's **Export for HMS
CPAP** reads the card once in a computer and writes one `.cpapcard` file: a
zip of the card's files at their card paths, plus `baseline.cbl1`, the card's
layout and metadata sectors:

```
"CBL1"   u32 LE json_len   json statement   u32 LE count   count x (u32 LE lba, 512 bytes)
```

The statement names the layout (`fat`, `partition_lba`,
`sectors_per_cluster`, `data_begin_lba`, `root_cluster`, `root_dir_lbas`,
`fat_begin_lba`, `boot_sha256`) and some labels (`volume_serial`,
`machine_serial`, `brand`) nothing keys on. The sectors are the partition
table, the boot sector, FAT #1 over the clusters in use and every folder's
sectors: never the nights. At most 32 MB.

Upload it on the **Upload** page, as a card zip. The nights go in as a card
zip's do. The layout is checked by content first (the boot sector parses,
agrees with the statement and hashes to `boot_sha256`; the root folder reads
as one; the FAT starts with its marks); a refused layout never refuses the
nights. Kept, it goes to every bridge banked here except one that read another
layout from its own card, and to a bridge that connects for the first time
afterwards unless another bridge already holds that card. With the Sleep
Bridge off it is kept for later.

A bridge that holds one feeds it to the rebuild first, every time the rebuild
starts, as a mount read in bridge session 0 (a bridge counts its sessions
from 1): every captured write outranks it, and a boot sector the stream reads
wins over it. A FAT16 card is kept but not fed (the rebuild reads FAT32).
`GET /api/sleepbridge` shows the install's latest learn (`learned_card`) and,
per bridge, `learned`: the card, how it was used, and a verdict, `waiting`
(nothing written since), `latched` (a session confirmed the layout by its boot
sector or its writes), `mismatch` (another card) or `not_used`.

The batches are the record; the card files are derived from them. After a
restart the rebuild reads the whole bank again from the start. A file is
written only when every sector of it was seen; a file still missing sectors is
listed in `held.json` and never written with holes in it.

`geometry.json` is the card's layout as the rebuild trusts it (sectors per
cluster, where the data and the FATs begin, the root cluster), the card it
describes, where it came from (`read`: the card's boot sector; `stated`: the
bridge's card statement; `solved`: from the writes alone) and what confirmed
it in which bridge session. It is written durably when a layout is first
trusted and whenever it changes, and read when hms-cpap starts, before any
batch is fed, so a restart neither forgets the layout nor holds the session
until the bank proves it again. It is a cache of what the batches said last:
when a later boot sector says otherwise, the boot sector wins and the file is
rewritten. Delete it and the bank establishes it again. (A build before it
kept the same thing as `rebuild.state`; that file is read once and replaced.)
The status page shows it under each bridge's `rebuild.geometry`.

## Updating the bridge

A bridge pointed at hms-cpap never hears from the cloud, so its firmware
comes from here, over the same connection it streams on. hms-cpap sends an
image you have (a `.bin` file), or the public release for the bridge's board.

```
POST /api/sleepbridge/TAP-S3-00000123/update
Content-Type: application/octet-stream    (the image as the body; ?confirm=true)
    or multipart/form-data with a file field (and a "confirm" field)
    or application/json {"source":"release","confirm"?:true}

200 {"ok":true,"req_id":815000124,"job":{...},"update":{"phase":"sending",...}}
```

Refused with 400 when the body is not a Sleep Bridge image (the ESP32 image
magic and an app descriptor whose project is `sd_capture`), 404 for a bridge
never seen, and 409 while it is not connected or while an update is already
running. **While the machine writes to its card** (a batch with records in
the last 15 minutes) it answers 409 with the recording warning of
[Commands](#commands) and runs at once when sent again with `confirm`: an
update parks the bridge's capture while it writes its flash, so the person
is told, never held.

**The public release.** `sleep_bridge.release_feed` in `config.json` names a
public JSON document, by default
`https://fw.cpapdash.com/public/tapper/latest.json`:

```
{"schema":1,"component":"tapper","version":"1.0.2","released_at":"...",
 "variants":{"":{"url":"https://.../tapper-1.0.2.bin","size":1136528,"sha256":"<64 hex>"}}}
```

It is read over HTTPS on a bridge's hello and when the Devices page loads,
never on a timer, and `GET /api/sleepbridge/release?sender=` answers
`{"state","version","available","variant","size","error"?}` for one bridge.
`state` is `ok`, `not_published` (the address answers 403 or 404: update from
a file), `failed` (out of reach or malformed), `off` (the setting is empty) or
`unchecked`. A release is offered only to a bridge whose hello states its
board (`state.variant`) and only when the feed lists that board; the image is
downloaded and checked against the feed's `size` and `sha256` before a single
byte goes to the bridge, and a mismatch ends the job `failed`
(`image_unavailable`) with nothing sent. Nothing is ever sent unasked.

On the stream connection, hms-cpap then sends:

1. `{"t":"cmd","cmd":"ota","req_id":N,"target":"tapper","size":S,"sha256":"<64 hex>"}`,
   the image's byte count and SHA-256 (lowercase hex);
2. the image as binary frames with the header above: `req_id` N, `seq` from
   0, `kind` 8, each carrying the next 4096 bytes of the image and nothing
   else, the last one (possibly shorter, never empty) with flags bit 0 set.

The bridge writes each chunk into its spare firmware slot as it lands, so the
connection's own flow control paces the flash. When the last chunk is in it
checks the byte count and the digest against the command, verifies the
image, and answers `{"t":"result","req_id":N,"result":{"ok":true,"slot":
"ota_1","version":"1.0.0","project":"sd_capture","built":"..."}}`; then it
restarts into the new image, so expect the disconnect. On any failure (a
chunk out of order, a byte count or digest that disagrees, an image its
loader rejects, 60 s without a chunk) it answers `{"ok":false,"error":...}`,
drops the slot, and keeps running what it has. It never restarts on an
error. Its next hello carries `fw_version`, which `GET /api/sleepbridge`
shows per bridge.

`GET /api/sleepbridge/{bridge}/update` follows the job. Its top level is the
job object every page reads (`ota` on each bridge in `GET /api/sleepbridge`):

```
{"job_id","serial","kind":"tapper","path":"local","origin":"owner","source":"file x.bin"|"release 1.0.2",
 "confirmed_while_recording","phase","step":1,"steps":1,
 "steps_detail":[{"target":"tapper","phase","bytes","total","bytes_meaning":"sent",
                  "version_before","version_target","version_after"}],
 "reason","detail","retryable","last_heard","started_at","updated_at","ended_at"}
```

| `phase` | meaning |
|---|---|
| `preparing` | the release image is being downloaded and checked |
| `transferring` | `bytes` of `total` handed to the connection |
| `verifying` | every chunk went; the bridge is checking and answering |
| `restarting` | answered `ok`; the bridge is rebooting into the image |
| `done` | the bridge came back; `version_after` is what it runs now |
| `failed` | `reason`: `refused_image` (its answer, in `detail`), `connection_lost`, `back_on_old_version` (it came back on the version it ran), `image_unavailable`, `offline`, `interrupted` (hms-cpap restarted mid-update) |

No clock fails a job: a bridge that does not answer stays `verifying`, and
one that does not come back stays `restarting` with `last_heard` as the
fact; its next hello ends the job. The job is kept in
`<data_dir>/ota/sleepbridge/<bridge>.json`, so a restart of hms-cpap reads it
back (one cut before `restarting` becomes `failed`, `interrupted`).

The older shape stays under `"update"` for one release, for scripts:
`phase` `sending`, `waiting`, `restarting`, `done` or `failed`, with `sent`,
`total`, `error`, `fw_before`, `fw_after`, `image_version`.

## Licence

hms-cpap's source is MIT. The Sleep Bridge component that rebuilds files from
the stream is a prebuilt binary under its own licence,
[LICENSE-sleepbridge](../LICENSE-sleepbridge), published as versioned assets on
this repository's releases and pinned by version and SHA-256 in
`cmake/sleepbridge-pins.cmake`. Its one public header is
`<sleepbridge/rebuild.h>`. A build with `-DBUILD_WITH_SLEEPBRIDGE=OFF` (the
default from source) has none of it and refuses bridges as described above.
