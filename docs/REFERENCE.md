# HMS-CPAP Full Reference

> This is the long-form reference that used to be the README. The short README lives at [../README.md](../README.md).

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![GHCR](https://img.shields.io/badge/ghcr.io-hms--cpap-blue?logo=docker)](https://github.com/hms-homelab/hms-cpap/pkgs/container/hms-cpap)
[![Build](https://github.com/hms-homelab/hms-cpap/actions/workflows/docker-build.yml/badge.svg)](https://github.com/hms-homelab/hms-cpap/actions)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-support-%23FFDD00.svg?logo=buy-me-a-coffee)](https://www.buymeacoffee.com/aamat09)

**Lightweight C++ microservice for CPAP data collection with built-in web dashboard, PDF reports, and Home Assistant integration.**

> ### ⚠️ Not a medical device
>
> HMS-CPAP is a hobbyist data viewer. It is **not** a medical device, it is **not**
> cleared or approved by any regulator, and it **cannot** diagnose anything or tell
> you whether your therapy is working. It is not a monitoring or alarm system.
>
> **Never change your therapy settings based on this software.** Talk to the
> clinician who manages your therapy. The numbers here can be wrong: the parsers
> read undocumented, reverse-engineered formats, and data collection can fail
> silently.
>
> Read **[DISCLAIMER.md](../DISCLAIMER.md)** before using this. By using it you accept
> the [Terms of Use](../TERMS.md).
>
> This project is independent and is **not affiliated with or endorsed by** ResMed,
> Philips, Löwenstein, SleepHQ, or any other company named here. See [NOTICE](../NOTICE).

Automatically extracts sleep therapy data from ResMed, Löwenstein Prisma, BMC / React Health Luna, Philips DreamStation 2 (through your own OSCAR), Sefam and Resvent machines (the [README](../README.md#what-it-is) has the table of what works from which source), parses EDF/WMEDF files with its own signal-analysis engine, and publishes 47+ metrics to Home Assistant via MQTT discovery. Includes a full Angular web UI with detailed waveform charting, PDF report generation, O2Ring pulse oximetry, automatic SleepHQ export, LLM-powered session summaries, and ML intelligence. Data comes from a Sleep Bridge Lite streaming to this computer, Bluetooth from this computer (AirSense 11, AirCurve 11, DreamStation 2), a Mule & Miner, an ezShare or FlashAir WiFi SD card, a local folder, or the upload page. With Remote on (9.0.0), a paired phone reads it from anywhere through CpapDash's relay.

## Screenshots

**Dashboard** -- Laid out like the CpapDash app: the CpapDash Index ring (7-night average, last night beside it), AHI, usage and mask leak gauges with the night's event indices, AI session summary, therapy insights, STR daily indices, sleep events as one dot per event, pressure gauges, respiratory metrics, and 30-day trend charts with tooltips.

![Dashboard](screenshots/dashboard.png)

**Sessions** -- Nightly session list with O2Ring SpO2/HR, event breakdown, and live session indicator.

![Sessions](screenshots/sessions.png)

**Events** -- Searchable table of every respiratory event across all nights. Filter by date range, event type, and minimum duration; every row links to its night.

![Events](screenshots/events.png)

**Session Detail** -- AHI, duration and events gauges (events split by type, with the night's time in apnea), O2Ring SpO2/HR overlay, 13 zoomable signal charts, event markers, and doughnut event distribution.

![Session Detail](screenshots/session-detail.png)

**PDF Reports** -- Generate multi-night therapy reports with date range picker. Download as PDF for sharing with your doctor.

![Reports](screenshots/reports.png)

**Settings** -- Configure data source, O2Ring oximetry, SleepHQ sync, database, MQTT, LLM summaries, ML training, and device identity. Hot-reload without restart.

![Settings](screenshots/settings.png)

**Upload** -- Bring data in by hand from any browser -- no shared network or WiFi SD required. Drop a CPAP `.zip` (ResMed, Löwenstein Prisma, BMC / React Health Luna, Sefam, Resvent, or a DreamStation 2 through your own OSCAR; see [UPLOAD.md](UPLOAD.md)) and it merges into the archive and reparses; drop a Wellue O2 Ring `.csv` export and it parses server-side into an oximetry session. The O2 Ring path is a simple, OSCAR-free way to actually view your pulse-oximetry data.

![Upload](screenshots/upload.png)

## Supported Devices

| Manufacturer | Models | Live Sessions | Data Import |
|---|---|---|---|
| **ResMed** | AirSense 10, AirSense 11, AirCurve 10, AirCurve 11 | Yes -- EDF files grow during therapy, real-time charts with 65s refresh | Yes |
| **Philips** | DreamStation 2 | Yes, through a Sleep Bridge Lite and your own OSCAR (its files are encrypted); over Bluetooth, after the night | Yes, through your own OSCAR |
| **Lowenstein** | Prisma SMART max | Yes, through a Sleep Bridge Lite -- the run's signal file grows during therapy (SDD-086) | Yes |
| **Lowenstein** | Prisma Line (20A, 20C, 25S, 25ST), Prisma Smart (Plus, Soft) | No -- files written post-session | Yes |
| **Sefam** | S.Box AUTO (1263R), SleepBox AUTO (1200R) | No -- the card is read after the night | Yes |
| **BMC / React Health** | Luna | Yes, through a Sleep Bridge Lite (flow and pressure per minute, growing live); from a card or an ezShare, after the night | Yes |
| **Resvent** | iBreeze 20A | No -- the machine writes a session when it ends | Yes |

An ezShare WiFi SD card works with a ResMed machine and a Luna; a Sefam card
in one is not tested yet, and a Löwenstein Prisma does not work with one (the
ez Share fails with error 601). A Toshiba FlashAir works with a ResMed machine; a Luna or Sefam card in
one is read the same way as in an ezShare, through a copy of the card in
`archive_dir`, and is not tested yet on a real machine. A Luna or Sefam card
is also read from a local folder or the upload page.

**ResMed** EDF files grow incrementally during therapy, enabling live session monitoring with pulsing LIVE badge and auto-refreshing charts.

**Lowenstein Prisma SMART max** grows its run's `signal_NNN.wmedf` during therapy; through a Sleep Bridge Lite, hms-cpap shows mask-on, live events and the live minute, and closes the night on the machine's own stop write (SDD-086).

**Lowenstein Prisma** (other models) files are written atomically after each mask-on/mask-off cycle. Prisma Line machines write `therapy.pdat` (ZIP archive) to SD card. Prisma Smart machines write raw directory trees. Both formats are auto-detected. Full session parsing includes WMEDF signals, XML events, AHI/event metrics, and breathing summaries.

A **Löwenstein prisma20A** (Prisma Line) is read after the night from a local
folder or the upload page (its `therapy.pdat`, with `config.pcfg` beside it),
and from a Sleep Bridge Lite on its card, which is not tested yet on a real
machine. Through a Sleep Bridge the card is known by its `config.pcfg` alone,
and its nights arrive once the bridge has written `therapy.pdat` whole; a
`therapy.pdat` or `config.pcfg` that changes on the card is read again.

## Features

- **App-Style Web Dashboard** - Laid out like the CpapDash app: index ring, AHI / usage / leak gauges, per-type event arcs with their share, an interactive events chart (point at or tap a dot for its type, time and length), time in apnea, pressure gauges, AI summary, therapy insights, ML predictions, and trend charts with tooltips
- **Apple Watch** - Sleep stages, blood oxygen, heart rate and breathing rate beside the CPAP night, pushed from the iPhone by Health Auto Export and set up from the Devices page. Off until set up; what the watch sends stays in the install
- **Bluetooth Nights End on the Machine's Word** - A stream that drops and comes back leaves the night in progress; the machine's own summary after therapy finishes it, with no timer. A night cut short is pulled again from the machine's stored pages, and the Sessions page offers "Recover from the machine" for it
- **Home Assistant Add-on** - Install CpapDash from the Apps store and run it through Ingress: no port to open, no second password, and the MQTT broker's credentials are discovered rather than typed. Add `https://github.com/hms-homelab/hms-cpap-ha-addon` under Settings -> Apps -> Repositories
- **CpapDash Index** - One number per night from usage, AHI and leak, with a 7-night average on the dashboard. Defined once in the shared parser so this project, the app and the cloud cannot drift apart, and computed on read so it is never a stale stored value
- **ResMed myAir Comparison** - Optional and read only. Pulls ResMed's own nightly summaries and shows their score, and the four sub-scores behind it, next to CpapDash's, per night and per component. Your myAir password is used once and erased; a revocable token replaces it. Useful for exactly one thing: spotting a night where the two disagree about something they should have read the same
- **2 Data Sources** - ezShare WiFi SD + bridge, or local files
- **47+ Metrics** - AHI, leak rate, pressure, usage hours, events, daily summary, LLM AI summary
- **Home Assistant Auto-Discovery** - Instant MQTT integration with 47 sensor entities
- **PDF Reports** - Generate multi-night therapy reports for sharing with your doctor
- **Therapy Insights Engine** - Automated analysis of AHI trends, leak correlation, compliance, best/worst nights
- **Pulse Oximetry** - Wellue O2Ring SpO2/HR with ODI calculation, session overlay, and fallback in session cards
- **Manual Upload Page** - Drag-and-drop a CPAP `.zip` or a Wellue O2 Ring `.csv` from any browser, no shared network needed. CPAP zips merge into the archive and reparse; O2 Ring CSVs (both Wellue export dialects, auto-detected sample interval) become oximetry sessions -- an OSCAR-free way to view your O2 ring data. See [docs/UPLOAD.md](UPLOAD.md)
- **Equipment & Supply Reminders** - Track machine and accessories per profile, with wear computed from your in-use dates. Publishes days-left and wear sensors to Home Assistant plus a due/overdue event so an automation fires once per crossing. Optional CpapDash cloud sync. See [Equipment & Supplies](#equipment--supplies)
- **SleepHQ Auto-Export** - Automatically forward each completed night's raw data to SleepHQ via their public API, toggleable on session complete and on local import, plus a manual per-night "Upload to SleepHQ" button
- **Multi-Database** - PostgreSQL, MySQL/MariaDB, or SQLite (auto-created on first run)
- **Signal Charts** - Per-minute resolution with event markers and oximetry overlay
- **Events Explorer** - A searchable table of every respiratory event across all nights: filter by date range, event type, and minimum duration; every row links to its night. Reads the event store directly, so it never depends on the machine's daily summary being present
- **Live Sessions** - Pulsing LIVE badge, 65s auto-refresh, growing charts during therapy
- **ML Intelligence** - AHI prediction, compliance forecasting, mask fit risk, anomaly detection
- **LLM Session Summary** - AI-generated therapy analysis (daily, weekly, monthly). Runs
  against Ollama, or any server speaking the OpenAI chat API: OpenAI itself, OpenRouter,
  LM Studio, vLLM, llama.cpp, or Ollama's own `/v1` surface. Set `llm.provider` to
  `openai` and put that server's BASE URL in `llm.endpoint`; the path is appended for
  you. `gemini` and `anthropic` are also supported.
- **Windows + Linux** - Native builds for both platforms, Docker image for CI


## Table of Contents

- [Supported Devices](#supported-devices)
- [Quick Start](#quick-start)
- [Docker](#docker)
- [Data Sources](#data-sources)
- [Configuration](#configuration)
- [CLI Reference](#cli-reference)
- [Deployment](#deployment)
- [Equipment & Supplies](#equipment--supplies)
- [Home Assistant Integration](#home-assistant-integration)
- [ResMed myAir](#resmed-myair)
- [Architecture](#architecture)
- [Development](#development)
- [FAQ](#faq)
- [Contributing](#contributing)

## Quick Start

Download it, run it, and go through five steps in a browser. No config file, no
terminal, no YAML.

### Windows

Download `HmsCpapInstaller-Setup.exe` from
[Releases](https://github.com/hms-homelab/hms-cpap/releases) and run it. It
installs to your user profile, so it never asks for administrator rights. When
it finishes, HmsCpap Installer appears in the notification area and your browser
opens on the setup wizard.

The tray icon gives you Open Dashboard, Sync Now, and a Start at Login
checkbox. It keeps the service running and restarts it with you.

### macOS and Linux

Download `hms-cpap-macos-arm64.zip` (or build from source on Linux), unzip, and
run the binary:

```bash
./hms_cpap
```

Your browser opens on http://localhost:8893/setup. If you are on a headless box
or in a script, pass `--no-browser` and open that URL yourself.

### What the wizard asks

1. **Where the data lives.** The built in option is a single file in your data
   folder and needs nothing installed. If you already run PostgreSQL or MySQL,
   choose it and CpapDash will test the connection, tell you whether that
   database already holds sessions, and offer to create it for you.
2. **Where the data comes from.** Scan the network for a CpapDash Mule and
   Miner, point at a folder of card files, or enter an ezShare address.
3. **Anything else**, all optional and all off by default: Home Assistant over
   MQTT, plain language night summaries from a local LLM, machine learning
   insights, and mirroring your equipment and cleaning lists to a CpapDash
   account.
4. **Whether it starts by itself**, at login or at boot.

Press Finish and it writes the config, restarts itself, and lands you on the
dashboard.

### Checking a configuration without starting

```bash
./hms_cpap --preflight
```

Validates the data folder, the web port, the database credentials and the
source, then tells you what is wrong and what to change. Startup runs the same
checks and refuses to boot rather than half starting, so a busy port or a wrong
password is named once instead of turning into a restart loop.

### Build from source

```bash
git clone https://github.com/hms-homelab/hms-cpap.git
cd hms-cpap
mkdir build && cd build
cmake .. && make -j$(nproc)
./hms_cpap
```

The wizard works the same way from a source build. Everything below this point
is for people who would rather set things by hand, which is still fully
supported: the wizard only writes the same `config.json` you can edit yourself.

## Data Sources

Which machine works from which source is in the [README](../README.md#what-it-is)'s table. The sources:

### Sleep Bridge Lite

**How it works:** the Sleep Bridge Lite sits between the machine and its SD card, reads the card bus, and streams what the machine writes to this computer; hms-cpap rebuilds the card in the machine's own layout and reads it live (ResMed, Luna, Prisma SMART max) or after each session ends (a DreamStation 2, through your own OSCAR). Setup, the protocol and the live topics: [SLEEP_BRIDGE_LOCAL_STREAM.md](SLEEP_BRIDGE_LOCAL_STREAM.md).

### Bluetooth from this computer

An AirSense 11 or AirCurve 11, paired from the Devices page, is read live over Bluetooth; a DreamStation 2 gives its night after therapy. No card or bridge needed.

### Mule & Miner

In Bluetooth mode a Mule & Miner streams the machine's night to this computer ([MULE_LOCAL_STREAM.md](MULE_LOCAL_STREAM.md)); with an ezShare card it is the WiFi bridge described under ezShare below.

### Remote (9.0.0)

Not a source: with "Let my paired phones reach this install from anywhere" on in Settings, a phone paired at home reads this hms-cpap from anywhere through CpapDash's relay, encrypted from the phone to hms-cpap (SDD-100). Needs the Remote plan or Pro on the CpapDash account; at most 3 hms-cpaps per account.

The two sources below are the older ones; the WiFi SD adapter sits in any standard SD card slot:

### ezShare WiFi SD (Recommended)

**How it works:** The ezShare creates its own WiFi AP, which means it can't talk to your home network directly. You'll need a bridge to bring it onto your network. A convenient dual-WiFi bridge is provided by [hms-mm](https://github.com/hms-homelab/hms-mm) -- one radio connects to the ezShare, the other to your home WiFi, and it serves the files over HTTP. HMS-CPAP polls the bridge every 65s.

**Hardware (optional):** ezShare WiFi SD adapter + a bridge device running [hms-mm](https://github.com/hms-homelab/hms-mm) firmware.

**Setting the bridge up:** the [hms-mm web flasher](https://hms-homelab.github.io/hms-mm/) flashes both ESP32-C3 boards from Chrome or Edge with nothing installed, then writes your home WiFi and the card's WiFi to the mule over the same USB cable. Once it is on your network, point HMS-CPAP at it with `"source": "ezshare"` and `"ezshare_url": "http://cpapdash.local"`.

### Local Filesystem

**How it works:** Reads EDF files directly from a local directory (USB drive, NAS share, or mounted storage).

**Use case:** Offline analysis, importing historical data, or running without WiFi SD hardware.

**Setup:**

1. Copy the **whole** ResMed SD card to a local path (or mount the card directly).
   Copy the card ROOT, not just `DATALOG`: `STR.edf` sits beside `DATALOG`, and
   without it you lose the machine's own nightly summaries.
   ```bash
   # Example: mount SD card
   sudo mount /dev/sdb1 /mnt/cpap-sd

   # Or copy to NAS/local disk. Note the trailing /. copies the card CONTENTS
   cp -r /mnt/cpap-sd/. /mnt/archive/cpap/
   ```

   The result must look like this:
   ```
   /mnt/archive/cpap/          <-- this is what you configure
   ├── STR.edf                 <-- nightly summaries
   ├── Identification.tgt
   └── DATALOG/
       ├── 20260206/
       └── 20260207/
   ```

2. Configure hms-cpap to use local mode. **`local_dir` is the card ROOT, the
   folder holding both `STR.edf` and `DATALOG`. Never `DATALOG` itself.**
   ```bash
   CPAP_SOURCE=local
   CPAP_LOCAL_DIR=/mnt/archive/cpap
   ```
   Or via `~/.hms-cpap/config.json`:
   ```json
   {
     "source": "local",
     "local_dir": "/mnt/archive/cpap"
   }
   ```

   If you point it at `DATALOG` by mistake, hms-cpap refuses to import and shows
   a red banner naming the folder to use instead. It keeps serving nights you
   have already imported, so nothing is lost, but nothing new is added until
   the path is corrected.

3. Start hms-cpap. It will poll the directory each burst interval for new sessions.

4. **Import existing history:** Open Settings in the web UI, expand "Import History", and click **Import History**. The start/end dates auto-populate from your DATALOG folder. This parses all EDF files and saves them to the database. See also the [CLI Reference](#cli-reference) for command-line alternatives.

**Expected directory structure:**
```
DATALOG/
  20250815/
    23243570851_BRP.edf    # Breathing pattern
    23243570851_PLD.edf    # Pressure/leak data
    23243570851_EVE.edf    # Events (apneas, hypopneas)
    23243570851_SAD.edf    # SpO2/heart rate (if oximeter)
    23243570851_CSL.edf    # Clinical summary
  20250816/
    ...
  STR.edf                  # Daily therapy summaries
```

### Lowenstein Prisma

Both data source paths above (ezShare, local) work with Lowenstein machines. Set `CPAP_SOURCE=lowenstein` and point `CPAP_LOCAL_DIR` at the SD card contents or a copy. HMS-CPAP auto-detects both Prisma formats:

**Prisma Smart** writes a raw directory tree:
```
therapy/
  events/
    20260514/
      event_000370.xml      # Respiratory events (apneas, hypopneas)
    20260515/
      event_000380.xml
  signals/
    20260514/
      signal_000370.wmedf   # Therapy signals (pressure, flow, SpO2)
    20260515/
      signal_000380.wmedf
```

**Prisma SMART max** (newer firmware, e.g. 3.17) writes a combined tree, with
events and signals together under a per-night session folder and 3-digit
sequence numbers:
```
0040181394/                # device serial
  20260607/
    0000/                  # session index
      event_000.xml
      signal_000.wmedf
      trendCurves.tc
  20260620/
    0001/
      event_003.xml
      signal_003.wmedf
```
Point `local_dir` at either the SD root (containing the serial folder) or the
serial folder itself; HMS-CPAP detects this layout automatically.

A SMART max names no serial in a `device.xml`; the 10-digit folder is its
serial (leading zeros kept). When its files grow in the folder (a Sleep
Bridge's rebuild), a night is read as it is written (SDD-086; built from the
format, not yet run against a machine here): each run file is read from where the last read stopped, and the
run is parsed again on its first sight, when a minute completes or a named
event lands. The night closes when the machine writes `statistic.psstat`
after the run, never on a timer; a run that grows after that is open again.
A Sleep Bridge in a SMART max is known by these files, so "Use this bridge"
sets the Löwenstein format. A card with no `statistic.psstat` at its root is
read as a copy: each run is complete as it is parsed.

**Prisma Line** writes ZIP archives:
```
therapy.pdat              # ZIP containing the directory tree above
config.pcfg               # ZIP containing device.xml and configuration
```

Configuration example:
```json
{
  "source": "lowenstein",
  "local_dir": "/mnt/archive/prisma",
  "device_name": "Lowenstein Prisma 20A"
}
```

### Sefam S.Box

Set `CPAP_SOURCE=sefam` and point `CPAP_LOCAL_DIR` at the card contents or a
copy. The card is read after the night rather than during it.

Over WiFi, set `CPAP_TRANSPORT=ezshare` or `CPAP_TRANSPORT=flashair` with
`CPAP_FORMAT=sefam` (in config.json, `"transport"` and `"format": "sefam"`)
and an archive folder: each burst copies the card into `CPAP_ARCHIVE_DIR` and
reads it there. A card rebuilt by a Sleep Bridge Lite is read as a local
folder, the bridge's own, and is recognised as Sefam by its files. None of
these is tested yet on a real machine.

Two device families are supported, and they disagree about what a folder holds,
so point at any level from the card root down and hms-cpap finds the sessions:

**S.Box AUTO (1263R)** writes one session per folder:
```
1263R24337476/
  DATA_1/
    DATA_1.INI            # manifest: channels, start time, device identity
    DATA_1.001            # channel data
  DATA_2/
    ...
```

**SleepBox AUTO (1200R)** writes one folder per DAY, holding every recording
that started that day:
```
1200R99001122/
  251110/
    222516.ini            # one session
    010203.ini            # another, same folder
```

Configuration example:
```json
{
  "source": "sefam",
  "local_dir": "/mnt/archive/sbox",
  "device_name": "Sefam S.Box"
}
```

**What you get, and what you do not.** The signals, breath-by-breath respiratory
mechanics, and apneas. Not an AHI. The machine flags apneas in its own event
bitfield but does not mark hypopneas in any form readable outside Sefam's
software, so hms-cpap computes an apnea-only index and labels it as one rather
than calling it an AHI. Expect it to read lower than a ResMed AHI for the same
night. Nothing is being hidden and nothing is broken: it is a different
measurement.

### BMC / React Health Luna

Set `CPAP_SOURCE=bmc` (format "BMC / React Health Luna" in Setup and
Settings) and point `CPAP_LOCAL_DIR` at the card contents or a copy. Point at
the card root or a folder up to three levels above it, and hms-cpap finds the
card by its files:

```
26601017.000            # one 256-byte record per second of therapy
26601017.evt            # the machine's own events
26601017.idx
26601017.log
26601017.USR
```

Configuration example:
```json
{
  "source": "bmc",
  "local_dir": "/mnt/archive/luna",
  "device_name": "BMC Luna"
}
```

Over WiFi, a Luna card in an ezShare (or a Mule & Miner) or in a Toshiba
FlashAir is copied each burst into `<archive_dir>/bmc` and read there, after
the night. The FlashAir path is not tested yet on a real machine:
```json
{
  "transport": "flashair",
  "format": "bmc",
  "flashair_url": "http://flashair.local",
  "archive_dir": "/mnt/archive/CPAPData"
}
```

**What you get, and what you do not.** Flow, pressure, leak, respiratory rate,
tidal volume, minute ventilation and I:E ratio per minute, and the apneas the
machine marks itself (obstructive and clear airway), which make up its index.
On a bi-level Luna, IPAP, EPAP and pressure support are reported too. The flow
and pressure scales were measured against the machine's own screen. Flow is
patient flow (the leak taken out), as for a ResMed, so it reads lower than the
total flow the Luna's screen shows. Pressure is the machine's own reading,
charted as "Pressure", not as mask pressure; a model whose pressure scale has
not been measured gets no pressure chart. A minute with no reading (the leak at
the machine's cap, or too little of it on the card) is left empty, not drawn
as 0. There is no breath-by-breath (25 Hz) view yet.

The format was decoded from a donated card without reference to any GPL or
vendor source. See `docs/BMC_FORMAT.md` in the parser repository for what is
confirmed, what is supported, and what is still unknown.

### Resvent iBreeze

Set `CPAP_SOURCE=resvent` (format "Resvent iBreeze" in Setup and Settings) and
point `CPAP_LOCAL_DIR` at the card contents or a copy. Point at the card root
or a folder up to three levels above it, and hms-cpap finds the card by its
tree:

```
THERAPY/
  CONFIG/                 # the machine's settings
  RECORD/202612/05/       # one folder a night
    STAT  STAT01          # the day's and the session's summary
    W01_01  P01_01        # waveforms and trends
    EV01  ALM01           # events and alarms
```

Configuration example:
```json
{
  "source": "resvent",
  "local_dir": "/mnt/archive/ibreeze",
  "device_name": "iBreeze"
}
```

The card is also read from the upload page (a zip of the card), which keeps
it under `<data_dir>/uploads/resvent/`. A WiFi SD card (ezShare, FlashAir) is
not offered for an iBreeze: none has been tried in one.

**What you get, and what you do not.** Flow and pressure at 25 Hz, and per
minute the machine's own pressure, leak, respiratory rate, tidal volume,
minute ventilation, inspiratory time and I:E ratio; SpO2 and pulse when an
oximeter is attached to the machine; the obstructive apneas the machine
marks; the machine's name and serial; its mode (CPAP or APAP), pressures,
ramp, humidifier and heated tube levels.

- **Nothing is live.** The machine writes a session to its card only when the
  session ends, so a night appears after the mask comes off. A session under
  about three minutes leaves no record.
- An event the machine marks with an id this build has not measured is kept
  as "other" and counted in no index.
- IPAP and EPAP are not charted yet. The SleepHQ and OSCAR exports do not
  carry an iBreeze night.
- Measured on one iBreeze 20A in CPAP and APAP, on sessions of a few minutes.
  A full night, and the machine's bi-level modes, have not been through it.

The format was decoded from the machine's own card without reference to any
GPL or vendor source. See `docs/RESVENT_FORMAT.md` in the parser repository
for what is measured and what is still open.

### Philips DreamStation card (plain files)

Card format `philips` reads a DreamStation card whose files are **not
encrypted**. A DreamStation 2 encrypts the files on its card and hms-cpap does
not decrypt them: an encrypted card is reported once in the log ("the Philips
card ... is encrypted") and nothing is stored from it. A night read over
Bluetooth (above) is unaffected.

The card's data sits under `P-SERIES/<folder>/`; point `local_dir` at the card
root or a folder up to three levels above it:

```
P-SERIES/<folder>/PROP.BIN      # the machine's identity, key=value text
P-SERIES/<folder>/P0/<session>.B05   # flow, appended as the session goes
P-SERIES/<folder>/P0/<session>.B01   # summary, written at mask-off
P-SERIES/<folder>/P0/<session>.B02   # events, written at mask-off
```

It is read from a folder (`"transport": "local", "format": "philips"`: a card
reader, a card shared on the network, a folder a Mule & Miner fills), or
through an ez Share or a Mule & Miner in proxy mode (`"transport": "ezshare",
"format": "philips"`, with an `archive_dir`: the card's session files are
copied into `<archive_dir>/philips`, never its `D/` and `E/` logs).

**While a session is recorded** the machine writes flow only, a 4-minute block
at a time. The night reads live: flow, breathing rate, I:E, tidal volume and
minute ventilation, and the pressure chart says "Pressure arrives when the
session ends". **When the session ends** its summary and events land, the
session closes at once on its own data, and the pressure the machine delivered
(a 2-minute average) and its events appear. A session that stops growing
without a summary is closed on its data after five minutes.

## Configuration

The setup wizard writes everything below for you, so this section is for people
editing by hand or automating an install.

`config.json` in your data folder is the source of truth. It lives at
`~/.hms-cpap/config.json` (`%USERPROFILE%\.hms-cpap\config.json` on Windows),
and the Settings page and the wizard both write to it. Environment variables
still work as a fallback for anything the file does not set, which is what makes
container and systemd deployments straightforward, but where both exist the file
wins.

Run `./hms_cpap --preflight` after editing to check the result before starting.

See [`.env.example`](.env.example) for the complete list of variable names, and
[`config.json.example`](config.json.example) for the file form.

### Required Variables

```bash
# Data source
CPAP_SOURCE=ezshare          # ezshare | flashair | local | lowenstein | sefam
# Or the two questions: CPAP_TRANSPORT (ezshare | flashair | local) and
# CPAP_FORMAT (resmed | lowenstein | sefam | bmc | philips). Over ezshare or
# flashair, sefam and bmc are read through a copy in CPAP_ARCHIVE_DIR.
EZSHARE_BASE_URL=http://192.168.4.1  # ezShare bridge IP
FLASHAIR_BASE_URL=http://flashair.local  # Toshiba FlashAir on your WiFi (config.json key: flashair_url)

# MQTT broker (required for Home Assistant)
MQTT_BROKER=localhost
MQTT_PORT=1883
MQTT_USER=mqtt_user
MQTT_PASSWORD=your_mqtt_password
```

### Optional Variables

```bash
# Local directory (required when CPAP_SOURCE=local, config.json key: local_dir)
# The SD card ROOT: the folder holding BOTH STR.edf and DATALOG. Not DATALOG.
CPAP_LOCAL_DIR=/path/to/card-root

# Device identification
CPAP_DEVICE_ID=resmed_airsense10
CPAP_DEVICE_NAME="ResMed AirSense 10"

# Collection interval (seconds)
BURST_INTERVAL=65

# Database (defaults to SQLite if not set)
DB_TYPE=sqlite                # sqlite, postgresql, or mysql
DB_HOST=localhost
DB_NAME=cpap_data
DB_USER=cpap_user
DB_PASSWORD=your_db_password

# Web UI port
WEB_PORT=8893
```

### AirSense 11 over Bluetooth

Some AirSense 11 machines cannot power a WiFi SD card in their slot, so there
are no session files to read. The machine has its own Bluetooth, and the
CpapDash bridge can pair with it once (the code on the machine's screen,
entered on the bridge's own page; this replaces the myAir app's Bluetooth
pairing) and answer the machine's daily summary: one record per therapy day
with the figures the machine itself computes, the same ones `STR.edf` carries.
hms-cpap pulls that summary through the bridge and stores the days as it
stores STR days, so the dashboard, trends and reports show them. No waveforms
and no event list come this way; a machine whose card can be read keeps the
card as the richer source.

```json
"airsense11": {
  "enabled": true,
  "mule_url": "",          // empty: the O2 ring's bridge (o2ring.mule_url)
  "pull_hours": 6          // how often the summary is asked for
}
```

The first pull asks for everything the machine keeps; each later one asks from
two days before the newest day it has, since the machine revises the current
day until it is over. A pull the machine does not answer (asleep, out of range,
not paired yet) is logged and retried on the next pace.

When this computer (or a Mule & Miner sending to it) streams the live night
itself, the night is written as a card under `<data dir>/as11/<machine
serial>/DATALOG/<night>/` and, when it ends, imported as a session through the
same parser a card folder goes through, under the install's `device_id`, with
its files recorded as `as11/<serial>/DATALOG/<night>/<file>`. That is so
whatever `cpap_source` is set to. At start-up, nights under that folder the
database does not hold are imported too. The link to the machine stays up
across nights. A card source reading the same machine wins the stretches it
carries: a card session that overlaps a Bluetooth one in time replaces the
Bluetooth row (the machine may cut its card files where the stream had one
stretch, so the test is overlap, not equal starts); where the card has nothing
the Bluetooth session stays.

#### Gaps in the live stream

A gap in the stream is the machine's samples that never reached hms-cpap.
Over a Bluetooth link from a computer they are common and vary with the
setup (the computer's Bluetooth, walls, distance, a PC in another room); a
Mule & Miner sits next to the machine and rarely has one.

By default a gap shorter than 60 seconds is joined, so a night stays one
waveform file, and the missing seconds read as zero flow and mask pressure.
Settings, AirSense 11 over Bluetooth, **Split the waveform at stream gaps**
(off by default; thanks to @djbill99-hue, #106) splits the waveform file at
every gap instead, so nothing missing is drawn. It applies to new blocks at
once, with no restart, from this computer's Bluetooth or a bridge's. It does
not repair existing files or recover missing samples. It is kept in
`config.json` as `airsense11_ble.strict_stream_gaps`.

Without the Settings page (Docker, the Home Assistant add-on),
`HMS_CPAP_STRICT_STREAM_GAPS=1` switches it on at start. Like the other
`*_ENABLED` variables it only switches on; switch it off in Settings or in
`config.json` with the variable unset.

### Device id

Every night is stored under `device_id`, and it names the device in Home
Assistant (`cpap/<device_id>/...`, entities `<device_id>_<sensor>`). A new
install generates its own, `cpapdash_` and eight hex characters, so two installs
on one broker never share topics.

An install still on one of the old fixed defaults (`cpap_resmed_23243570851`, or
`cpapdash` from 5.4.12) is given a generated id once, at startup: its nights move
to the new id and its old Home Assistant device is removed. Home Assistant then
shows a new device with new entities, so dashboards and automations built on the
old ones need pointing at the new ones, and their history does not carry over.

To keep the id you have, pin it before upgrading:

```json
"device_id": "cpap_resmed_23243570851",
"device_id_pinned": true
```

The Home Assistant add-on pins any id typed into its `device_id` option.

## CLI Reference

HMS-CPAP supports several command-line modes for batch operations. These run once and exit (no web server, no polling loop).

### Reparse Sessions

Re-parse therapy sessions from a local DATALOG archive for a date range. Deletes existing DB records for those dates and re-imports from the EDF files.

```bash
# Reparse a date range
hms_cpap --reparse /path/to/DATALOG 2025-08-15 2025-09-15

# Reparse a single day
hms_cpap --reparse /path/to/DATALOG 2025-08-15
```

This is the CLI equivalent of the "Import History" button in the web UI Settings page.

On a Löwenstein prisma card's root (SDD-086), `--reparse` is a dry run: it
lists the runs of the nights in the range, each parsed again beside what is
stored for it. Add `--apply` to store them again; the rows of those nights
are written to `<data_dir>/backups/reparse-prisma-*.json` first.

```bash
hms_cpap --reparse /path/to/prisma-card 2026-11-01 2026-11-30           # lists
hms_cpap --reparse /path/to/prisma-card 2026-11-01 2026-11-30 --apply   # stores again
```

### Backfill STR Daily Summaries

Parse a ResMed `STR.edf` file and upsert all daily therapy summaries into the database. This populates the `cpap_daily_summary` table with AHI, usage hours, leak rates, and other per-day metrics.

```bash
hms_cpap --backfill /path/to/STR.edf
```

### Custom Config Path

```bash
hms_cpap --config /etc/hms-cpap/config.json
```

## Docker

```bash
docker compose up -d
```

Brings up CpapDash, PostgreSQL and a Mosquitto broker. Open
http://localhost:8893/setup and answer the same wizard. The compose file waits
for PostgreSQL to actually accept connections before starting CpapDash, so the
first run does not race the database while it initialises.

Docker owns the lifecycle here, so the wizard does not offer to install a
startup entry. `restart: unless-stopped` in the compose file plus Docker itself
starting at boot is what makes it survive a reboot, and the wizard says so
rather than showing you a checkbox that would write a systemd unit into a
container that has no systemd.

Your data lives in the `cpap_data` volume and your config in `cpap_config`.
Neither is touched by pulling a new image.

## Deployment

### Native Systemd (Recommended)

```bash
# Build frontend + backend, run tests, and deploy
./build_and_deploy.sh --deploy

# Or manually:
cd frontend && npm ci && npm run build -- --configuration production && cd ..
mkdir build && cd build && cmake -DBUILD_WITH_WEB=ON .. && make -j$(nproc)
sudo cp hms_cpap /usr/local/bin/
sudo cp ../.env /etc/hms-cpap/.env  # Edit with your settings

# Service file: /etc/systemd/system/hms-cpap.service
```

```ini
[Unit]
Description=HMS-CPAP Data Collection Service
After=network.target postgresql.service emqx.service

[Service]
Type=simple
EnvironmentFile=/etc/hms-cpap/.env
ExecStart=/usr/local/bin/hms_cpap
Restart=always
RestartSec=10

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable hms-cpap
sudo systemctl start hms-cpap
```

### Docker

```bash
docker run -d \
  --name hms-cpap \
  --env-file .env \
  -p 8893:8893 \
  -v cpap_config:/config \
  -v cpap_data:/data \
  ghcr.io/hms-homelab/hms-cpap:latest
```

`/config` holds `config.json`, which is where `setup_complete` and everything the
setup wizard writes lives. Keep it on a volume: without one it sits in the
container's writable layer, so `docker compose down` (or any image update)
discards your configuration and the next start returns to the setup wizard.

Mounting your CPAP data read-only for `CPAP_SOURCE=local`? Point the mount at the
**SD card root** -- the folder that contains both `STR.edf` and `DATALOG/` -- not at
`DATALOG` itself. `STR.edf` is what carries the machine's own nightly aggregates
(mask on/off pairs, leak percentiles, therapy mode). Without it the dashboard is
still populated, but from the sessions alone, so those fields stay empty.

### Raspberry Pi

Two deployment scripts are provided for running hms-cpap on a Raspberry Pi. Both read `PI_HOST` and `PI_PASSWORD` from environment variables or your `.env` file -- no hardcoded IPs or passwords.

**Setup:** Add your Pi credentials to `.env`:

```bash
# In .env
PI_HOST=user@192.168.1.50
PI_PASSWORD=your_password
```

Or pass them inline:

```bash
PI_HOST=user@192.168.1.50 PI_PASSWORD=mypass ./deploy_to_pi.sh
```

If either variable is missing, the script exits with a clear error message telling you what to set.

**Cross-compile deploy** (build on your machine, deploy ARM binary to Pi):

```bash
./deploy_to_pi.sh
```

Builds the Angular frontend, cross-compiles the C++ backend for ARM, copies the binary and static files to the Pi, and restarts the service.

**Native build deploy** (push code to Pi, build on Pi):

```bash
./deploy_to_pi_native.sh
```

Pushes via git, builds natively on the Pi (slower but avoids cross-compilation issues), deploys, and restarts. Use this if cross-compiled binaries have issues on your Pi model.

### Windows

Download the latest release from [Releases](https://github.com/hms-homelab/hms-cpap/releases). Unzip and run:

```powershell
# Edit config.example.json with your settings
hms_cpap.exe
# Open http://localhost:8893
```

## Equipment & Supplies

Track what you actually run and get told when a part is due, without a spreadsheet.

### Profiles

A **profile** is one named setup: exactly one machine plus its accessories. Most
people need a single profile. A second is useful when you genuinely run two rigs
-- a home AirSense and a travel AirMini, say -- and want their wear tracked apart.

Each item records what it is (from a type catalog), optionally brand and model,
the date you started using it, and how often it should be replaced. Leave the
interval blank to inherit the type's default; set it to override.

### Wear is computed, never stored

Nothing runs a nightly job to decrement a counter. Days-left and wear percent are
derived from your in-use date and the interval every time they are read, so a
value can never drift, go stale, or need repairing after downtime. Change the
date and every number updates instantly.

An item is **untracked** if it has no in-use date, or no interval -- machines
included. Untracked items are skipped rather than reported as 0% worn, because a
sensor pinned at zero forever is worse than no sensor.

States: `fresh`, `due_soon` (inside 14 days), `overdue`.

### In Home Assistant

Published on the normal collection cycle, under your existing CPAP device -- no
extra scheduler, no new integration to install.

**Retained sensors** (state -- what IS true):

```
cpap/<device_id>/supplies/<profile>_<type>/days_left
cpap/<device_id>/supplies/<profile>_<type>/wear_percent
cpap/<device_id>/supplies/due                          # ON if anything is due
```

**Events** (what just CHANGED) -- not retained, one message per crossing:

```
cpap/<device_id>/supplies/event
{"entity":"home_mask","profile":"Home","type":"mask",
 "from":"fresh","state":"overdue","days_left":-3,"replace_by":"2026-07-16"}
```

Retained state cannot say "this just went overdue" -- the value looks identical
on the cycle it crossed and every cycle after -- so an automation built on state
alone either fires once and misses later items, or re-fires on every cycle. The
event topic exists for exactly that, and it fires on the crossing back to `fresh`
too so an automation can clear whatever it raised. Crossings are remembered
across restarts, so a restart does not re-announce anything.

```yaml
automation:
  - alias: CPAP supply due
    trigger:
      platform: mqtt
      topic: cpap/cpap_resmed_12345/supplies/event
    condition: "{{ trigger.payload_json.state in ['due_soon', 'overdue'] }}"
    action:
      service: notify.mobile_app_phone
      data:
        message: >-
          {{ trigger.payload_json.type }} is
          {{ trigger.payload_json.state | replace('_', ' ') }}
```

### Optional cloud sync

Equipment can mirror to [CpapDash](https://www.cpapdash.com) so the same profiles
appear in the app. **Off by default**, opt-in with a pasted token, and local stays
the source of truth -- an unreachable cloud degrades to local-only with no data
loss. Only equipment data syncs; therapy and session data never leave. See
[PRIVACY.md](../PRIVACY.md).

## Home Assistant Integration

There are two ways in, and they are not alternatives: the add-on runs the whole
service inside Home Assistant, and MQTT discovery is how the sensors appear
either way.

### Install as an add-on (easiest)

Settings -> Apps -> the three dots -> Repositories, and add:

```
https://github.com/hms-homelab/hms-cpap-ha-addon
```

Then install **CpapDash** and start it. The first start opens CpapDash's own
setup wizard through Ingress, so there is no port to open, no second password,
and no configuration file to write. If Home Assistant has an MQTT broker, the
add-on is handed its credentials and you never type them.

`amd64` and `aarch64`, which covers 64-bit Raspberry Pi 3/4/5, x86 boxes, VMs,
Green and Yellow.

There is no custom integration and there does not need to be one: CpapDash
publishes MQTT discovery itself, so Home Assistant creates the entities. That is
also why this is not on HACS, which distributes integrations, cards and themes
but not add-ons.

### Or run it anywhere and point it at your broker

### 1. Configure MQTT in Home Assistant

`configuration.yaml`:
```yaml
mqtt:
  broker: localhost
  username: mqtt_user
  password: your_mqtt_password
  discovery: true
```

### 2. Restart Home Assistant

Sensors auto-appear as a device with 47+ entities:

- `sensor.cpap_ahi` - Apnea-Hypopnea Index
- `sensor.cpap_leak_rate` - Leak rate (L/min)
- `sensor.cpap_pressure_current` - Current pressure (cmH2O)
- `sensor.cpap_usage_hours` - Total usage hours
- `binary_sensor.cpap_session_active` - The session is running; OFF a minute
  or two after the mask comes off on a streamed night, an hour after the files
  stop on a card (use `binary_sensor.cpap_mask` for real time)
- `binary_sensor.cpap_mask` - Mask on or off, from every source
  (`cpap/<device_id>/realtime/mask`), with the change's `source`,
  `occurred_at`, `detected_at` and `delay_s` as attributes
- `sensor.cpap_live_events` - Respiratory events since the mask went on, from
  the live sources (`cpap/<device_id>/realtime/live_events`)
- `sensor.cpap_sleep_index` - The CpapDash index for the night, plus its band
- ... and 42 more metrics

Which source fills the mask and the live events, and how late each says it:
the table in the README, "The night, live, on MQTT".

## ResMed myAir

Optional, off by default, and **read only**: nothing is ever written back to
ResMed.

ResMed already scores every night on their own servers, from data your machine
uploaded over its own modem. Connect a myAir account under Settings and CpapDash
fetches those summaries and puts them beside its own, per night and per
component.

The point is not that the two agree. They score nights with different weights,
so the composite numbers will differ and a steady offset means nothing. What is
worth seeing is a night where they disagree about a measurement they should both
have read the same, which usually means the card is missing a session ResMed's
modem already received, or the two disagree about where the night ended.

**Your password is not stored.** It signs in once and is erased; ResMed issues a
revocable token that replaces it, which can only read that account's sleep data
and cannot sign in as you anywhere. Disconnecting forgets the token and keeps the
nights already fetched.

Region is `NA` or `EU`. `NA` covers Australia, because ResMed serves Australian
accounts from the North American endpoints. `EU` emails a verification code the
first time and then stops asking.

myAir is not a data source and cannot replace the SD card: it reports one summary
row per night, with no waveforms, no event timestamps, no sessions and no
oximetry. With no card data at all the dashboard shows ResMed's summaries on
their own and says as much.

This uses an undocumented API that ResMed can change without notice, so treat it
as a second opinion on the card and never as something to depend on.

## Architecture

The detailed maps are in [`architecture/db.md`](../architecture/db.md) (every
table, key and writer) and [`architecture/layers.md`](../architecture/layers.md)
(the code's layers and how a request and a burst flow). This section is the
overview.

```
┌─────────────────┐     ┌──────────────────┐
│  ResMed CPAP    │     │ Lowenstein Prisma │
│  AirSense 10/11 │     │ Line / Smart      │
└────────┬────────┘     └────────┬──────────┘
         │ SD Card Slot          │ SD Card Slot
         │                       │
         └───────────┬───────────┘
                     │
             ┌───────────┴───────────┐
             │                       │
             ▼                       ▼
       ┌──────────┐            ┌──────────┐
       │ ezShare  │            │  Local   │
       │ WiFi SD  │            │  FS/USB  │
       └────┬─────┘            └────┬─────┘
            │ WiFi AP               │
            ▼                       │
       ┌──────────┐                 │
       │ hms-mm   │                 │
       │ bridge   │                 │
       └────┬─────┘                 │
            │ HTTP                  │
            ▼                       ▼
┌──────────────────────────────────────────┐
│            HMS-CPAP Service              │
│  BurstCollector + PrismaIngestion        │
│  EDFParser + PrismaParser (WMEDF/XML)    │
│  Angular Web UI (port 8893)              │
│  PDF Reports + LLM Summary + ML Intel    │
└──────────┬──────────┬────────────────────┘
           │          │
    ┌──────┘          └──────┐
    ▼                        ▼
┌──────────┐       ┌──────────────┐
│ Database │       │ MQTT (EMQX)  │
│ PG/MySQL │       │ 47 sensors   │
│ /SQLite  │       └──────┬───────┘
└──────────┘              │
                          ▼
                  ┌───────────────┐
                  │Home Assistant │
                  └───────────────┘
```

### ResMed EDF File Types

| File | Content | During Therapy | After Mask-Off |
|------|---------|----------------|----------------|
| BRP.edf | Flow/pressure (25 Hz) | Grows every 60s | Final flush |
| PLD.edf | Pressure/leak (0.5 Hz) | Grows every 60s | Final flush |
| SAD.edf | SpO2/HR (1 Hz) | Grows every 60s | Final flush |
| EVE.edf | Apnea/hypopnea events | Updated live | Final flush |
| CSL.edf | Clinical summary | Created at start | Final flush |
| STR.edf | Daily therapy summary | N/A | Written ~50s after mask-off |

### Lowenstein Prisma File Types

| File | Content | Notes |
|------|---------|-------|
| signal_NNNNNN.wmedf | Therapy signals (pressure, flow, leak, SpO2, HR) | 8-bit or 16-bit EDF variant, 1s resolution |
| event_NNNNNN.xml | Respiratory events (apneas, hypopneas, RERA, snore) | Flat XML with RespEvent and DeviceEvent elements |
| device.xml | Device serial number, type, firmware version | In config.pcfg ZIP or conf/ directory |

## Development

### Build Requirements

- C++17 compiler (GCC 9+, Clang 10+, MSVC 2022+)
- CMake 3.16+
- Node.js 22+ (for Angular frontend)

### Build & Test

The recommended way to build is via the build script, which handles frontend + backend + tests in one step:

```bash
# Build everything (frontend + backend + run tests)
./build_and_deploy.sh

# Build and deploy to systemd service
./build_and_deploy.sh --deploy

# Backend only (skip Angular build)
./build_and_deploy.sh --skip-fe
```

Or manually:

```bash
# Build frontend
cd frontend && npm ci && npm run build -- --configuration production && cd ..

# Build backend
mkdir build && cd build
cmake -DBUILD_TESTS=ON -DBUILD_WITH_WEB=ON ..
make -j$(nproc)

# Run tests
./tests/run_tests

# Run service
./hms_cpap
```

### Database Setup

**SQLite** (default) -- auto-created, no setup needed.

**PostgreSQL:**
```bash
psql -U postgres -c "CREATE DATABASE cpap_monitoring;"
psql -U postgres -d cpap_monitoring -f scripts/schema.sql
```

**MySQL:**
```bash
mysql -u root -e "CREATE DATABASE cpap_monitoring;"
mysql -u root cpap_monitoring < scripts/schema_mysql.sql
```

### Running Tests

```bash
cd build && ./tests/run_tests
```

**425 tests** across 34 test suites covering EDF/WMEDF parsing, session discovery, Prisma ingestion, ezShare firmware compatibility, MQTT publishing, database operations, ML training, and more.

## FAQ

### Why not use existing CPAP data solutions?

Most solutions require cloud services, proprietary apps, or manual SD card removal. HMS-CPAP provides:
- 100% local, no cloud
- Automatic collection via WiFi
- Built-in web dashboard with full signal charting
- Open-source parsing & analysis algorithms
- Home Assistant integration
- ML-ready database storage

### Does this work with other CPAP brands?

Currently supports **ResMed AirSense 10/11** (real-time + import) and **Lowenstein Prisma** (import). ResMed has full real-time live session support via WiFi SD adapters. Lowenstein Prisma supports SD card data import with full session parsing, event detection, and breathing signal analysis.

### What about data privacy?

All data stays local:
- No cloud services
- No external API calls
- Your network only

### Can I use this alongside OSCAR?

Yes. HMS-CPAP reads the same SD-card files independently, so you can run both simultaneously and cross-validate metrics.

## Contributing

Contributions welcome! Please:

1. Fork repository
2. Create feature branch (`git checkout -b feature/amazing-feature`)
3. Add tests for new functionality
4. Ensure tests pass (`./tests/run_tests`)
5. Open Pull Request

## Legal

| Document | What it covers |
|---|---|
| **[DISCLAIMER.md](../DISCLAIMER.md)** | **Not a medical device.** Read this first. |
| [LICENSE](../LICENSE) | MIT License -- the binding grant |
| [TERMS.md](../TERMS.md) | Terms of use, warranty, liability, contributions |
| [PRIVACY.md](../PRIVACY.md) | What is stored, and every way data can leave your machine |
| [NOTICE](../NOTICE) | Trademarks, independence, clean-room statement, dependencies |

### License

MIT -- see [LICENSE](../LICENSE). Use it, modify it, sell it; keep the notice.

### Independence

Not affiliated with, endorsed by, or supported by ResMed, Philips, Lowenstein
Medical, SleepHQ, or any other company named in this repository. All trademarks
belong to their owners and are used descriptively. See [NOTICE](../NOTICE).

The parsers were written independently from public format documentation and
inspection of files from physically owned devices. **No OSCAR source code was
copied or derived from** -- OSCAR is GPLv3 and was consulted only to understand
device data formats. See [NOTICE](../NOTICE) section 2.

### Privacy at a glance

No telemetry, no analytics, no phone-home. Your data stays on your hardware. The
only outbound integrations are SleepHQ export, CpapDash sync, and LLM summaries
-- all **off by default** and each one you enable yourself. The service ships
with **no authentication**; do not expose it to the internet. Details in
[PRIVACY.md](../PRIVACY.md).

### Third-Party Components

Full list with licenses in [NOTICE](../NOTICE). Direct dependencies include Drogon,
libcurl, OpenSSL, SQLite, libpqxx/libpq, Paho MQTT (EPL 2.0), JsonCpp,
nlohmann/json, spdlog, miniz, Angular, and Chart.js.

## Acknowledgments

- The open-source CPAP community - public documentation of the EDF/WMEDF file formats
- [ResMed](https://www.resmed.com/) - CPAP hardware
- [Lowenstein Medical](https://www.lowensteinmedical.com/) - Prisma CPAP hardware
- [Home Assistant](https://www.home-assistant.io/) - Smart home platform
- CPAP community on Reddit

---

**Made for better sleep and open health data**

*If this project helps you, consider starring the repository!*

---

## Support

If this project is useful to you, consider buying me a coffee!

[![Buy Me A Coffee](https://www.buymeacoffee.com/assets/img/custom_images/orange_img.png)](https://www.buymeacoffee.com/aamat09)
