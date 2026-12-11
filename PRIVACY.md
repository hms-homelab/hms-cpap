# Privacy

**Short version: this software has no operator. It collects nothing, sends
nothing home, and has no analytics. Your data sits on your hardware. The only
ways data leaves your machine are integrations you switch on yourself, and each
one is listed below.**

This document describes what the software does, not a promise made by a service
provider, because there is no service provider. You run it, so you are the one
handling the data.

## There is no telemetry

HMS-CPAP contains no analytics, no crash reporting, no usage tracking, no update
pings, no license checks, and no phone-home of any kind. The authors of this
project cannot see your data, your usage, or even that you are running it.

There is no hosted HMS-CPAP service. Nobody receives your data by default.

## What is stored, and where

All of it stays on infrastructure you control:

| What | Where |
|---|---|
| Therapy sessions, metrics, summaries | Your database (SQLite, PostgreSQL, or MySQL) |
| Raw device files copied from the SD card | Your archive directory on your disk |
| Pulse oximetry readings | Your database |
| An Apple Watch's sleep stages and its blood oxygen, heart rate and breathing rate readings, if you set that up | Your database |
| Equipment profiles and supply dates | Your database |
| Generated PDF reports | Your reports directory on your disk |
| Configuration, including any API tokens | `~/.hms-cpap/config.json` on your disk |

Nothing is encrypted at rest by the application. Anyone with access to that
machine, that disk, or a backup of either can read all of it. Treat the archive
directory and the database as sensitive health data, because that is what they
are. Full disk encryption is a reasonable idea.

**Tokens are stored in plaintext** in the config file. The API redacts them when
it returns settings, but the file itself is readable by anyone who can read it.
Restrict its permissions.

## Every way data can leave your machine

All of these are **off by default** (see the one exception in section 3, the
Sleep Bridge setup). Each requires you to enable it and provide credentials.
This is the complete list.

### 1. Your MQTT broker
If MQTT is configured, therapy metrics, session state, and supply status are
published to the broker you name -- typically for Home Assistant. Whatever your
broker and its subscribers do with that data is between you and them. If your
broker is exposed to the internet or shared, so are these metrics.

### 2. SleepHQ export (`sleephq.com`)
If SleepHQ export is enabled, this uploads **complete therapy data files**,
including `STR.edf` and your machine identification files, to SleepHQ's servers.
This is a real transfer of your health data to a third party. Their handling of
it is governed by their own privacy policy and terms, not this project's. Review
them before enabling this.

### 3. CpapDash (`api.cpapdash.com`)
CpapDash is a separate service with its own privacy policy and terms. Both of
the following need a CpapDash token, and nothing goes to CpapDash without one.

**Equipment sync.** If cloud sync is enabled with a token, **equipment profiles
and supply information** are mirrored to the CpapDash API: machine and
accessory names, models, and replacement dates. It is opt-in, off by default,
and local remains the source of truth. This one sends no therapy data.

**Send my nights to CpapDash.** If this switch is on, hms-cpap sends **your
therapy data** to your CpapDash account, over one WebSocket
(`wss://api.cpapdash.com/socket/v1/hms`) and nowhere else:

- every card file it holds, from every source: an ez Share card, a local
  folder or ZIP, a Sleep Bridge's rebuilt files, and nights read from an
  AirSense 11 or AirCurve 11 over Bluetooth. That includes your past nights,
  not only new ones, and it sends them all again each time the switch is
  turned back on;
- **oximetry**: a ring's own recordings, Garmin nights, CSV uploads, and live
  readings as they are stored.

In Settings the switch is off by default. **In the Sleep Bridge setup (the
installer and the web wizard), the optional CpapDash step shows the box
already checked**: if you paste a token there and save, your nights are sent
unless you untick it first. Turning the switch off stops sending; what
CpapDash already received stays in your CpapDash account until you delete it
there.

### 4. LLM session summaries
If LLM summaries are enabled, **session data is sent to whatever endpoint you
configure**. The default provider is Ollama, which normally means a model running
on your own hardware, and in that case nothing leaves your network. **If you
point the endpoint at a hosted provider instead, your therapy data is sent to
that company** and becomes subject to their retention, logging, and training
policies. This is entirely your choice and your responsibility. Check whether
your provider trains on submitted data.

### 5. Your CPAP device and SD bridge
The service talks to your machine's WiFi SD card or bridge over your local
network. This traffic is unencrypted HTTP on your LAN. It does not leave your
network, but anyone on that network can observe it.

## What an iPhone can send in (Apple Watch)

This is the one way data comes in from an app instead of from your machine,
and it is **off until you set it up** on the Devices page.

- Setting it up makes a token. An app on your iPhone (Health Auto Export, or
  a Shortcut) then sends Apple Health data to `POST /api/health/apple` with
  that token. Without a token the route answers as if it were not there.
- **Four kinds are read:** sleep stages, blood oxygen, heart rate and
  breathing rate. Anything else the app sends in the same upload (workouts,
  ECGs, medications, symptoms, cycle tracking, every other metric) is skipped
  unread: never stored, never logged.
- **It stays in this install.** What the watch sends is not sent on to
  CpapDash, to SleepHQ, or anywhere else, whatever else you have turned on.
- Logs and the upload's answer carry counts and dates, never a reading or the
  name of the device.
- "Remove" on the card takes the token away, and can delete everything the
  watch brought.
- The token guards that one route only. Like every other setting, it can be
  read by anyone who can reach the web UI (see below), and the upload travels
  as plain HTTP unless you put the service behind something that adds TLS.
  Send from your own network or over a VPN.

## No authentication by default

HMS-CPAP is designed for a trusted home network and **ships with no
authentication**. Anyone who can reach the web UI or the API can read all of your
therapy data and change your configuration.

**Do not expose this service directly to the internet.** If you need remote
access, put it behind a VPN, or behind a reverse proxy that enforces
authentication. Port-forwarding it publishes your health records.

## Deleting your data

There is no account and nothing to request. Stop the service, then delete the
database, the archive directory, the reports directory, and `~/.hms-cpap/`. Data
already uploaded to SleepHQ or CpapDash must be deleted through those services
under their own policies.

## If you run this for other people

The moment you run this for someone other than yourself, you are processing
another person's health data and you take on the corresponding legal obligations.
Depending on where you are and what you are doing, that may include HIPAA, the
GDPR or UK GDPR, or local health privacy law. **This project provides no
compliance features** -- no access controls, no audit logging, no encryption at
rest, no breach notification, no data processing agreement. Meeting those
obligations is entirely on you. See [DISCLAIMER.md](DISCLAIMER.md).

## Changes

This document describes the software's behavior at the version you are running.
Read `CHANGELOG.md` when upgrading, since a new release can add a new
integration. No update ever enables an outbound integration on your behalf.
