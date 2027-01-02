# Changelog

All notable changes to HMS-CPAP will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Changed
- **The O2 ring is read on a thread of its own**, no longer as a step of the
  burst cycle. A ring says nothing when it comes off the finger, and an
  O2Ring-S has been seen to go to sleep about a minute after its recording
  ended, so a cycle held up by something else (an AirSense 11's stored pages, a
  slow card) could miss the night until the ring was woken by hand. Connected
  over this computer's Bluetooth it is now asked every 30 s, or every burst
  interval if that is shorter. A ring that is out of reach, or read through a
  Mule & Miner, is asked once per burst interval as before.
- **An AirSense 11's stored night no longer waits for the O2 ring.** It was put
  off to the next Summary pull while the ring was being read. The two have
  connections of their own; the Bluetooth adapter is still never reset under
  either.

### Fixed
- SQLite: a live SpO2 reading is saved under the database's lock, like every
  other write.

## [9.2.4] - 2027-01-02

### Fixed
- **A ResMed's night is over when its breathing file stops growing, never
  because it wrote its STR.** AirSense 10 and 11 rewrite STR.edf every 10
  minutes of therapy. Through a Sleep Bridge each of those could be taken as
  the mask coming off: on an AirSense 11 the Mask sensor went off and on again,
  the session closed and reopened, and the night was announced and summarized,
  every 10 minutes. Now one rule holds for both machines, and for a Sleep
  Bridge, an ez Share and a local folder: while the breathing file grows the
  mask is on. The mask-off is said about 100 seconds after its last write, at
  the machine's own time.
- **A lost connection no longer ends the night.** A file also stops growing when
  a Sleep Bridge, a card, a Mule & Miner or Bluetooth drops. HMS-CPAP now waits
  for the link to show it is working and holds nothing back before it says the
  mask came off. An AirSense 11 whose Bluetooth drops in therapy, directly or
  through a Mule & Miner, keeps the Mask sensor on and carries on the same night
  when it is back. A link gone for 15 minutes still ends it. The log says when a
  link fails, why, and when it is back.
- **Memory no longer grows with every sector a Sleep Bridge sends.** The
  rebuild kept each one in memory until the bridge's next restart, though
  batches/ already holds them all. It now reads them back from there in the few
  cases that need them (a card swapped while the bridge runs, a session held
  until its card is known).

## [9.2.3] - 2026-12-29

### Fixed
- **An AirSense 11 read over Bluetooth no longer teaches a wrong clock** (#269,
  thanks @grilledcheese71). HMS-CPAP writes that machine's folder itself, so its
  file times are this computer's, not the machine's. They are no longer read as
  the machine's clock, and a clock already learned from them is dropped at the
  next start. A clock you set yourself stays.
- **A learned clock needs two nights that each show it.** A night whose files
  did not show the time zone used to count as agreeing with the one before.
- **"Use this" is only offered for an offset a clock can have**, UTC-12:00 to
  UTC+14:00.
- **AirSense 11 gaps are filled when the machine stamps two signals a few
  milliseconds apart.** Such a stretch used to stay empty.

## [9.2.2] - 2026-12-28

### Added
- **An O2 ring read through a Mule & Miner has its clock corrected too**, by the
  same rule as over direct Bluetooth: more than 60 s off the Ring clock, never
  while it is recording, and only up to 14 minutes unless the Ring clock names a
  time zone. A ring that was never set is set. It needs Mule & Miner firmware
  that reports the ring's clock; with older firmware nothing changes.
- **The ring's card on the Devices page shows the ring's own clock**: what it
  read, how far off, the last correction, and why one was not made. A ring read
  by an automatically chosen Mule & Miner gets a card once its clock is known,
  with the Ring clock setting on it.

## [9.2.1] - 2026-12-28

### Fixed
- **O2Ring-S over direct Bluetooth: the ring's clock is only written to correct
  it** (#260, thanks @rccoleman). The opening exchange was meant to run once per connection but ran at
  every poll, and each time it wrote the ring's own clock back, already late by
  the round trip. The ring lost about 26 s over one night on a real ring. Now
  the clock is checked on connecting and after a recording is stored, and
  nothing is written unless it is more than 60 s off and the ring is not
  recording.

## [9.2.0] - 2026-12-27

### Removed
- **Reading an encrypted DreamStation 2 card through OSCAR is gone**, on this
  computer and through the OSCAR helper on a home PC. A DreamStation 2 is read
  over Bluetooth, from the computer hms-cpap runs on or through a Mule & Miner.
  Nights already stored stay. A PC that was only an OSCAR helper has nothing
  left to do: hms-cpap can be uninstalled from it. An encrypted card uploaded
  here is refused, saying so; a DreamStation card whose files are not encrypted
  is read as before.

## [9.1.3] - 2026-12-25

### Added
- **A connected Mule & Miner is the default O2 ring source.** With no ring
  source set, one connected Mule & Miner whose ring is on is read for the
  night's oximetry. Two of them with rings on give no default. Settings shows
  which source is read, and says so when this computer reads the ring over
  Bluetooth while a Mule & Miner's ring is on too.
- **Settings: "Read the O2 ring from"** (Automatic, Off, or Set below) replaces
  the ring's enable checkbox. Automatic keeps an address or Bluetooth ring you
  had set. **If you had unchecked the box and a Mule & Miner's ring is on, it is
  now read until you choose Off.**

### Changed
- **AirSense 11 over Bluetooth: the ring's own recording fills the night's SpO2
  and pulse.** When the ring's file for a night streamed by a Mule & Miner is
  stored, that night's SA2 is written again from it. Seconds the ring did not
  cover keep the streamed values.
- **AirSense 11 pairing: the log can tell one attempt from another (#245).** It
  now has the number of digits in the code, the sizes exchanged and a short
  fingerprint of the machine's public key, never the code or the keys. How
  pairing works is unchanged.

### Fixed
- **AirSense 11 over Bluetooth: hypopneas and unclassified apneas read back from
  the machine's stored events are kept (#257).** Only two of the four stored
  types were recognized, so a night filled from the stored events lost the rest.
- **AirSense 11 over Bluetooth: an old night named on the wrong clock offset is
  not imported again beside the card's copy (#255).** The import now also looks
  for the card's session on the machine's own clock. Duplicates already in the
  database are not removed.
- **Linux Bluetooth: no retries on a device BlueZ has dropped.** BlueZ forgets
  an unpaired device it has not seen for 30 s, and a connect that timed out
  (10 s) had often outlived it. The two retries after it went to the dropped
  path and failed at once ("Method Connect ... doesn't exist"), 6 s lost before
  the device was looked for by its advert. Now that search starts at once. A
  connect that fails while the device is still held (le-connection-abort-by-local)
  is retried as before. macOS and Windows are unchanged.
- **Settings: "Let devices on the home network read the card" can be turned
  on.** Only the setup wizard's save read the switch. A save on the Settings
  page left it out, answered as saved, and the switch was off again on reload.

## [9.1.2] - 2026-12-22

### Fixed
- **Windows: no crash when the ez Share pair walk has no clock (#249).** With
  no burst clock set, the 9.1.1 pair walk worked out a folder's age from a time
  before 1970; Windows refuses such a time and the program stopped
  (0xC0000409). Without a clock only tonight's folder is walked now.

## [9.1.1] - 2026-12-21

### Fixed
- **ez Share 4.4.0: every BRP inside one mask-on is found (#249).** A machine
  can restart its session several times inside one STR mask-on/off pair, often
  after one or two header-only starts (1 KB, no records). Only the first minutes
  after a pair's start were searched, so a recording that started later was
  never asked for, even after a restart (21 December: 16:34:49, 16:35:12 and the
  41-minute 16:35:37). From each BRP a pair holds, the time up to the next BRP
  or the mask-off is now searched, and searched again when a later STR moves the
  mask-off on. The log names each STR start's BRP, each restart found and after
  which BRP, and the BRPs each pair holds.

## [9.1.0] - 2026-12-19

### Added
- **hms-cpap can serve its machine's card on the home network the way an ez
  Share does.** A new Settings switch, "Let devices on the home network read the
  card", off by default, answers `GET /dir`, `GET /download` (with ranges) and
  `GET /api/status` like an ez Share card, so a tool that reads an ez Share can
  read the card hms-cpap holds. Only the card's own files are served; nothing
  answers through a paired phone's relay, and an empty card serves nothing.
- **Disconnect from CpapDash.** Settings > CpapDash has a button that asks
  CpapDash to unlink this install, then stops it connecting with that token, so
  the cloud cannot link it back on its own. If CpapDash does not confirm,
  nothing changes. To link again later, paste a token. A paired phone cannot
  disconnect the install.
- **A day your machine's STR holds without session files is a night (#250).**
  A ResMed given a new card writes up to a year of its daily records to STR.edf,
  while the session files stay on the old card. Those days now show in the night
  list and on the night page with a "Summary only" badge and the machine's own
  AHI, and count in the weekly and monthly summaries.

### Fixed
- **ez Share 4.4.0: a new night and its restarts are found without a full scan
  (#249).** A night whose first folder alias was missing was never found, and a
  restart inside a night was found only on a full scan. The quiet-night STR
  check now runs at most every 11 minutes and only when the card gives no
  listing.
- **AirSense 11 Bluetooth: a recovered run in a short stream fragment's second
  is kept (#212).** The recovered data was skipped as already there when a
  fragment under a second held its file name. On the reporter's night of
  19-20 December this keeps 101 more BRP files (13,732 of 13,821 samples that
  9.0.4 left out); a second recovery adds nothing twice.
- **On a phone, a two-word status badge in the night list wraps as one box with
  its lines centered**, instead of splitting its box across two lines
  ("Summary only", and "EN VIVO" or "EN DIRECT" in Spanish and French).

## [9.0.5] - 2026-12-18

### Fixed
- **A Sefam S.Box night counts the machine's own events (#247).** The parser
  moves to v12.16.0: a Sefam night now has its hypopneas (obstructive or
  central) and every apnea the machine marked, where it read only apneas of 10
  seconds or more. Checked against the machine's events as OSCAR 2.2.0 shows
  them on a 241-session card: 984 apneas and 2,714 hypopneas against 876 and
  2,708, AHI 6.35 against 6.15. The night's index is now an AHI. Apneas are not
  yet split into obstructive and central. A night already imported is read again
  with **Reparse** on the Sessions page.
- **A Sleep Bridge Lite on a small card (2 GB and under, as in a DreamStation 1)
  is read.** Such a card (SDSC) is addressed in bytes, not in 512-byte sectors,
  and hms-cpap read every address as a sector, so the rebuild never found the
  card's layout and held every night. A mount is now byte-addressed when its
  card statement says so (bridge firmware 1.1.1 states the card's OCR; a CSD of
  structure 0 says so too), or when the sector at address 0 gives the volume's
  size and a record arrives past it; its addresses are divided by 512 before the
  rebuild reads them, and one that is not a multiple of 512 is refused, never
  rounded. A mount found byte-addressed after some of its records were read is
  read again from the bank, divided from its start (kept in
  `batches/addressing.json`). The same rules as the CpapDash cloud
  (cpapdash-coyote SDD-019).

## [9.0.4] - 2026-12-16

### Added
- **A Luna G3 card in the newer layout (G3X) is read.** The parser moves to
  v12.14.0: a G3X writes one continuous stream cut into numbered data files
  (`<serial>.000`, `.001`, ...) instead of one file per night, and hms-cpap
  now reads it like the older Luna layout.

### Fixed
- **An O2 ring that drops its link at night is found again (Linux).** hms-cpap's
  Bluetooth scan could end at the very moment BlueZ restarted its own. BlueZ
  then kept the scan registered and refused every later one, so the ring could
  be out of reach until the morning. A scan now ends in BlueZ's pause, about
  3 s earlier, and if one is still refused, the next can start. The same scan
  finds the other Bluetooth machines, so they gain from it too.
- **A night the O2 ring recorded out of reach is read in the morning.** The
  ring was asked for its files only when hms-cpap had seen it go off the
  finger. One that answers again after 30 minutes or more away is now asked
  too.
- **A night's AI summary quotes that night's oximetry.** A night's recording
  was looked for under its date and the day after, so one started after
  midnight was found, but the next evening's is filed under that day too, and
  the longer one won. Regenerating an older night's summary could quote the
  next night's SpO2, ODI and heart rate, and a night the ring was not worn got
  the next one's. The recording now has to start in the night, noon to noon,
  as the oximetry chart and the sessions list already read it.
- **The AI summary has the night's oximetry when the O2 ring is read after the
  CPAP.** The summary is written as soon as the machine says the night is over,
  and a ring often hands over its recording a minute later, so the summary said
  nothing of SpO2 or desaturations until it was regenerated by hand. When the
  ring's recording lands after the latest night's summary, the summary is now
  written again, once.

## [9.0.3] - 2026-12-14

### Added
- **German (Deutsch) (#233).** Thanks to @jensmc. The web UI, the PDF
  clinician and compliance reports and the data-move page are available in
  German. The browser's language picks it, or the language switcher in the
  navigation bar.
- **A Sleep Bridge tells CpapDash when its capture overflows.** The bridge's
  overflow counters (overflows, those during a machine's write, and torn
  writes dropped) go to CpapDash with this install's health, only when one of
  them moved, so a machine that writes faster than the bridge keeps up is
  seen without a diagnostics file.
- **A ResMed night's Cheyne-Stokes stretches show on its chart.** The
  machine writes each stretch of Cheyne-Stokes breathing into the night's CSL
  file as a start and an end, and hms-cpap kept the file but never read it.
  With parser 12.12.0 each stretch becomes a Cheyne-Stokes event with its
  length, drawn as a shaded span on the night's chart like the other events.
  It counts toward no index and is not added to the longest event or the time
  in apnea. An AirSense 11 read over Bluetooth gets them too, since its CSL is
  written from the machine's own marks. Re-read a night to fill in its
  stretches.
- **A Löwenstein prisma through a Mule & Miner.** A Mule & Miner whose miner
  reads a prisma SMART max over Bluetooth (hms-mm 2.1.0 or newer) now shows
  it on its Devices card: a prisma choice under "Reads from", pairing with
  the four digits the machine shows, typed on the page, Read last night,
  and Forget this prisma. Its nights are
  recorded exactly as a prisma read over this computer's own Bluetooth: the
  live values while the blower runs (the machine's own messages, passed on
  byte for byte), the summary-only night when therapy stops, and the
  after-night read with the machine's statistics, in the same night list
  and the same files for OSCAR. The miner reads the night by itself when
  therapy stops and holds it; hms-cpap asks for it as soon as the unit says
  it holds one, and never while therapy runs. Reached on the unit's local
  socket as `prisma_bond`, `prisma_read`, binary kind 9 (the read) and kind
  10 (one live message), and `config {"ble_machine": "prisma"}`.

### Changed
- **One recorder for a prisma's messages.** The direct Bluetooth read and a
  Mule & Miner's frames go through the same code for the runs, the nights
  and the after-night answers, so a night lands the same whichever reads it.
- **A clearer Mule & Miner card.** "Reads from" is one choice (Card,
  AirSense 11, DreamStation 2, Löwenstein prisma) instead of a checkbox per
  machine, with the O2 ring as its own checkbox. The machine it reads gets
  one highlighted block, named after it, with a status chip, its live values,
  its facts and only its own actions; a machine not paired yet shows numbered
  steps with the code field inline (the AirSense 11 pairing moved there from
  More). The unit's own part follows: "Sends to" as two radios with Apply,
  Restart and Reset Wi-Fi on the left, Remove from hms-cpap on the right.
  Which board Restart restarts is under More. Every button sends the same
  command as before.

### Fixed
- **The last seconds of a Bluetooth gap recovered from the machine are kept
  (#212).** Thanks to @bigfeetneedbigboots. A BRP file holds its samples in
  records of a fixed length (4 s for flow read back from the AirSense 11's
  stored pages), and only whole records were written, so what came after the
  last one was dropped: a recovered gap with 273 flow and pressure samples
  kept 250 and lost its final 3.68 s. With parser 12.13.0 the last record is
  written too, the samples it lacks marked as no data, and read back as
  exactly the samples there were. The same goes for the last part of a
  second of a streamed night's BRP. An EDF reader that does not know the
  no-data marker may show the last fraction of a second of
  such a file as one out-of-range value.
- **An O2 ring with no Ring clock follows the Machine clock, not this
  computer's.** When the Machine clock was set to another zone than the
  computer's (a Docker install runs on UTC), every ring recording was moved
  by the difference: a CSV that printed 23:20 was stored, and sent to
  CpapDash, as 15:20 Los Angeles time. Now a ring with no Ring clock is read
  on the Machine clock and nothing is moved, and the O2Ring-S clock
  correction aims an unset ring at the Machine clock too (still only up to
  14 minutes unless the Ring clock is a time zone). On the Devices page the
  ring's default reads "Same as the Machine clock". Nights already stored are
  not read again: import the ring's files or CSVs again to correct them.
- **If your CPAP keeps a fixed offset and your ring follows daylight saving**
  (for example a machine on UTC+10 and a ring on Sydney time), set the Ring
  clock to the ring's time zone on the Devices page. Otherwise its
  recordings sit an hour off the CPAP during daylight saving.
- **The CpapDash index is centred in its ring.** Since 8.4.0 the Dashboard's
  7-night score and last night's sat a few pixels low in their circles.

## [9.0.2] - 2026-12-13

### Fixed
- **Pairing an AirSense 11 through a Mule & Miner says how it went.** The
  Devices page showed only that the command was sent, never the unit's
  answer, so a pairing that worked looked the same as one that did not. It
  now says when the machine is waiting for its code, when it paired, when it
  was cancelled, and why it was refused. The AirSense 11 line names the
  paired machine by its serial when the unit does not report a name, and a
  pairing the machine dropped now reads as dropped ("pair it again") instead
  of "Paired", with any other error the unit reports shown under it.

### Changed
- **The 32-bit Raspberry Pi build runs on its own.** It has its own workflow,
  "Raspberry Pi (32-bit)", that can be started by hand from the Actions tab
  on any branch to get the Pi zip without the rest of the pipeline. Releases
  build the Pi zip through the same file, unchanged.

## [9.0.1] - 2026-12-13

### Fixed
- **Apple Health: a German phone's sleep stages are read.** Health Auto
  Export names each stage in the phone's language, and only the English
  names were known, so on a German iPhone "Kern", "Tief" and "Wach" were
  skipped and the night showed REM alone. They now map to core, deep and
  awake, and "Im Bett" and "Schlafend" to in bed and asleep. Send the nights
  again from Health Auto Export to fill them in.

### Changed
- **Docs: the Resvent iBreeze on the Sleep Bridge Lite arrives after the
  night.** The machine writes nothing to the card during therapy and writes
  the session once it ends. Shown on a real iBreeze 20A.

## [9.0.0] - 2026-12-13

### Added
- **Remote: read this hms-cpap from anywhere with the CpapDash app.** A new
  switch in Settings, "Let my paired phones reach this install from anywhere",
  off by default. Turned on, hms-cpap connects out to CpapDash's relay with the
  hms-cpap token it already uses and gets its own address
  (`<name>.hms.cpapdash.com`), shown on the card. Nothing at home listens for
  the outside: hms-cpap opens the only connection. (SDD-100)
- **Pairing a phone happens at home.** The CpapDash app on the same network
  asks to pair; the card shows the phone's name and a 6-digit code with Confirm
  and Decline. A request lasts 5 minutes. Paired phones are listed with Remove,
  which disconnects that phone at once. Pairing is refused when it comes
  through the relay.
- **Encrypted from the phone to hms-cpap.** The app and hms-cpap encrypt
  everything between them (Noise IK); the relay passes along what it cannot
  read, and nothing is kept in the cloud. Turning the switch off disconnects
  every phone. Collection and this dashboard carry on either way.
- **The card says how the connection is:** connected with the address,
  connecting, no token, the token refused, linked to another CpapDash account,
  replaced by another copy of this install, or the relay's own words when the
  account has no Remote plan.
- **"This feature is not available yet"** when the relay does not answer, or
  while Remote is not open for the account yet; the switch is not offered then.
  An install already switched on asks again every hour and connects by itself
  once Remote opens.
- **Up to 3 hms-cpaps per CpapDash account.** A fourth is told so on the card,
  in the relay's words, and connects by itself once one is removed in the
  CpapDash app.

### Fixed
- **The Garmin card no longer changes the CPAP's clock.** The Devices page
  showed a "Machine clock" on the Garmin card that was really the CPAP's
  setting, so choosing a time zone there moved every CPAP night read after it.
  Garmin's times already carry their time zone, so its card has no clock now.
  (#79)
- **A night that came in over Bluetooth and again from the card lands at the
  same time.** Bluetooth named the night on the machine's own clock, while the
  card's copy was stored on this computer's clock when no Machine clock was
  set, so a machine not on this computer's daylight saving moved by an hour
  when its card was imported. Both are now read on one clock: the Machine
  clock setting; else the offset the machine itself reports (the AirSense 11's
  Summary, or the card's own file times seen on two nights); else this
  computer's. (#79)
- **Garmin, Apple Health and the watch's night use the Machine clock
  setting**, as the CPAP's nights do, so the watch lines up with therapy.
  (#79)

### Nights already stored
- Nights read before this version keep the times they were stored with.
  To correct them, set the machine's clock on its card on the Devices page,
  then use "Re-read my nights" there: it backs up the machine's rows and reads
  every archived night again on that clock.

## [8.4.3] - 2026-12-12

### Fixed
- **The Apple Watch card works on the Home Assistant add-on.** Opened through
  Home Assistant, the card built its QR code and address on Home Assistant's
  own page address, which an iPhone cannot open, and the code was too long to
  make, so no code showed. The card now asks Home Assistant which port the web
  UI (8893) is published on and builds the iPhone's address on it. When 8893
  is not published (the add-on's default), the card says how to publish it in
  the add-on's Network settings instead of showing a code that cannot work.
  (#225)
- **A QR code that cannot be made is said on the card**, never an empty space,
  and the QR code route takes addresses up to 213 characters.

## [8.4.2] - 2026-12-12

### Fixed
- **SleepHQ uploads keep working after the source is changed while hms-cpap
  runs.** Choosing a Sleep Bridge on the Devices page, or a new folder in
  Settings, moved the collector to the new folder at once, but the SleepHQ
  export kept looking in the folder from when hms-cpap started, so every night
  failed with "no files to export" until a restart. The export now reads the
  current settings, and the new folder is also passed on to the reports.
- **The PDF report's Oximetry Summary counts nights, as its chart and table
  do.** "Nights with O2 Data" counted recordings, so a night a Garmin
  recorded in two pieces (before and after midnight) counted twice, and the
  summary picked nights by a different date than the chart. It now uses the
  same nights as the chart and the per-night table: Average SpO2 is their
  mean, and ODI, heart rate and time below 90% are taken per night. (#216)

### Changed
- **CpapDash knows whether hms-cpap sends your nights to SleepHQ itself.** The
  health this install reports to CpapDash says whether its own SleepHQ upload
  is on. When it is, CpapDash does not send the same nights again; when it is
  off, CpapDash can send them for you. Nothing else about the settings leaves
  this computer.

## [8.4.1] - 2026-12-11

### Changed
- **A night ends when the machine says so, not after an hour of quiet.** A
  ResMed writes STR.edf when the mask comes off. As soon as the STR's last
  mask-off is the end of the night's stored data, the night is over: its
  outcome is published, it is marked completed and its summary is written, on
  the card read that sees it. That used to wait for an hour with no growth.
  This is one rule for every card path: the Sleep Bridge, a mule, ez Share,
  FlashAir and a local folder.
- **A night the machine never ends is partial, not completed.** When an hour
  passes with no growth and no STR mask-off at the end of its data, the night
  is partial: its Garmin SpO2 is asked for and SleepHQ still gets it, but it
  is not published as a completed night. An STR that ends it later completes
  it then.
- **SleepHQ keeps its own 15 minutes.** A night is sent once its files have
  been quiet for `sleephq.quiet_minutes` (15), completed or partial, and no
  longer right after the night is announced.
- **A Sleep Bridge stops showing "Recording" when the machine ends the
  night,** not 15 minutes after its last write. The next write makes it
  recording again.

### Fixed
- **A DreamStation 2's Bluetooth night is no longer replaced by its card.**
  hms-cpap cannot decrypt a DreamStation 2 card, so the night the machine
  sends over Bluetooth is the one it decodes and shows. A card session read
  through OSCAR, or from a card that is not encrypted, over the same stretch
  used to delete that night and take its place. Now the Bluetooth night stays
  the night, and the card's files stay beside it in the card folder, where
  OSCAR and the backups still read them.
- **The PDF report's SpO2 chart agrees with its per-night table.** The chart
  read the oximetry by the CPAP session's date and the table by the sleep day,
  so a night could be shifted by one: a night with no oximetry showed the
  night before's reading, and a night with some had no point. The chart now
  plots the table's own per-night figures. (#216)
- `scripts/ingestion-paths.sh` printed `xargs: unterminated quote` because of
  an apostrophe in a group's description.

## [8.4.0] - 2026-12-11

### Changed
- **The dashboard and the night page look like the CpapDash app.**
  - The CpapDash index is a ring (the 7-night average) with a smaller ring
    for last night, in the app's band colours.
  - Key Metrics are gauges: AHI and mask leak on their bands, usage filling
    toward the target, and the night's OAI, CAI, HI, RERA (and UAI) as small
    arcs in their event colours. Session is now "Session Status".
  - Sleep Events Breakdown draws one dot per event in rows by type, with the
    total under them and the event lengths on a 0 to 30 s strip. Pointing at
    or tapping a dot (or a tick on the strip) lights that event in both and
    names it: its type, when it began and how long it lasted.
  - Time in apnea is laid out as in the app ("1 h 4 min"), and a night whose
    events carry no lengths still shows its stored total.
  - The AI summary card is as tall as Therapy Insights beside it and scrolls
    inside; with no summary it shows the robot and the Regenerate button.
  - The night page shows AHI, duration and events as gauges; the events
    gauge is split by type, with the night's time in apnea under it.
- **The red "Nothing is being imported" banner shows on one line**, with a
  button to see it in full.
- **A night's menu on the Sessions page is no longer cut off** when the list
  is short; it opens below its button, or above it near the bottom.

### Added
- **An Apple Watch's night, beside the CPAP night.** An app on the iPhone
  (Health Auto Export) sends the watch's sleep stages, blood oxygen, heart
  rate and breathing rate to hms-cpap; nothing is fetched. Set it up on the
  Devices page: the new Apple Watch card makes a token and shows the address,
  the header and the app's settings. Off until then. (#208)
  - The night's page shows the sleep stages as a chart in colour with the
    time and share of each stage, the sleep efficiency and the deep and REM
    share, and the watch's readings with a breathing rate chart.
  - The dashboard gains "Last night from your watch" (three gauges, the
    readings and the stages) and two night-by-night charts.
  - A watch reads blood oxygen a handful of times a night, so its readings
    are labelled as spot readings and no ODI, desaturation count or time
    below 90% is ever worked out of them. A night that has a ring, Garmin or
    uploaded recording shows that instead.
  - A night that fills in late or arrives twice is handled: readings are kept
    once, and the night is built again when more arrive.
  - What the watch sends stays in the install. It is not sent on to CpapDash
    or SleepHQ. `PRIVACY.md` says what is read and what is skipped.
- **AirCurve 11 ASV (product code 39478) writes its STR from a Bluetooth
  summary.** Its STR layout is built in, from a header-only copy of the card's
  STR.edf an owner supplied. (#217)

### Fixed
- **A Bluetooth stream that drops and comes back no longer ends the night.**
  The machine lets the link go for a few seconds during therapy; that used to
  publish the night as finished (partial off, final metrics, the AI summary)
  while therapy went on. A Bluetooth night is now partial, in progress, until
  the machine's own Summary says it is over: one read after therapy ends, with
  the machine out of therapy, that carries the night. The night is finished
  then, at once. A mask put back on later makes it in progress again. (#214)
- **A Bluetooth night that went on after its recovery pull is pulled again.**
  The stored pages were pulled once, and the night was marked done even if
  that was 26 minutes in. The mark now records how far the night reached, and
  a night that grew past it is pulled again on the next summary read. With
  "split waveform at stream gaps" on, holes of 2 seconds or more are filled
  from the stored pages too, not only holes of a minute or more. A night whose
  stored pages could not be read to the end stays Partial, and in Bluetooth
  mode its menu on the Sessions page offers "Recover from the machine": the
  night is read again now if the machine answers, or the next time it does.
  (#212)
- **No more all-zero records at the end of Bluetooth PLD files.** A 2-second
  slot the machine sent nothing for was written as zero pressure, zero
  ventilation and so on. Such slots at the end are left out, and one inside a
  file is written as a no-data record, which readers skip. (#213)
- **Too few therapy days for the ML models no longer retries every minute.**
  It waits until there are enough days and says "waiting (27 / 30)" in
  Settings; any other failed training waits for the schedule. The training
  window (max training days) now works on SQLite and MySQL too. (#215)
- **PDF reports name the oximetry by what recorded it** (a Garmin, a ring, an
  uploaded file) instead of "O2 Ring" for everything, fill the per-night SpO2
  from the night's oximetry when the machine records none, and use it for
  "Avg SpO2" in that case. (#216)
- **The report's AHI standard deviation is real on SQLite and the same on
  every database.** SQLite had none and printed 0.0; PostgreSQL and MySQL used
  different formulas. It is now the sample standard deviation on all three,
  the one the assistant's statistics tool uses, and "N/A" when there is no
  spread to state (fewer than two nights). (#218)
- `GET /api/sessions/{date}/sleep_stages` answered only on PostgreSQL; it now
  answers on SQLite and MySQL too.

## [8.3.3] - 2026-12-10

### Fixed
- **A page from an older build loads again instead of showing only the
  header.** Each update renames the web UI's script files. A page still
  running the previous build asked for a file that was gone, and the server
  answered the missing file with status 200 and a JSON body, which the
  browser took as the script and refused: the header showed and nothing else
  worked until a reload. Any browser could hit this on a tab left open
  across an update; on an iPhone it was frequent, because iOS (Safari, and
  Chrome there too) reopens a tab it had put to sleep from its own cache.
  The page itself is no longer stored by the browser (`Cache-Control:
  no-store`), a missing file is a real 404, and a page whose script still
  fails to load is loaded again, once.

## [8.3.2] - 2026-12-09

### Fixed
- **Nothing automatic re-derives the whole history any more.** After every
  read of the machine's summary file, each night's daily summary was
  recomputed from its sessions. On a small computer with a long history
  (a Pi Zero 2 W, 328 nights) that took about a minute per cycle, and while
  it ran nothing else was stored: a Sleep Bridge's session appeared late and
  its mask-off close took 83 seconds. Now only the nights whose day changed
  in the summary file are recomputed (on the first read after a start, its
  two newest days are checked), and the same step takes milliseconds.
- **Every import recomputes only the nights it stored.** Card upload, the
  AirSense 11 Bluetooth import, DreamStation 2, the OSCAR reader, backfill
  and the prisma reparse each recomputed every night. MySQL and PostgreSQL
  had no one-night form at all: asking for one night recomputed all of them.
- **The summary file's days are saved only when they change.** All days on
  the first read after a start, then only days that are new or differ.
  An AirSense 11's Bluetooth-built days are therefore no longer overwritten
  by the card's on every cycle, only when that day changes.
- **Regenerate summary works with no LLM configured.** It failed with
  "LLM not enabled". It now writes the night again with the model on this
  computer.

A full recompute of every night is still there when asked for in Settings.

## [8.3.1] - 2026-12-09

8.3.0 was not released by itself: this release carries it.

### Added
- **A Sleep Bridge is asked for its own log when a record is lost.** The
  moment a session file is found with a minute that was not captured,
  hms-cpap asks the bridge for its last 1,000 log lines, once, while the
  bridge still holds that minute. The answer is kept in the bridge's
  `batches` folder as `bridge-log-<time>.txt` (the newest five) and is part
  of the diagnostics file. The bridge's command list says hms-cpap asked,
  and why.
- **The log names the files a Sleep Bridge's rebuild is holding.** It said
  only how many. It now says which files, how many sectors each is missing
  and their size, whenever that list changes.

### Fixed
- **A Sleep Bridge's session closes at its mask-off on a computer in another
  time zone than the machine.** The close was left to the next read of
  "tonight's" folder, which is worked out from the computer's clock. On a
  computer five hours ahead of the machine (a container on UTC, a machine in
  the US) that was the wrong folder from the machine's 7 AM to its noon, and
  a session ending in those hours stayed open. The mask-off now closes the
  session itself.
- **One badly captured minute no longer stops a Sleep Bridge's night.** When
  a sector of a session file (the flow, the pressure or the oximetry) was not
  captured, or did not agree with the machine's own checksum, the whole file
  was held and stayed as it was at that moment: the flow charts ended there
  while the rest of the night went on. The file is now kept as one file under
  its own name, with that minute written as "no data" and everything after
  it in place, so the charts show a short break and carry on to the end of
  the night. A night already held this way is put right at the next start.
  The minutes left out are listed in the bridge's `cut.json` (which file,
  which records, how many seconds in), and that file is part of the
  diagnostics file. The marked minute is every sample at the signal's lowest
  value; a program that does not know the marker draws it as such.
- **A session file cut in pieces keeps its first piece.** When a closed file
  had damaged records and its first piece kept the file's name, that piece
  was removed right after it was written.

## [8.3.0] - 2026-12-09

### Added
- **A Sleep Bridge's night is on the page as it is breathed.** Each minute
  the machine writes, the bridge's files are rebuilt and the session they
  belong to is stored within a second, where it waited for the next
  five-minute cycle. The dashboard is told at each of them and at the close,
  so the live night, its charts and the banner follow without a refresh.
- **The STR is rebuilt for a Sleep Bridge (ResMed).** A machine never rewrites
  its whole `STR.edf`, only the records that changed, so a bridge alone never
  saw the file whole and the day's summary and its mask-off were missing. The
  sectors the bridge captures are now laid over a whole copy of the file, and
  the result is kept only when every record's checksum agrees. The whole copy
  comes from a card read (the `.cpapcard` export), from an ez Share archive of
  the same machine, or from `str-base.edf` placed in the bridge's `batches`
  folder. A copy of another machine, or of another card of the same machine,
  is refused and the file stays held.

### Changed
- **A Sleep Bridge's card is read when the bridge says something, never on
  the clock.** The five-minute cycle no longer walks a bridge's rebuilt card:
  a step, a mask-off and the bridge's stream ending are what start a read.
  "Next burst cycle" is no longer printed for a bridge.
- **A Sleep Bridge's session closes at its mask-off.** The machine's own
  mask-off, read from the STR it writes, ends the session at that moment. No
  timer closes it.

### Fixed
- **A Sleep Bridge's evening test is no longer joined to the night after
  it.** Where one session ends was read from each file's modification time.
  On a bridge's rebuilt card that is when hms-cpap last wrote the file, not
  when the machine did, so a rewrite hours later (a restart, a card read)
  made a two-minute test at 5:45 PM and the night from 9:51 PM one session,
  starting at 5:45 PM. A bridge's file now ends where its own records end.
- **The live banner clears by itself.** When nothing was live, the page was
  answered with nothing at all and kept showing the last live night until it
  was refreshed.
- **A Sleep Bridge's files are placed again after a restart.** The card's
  layout, worked out from the first few writes, was kept as first answered
  even when later writes proved another. After a restart every file was then
  "unplaced" and nothing was complete. What is kept now follows what the
  writes prove.

## [8.2.1] - 2026-12-08

### Changed
- **One night's summary is written at a time (the local sleep model).** The
  service's own summary, a one-shot `--local-model-night` and a second
  service on the same data folder each started their own, all at once. On a
  Raspberry Pi Zero 2 W one summary takes a minute and two at once took
  twenty minutes each. Whoever writes a summary now takes a lock in the data
  folder (`local-model.lock`); the next one waits its turn.
- **On a 32-bit Raspberry Pi, a card's backlog and a summary take turns.**
  Both take every core. The older nights still on the card are not started
  while a summary is being written (they wait for the next cycle), and a
  summary waits for a cycle that is reading them. Tonight's night is read
  either way.

### Fixed
- **An import no longer re-derives every night after each file.** Reading a
  card's nights (a first read, a backlog after the card was away) re-derived
  the daily summary of every stored night after each file it saved. On a
  small computer with a few hundred nights that was most of a minute of
  database writing per file: the import crawled, and meanwhile the CpapDash
  stream's record of what it had sent and the local sleep model's summary
  gave up with "database is locked", the summary lost after it was written.
  Only the night that changed is re-derived now.
- **The service comes up at once on a large database (SQLite).** Every start
  re-derived every night's daily summary before the web pages were served,
  as one database write. On a Raspberry Pi Zero 2 W with a few hundred nights
  that took most of a minute or more, with nothing answering and nothing
  else able to write. It was an upgrade step for installs older than 5.2.4
  and has not been needed since: every night is worked out as it is read. It
  no longer runs at start.
- **A slow database write is waited for (SQLite).** Another part of the
  service waits up to a minute for a write in progress, where it gave up
  after five seconds.
- **A Reparse no longer freezes the web pages (SQLite, #205).** The Reparse
  shared the web layer's database connection, so every page waited for its
  writes (a page read took 55 s during a one-night Reparse). It has its own
  connection now. Reported by @nathanzm.
- **The session summary in the log shows the machine's start (#200).** The
  summary a burst prints before publishing read the start back outside the
  parser's label frame, so it was moved by the host's zone (19:37:53 the day
  before for a 00:37:53 start on a host at UTC-5). It is now printed in the
  label frame, as the night's other times are (cpapdash-parser 12.10.1).
  Thanks to @nathanzm.
- **SleepHQ export from a local source (a Sleep Bridge's card, a mounted
  card) finds its files.** With an archive folder set, the export looked
  only there, where a local source's files never are: every night logged
  "no files to export" and retried forever. It reads the card's own folder.

### Added
- **Settings, Database: "Recompute every night's summary".** The step that
  ran at every start, for whoever wants it (an install upgraded from before
  5.2.4 whose old nights still show the machine's figures). It runs in the
  background between two syncs, one night at a time on SQLite, so pages and
  other writes carry on.

## [8.2.0] - 2026-12-08

### Added
- **The dashboard opens in a window of the app's own (macOS and Windows).**
  Open Dashboard no longer sends you to the browser: the page opens in the
  desktop app's own window, drawn by the system's web view (WKWebView on
  macOS, Edge WebView2 on Windows). Back, Forward, Reload and "Open in
  browser" are on a small bar, and the window keeps its size and place. The
  browser is still used when the window cannot show the page, for example on
  a Windows PC without the WebView2 runtime.
- **CpapDash support can ask for a Sleep Bridge's diagnostics file, under the
  same setting as the log.** With "Let CpapDash support read this install's
  logs" on, support can also ask for the file the Devices page downloads for
  a bridge (which files a rebuild holds, the card layout, the bridge's state
  history). It never carries the therapy data, the log inside it is masked of
  your tokens and passwords, CpapDash keeps no copy, and each request is
  written to your own log. With the setting off the request is refused and no
  file is made.

### Fixed
- **A card night read late ends where its data ends (#198).** The burst
  that sees a card session's files stop closed it at the clock. A night read
  days after it ended (the card away, or its history read at install) got the
  read time as its end, up to days after its data; its length was right. It
  now closes at its start plus its stored length, as a local folder's night
  and a night closed by hand (#185) do. A session with no stored length still
  closes on the clock. Thanks to @nathanzm.

### Changed
- Windows builds use Qt 6.12 (the system web view needs it).

## [8.1.3] - 2026-12-08

### Added
- **CpapDash support can read this install's log, with your leave.** A new
  setting under Settings, CpapDash: "Let CpapDash support read this
  install's logs". It is off unless you turn it on. When on, support can read
  the end of the log the Logs page shows and follow it while they look into a
  problem, over the connection hms-cpap already holds to CpapDash. Tokens and
  passwords are masked before a line is sent, CpapDash keeps no copy, and
  each request is written to your own log. Turn it off and a request is
  refused; a read that is running stops.
- **Devices shows where a Sleep Bridge is on your network.** Its IP address,
  and its Wi-Fi MAC address written the way a router lists it
  (AA:BB:CC:DD:EE:FF), for an address reservation or a firewall rule. The
  line a bridge writes to the log when it connects says the address too:
  `[sleepbridge] <serial> connected from <address>`.

### Changed
- The row labelled "Chip" on a Sleep Bridge's card is now "Wi-Fi MAC
  address". It is the same value, with colons.

## [8.1.2] - 2026-12-07

### Fixed
- **A failed or dropped CpapDash connection no longer leaves a descriptor
  open, or writes into another file (Linux).** The CpapDash uploader and the
  OSCAR helper made an event loop for each connection and ended it
  afterwards. On Linux, ending one left a descriptor open and wrote 8 bytes
  to a descriptor number it had just closed. With CpapDash unreachable for
  long enough the process could run out of open files, and the 8 bytes could
  land in a file opened in the same instant: seen once in a Bluetooth
  night's stream file, where the night then kept only its first seconds.
  One loop now serves every connection for the life of the process.
  macOS and Windows were not affected.
- **Sleep Bridge: Devices no longer says "Card format: not known yet" over a
  working ResMed card.** The nights were read as ResMed all along; the line
  did not look at the learned card's brand or at the folder's own files, as
  the card source does. It now does both.
- **Sleep Bridge: the Recording badge goes when the machine stops.** An open
  Devices page reloads when something changes, and a night going quiet
  changed nothing, so the badge stayed until something else happened. The
  quiet night is now said, 15 minutes after the machine's last write.

## [8.1.1] - 2026-12-07

### Fixed
- **A night's EVE rewritten after its session stopped is fetched, and the
  night settles (#191).** Since 7.7.0 a folder is done only when each copy
  carries the stamp the card lists, but a stopped session was looked at by
  its BRP, PLD and oximetry files alone. An EVE or CSL the machine wrote again
  afterwards (the morning's block) was never fetched: its events never
  arrived and the night was found again on every burst. Such a file is now
  downloaded once per stamp, as a repair, so the night stays closed. A folder
  already stuck settles after the update.
- **A card session with no length no longer deletes a Bluetooth night
  (#188).** An AirSense 11 card session whose end is at its start (a block
  the machine opened and closed at once, or a file with only its header yet)
  replaced every Bluetooth session it touched, and its row then made the
  importer drop that stretch. It now replaces nothing. One second of data
  still wins: a night that is growing is the card's.
- **A stretch regrouped into another session is stored once (#188).** Where
  two stretches of a night split depends on the files' modification stamps.
  When a later pass grouped two stretches as one session, the second kept
  its own row and was stored twice. That row is now removed when the session
  holding its files is saved.

### Changed
- The arm64 half of the Docker image is built on an ARM runner, not emulated.

## [8.1.0] - 2026-12-06

### Added
- **A Sleep Bridge's diagnostics, as one file (#180).** A bridge states its
  own counters with its hello and every 30 s: what its capture lost and why,
  the blocks it decoded per write command, its uplink, its uptime. hms-cpap
  held only the latest. It now keeps each one as a line, with every
  disconnect and every rebuild that wrote files, for 7 days, with nothing to
  switch on. "Download diagnostics" under the bridge's logs on the Devices
  page (`GET /api/sleepbridge/<bridge>/diagnostics`) hands them over as a zip,
  with every stored batch as the sector addresses it carried and when it
  arrived, the receiver's own notes and the end of the hms-cpap log. The file
  carries no therapy data: counters, addresses, the card's id and file names.
  `?sectors=1` adds the batches themselves, which are the therapy data
  (docs/SLEEP_BRIDGE_LOCAL_STREAM.md, "Diagnostics").

### Fixed
- **Done closes a night at its data end, not at the moment it was pressed.**
  Marking a night done by hand, from the web page or over MQTT, stamped the
  clock as its `session_end`, so a night marked done in the morning ended at
  that moment. It now closes on the stored span (start + duration), as a
  settled night already does; a session with no stored duration still closes
  on the clock. (#185, thanks @ytwytw)
- **AirSense 11 Bluetooth: an oximetry segment is never left without its
  file.** The writer removed a segment's older `_SAD.edf` before writing its
  `_SA2.edf` replacement, so a write that failed lost the SpO2 and pulse data.
  The old file now goes only once the new one is written. (#186, thanks
  @ytwytw)
- **A night's summary is filed under that night, whenever it is written.**
  A night's LLM summary was filed under "now minus 12 hours", which is the
  night only the morning after. A card read in the afternoon (the night is
  announced an hour after it last grew), a night marked done after noon, or a
  regenerate over MQTT filed it under the next day: that day's row held the
  wrong night, and the night kept its older summary. Every caller now names
  the night of the session it summarizes. (#187, thanks @ytwytw)

## [8.0.0] - 2026-12-06

### Added
- **A Resvent iBreeze card is read.** A new format, "Resvent iBreeze", for a
  card in a folder and for an uploaded card (a zip of the card): flow and
  pressure at 25 Hz, the machine's own pressure, leak, respiratory rate,
  tidal volume, minute ventilation, Ti and I:E per minute, SpO2 and pulse
  with an oximeter, the obstructive apneas the machine marks, its name and
  serial, and its settings (CPAP or APAP, pressures, ramp, humidifier, heated
  tube). The machine writes a session only when it ends, so a night appears
  after the mask comes off and nothing is live; a day folder is read again
  only when a file in it changed. A Sleep Bridge's folder holding an iBreeze
  card is recognised by its files. Measured on one iBreeze 20A, on short
  sessions in CPAP and APAP: a full night and the bi-level modes have not been
  through it (docs/REFERENCE.md, "Resvent iBreeze").

### Fixed
- **A Sleep Bridge no longer writes a `therapy.pdat` made of two versions of
  the file (#180).** A Löwenstein prisma 20A writes a whole new `therapy.pdat`
  and renames it over the old one. Where the new copy landed on sectors a card
  read held for the old copy, and the bridge had not captured the new ones, the
  rebuild filled them with the old copy's bytes and wrote the file as
  complete: a zip with no index. A card read's sector now counts only for the
  file it belonged to when the card was read, so such a file is held, and
  listed as held, until its own sectors arrive (Sleep Bridge component 0.5.1).
  Still open: the bridge records only the start of each long write a prisma
  20A makes, so its `therapy.pdat` stays held and its nights come in from a
  card read (`.cpapcard`) taken after the night, not live.
- **A `therapy.pdat` that will not open no longer empties the nights already
  read (#180).** A Löwenstein container that arrived torn was extracted over
  the working copy, so one bad file left nothing to read, and the same line
  was logged on every burst. It is now extracted beside the working copy and
  swapped in only once it opened; a container that will not open leaves the
  last good one in use and is not tried again until it changes. The log gives
  the reason (`cannot open ZIP: ... (failed finding central directory)`), and
  an entry that fails its check is left out while the rest is read.
- **An old folder that listed empty is not imported again on every burst
  (#179).** A folder in the card's index with no files in it is never done
  and is not listed again, so every burst logged `importing N folder(s) from
  their stored listing` for it, forever. A stored listing with no files is no
  longer imported; the folder is still listed again when there is a reason to.

## [7.8.4] - 2026-12-06

### Fixed
- **ML Training's models are kept in the data folder.** With no Model
  directory set they went to `$HOME/.hms-cpap/models` whatever
  `HMS_CPAP_DATA_DIR` said, so the Docker image (data in `/config`) trained
  into the container's own layer and lost every model on a recreate or an
  update. They now go to `models` in the data folder; a Model directory set in
  Settings still wins.
- **Changing ML Training in Settings asks for a restart.** The training
  service is built once, at start, so switching it on had no effect until
  then and Train answered "Failed to start training" with no reason. Saving
  any ML Training setting now raises Restart now, as the other start-only
  settings do.
- **A Sleep Bridge card read uploaded before 7.7.0 is used again.** 7.7.0
  started recording where a card read falls in the bridge's stream, and set
  aside any read kept without that ("not used, re-upload the card read"), so
  updating from 7.6 or older left the rebuild without the card it was using.
  Such a read now applies first, ahead of the whole stream, as it did before.
- **No MQTT publish is dropped with "No more messages can be buffered".**
  The MQTT client buffered at most 100 publishes not yet written to the
  broker, even while connected, and refused the rest (`MQTT error [-12]`).
  The connect burst (Home Assistant discovery, the cleared live figures and
  the rest) is more than that, on every reconnect and Home Assistant restart,
  so some entities never got their config or value. hms-shared 1.9.2 raises
  the buffer to 10,000.

## [7.8.3] - 2026-12-05

### Changed
- **The web UI updates when something changes, not on a timer.** Pages hear
  changes on one Server-Sent Events stream, `GET /api/live` (a new night, a
  session, the mask on or off, a device), and fetch only what changed. The
  periodic polls are gone. It works through Home Assistant ingress and any
  proxy that passes `text/event-stream` unbuffered.
- **A ResMed AirSense 10's mask-off is read from its STR.** The machine
  rewrites STR.edf at mask-off, with the day's last MaskOff equal to the
  BRP's end, so that rewrite now calls the mask-off, at the machine's MaskOff
  time, instead of waiting for BRP files to go quiet:
  - Sleep Bridge: the STR the machine writes every ~10 minutes during
    therapy no longer calls a mask-off mid-therapy when it arrives on its
    own. If the mask came off in a checkpoint's minute, the mask-off is
    called 90 s after the last BRP write.
  - ez Share and a local card: the mask-off comes one listing sooner, and
    the STR is read at mask-off, so the night's summary and the archive's
    STR.edf are current right away instead of an hour later.
  - An AirSense 11 keeps the rules it had until one is checked on the bench.
    Other machines are unchanged.

## [7.8.2] - 2026-12-04

### Fixed
- **A night folder holding only a CSL and an EVE now settles** (#172). With
  no BRP, PLD or oximetry file it gives no session, so nothing fetched its
  files and every burst imported it again from its stored listing ("importing
  N folder(s) from their stored listing" never went down). Once its night is
  over, its CSL and EVE are fetched with the folder's other files, the
  folder is archived and it leaves the import. Seen on an ez Share; a card
  read in place was not affected.

### Changed
- README: an "Add to Home Assistant" button for the add-on repository, and
  the CpapDash integration in the Home Assistant feature line.

## [7.8.1] - 2026-12-04

### Fixed
- **Force done no longer stops a night's missing files from being fetched**
  (#167). A night marked done was skipped before anything was read, so a
  night forced while files were still on the card stayed short of them. A
  forced night is now skipped only when it is whole and unchanged; when its
  files grow, the new data is stored, and the night stays done.
- **Windows: a card file dated near 1970 had its changes noticed.** Its
  modification time read as 0 on Windows, so only its size was compared.
  It is now read from the file's own UTC time.
- **No more hang on connecting to an MQTT broker when built against Paho C
  1.3.13**, the version Ubuntu 24.04 ships (hms-shared 1.9.1). The Docker
  image uses Debian's 1.3.14 and was not affected.

### Changed
- hms-shared 1.9.1.

## [7.8.0] - 2026-12-04

### Added
- **The CpapDash integration for Home Assistant** (SDD-090). With the new
  [CpapDash integration](https://github.com/hms-homelab/cpapdash-homeassistant)
  installed, hms-cpap pushes each machine's nights, the night in progress and
  its controls straight to Home Assistant, with or without an MQTT broker.
  - Same entities as MQTT discovery, by the same unique ids, so a machine moved
    from MQTT to the integration keeps its entity ids and its history.
  - While the integration owns a machine, hms-cpap stops announcing it over
    MQTT. Settings locks the MQTT fields and says so, and Devices shows which
    Home Assistant owns it, with **Send over MQTT again** to take it back.
    Removing the integration gives the machines back to MQTT.
  - Found automatically: hms-cpap advertises `_cpapdash._tcp` on its web port.
  - `/health/details` reports the integration: connected, away, or off.
- **A Sleep Bridge remembers every card it has seen** (Sleep Bridge component
  0.4.0). Each card keeps its own image and card read, so moving a bridge
  between machines no longer mixes their cards. Devices lists the cards a
  bridge knows, each with **Forget**.
- **The empty Dashboard points at the hardware** that reads a machine
  automatically, with a link to cpapdash.com/hardware. All five languages.

### Changed
- hms-shared 1.9.0.
- `docker-compose.yml` pulls the image from `ghcr.io/hms-homelab/hms-cpap`,
  where it is published (it still named an older location).

## [7.7.0] - 2026-12-03

### Added
- **A Löwenstein prisma read over its own Bluetooth** (SDD-085). Add a prisma
  on the Devices page (it allows one bond, so the page says so first), enter
  the code it shows, and hms-cpap pairs with it in one link. The night is read
  when therapy stops, on the machine's own day, and the machine is reached at
  its bonded address while it sleeps. A link that drops during therapy, or a
  machine that goes to low power, is picked up again; the night is never
  asked for while therapy runs. Settings has the read schedule, and the
  Dashboard shows the live figures while the blower runs. All five languages.
- **A prisma night read over Bluetooth is written as card files for OSCAR**,
  under `<archive_dir>/prisma/`: the machine's settings and statistics files
  as it writes them, and for each run its pressure, leak and breath rate (no
  flow) with the run's start and end. A card night of the same machine and
  day always wins. SleepHQ refuses these files, so a night known only over
  Bluetooth is not sent there; the export says why.
- **A prisma Bluetooth night shows as summary only** in the night list, the
  night page and the Dashboard: pressure, leak and breath rate, with no AHI or
  event counts, and its leak is not graded against L/min bands.

### Fixed
- **A file that grows inside the same KB on an ez Share is fetched again**
  (#164, found by [nathanzm](https://github.com/nathanzm)). The ez Share lists
  sizes in whole KB, so a file the machine finished writing after our download
  but inside the same KB looked complete, and the archive kept a short copy (a
  PLD file 542 bytes short, an EVE file missing four apneas). Such a copy is
  now checked against the file's time as well, and a one-time pass repairs the
  copies earlier versions left short, one night at a time.
- **A Sleep Bridge card read applies at its place in the stream** (Sleep
  Bridge component 0.3.3). An uploaded `.cpapcard` was applied ahead of the
  whole stream, so on a bridge that had moved from one machine's card to
  another's it was dropped, and files only the read could complete stayed
  incomplete. Upload the `.cpapcard` again after updating.
- **The live figures on `cpap/<id>/realtime/current_*` are no longer
  retained**, so a Home Assistant restart does not replay last night's
  pressure, flow, leak, SpO2 and the rest as current. The session's state
  stays retained, and figures older versions retained are cleared once.

### Changed
- **Drogon 1.9.14, unpatched, in the Docker image and the Raspberry Pi
  build.** Drogon fixed the fragmented WebSocket read upstream in 1.9.11, so
  our patch to 1.9.0 is gone.
- **The parser is v12.8.0.**

## [7.6.0] - 2026-12-01

### Added
- **DreamStation 2 nights read over Bluetooth reach CpapDash.** With CpapDash
  streaming on, the records of a night read from a DreamStation 2 over
  Bluetooth are sent to your CpapDash account as they are stored, the same way
  card files are.

## [7.5.6] - 2026-12-01

### Added
- **Time in apnea on the dashboard**, as a gauge of the minutes spent in
  apnea split by type (obstructive, central, unclassified, clear airway), with
  the share of the night as a plain number under it.

### Fixed
- **Unclassified apneas are counted on the dashboard.** A ResMed night's bare
  "Apnea" events (common on an AirCurve ASV) are in the AHI but had no card in
  the events breakdown, so the counts fell short of it. They have their own
  card now, and Total Events includes them.

## [7.5.5] - 2026-12-01

### Fixed
- **A night no longer stays Live for good when a block has no records**
  (#163). Since 7.5.1 imports split folders (#158), a short mask-on whose
  BRP files hold only their header is stored as its own 0-length session,
  and the settled-night sweep skipped every 0-length session. Such a block
  now closes at its own start, and nights an earlier version left Live close
  on the first sync after the update.
- **A Löwenstein prisma Line card is recognised from config.pcfg alone**, so
  a Sleep Bridge on a prisma20A is known as a prisma before its therapy.pdat
  has arrived.
- **A prisma Line card's files are read again when they change** (size and
  time), each reader in its own folder instead of one shared cache.
- **A clearer message while a prisma Line card waits for therapy.pdat**,
  instead of "no events/signals found".

### Added
- **The Löwenstein prisma20A is on the supported machines list.**


### Added
- **A Löwenstein prisma night is read as it is written** (SDD-086 P8, P10).
  Each run file keeps where the last read stopped, in a new table on SQLite,
  MySQL and PostgreSQL, and a run is parsed again on its first sight, when a
  minute completes, when a named event lands, or when its file starts over.
  A run already stored is no longer done, so the night in progress is no
  longer frozen at the size it had at the first look. Through a Sleep Bridge,
  the run's growth is the mask on, its new events go to the live MQTT topics,
  and each parse publishes the night as it stands. Checked against files
  built from the format, not yet against a machine's live night.
- **A prisma night closes on the machine's own stop write** (SDD-086 P9). The
  night completes, and its local summary and listeners run, when the machine
  writes `statistic.psstat` after the run, never on a timer; a run that grows
  after that is open again and the next stop completes it again. A card with
  no `statistic.psstat` is read as a copy, as before.
- **`--reparse` on a prisma card** (SDD-086 P15). A dry run lists the runs of
  the nights in the range, each parsed again beside what is stored; with
  `--apply` the nights' rows are written to `<data_dir>/backups/` first and
  the nights are stored again.

### Fixed
- **An AirCurve or AirSense day keeps only its active therapy's pressures**
  (SDD-086 P3, P4). A ResMed STR lists every therapy profile's settings on
  every day, and an AirSense 11's STR the ASV ones too, so an AirSense 11
  AutoSet day could be read as ASV and keep bi-level pressures it never ran,
  and an AirCurve night read over Bluetooth in ASV, ASVAuto, S/T or Timed kept
  every profile's bi-level pressures beside its own. Each day's pressures now
  come from the therapy it ran: on a card, its Mode read in the family the
  machine's own identity names (an AutoSet or CPAP keeps none); through a
  Mule & Miner, the therapy the machine's settings history names for that
  day. The STR.edf itself is unchanged, so OSCAR reads it as before.
- **A Sleep Bridge in a prisma is read as a prisma** (SDD-086 P12). Its folder
  is known by the card's files, so "Use this bridge" sets the Löwenstein
  format instead of ResMed, and the bridge card says "Löwenstein Prisma".
- **A prisma SMART max has its serial** (SDD-086 P11). It writes no
  `device.xml`; the 10-digit folder holding its nights is its serial (leading
  zeros kept), and `config.pscfg` goes with each run to the parser.
- **A prisma event whose meaning is open is never said live** (SDD-086 P13).
- **build_and_deploy.sh installs what is missing** (#161). One requirements
  list, checked before building; a plain run installs what is missing and
  stops only on a conflict, `--validate-deps` (or `--check`) only checks.
  Drogon 1.9.11 or later is used when installed, else upstream 1.9.14 is
  built into `~/.local/opt/hms-cpap-deps` (never Ubuntu's 1.8.7), and CMake
  loads jsoncpp once when Drogon already did.

## [7.5.3] - 2026-11-30

### Fixed
- **An STR.edf built from an AirSense 11's Bluetooth carries Ti and I:E
  ratio** (SDD-086 P1). The parser is pinned to 12.7.0, which reads the
  Summary's Ti and I:E ratio, so a day hms-cpap writes into the STR.edf of a
  machine read over Bluetooth (directly or through a Mule & Miner) has
  `Ti.50/95/Max` and `IERatio.50/95/Max` where the machine's STR layout has
  those signals, instead of -1, and OSCAR and a SleepHQ export show them. Days
  already written stay as they are.
- **A Löwenstein prisma night keeps every event the machine wrote** (SDD-086
  P2). RespEventIDs 330, 1230, 1240 and 1241, whose meaning is not known, were
  dropped; they are now stored with the night as "Other", with the id in the
  event's details, and never count toward the AHI or any other index.

## [7.5.2] - 2026-11-30

### Fixed
- **Large uploads work in the macOS app opened from Finder** (#144). Drogon
  kept any request body over 64 KB (a card zip, an oximetry CSV) under
  `./uploads/tmp/` in the working directory, which is `/` for an app opened
  from Finder and is read-only: the app logged "Error 30 creating path
  ./uploads/tmp/00/" 256 times at start, and a body over 64 KB arrived empty.
  The folder is now `uploads/` in the data folder (`~/.hms-cpap/uploads`) on
  every platform, or the OS temp folder when that cannot be written. The Linux
  unit no longer leaves an `uploads/` folder in the home folder, nor Windows
  in the install folder.
- **An AirSense 11 pairing refused because the code came too late says so**
  (#144). The machine stops waiting about 45 seconds after it shows its code
  and then refuses even the right code with the same VerificationFailure
  (-11005) as a wrong one. A refusal after that window now says "the code came
  too late" instead of "refused the code", and every refusal logs how many
  seconds after the code appeared it was typed. The hint under the code field
  says 45 seconds.
- **build_and_deploy.sh says why the web UI did not build** (#161). It checks
  the tools first, and that Node.js is 20.19, 22.12 or later (Ubuntu 24.04's
  own nodejs is 18, which the web UI's Angular refuses), and prints the end of
  the failing step's log instead of only "no index.html". A failed step stops
  the script; before, a failed cmake or make went on. The README lists the
  Ubuntu 24.04 packages and how to get Node.js 22.

## [7.5.1] - 2026-11-30

### Fixed
- **A split folder read from an ez Share or a FlashAir stores each of its
  nights** (#158, found and fixed by [nathanzm](https://github.com/nathanzm)).
  When a date folder holds more than one block (an afternoon nap and the night,
  for example), each block is parsed from its own staged copy. That copy was
  made before the block's files were downloaded, so it was empty, every parse
  failed ("No BRP.edf files found") and the night was never stored; every
  restart downloaded it again. The copy is now made when the block is parsed,
  after the download. A local folder was not affected.
- **A night whose files are already on disk is stored when only its CSL or EVE
  is fetched again.** Fetching a sidecar beside checkpoints already held used
  to count as a download, so the night was never handed to the parser. With
  this, the nights a card lost to the defect above are stored on the next run
  after the upgrade, with no reparse asked for.

## [7.5.0] - 2026-11-30

### Added
- **An AirCurve read over Bluetooth knows its mode and settings.** The
  settings the machine sends (and a card's CurrentSettings.json) now give an
  AirCurve 11's Mode (S 4, VAuto 8) and its S and VAuto pressures, times,
  trigger and cycle, and an ASV's or ASVAuto's EPAP and pressure support,
  under the STR's own labels. Before, an AirCurve read over Bluetooth had Mode
  -1 and none of its bi-level settings. Only values matched against a real
  card are written; ASV's and ASVAuto's Mode stays unset until a card shows
  its code.
- **A Mule & Miner's settings history is read.** The settings file a Mule
  sends was kept but never parsed; each day built from Bluetooth now carries
  the settings in force when it ended, whichever source the machine applied
  last.

### Changed
- **An AirCurve day's pressures are its active therapy's** (parser 12.5.0).
  An AirCurve writes every therapy's profile on every day, so an S night
  showed VAuto's limits and a VAuto night S's fixed IPAP/EPAP. A day whose
  Mode a card has shown (AirCurve 11: 4 S, 8 VAuto; AirCurve 10: 6 VAuto)
  now carries its own therapy's pressures only.

## [7.4.2] - 2026-11-30

### Fixed
- **Equipment and cleaning tasks added on the CpapDash website come down to
  hms-cpap.** The cloud sync skipped every profile, item and cleaning task
  that came back without a client_uuid, which is how a row made on the
  website arrived, so it never showed here. Such a row is now matched by its CpapDash id, kept under a uuid
  this install gives it, and that uuid goes back to CpapDash with the id on the
  next push. When CpapDash sends its own uuid for a row bound to the same id,
  the local row takes it, without counting as an edit.

## [7.4.1] - 2026-11-29

### Fixed
- **A Devices card's buttons line up at every width (#152).** The
  destructive buttons (Forget the pairing and the like) get their own line after
  the everyday ones instead of sitting alone at the right of a second line,
  every button is the same width, a phone-width card puts two to a line
  without wrapping a label, and the destructive buttons have the same border
  and weight as the rest, still in red. Thanks
  [rccoleman](https://github.com/rccoleman).
- **`./hms_cpap` runs straight out of `hms-cpap-macos-arm64.zip`.** The
  zip stored the binary without its executable bit, so the README's "unzip,
  run" met "permission denied" until a `chmod +x`. The Raspberry Pi zip's
  `apply-update.sh` gets its executable bit back too.

## [7.4.0] - 2026-11-29

### Added
- **`/health/details` says how every part of the install is, and each device
  it reads.** It lists the database (and its engine), the data folder's
  storage (free space), memory (resident size, and the limit when a container
  sets one), MQTT, the CpapDash stream, the source (what feeds it: kind,
  transport, format, the Sleep Bridge, Mule & Miner or Bluetooth reader behind
  it, and the machine's model and serial), the newest night here, and each
  device (Sleep Bridge, Mule & Miner, ez Share or FlashAir card, O2 Ring,
  AirSense 11 or DreamStation 2 over Bluetooth, Garmin) with whether it is
  present, since when, and its firmware. Each part is `ok`, `degraded`,
  `fail`, `off` or `unknown`, with a reason from a fixed list when it is not
  ok. Only what stops a night being stored can fail: the database not
  answering, the data folder not writable, or under 200 MB free. Under 2 GB or
  5% free, memory over 85% of a known limit, MQTT not connected, a card not
  answering or an always-on device away are degraded. It answers 200 when all
  is ok and 503 otherwise, so a monitor such as Uptime Kuma can raise on it.
  Tokens, passwords, file paths, addresses, host names and names you typed
  never appear in it.
- **CpapDash sees the install's health.** With "Send my nights to CpapDash"
  on, the stream carries the same health (by status only, no free space or
  memory figures) when it connects and once on each change, never on a
  timer. With the switch off, nothing of it goes. The switch's hint says so,
  in all five languages.
- **An AirSense 11's live figures in Home Assistant while it streams therapy
  (#147).** With "Send live figures to Home Assistant during therapy" on (in
  the AirSense 11's Bluetooth settings, needs MQTT), the leak, mask pressure,
  therapy and expiratory pressure, respiratory rate, tidal volume, minute
  ventilation, snore, flow limitation, and SpO2 and heart rate when the
  machine's oximeter sends them, appear as 11 sensors of the hms-cpap device
  on `cpap/<device_id>/realtime/as11/<name>`. A figure goes out at most every
  10 seconds and only when it moved, and never retained, so a Home Assistant
  restart does not replay a stale value into automations. The sensors read
  unavailable when therapy ends or when hms-cpap stops (through the broker's
  will on `cpap/<device_id>/status`). They are announced under the device id,
  so a device id change clears them, and again whenever Home Assistant comes
  online, like every other hms-cpap entity. Switching the option off removes
  them. Thanks [rccoleman](https://github.com/rccoleman).
- **The Dashboard shows an AirSense 11's live figures while it streams
  (#151).** A card of the same figures, from a new `GET /api/as11/live`,
  asked for every 2 seconds while the machine streams therapy and every 15
  seconds while it waits. It shows whenever the AirSense 11 is set up over
  this computer's Bluetooth, with or without the Home Assistant option. A
  figure that has not moved for 10 seconds is greyed out and says how long.
  The card also turns stale while its requests fail, not only on a reply
  that says so, and a request that fails while the machine streamed is
  tried again in 2 seconds. Thanks [rccoleman](https://github.com/rccoleman).

### Changed
- **`/health` keeps its shape and is still 200 whenever hms-cpap answers.**
  Its `status` now comes from the same health (`ok`, `degraded` or `fail`),
  and it gains `components` (each part's status), `started_at` and
  `uptime_s`. The updaters, the tray, the Home Assistant add-on's watchdog and
  the Docker health check read it as before. Neither route asks the database:
  both answer from memory, so a slow or stopped database no longer holds them
  up.

### Fixed
- **The 32-bit Raspberry Pi build says it is `linux-armhf`**, where it said
  `linux-x64`.
- **`hms-cpap-macos-arm64.zip` starts on a Mac without Homebrew.** The zip
  held the bare build, which loads jsoncpp, OpenSSL, libpq, mysql-client and
  a dozen more from Homebrew, so "unzip, run" stopped with "Library not
  loaded" on a Mac without them. Those libraries now ride in `lib/` beside
  `hms_cpap`, and the build fails if anything still loads from outside the
  folder. `HmsCpap.dmg` is unchanged and is still the download for most
  people.
- **The setup wizard's welcome says "your CPAP machine"**, not "your ResMed
  device", in all five languages: hms-cpap reads more than ResMed.
- **The README's install steps match the app.** The setup wizard has five
  steps, not four, and an AirSense 11 is paired from the Devices page, not
  from Settings.

## [7.3.5] - 2026-11-29

### Added
- **A Linux x86_64 release download.** `hms-cpap-linux-x86_64.tar.gz` runs
  CpapDash natively on a 64-bit PC or server with Debian 13 (trixie), without
  Docker. It holds the service built the way the Docker image is built (the
  same patched Drogon), the web UI, the narrator model, a sample systemd unit
  for `/opt/hms-cpap` and the list of Debian packages it needs; the
  `README.txt` inside has the install lines. Every build installs and starts
  it on a clean Debian 13 before it ships. No earlier release had one: a
  64-bit Linux computer had the Docker image or a build by hand.

### Fixed
- **The test suite never talks to a real home broker.** The agent's tests
  built their MQTT clients on `localhost:1883`, so a run on a computer that
  is also the house's MQTT broker left test topics retained there. They now
  use the throwaway test broker like every other test, and skip without one.
  A new guard test fails on any test that names a local broker.

## [7.3.4] - 2026-11-28

### Added
- **The session page's detail chart zooms to a drag (#145).** A mouse drag
  across the chart zooms to that part, as OSCAR's charts do, with a blue box
  while dragging; Shift and drag pans. Touch is unchanged (one finger pans,
  two pinch). Thanks [rccoleman](https://github.com/rccoleman).
- **The detail chart lists the night's figures (#140).** One line with the
  night's min, median, 95% and 99.5% under the chart, and a second line for
  the part in view once zoomed. They are taken from the values the chart
  draws, so they will not match OSCAR's full-resolution figures exactly; the
  ⓘ note says so. Flow has no line. Thanks
  [rccoleman](https://github.com/rccoleman).

### Fixed
- **An O2Ring over a Mule: one request at a time, and a failed download no
  longer breaks every later one (#135).** In `http` mode the collect
  endpoint's download and the regular live poll shared one connection to the
  Mule; a poll during a long download broke it, and every later request
  failed with `Failed initialization` until a restart. Requests now take
  turns, a failed request starts over on a fresh connection, collects run
  one at a time, and `POST /api/oximetry/collect` answers `502` with
  `ring_unreachable` or `download_failed` instead of `no_new_files` when the
  ring cannot be read. Direct Bluetooth was not affected. Reported by
  [szabolcs-kun](https://github.com/szabolcs-kun), fixed with
  [rccoleman](https://github.com/rccoleman) (#139).
- **force_complete closes a night that started after midnight (#136).** The
  night was closed under the date the session started instead of the card
  folder it is stored in, so it stayed `live`; the MQTT `force_complete`
  command did not close the night at all. Both close it under its card
  folder now, and the close holds through a reparse and a restart. Reported
  by [szabolcs-kun](https://github.com/szabolcs-kun).
- **Stream stamps that run a little early no longer cost a sample (#138).**
  An AirSense 11 stamps each second a few ms short of its samples; over an
  hour the sample grid got ahead of the stamps and a real sample was taken
  for a repeat and dropped, one to four times a night. A block's samples are
  skipped only when it repeats time already covered. Thanks
  [rccoleman](https://github.com/rccoleman).
- **AirSense 11 pairing failures now include the machine's own error code
  (#144).** "machine refused the code" now says which refusal, for example
  `(-11005 VerificationFailure)`.

## [7.3.3] - 2026-11-28

### Added
- **An O2Ring-S whose clock has drifted is set to the current time (#129).**
  When a session opens and the ring's clock is more than 60 s from the time
  now on the Ring clock setting (Devices page), the ring is set to the time
  now. With "Same as this computer" or a fixed offset, a difference over 14
  minutes is left alone, since it may be a ring on another time zone; it is
  logged and shown on the ring's card on the Devices page with the advice to
  set a time zone. The ring is not changed while it is recording. On by
  default, as "Correct the ring's clock" in Settings (`o2ring.set_clock`),
  for direct Bluetooth. Thanks [rccoleman](https://github.com/rccoleman).
- **A Luna or a Sefam card in a Toshiba FlashAir (#134).** A FlashAir with a
  BMC / React Health Luna or a Sefam S.Box card is now read through a copy of
  the card, as over an ez Share, instead of looking for a ResMed DATALOG that
  is not there. Settings and the setup wizard ask what machine wrote the
  card. A Luna's growing file is appended over a FlashAir instead of fetched
  whole every burst. On a Sleep Bridge Lite, a folder holding a Sefam card is
  read as Sefam. These paths are not tested on a real machine yet.

### Fixed
- **Strict stream gaps: the threshold follows the sample interval (#131,
  follow-up to #125).** The strict split is now three quarters of the
  block's own sample interval, the same slack the sample placement uses, so
  a block exactly that late stays in the same file. Delays that each stay
  within it but add up past it now split the segment instead of filling a
  zero, also after a restart. Thanks [rccoleman](https://github.com/rccoleman).
- **A segment under a second writes no empty BRP (#132).** A BRP holds whole
  one-second records, so a piece of stream under a second wrote a 0-byte
  `_BRP.edf` and told the CpapDash uploader about it. Nothing is written or
  noted for it now; its PLD is still written. Thanks
  [rccoleman](https://github.com/rccoleman).

## [7.3.2] - 2026-11-27

### Fixed
- **Mask ON and OFF from a card, and one night's summary per saved session
  (#124, fixes #122 and #123).** On a card, only the `_BRP.edf` file counts
  toward mask off: the `.crc` file beside it no longer resets the unchanged
  count, so the mask goes off when the therapy ends. A new session's first
  burst now says the mask is on (for the current night only). A saved
  session re-derives its own night's daily summary instead of every night's,
  so a save no longer gets slower as the history grows on SQLite; MySQL and
  PostgreSQL keep the full pass, and so does a save that removed a replaced
  Bluetooth copy. Thanks [nathanzm](https://github.com/nathanzm).
- **Strict stream gaps split where a sample is missed (#125).** With the
  strict stream gaps option on, an AirSense 11 night streamed over Bluetooth
  was cut into a new BRP/PLD file pair whenever a block arrived 1 ms or more
  late, and the machine's seconds wander a few ms either way, so the night
  ended up in hundreds of one-minute files. A block now starts a new
  segment only when it begins 30 ms or more after the previous one ended,
  the same dead band the sample placement uses; a block a whole sample
  (40 ms) late still splits. The default 60-second joining is unchanged.
  Thanks [rccoleman](https://github.com/rccoleman).
- **A card's settled night is closed, and a done folder's night is not
  Partial (#128, fixes #127).** The sweep that closes settled open nights
  now also closes ez Share and FlashAir nights, at their own data's end, so
  they no longer stay Live. A folder with every EDF stored that closed once
  has its ledger row completed, so its night no longer reads Partial.
  Thanks [nathanzm](https://github.com/nathanzm).

### Thank you
hms-cpap 7.x was shaped by the people who use it. A special thank you to:
- **[rccoleman](https://github.com/rccoleman)**, for the O2 ring and Home Assistant work, the AirSense 11 stream timing fixes and much more across ten pull requests.
- **[nathanzm](https://github.com/nathanzm)**, for finding and fixing the card mask-off, the SQLite summary cost and the nights stuck Live or Partial.
- **[djbill99-hue](https://github.com/djbill99-hue)**, for the strict AirSense 11 stream gap option and the Home Assistant collector proposal.
- **[TLaren](https://github.com/TLaren)**, for the two-machine AirSense 11 Bluetooth report.

## [7.3.1] - 2026-11-25

### Fixed
- **A reparse no longer deletes the night before, and a missing night is
  imported again (#126).** A night that starts after midnight is stored
  under the card folder its files are in (the card's folders run noon to
  noon), not under the date it started on. A reparse deletes only the
  sessions of the night it re-reads, so a night stored the old way is kept.
  A night missing from the database whose folder was already done is listed
  and fetched again on the next history catch-up, instead of yielding
  nothing. On start, paths stored the old way are put under the folder their
  files are in (paths only, nothing is moved or deleted), so the SleepHQ
  export finds those nights' files again. Thanks @nathanzm.

## [7.3.0] - 2026-11-25

### Added
- **Forget this machine, for a Mule & Miner's AirSense 11 (#108).** On the
  Devices page, a Mule & Miner in local mode now shows which AirSense 11 it
  is paired with, and a "Forget this machine" action with the usual inline
  confirm. The unit lets go of the machine and the pairing's keys, so a
  different AirSense 11 can be paired (under More). It needs firmware 6.0.3
  on both the mule and the miner; an older unit is told to update first.
  The local socket takes it as `as11_forget` (`keys`, default true); see
  docs/MULE_LOCAL_STREAM.md.

## [7.2.1] - 2026-11-24

### Fixed
- **An AirSense 11 night over Bluetooth fills the live sensors (#119, #115).**
  Live therapy, Live event count, Live AHI and Live last event now get their
  values on a Bluetooth night, as they do from a Mule & Miner, and the live
  AHI counts over the hours the night's blocks cover: one event no longer
  reads 12.0/h all night. The four sensors are announced on every install
  with MQTT on, and Live therapy starts off rather than unknown; a machine
  found already streaming after a restart is stated as on. Thanks @rccoleman.
- **The ring's night reaches Home Assistant when its file lands (#118).**
  The ring's average SpO2, heart rate, ODI and desaturation count were
  published only at the end of the nightly summary, under the summary's own
  day, which could be a day off the ring's night or run before the ring's
  file was stored, so Home Assistant kept the previous night's figures. The
  figures now go out as each ring file read over Bluetooth is stored, under
  the ring's own night. Thanks @rccoleman.
- **The sessions list reads only the ring's own recordings** for each night's
  SpO2 and heart rate, as every other oximetry reader does (#116 follow-up).

## [7.2.0] - 2026-11-24

### Added
- **The O2 Ring's night ODI and desaturation count go to Home Assistant
  (#114).** The ring's summary now publishes `oximetry/odi` (one decimal) and
  `oximetry/desat_count`, discovered as O2Ring odi and O2Ring desat_count.
  The count is the night's stored count, not the ODI times the session's
  length: the ODI is per hour of valid samples, so with the finger off part
  of the night that product overstated it (7 desaturations published as 11).
  Thanks @rccoleman.
- **Home Assistant shows our sensors rounded (#113).** MQTT discovery
  suggests a display precision for each sensor (1 decimal for pressure, flow,
  % and breaths/min; 0 for SpO2, mL, bpm and counts; 2 for an AHI), and a
  unitless number gets a state class so Home Assistant formats it at all. The
  published states are unchanged, and a precision set on an entity in Home
  Assistant still wins. It applies when the entities are re-added (reload the
  MQTT integration). Thanks @rccoleman.
- **The sessions list carries each night's SpO2 and heart rate from the ring,
  for every night (#116).** The Sessions page showed them for only the newest
  seven nights. The list now reads the ring's figures for every night (the
  machine's own figure wins when it has one), on SQLite, MySQL and
  PostgreSQL, and shows "Loading..." instead of "Sessions (0)" until the list
  arrives. Thanks @rccoleman.

### Fixed
- **AirSense 11 stream: a few ms of timing wander no longer drops a sample
  and invents a zero (#112).** When a streamed block sat half a sample off
  its place, the writer dropped a sample from one block and inserted a zero
  in the next, for minutes at a time, so per-minute pressure minima read 0
  and OSCAR drew false drops. A block within three quarters of a sample of
  its place is now laid there; a real gap is handled as before. Thanks
  @rccoleman.

## [7.1.2] - 2026-11-24

### Fixed
- **The CpapDash stream sends your machine's card and nothing else.** With
  the stream on, 7.1.1 walked the archive folder as a card root even when the
  source was a local folder, and sent every file at its root. An archive
  holding a 190 MB `Archive.zip` ran a 2 GB Home Assistant box out of memory
  (the add-on was killed twice), and a previous machine's files lying there
  (a Luna's) went to CpapDash as the current machine's. Now:
  - Only the configured source's card is read: the archive for ez Share and
    FlashAir, the local folder for a local source, never both. The Bluetooth,
    Sleep Bridge and oximetry folders are unchanged. A folder no longer
    configured (after a source switch) is not read either.
  - Only the files of that card's layout are sent: for ResMed `STR.edf`,
    `Identification.*`, `journal.jnl`, `SETTINGS/` and `DATALOG/<date>/`; for
    a DreamStation `P-SERIES/`; for a Luna its own `<serial>.NNN`, `.EVT`,
    `.IDX`, `.LOG` and `.USR`. A zip, a note or another machine's files beside
    the card are never read or sent.
  - Every file is sent in pieces of at most 64 KB, its md5 worked out as it
    goes, so a file of any size never sits in memory whole.

## [7.1.1] - 2026-11-23

### Fixed
- **AirSense 11 over Bluetooth uses only your own machine.** With
  `airsense11_ble.address` blank (the default), the Bluetooth loop connected
  to any ResMed machine advertising. A neighbour's machine in range was
  connected to every 30 seconds, each time refusing the pairing, and the
  owner's nights were not streamed. Now:
  - After a pairing, the machine's address is saved in
    `airsense11_ble.address`, and its serial in the new
    `airsense11_ble.paired_serial` after its first session. Only that machine
    is connected to from then on. On an install paired before 7.1.1, the
    first machine that opens a session with the pairing is saved (said once
    in the log). An address set by hand is never replaced.
  - Another ResMed machine in range is named once in the log and never
    connected to. One that refuses the pairing is passed over for the rest of
    the run instead of being asked again every 30 seconds.
  - When the saved machine itself no longer knows the pairing, it is said
    once ("pair it again from the Devices page"), the status and Settings
    show it, and the machine is not asked again until it is paired again.
    Removing the pairing keeps the saved machine, so pairing again goes to
    it.
  - Settings, AirSense 11 over Bluetooth, shows the paired machine (serial
    and address), a lost pairing, and other ResMed machines seen nearby
    ("only yours is used"), with **Pair a different machine** (an inline
    confirm; `DELETE /api/airsense11/ble/machine`), in the five UI languages.
    `GET /api/airsense11/ble/status` carries `paired_machine`,
    `pairing_lost` and `others_nearby`.
  - Saving Settings no longer sends the address back, so a page opened
    before the machine was saved cannot blank it.
  Closes #108 (thanks @TLaren).

## [7.1.0] - 2026-11-22

### Added
- **Compliance and Clinician reports, as CpapDash's (SDD-082).** Reports has
  three kinds now. The compliance report counts every calendar night, a night
  without use being a miss, against a rule of hours per night and percent of
  nights (30, 60 or 90 nights); the last rule used is remembered. The
  clinician report has the statistics grid, the CMS check, a monthly page,
  the settings changes and the last and worst nights, computed from this
  install's own per-minute rows and events. Pressure rows show the pressure
  the machine delivered (#56), and night pages use the machine's clock. Both
  in the five UI languages, on SQLite, MySQL and PostgreSQL. The STR's machine
  family, AutoSet limits and bi-level settings are now stored, so the settings
  table shows the right pressures; they fill on the next STR read.
- **A night with only a daily summary gets its AI summary (#74).** A night
  with no session files, only myAir's daily figures or the card's STR record,
  is summarized from those figures and says so ("summary only"): by the
  configured AI, or by the local sleep model's checked template. It is written
  when myAir's data or the STR night lands, never on a timer. When the night's
  sessions arrive later, the full night's summary replaces it. Summary-only
  nights are not counted in the weekly and monthly summaries.
- **An encrypted DreamStation 2 card can be uploaded (SDD-083).** With an
  OSCAR paired (OSCAR on this computer, or the OSCAR helper), a zip of a
  DreamStation 2 card is read through that OSCAR, as a Sleep Bridge Lite card
  is, and the page says how many nights were stored; uploading it again
  brings back nights you removed, as a ResMed card does. With no OSCAR paired
  it is refused and says how to pair. hms-cpap still decrypts nothing itself.
  Proven with OSCAR 2.1.1 on a real DreamStation 2 card. A plain (not
  encrypted) DreamStation card zip is read like a card folder. The upload
  page's hint names the DreamStation 2.
- **Settings, AirSense 11 over Bluetooth: "Split the waveform at stream
  gaps".** Off (the default), a gap under a minute between the blocks of an
  AirSense 11 Bluetooth stream is joined and its samples written as zero, as
  before. On, the waveform is split at every gap, so nothing missing is drawn.
  It covers every AirSense 11 stream, this host's Bluetooth or a bridge's,
  applies to new blocks at once with no restart, and leaves nights already
  written as they are. `HMS_CPAP_STRICT_STREAM_GAPS=1` switches it on for an
  install without the Settings page (Docker, the Home Assistant add-on).
  Closes #103 (#106, thanks @djbill99-hue).

### Changed
- **"Regenerate AI summary" always writes a new text,** even when the night's
  figures have not changed. The automatic summaries still skip a night already
  summarized from the same figures.

### Fixed
- **The session page's metric cards are one size.** The cards in a row share
  its width and height, so the SpO2 card's ODI line no longer makes it taller
  than its neighbours (#107, thanks @rccoleman).
- **A DreamStation 2 night read through OSCAR is dated on the machine's
  clock.** OSCAR's times were stored as UTC, so a session starting in the
  morning could become a night of its own. Every OSCAR read is fixed (this
  computer, the OSCAR helper, a Sleep Bridge Lite card).
- **The central apnea index counts clear airway apneas,** as the AHI does. A
  DreamStation and a Luna record their central apneas as clear airway, so
  their CAI read 0. A night picks it up when it is next read or reparsed.
- **A refused upload leaves nothing behind.** A card zip that is refused no
  longer leaves its files in the card folder.

## [7.0.2] - 2026-11-22

### Fixed
- **Report PDFs have their charts again in Docker and the Home Assistant
  add-on.** The charts are drawn by gnuplot, which the image did not carry,
  so every chart in a daily or range report was missing; installing it by
  hand inside the container was lost on the next update or restart. The
  image now ships gnuplot (the no-X build, which has the pngcairo terminal
  the reports use) and the DejaVu fonts the charts name. The Raspberry Pi
  installer installs the same two packages. Reported by Robert.
- **Settings, ML Training shows how many models are loaded** instead of
  "Models {{count}} loaded": the status now carries `model_count` (#102,
  thanks @rccoleman).

## [7.0.1]

### Changed
- **The local sleep model comes with hms-cpap (SDD-013).** Every package now
  carries the narrator model (narrator-v1, about 45 MB): the Windows installer
  and zip, the macOS app and zip, the Raspberry Pi zip, and the Docker image,
  so the Home Assistant add-on too. It is checked against the same pinned
  SHA-256 as before and read where the package put it; nothing is downloaded.
  A build without it still downloads it from Settings, or loads it from a
  file.
- **The local sleep model is on by default.** An install whose Settings switch
  was never used comes up with it on once the model is found. A switch turned
  off in Settings stays off, including on a 7.0.0 install that downloaded the
  model and then turned it off.

### Fixed
- **Uploaded and imported nights get the local summary too.** Until now only a
  night that closed on its own while hms-cpap was collecting was summarized by
  the local model, so a night that came in by an uploaded card, a Reparse, a
  backfill, "Re-read my nights", a Sefam, Löwenstein or BMC card, the
  AirSense 11 or DreamStation 2 over Bluetooth, a Mule, or OSCAR had none.
  Every one of those now says when a night is stored, and the model writes its
  summary. A night read again with the same data is not summarized twice; one
  whose data changed gets a new summary in place of the old one.

## [7.0.0] - 2026-11-21

### Added
- **A DreamStation 2 card is read by an OSCAR helper on a home PC (SDD-081).**
  hms-cpap in Docker or the Home Assistant add-on cannot run OSCAR. A Windows,
  macOS or Linux PC at home that has OSCAR 2.1.1 now reads the card for it:
  install hms-cpap there and choose "Read OSCAR for hms-cpap" (Linux:
  `install.sh --oscar-helper`, or `hms_cpap --oscar-helper --setup` and the
  `hms-cpap-oscar-helper` systemd unit). The helper finds hms-cpap by itself
  (mDNS, then port 8894 on the network) and asks for the address only when
  it cannot. It connects out to hms-cpap on port 8894; the first one to
  connect is remembered with no code to type, later ones are refused, and
  the Devices page shows "OSCAR helper: <PC name>" with Forget. When the
  machine ends a session, hms-cpap sends the PC the card's changed encrypted
  `P-SERIES` files, the PC's own OSCAR imports them with no window into
  hms-cpap's profile, and only the sessions hms-cpap asks for come back, as a
  small `oscar.db` read exactly as a local one (source `card`). A PC that was
  off is read when it next connects; no timer. Nothing is decrypted outside
  OSCAR, and OSCAR is never shipped. Settings > Source offers "On this
  computer" or "On a home PC"; hms-cpap advertises itself as `_hms-cpap._tcp`.
- **Each machine is read on its own clock (SDD-074, issue #79).** Each
  machine's card on the Devices page has a "Machine clock": same as this
  computer (the default, and what every install had), a fixed offset from
  UTC-12:00 to UTC+14:00 in 15 minute steps, or a named time zone from the
  computer's own zone database. A machine kept on a fixed UTC+10 next to a
  computer on Australia/Sydney now has its nights stored, closed, and sent to
  Home Assistant on its own clock (22:00 is published as 22:00+10:00). When
  the card's files show the machine on another offset, the card says so and
  offers "Use this"; it warns when the two differ by 15 minutes or more. The
  O2 ring's card has a "Ring clock" of the same shape, and a ring on another
  clock is lined up with the machine's. A setting wins over a Mule & Miner's
  zone and over the offset an AirSense 11 reports over Bluetooth. Settings
  has "Show times on": the machine's clock (the default) or this computer's.
  A "Re-read my nights" button backs the machine's rows up into tables named
  `<table>_bk_<time>`, then reads every archived night again. Each session
  now records the offset it was read with (`machine_offset_s`). The CpapDash
  stream's hello carries the setting (`machine_clock`) when one is set.
- **A night across a daylight saving change keeps every minute.** Times are
  held as the machine wrote them, with no zone, on every install: a night
  across the computer's fall-back hour no longer drops or overwrites the
  repeated hour, and a start inside the spring-forward hour is no longer
  moved an hour. A night that ends by the clock ends on the machine's clock
  on all three databases (it was UTC on SQLite and MySQL, and the database
  server's zone on PostgreSQL).
- **A DreamStation 2 card is read through the user's own OSCAR (SDD-080).**
  hms-cpap never decrypts a card and ships no OSCAR. When the machine ends a
  session (a `.B01` landing on the card copy: a Sleep Bridge's rebuild, an ez
  Share's copy, a folder), hms-cpap runs the OSCAR installed on the same
  computer with no window (`--datadir --profile --import PRS1 <card root>`,
  never `--upgrade-database`) into a profile of its own, and on its exit reads
  `oscar.db` query-only with its own SQL (OSCAR 2.1.1, schema 19 only):
  sessions, events, per-minute rows and breaths from the flow, stored as
  `card` (a `ble-ds2` copy of the same stretch is replaced). No timer: the
  close starts a read, OSCAR's exit ends it, a close during a read is one more
  read. Settings > Data Source gains the three OSCAR fields, checked on save
  (`GET`/`PUT /api/oscar`); the Devices tile of the bridge or ez Share shows
  the last read and "Read now" (`POST /api/oscar/read`). Five languages.
  A Sleep Bridge on a DreamStation 2 is now a Philips source, not ResMed.
  Docker and the Home Assistant add-on cannot run the host's OSCAR (the tile
  says so).
- **A DreamStation 2's encrypted `P-SERIES/` card files are sent to CpapDash
  as card files (SDD-080, platform SDD-061 D10).** Normal card `file_ready`
  frames with `source: "card"`, unopened; the open session's `.B05` goes as
  ranges.
- **A Luna night streamed by a Sleep Bridge is live on MQTT and in the log,
  as a ResMed's is (SDD-058 D1).** The Luna's data file growing on the rebuilt
  card is the mask on, and the same quiet rule takes it off; the mask change
  names the session by its start (`YYYYMMDD_HHMMSS`) and says when it began
  and when its last second was. When the Luna writes its `.evt` (at the
  stop), its new obstructive and clear airway apneas go out as live events.
- **Apneas computed from a Luna's flow are stored apart from the machine's,
  behind a gate that is closed (SDD-058 D3 to D6).** A new table,
  `cpap_computed_events`, and a new column, `cpap_session_metrics.index_events`
  (`machine` by default), on SQLite, MySQL and PostgreSQL. With the gate open,
  the machine's `.evt` wins its night once it is there and the session has
  stopped; before that the computed apneas are the night's index (apnea-only,
  so ungraded), never added to the machine's. Hypopneas pair the flow with the
  O2 Ring's 3% desaturations, the ring's clock put on the machine's. The gate
  stays closed until the computed index agrees with a reference on real
  nights: nothing is computed, stored or shown in this release, and no screen
  reads either.
- **The local sleep model (SDD-013): each night's summary written on this
  machine, with no network.** The model, narrator-v1 (about 62M parameters,
  trained from scratch on synthetic nights, 47 MB), is the release asset of
  the `narrator-v1` tag and is pinned by URL and SHA-256; with the pin filled,
  the Settings section "Local Sleep Model" shows. It runs on llama.cpp, built
  in through CMake FetchContent at a pinned commit (static, CPU only, on every
  target: macOS, Windows, Linux amd64/arm64, and the 32-bit Pi build without
  NEON); `-DBUILD_WITH_LOCAL_MODEL=OFF` builds without it. The prompt is the
  night's fact block in the form the model was trained on, greedy at
  temperature 0 and seeded otherwise, so one night gives one text. A new
  one-shot mode, `hms_cpap --local-model-night YYYYMMDD`, runs the nightly
  job for one night and exits. On a Pi Zero 2 W a night's summary takes
  under a minute with about 105 MB of memory; on a desktop, under a second.
- **The local sleep model's harness (SDD-013).** A
  Settings section, "Local Sleep Model", whose switch writes each night's
  summary on this machine from the stored data, with no network. The section
  stays hidden until a model is published. The job runs when a night closes (the SDD-046 quiet close),
  never on a timer: the night is read through the database layer into the
  shared night facts (SDD-072), the model is given only those facts, every
  number and date it writes is checked against them, a rejected text is tried
  once more at a lower temperature, and a second rejection gives a plain
  template instead. Turning it on downloads the pinned model and checks its
  SHA-256; "Load model from file" does the same check for an install with no
  network. With no model published, turning it on is refused with that
  reason. Summaries now carry a `source` (`llm` for the configured LLM,
  `local` for the local model) on SQLite, MySQL and PostgreSQL, and
  `/api/summaries` returns it. New routes: `GET /api/local-model/status`,
  `POST /api/local-model/enable`, `/disable` and `/file`.
- **The local sleep model's training corpus pipeline (SDD-013), offline.**
  `training/narrator/` generates synthetic nights from aggregate
  distributions (an install's own nights, widened with published clinical
  ranges), renders them with the runtime's own fact block, asks a teacher
  model for each summary, keeps only those that pass the runtime's number and
  date check, and writes train/val/test JSONL, a token histogram, a BPE
  tokenizer and a Colab notebook that trains the ~64M model from scratch and
  exports GGUF Q4. A new build tool, `hms_cpap_narrator_facts` (not
  installed), runs the fact block and the check for it with no database.
  The teacher is Claude Haiku 5.5 by default (`--teacher-provider anthropic`,
  live or Message Batches, the instruction cached as the system prompt);
  `--teacher-provider gemini` keeps the Gemini path. The teacher instruction
  names AHI bands in words only, never their limits, writes no number the
  facts do not give, and skips zero counts.
- **Each file sent to CpapDash says its source, and oximetry goes too
  (SDD-079, platform SDD-061).** Every `file_ready` now carries `source`:
  `card` for the machine's own card (ez Share, a local folder, a ZIP, a Sleep
  Bridge's rebuild), `ble-as11` for a night built from an AirSense 11's
  Bluetooth stream. Files sent before this release say theirs once, with a
  zero-byte source note, before any new bytes of their folder go. Oximetry is
  sent with "Send my nights to CpapDash" on: a ring's own recording byte for
  byte, a Garmin night and a CSV upload as `hms-json` (Garmin on its own UTC
  times), and live samples as they are stored. Each store writes the file
  first, under `cpapdash/oximetry/` in the data folder, and the uploader sends
  it after the night's card files; recordings stored before this release are
  added on the next connection. A CpapDash that does not take oximetry yet is
  not an error: oximetry waits for the next connection and card files carry
  on. The CpapDash status gains `oximetry_acked` and `oximetry_state`
  (`sending` or `held`). The upload index gains a `source` column on SQLite,
  MySQL and PostgreSQL.
- **A Sleep Bridge is set up entirely in the installer** (SDD-073). Choosing
  the Sleep Bridge at first run now walks through every step, one a screen,
  each with a picture of the hardware and a "Skip, I'll do it later": put the
  machine's card in this computer and HmsCpap reads it (asking for the
  computer's permission once, for the card's layout; a `.cpapcard` file
  otherwise); put the bridge together; point it at this computer (its
  address large, with Copy and a QR code); wait for the bridge, which then
  becomes the source by itself (Local folder at its folder, its card format)
  and the card's nights go in; put the extender in the machine and power it
  off and on, until the machine's mount is seen (and says so if it is another
  card); and, optionally, the CpapDash token and "Send my nights to
  CpapDash". Every wait is for an event, never a clock. In the desktop app
  (Windows, macOS; "Set up your Sleep Bridge..." in the menu brings it back)
  and in the web wizard (Linux, Docker, Pi), in English, Spanish, French,
  Hungarian and Portuguese. The pictures are renders of the bridge, the
  extender and the machine: the web wizard plays them as short loops (a
  still when the system asks for reduced motion), the desktop app shows the
  still. No picture placeholders remain: on a Mac, the connect step has a
  notice instead of a picture, to click Allow if macOS asks whether
  HmsCpap may accept incoming network connections.
- **The Devices page and Settings > Source show each bridge's folder**, with
  Copy, and a "Use this bridge as my source" button (SDD-073 D8, D10). No
  path to type.
- **Windows: the installer lets the Sleep Bridge through the firewall**: an
  inbound rule for hms_cpap.exe on TCP 8894, private networks only, added
  once (the one step that asks for Windows' permission) and removed on
  uninstall (SDD-073 D7).
- `hms_cpap --read-card`, `ws://.../api/sleepbridge/watch`, `POST
  /api/sleepbridge/<bridge>/use` and `GET /api/sleepbridge/qr`, which the
  setup steps use (docs/SLEEP_BRIDGE_LOCAL_STREAM.md).
- **The Home Assistant add-on can keep its data directory under `/share`,
  `/config` or `/media`** (SDD-067). hms-cpap gains a move mode,
  `hms_cpap --move-data <from> <to> [--port N]`, which the add-on calls when
  the data has to move. It never overwrites a file that exists at the
  destination, leaves `options.json`, a copy of `config.json` and the marker
  `.data_dir_moved` in `/data`, prints its progress to the log, and serves
  only a progress page on the web port until it is done. When the add-on
  cannot write the chosen directory, `GET /api/capabilities` reports
  `data_dir_fallback` and every page shows a banner naming both directories.
- **Garmin SpO2 is an oximetry source (SDD-078, #76).** With a Garmin email
  and password in Settings (stored masked, like the CpapDash token), each
  night's SpO2, heart rate and movement are read from Garmin Connect after the
  night: when a CPAP night closes, when the dashboard or the night list is
  opened, or with "Fetch from Garmin now" on the Devices page, which also asks
  for Garmin's code when it wants one. Nothing runs on a timer. Garmin's API is
  unofficial and can change; when it does, the Garmin card says so.
- **Oximetry says where it came from.** Each recording now carries its source
  (O2 Ring, Garmin, upload) and device name, and a night shows "Oximetry" with
  the device, for example "Oximetry - Garmin Fenix 7X", instead of "O2 Ring"
  for every source. `/api/upload/oximetry` accepts optional `source` and
  `device_name` fields, so an outside importer can label what it sends.
- **Desaturation threshold, ODI in Home Assistant, breath by breath on the
  session page (SDD-001).** Settings has a desaturation threshold (how far SpO2
  must fall below its recent baseline, 3 % by default, the AASM rule; 4 % is
  the CMS rule). Nights saved after it changes store their desaturations, their
  count and their ODI at that threshold, replacing the ones stored before, on
  SQLite, MySQL and PostgreSQL. The night's ODI and desaturation count are new
  Home Assistant sensors (`hist_odi`, `hist_spo2_drops`), published only for a
  night with SpO2. On the session page the SpO2 card carries the night's ODI,
  the event badges a desaturation count, every chart with event spans a colour
  key, the machine's SpO2 chart its stored desaturations (and the flow, pressure
  and leak charts no longer draw them), and the flow chart, zoomed to a minute,
  marks each breath. A new tile charts flow limitation per breath.
- MySQL: `cpap_session_metrics.spo2_drops` is added to a table created before
  the column existed.
- `GET /api/sessions/{date}/breaths` answers column by column (`onset`,
  `tidal_volume`, `inspiratory_time`, `expiratory_time`, `flow_limitation`).
- **An AirSense 11 night the stream missed is filled from the machine's
  stored pages (SDD-070, #61, #62).** After a night, the Summary pull also
  reads the machine's stored pages for each night with usage: its respiratory
  events, flow and mask pressure (6.25 Hz), leak and inspiratory pressure
  (0.5 Hz). The pages are kept as they came under
  `as11/<serial>/stored/<night>/`. The minutes the machine was on the mask and
  no streamed segment covers are written into the night's folder as card
  files: a BRP at 6.25 Hz (its EDF recording field ends `STORED=6.25Hz`) and a
  PLD, named as the card names them, so the charts, the OSCAR export and
  SleepHQ read them as any other. The stored events go into the night's EVE,
  an event the stream already gave (same kind, within 2 s) kept once. A file
  already in the folder, streamed or a card's, is never replaced. Nothing runs
  on a timer: the pull follows the Summary pull, never while the machine
  records, a night streams or an O2 Ring transfer runs; a night not read to
  the end is asked for again by the next Summary pull.
- **A live night on an ez Share card with no listing (SDD-069).** On firmware
  4.4.0, which lists nothing, each burst now asks the card only what can have
  changed while therapy runs: the next 8.3 alias of tonight's folder (one
  request per name stem; the three-miss scan stays for the daily index and a
  re-list), and the files of the open session. A session the card has
  finished (its BRP held to the end and unchanged in size and record count
  across two bursts, or followed by a new BRP) is asked about again only 5,
  35 and 65 minutes after its last growth. A file that answers with the
  welcome page, or a transfer that stalls, changes nothing. The probe reads
  the record duration with the record count, and a BRP that grows teaches the
  machine's clock, so tonight's folder follows the machine's day rather than
  the host's zone. STR.edf is no longer read on every burst: it is read with
  the daily index and 65 minutes after the night's growth stops, never while
  the night grows. This card publishes no mask on or off: it holds no file
  dates. Its night is complete only when every file is held to its exact
  size; a BRP the card never lets reach its end leaves the night partial
  after its hour of quiet, until a later burst gets the rest. Shown on
  synthetic tests only: no live night on this card has been logged yet.
- **An AirCurve ASV's target ventilation is kept from Bluetooth (ticket 179).**
  Every Bluetooth night now asks the machine for its target ventilation
  (`_TGT`) and, when the machine sends it, writes it into the night's PLD as
  the card has it: `TgtVent.2s`, L/min, one value every 2 s, between
  `MinVent.2s` and `Snore.2s`. Charts and the parser read it as a card
  night's. A machine without it streams as before, and one that refuses the
  call over it is asked again without it. Reported and tested by Jason.

### Changed
- **A Garmin SpO2 reading counts without a pulse (SDD-078, decided
  2026-11-19).** Validity is per field: an SpO2 epoch with no heart rate
  within 2 minutes keeps its SpO2 in the metrics and the chart, and its pulse
  is left blank (a gap in the chart, never 0 bpm). The night's pulse figures
  are of the samples that have one.
- **The AI is given facts that add up, and says only those (SDD-072).** The
  daily summary, the weekly and monthly summaries and the chat agent now read
  one set of facts per night instead of three hand-built ones: the events
  behind the index by type (obstructive, central, clear airway, unclassified,
  hypopnea), RERAs and other recorded types beside them, so the parts always
  equal the night's total. A night from a machine that detects no hypopneas
  carries no AHI and no per-type zeros anywhere, including the weekly and
  monthly text, which used to grade and average it. A figure the night does
  not have is left out, never shown as 0 (a night with no usage recorded
  reads "Usage: not recorded", not "0.00 hours"). The rules for reporting
  them travel with the facts, so they reach a custom `LLM_PROMPT_FILE` too.
- **Every number in a summary is checked against the data it was given.**
  After the model writes a daily, weekly or monthly summary, each sentence
  that states a number not in its data (allowing for rounding) is asked for
  once more. If the second answer still fails, the sentence is kept and the
  summary ends with a line saying it holds an unverified figure. Works the same
  with Ollama, Gemini, OpenAI or any other provider.
- **The chat agent runs on SQLite and MySQL, not only PostgreSQL.** Its seven
  tools read through the database layer, and their answers are the same night
  facts the summaries use. Its prompt no longer tells the model to flag
  "AHI > 5" for every machine; every number it states must come from a tool
  result, and a list that was cut short says so. Conversation memory
  (pgvector) is still PostgreSQL's only; on SQLite and MySQL each question is
  answered on its own.
- **`llm_prompt.txt` is machine-neutral.** The example prompt for
  `LLM_PROMPT_FILE` described an AirSense 10 and asked for AHI severity on
  every machine; it now grades the AHI only where the data gives one.
- **The AI agent's MQTT connection has no built-in user name.** With `MQTT_USER` unset it connects anonymously, as the collector does; a set `MQTT_USER`/`MQTT_PASSWORD` is used as before.

### Fixed
- **The Devices page is tidier.** Each card's facts are aligned rows with a
  thin line between them, the Sleep Bridge's folder has Copy beside it, and
  the Machine clock is one line with "Change" (its suggestion and warning
  only when the machine's own files said it on two nights). The actions are
  one row of same-size buttons: the everyday ones at the left (Read now,
  Re-read my nights, Pair, Switch to the CpapDash cloud, Restart), Reset
  Wi-Fi and Forget this device in red at the right; rarely used ones are
  under More. A device alone uses the page's width; on a phone the buttons
  sit two to a row, the red ones on their own last line.
- **The dashboard's usage target is a setting.** Settings > Display has
  "Nightly usage target (hours)", 4 by default (the usual insurance
  compliance rule), 1 to 12; the dashboard's "Xh+ target met" and its usage
  colours use it. The local sleep model's night summary keeps judging usage
  against 8 hours, the target it was trained on, and a summary whose wording
  contradicts its own facts (a met target called short, or the reverse) is
  not stored; the plain summary is written instead.
- **Settings follows "Load model from file" to the end.** The Local Sleep
  Model section stayed on "Checking the model file..." until the page was
  reloaded. The server now says when the file is in place (or why it was
  refused), and the section shows it; a download is followed the same way.
- **`hms_cpap --local-model-night` runs beside the service.** It refused to
  start because the service held web_port, though that mode serves no web
  page; it no longer checks that port.
- **Sleep Bridge setup notices a card put in after its first step opened
  (macOS).** The step heard /Volumes change when the card's folder was made,
  before the card was mounted on it, looked too early and was never told
  again, so "Found your machine's card" and Read card never appeared until
  the step was opened again. It now also hears macOS say the card finished
  mounting (and was removed).
- **A Mule & Miner that reads a card can be switched to the cloud from here
  (#100).** A unit pointed at hms-cpap with its miner reading the card (its
  DreamStation 2 mode off) was refused before it counted as connected, so it
  never showed on the Devices page and "Switch to the CpapDash cloud" could
  not reach it: it kept trying this computer. It is now listed, with "This
  unit reads the machine's card, so hms-cpap takes no nights from it here",
  "Switch to the CpapDash cloud" and, once it is away, Forget this device.
  Its stream is still refused (no night is taken from it over this link), and
  it takes no other command or firmware update from hms-cpap. The switch
  follows the unit's answer, also when a 6.0.0 unit closes the link to test
  the cloud and opens it again to answer.
- **The Windows tray icon is no longer a blank square (#97).** Each tray
  state is now an .ico with 16, 20, 24, 32 and 48 px images built into the
  program and loaded by Windows itself at the size the notification area
  asks for. macOS keeps its menu bar icons.
- **The dashboard shows LIVE SESSION on first load while a night is open
  (#96).** The page read the live state once, which could be before the
  night was live (the service just started, the bridge's first batch not
  read yet), and never asked again until a reload. A burst that leaves a
  night live, or settles it, now tells an open dashboard on the watch socket,
  and the page reads the live state again then and when the socket opens.
- **Settings > CpapDash Cloud shows the stream's state right after Save
  (#98).** The line stayed an empty box until a reload: the stream was still
  starting when Save read it, and the page did not listen for the change.
  It now follows each state change the server pushes, and says "Connecting"
  while the stream starts.
- **A Sleep Bridge machine is no longer said to be on UTC+00:00 (#95).** The
  machine's clock was learned from the file times of the bridge's folder,
  which hms-cpap writes itself with this computer's clock, so an Eastern
  machine read as drift -5 h and zone +00:00, and "Use this" would have moved
  every night by 5 hours. A bridge's folder no longer teaches the clock, and
  a clock learned from one before is dropped at startup (the Machine clock
  setting stays). The Devices page shows and compares the whole learned
  offset, says where it was learned, and offers "Use this" only when the
  machine's own card file times said the same offset on two separate nights,
  with the change it makes beside the button ("last night would start at
  07:10 instead of 22:10"); anything else is shown as information only.
- **A DreamStation 2 read over Bluetooth brings its events (#99).** A read
  brought every session's summary but none of its detail: the machine answers
  the events' first request with "nothing here" when it comes straight after
  the summaries ended, so every session showed 0 events. The read now asks the
  machine for its place before moving on, as the machine's own app does, and
  the events and the second log arrive (cpapdash-ds2-ble). Sessions read
  before this keep their summaries; the next read brings their events.
- **A failed DreamStation 2 read shows as failed on the Devices page (#99).**
  A read that ended before the machine answered (not in range, no connection,
  the link dropped) left the last successful read on the page as if nothing
  had happened. It is now the machine's last attempt, with its error.
- **An AirSense 11 is no longer titled "ResMed AirSense 10" (#94).** The
  dashboard's title and the report cover used the configured device name, and
  the config.json the desktop setup wizard writes has none, which has always
  loaded as "ResMed AirSense 10" whatever the machine. When the name is that
  one or "CPAP", both now name the machine from its card's identification
  file (or what an AirSense 11 said over Bluetooth): "ResMed AirSense 11
  AutoSet", "ResMed AirCurve 11 VAuto", and "CPAP" when the machine names no
  model. A name chosen in Settings is kept. A card moved from one machine to
  another keeps the first one's identification file beside the second's; the
  machine whose serial the newest night's EDF header names is the one read.
  When those headers carry no serial, STR.edf's header decides, and with
  neither the Identification.tgt is read, never the older .json on its own.
- **Home Assistant names the machine the same way (#94 follow-up).** The
  device's name in Home Assistant was the configured device name, so it too
  said "ResMed AirSense 10" on a desktop install. Every announcement of the
  device (the readings, the live mask and events, supplies, cleaning) now
  uses the dashboard title's rule: a name chosen in Settings, else the
  machine's maker and model from its card, else "CPAP".
- **A new desktop install starts on its own device id (#94 follow-up).** The
  setup wizard wrote no device id, so a fresh install started on the old
  fixed id `cpap_resmed_23243570851`, moved off it, and on the way emptied
  that id's retained Home Assistant topics on the broker, which another
  install on the same broker may still use. The wizard now writes a new id
  (`cpapdash_` and 8 hex characters) and the name "CPAP"; Start Over with
  "Settings only" keeps the id the kept nights are filed under. A move off
  an old id now empties that id's retained topics only when this install
  has nights under it, which says it published there. No existing install's
  id changes.
- **"Record each night for support" applies without a restart (ticket 179).**
  Turning it on or off in Settings did nothing until hms-cpap restarted: the
  setting was read once, when the Bluetooth client was made. It now reaches
  the running client and counts from the next stream, including a night whose
  machine is already connected and waiting for therapy. A stream already
  running is not cut and keeps the file it has. Reported and tested by Jason.
- **The Sleep Bridge setup's token link opens CpapDash on the Sharing tab
  (#90).** Step 6's "Generate a token on CpapDash.com", in the desktop app and
  the web wizard, opened Settings > Account; it now opens
  `https://www.cpapdash.com/settings?tab=sharing`, where the hms-cpap token
  is, and a signed-out visit comes back to that tab after sign-in. The web
  wizard's words name Settings > Sharing instead of a "Settings > hms-cpap"
  that does not exist.
- **The Sleep Bridge setup's "Choose a .cpapcard file..." opens in Documents
  (#93),** where CpapDash Desktop's Export for HMS CPAP saves it. On Windows
  it opened in the program folder.
- **Windows: the installer, its title and both programs say the release's
  version (#91).** The installer reads the VERSION file itself instead of
  taking a version only from the build, and stamps it into its title, its own
  file version and Add/Remove Programs; hms_cpap.exe now has a file version
  (it had none) and HmsCpapInstaller.exe a numeric one, both from VERSION.
- **Windows: uninstalling removes the Sleep Bridge firewall rule and the
  program folder's run-time files (#92).** The rule's removal was decided
  while installing, before the rule existed, so a first install never
  removed it. The uninstaller now checks at uninstall time and removes it
  with one permission prompt, only when the rule is there; it also removes
  hms-cpap.log (and its rotations) and the upload scratch folder. The data
  folder (`%USERPROFILE%\.hms-cpap`) is still never touched.
- **The local sleep model writes greedily, with no second try.** Every
  measurement of narrator-v1 (all held-out test nights through the facts
  check, the Pi and desktop parity) used greedy decoding; sampling at 0.7 and
  then 0.2 never was. A summary is now written greedily, and one the facts
  check rejects is replaced by the plain template at once, since a greedy
  retry would write the same text.
- **The Sleep Bridge setup reads the card only when you press "Read card"
  (#89).** Reading the card's layout needs the computer's permission, and
  the read started on its own the moment a card appeared, so on Windows the
  permission prompt popped up right after setup with nothing on screen
  asking for it. The step now finds the card, says why permission is needed,
  and asks only when Read card is pressed.
- **A stop during a re-parse no longer loses the night.** With the web UI,
  a SIGTERM (docker stop, a service restart) ends the server through Drogon's
  own handler, and the backfill worker was left running until a static
  destructor joined it inside exit(). A re-parse caught mid-save kept writing
  after the database client's statics were destroyed: on PostgreSQL the
  COMMIT went out as an empty statement, the save printed "saved
  successfully" and rolled back on exit, the process then crashed, and the
  night the re-parse had already deleted was missing until the next import
  read it from the card again. The worker is now stopped as soon as the
  server returns, and finishes the session it is saving first.
- **A re-parse killed halfway no longer loses the night.** A re-parse (the
  Reparse button, a backfill, `--reparse`) deleted the night and committed,
  then saved the new parse in a separate transaction, so a process killed in
  between (docker stop sends SIGKILL after 10 s) left neither the old night
  nor the new one until the card was read again. The delete and every save
  of the night are now one transaction on SQLite, MySQL and PostgreSQL: a
  kill or a failure at any point leaves the old night, a commit the new one.
  A night is parsed whole before anything is written, a stop during the
  parse writes nothing, and a session that fails to save keeps the night as
  it was instead of storing the rest of it. The card still wins a stretch
  stored from Bluetooth (SDD-077), after the card's copy is committed.
- **A night saves in well under a second on a network database.** PostgreSQL
  wrote each breath, event and desaturation as its own statement, and MySQL
  every row of a night (minutes, breaths, events, SpO2): one network round
  trip per row. An 8 hour night took 22 s on PostgreSQL and 24 s on MySQL at a
  2 ms round trip (109 s on MySQL with an oximeter), and the fixture night the
  7.0.0 test run re-parsed took 30 s over a 20 ms link. The rows now go in
  multi-row INSERTs: the same 8 hour night saves in 0.14 s on PostgreSQL and
  0.22 s on MySQL (0.69 s with SpO2), the fixture night in 0.2 s.
- **The local sleep model is given the night's STR row, as the daily summary
  is (SDD-013).** It was given the stored night alone, so every ResMed night
  reached it as "Therapy mode: CPAP" (no ResMed session stores its mode) and
  without the machine's own daily figures. The night's STR row now goes with
  the night-closed event, naming the mode through the machine's family (APAP,
  VAuto, ASV); a night the card has no STR row for yet has no mode line rather
  than a wrong one.
- **A Luna night takes the events the machine writes at the stop (SDD-058
  D2).** The Luna writes its `.evt` when therapy stops, after the last second
  the session grew by, and the night was saved again only when it grew, so the
  newest night's apneas waited for the next restart. A change in the machine's
  events now saves the night again, without reopening it as live. A card the
  machine has not stopped on yet (no `.evt` beside its `.000`) is read from
  its data files, with no events until the `.evt` arrives.
- **An SD card import no longer reopens finished nights, and the card's
  files always replace ones built from Bluetooth** (#85, SDD-077). The SD/ZIP
  import and the collector recorded file sizes differently, so every imported
  session read as changed on the next pass and was reopened. Both now use one
  rule (exact bytes, the same file types). Each session file now records
  where it came from (the card, or built from an AirSense 11 or DreamStation 2
  over Bluetooth), and every card path, the SD/ZIP import included, replaces a
  Bluetooth-built copy of the same stretch. A download that only repairs the
  archive never reopens a session, and a session from any night before the
  current one is read again but stays completed.
- **Live O2 Ring samples in bridge mode sit on the same clock as the rest of
  the night.** On PostgreSQL and MySQL they were stamped with the database's
  own `NOW()`, which follows the database server's time zone (UTC in most
  Docker setups), so the live trace could land hours away from the CPAP data
  and from the ring's own file for the same night. They are now stamped with
  this host's local wall clock, the clock every other ring intake stores.
  SQLite already did this.
- **The ring's own file replaces the night's live samples.** When the .vld,
  O2Ring-S file, CSV or Bluetooth download for a night is saved, that night's
  live session is removed in the same step. A live session that is still
  beside a real file (written before this release, or a second wear the same
  morning) is left out of the night chart, the daily report, the sessions list
  and the SleepHQ export. Before, a bridge-mode night could export both sets
  of samples to SleepHQ and chart them twice. Nights with only live samples,
  and setups without a bridge, read as before.
- **A PostgreSQL database object closes its query connection when it goes
  away.** Each one left a server connection open until the process exited.
  In the test suite that ran the server out of connections and failed the
  later PostgreSQL tests.
- **A night's Bluetooth stream no longer freezes everything else.** When the
  AirSense 11 let go mid-night and the stream reconnected, the Summary pull
  that the night's end had asked for waited on the stream for the rest of the
  night, and the burst loop and the ring's readings stopped with it (2 h 20 min
  in one night's log). A Summary pull or a pairing now waits for the radio at
  most 25 s; a night still streaming keeps it and the Summary is read when the
  night ends.
- **A small gap in the stream is laid to the nearest sample.** A gap shorter
  than one sample (40 ms) was rounded down to none, so every sample after it
  stood a little earlier than the card has it, about 17 samples over 80
  minutes. Each streamed second is now laid at its own time.
- **The O2Ring's Bluetooth link is held** instead of a scan and a connect at
  every poll, which took the radio from the AirSense 11's stream on the same
  adapter. The link is checked before each read and made again only when the
  ring has let go; a request it does not answer drops it for the next poll.
- **An O2Ring-S is read in the order its phone app uses** (#70, thanks @rccoleman): GET_INFO first, the file list before any close, a close only when the list hangs, and auth first only for a ring that needs it.
- **An O2 Ring's file is asked for again after a session ends** (#71, thanks @rccoleman): the file is owed from the session's end and asked for on each poll with the ring off the finger, up to three times, with no wait, and an O2Ring-S file listed before it is whole is left for the next ask.

### Removed
- Unused code (SDD-045): functions nothing calls and 26 translation keys nothing shows; no behaviour change.
- Seven hand-run scripts nothing in hms-cpap runs: `scripts/agent_schema.sql`
  (the agent's tables are created by the app itself),
  `scripts/fix_session_ends.py`, `scripts/reparse_sessions.py`,
  `scripts/str_backfill.py`, and `scripts/ezshare-monitor.sh` with its
  `scripts/ezshare-monitor.service` unit and
  `scripts/ezshare-monitor.conf.example`.
- Five web routes nothing calls: `GET /api/source/status`,
  `GET /api/oximetry/status` and `GET /api/garmin/status` (the Devices page
  reads the same facts from `GET /api/devices`), `GET /api/sleep-stages/status`
  (it only ever answered "not_configured"), and `POST /api/equipment/cloud-sync`
  (the equipment mirror still syncs by itself after a local edit when
  `cpapdash.auto_sync` is on).

## [6.4.6] - 2026-11-19

### Fixed
- **Pairing a DreamStation 2 over Bluetooth on Linux and the Home Assistant
  add-on no longer times out** (#83). hms-cpap asked BlueZ to pair with a call
  that held the same connection BlueZ uses to deliver the six-digit code, so
  the code reached the page only after the machine had given up. The pairing
  request now leaves that connection free: the code reaches the page within a
  couple of seconds, and the log says how long it took. Confirm on the
  DreamStation within about 30 seconds of the code appearing.

## [6.4.5] - 2026-11-19

### Added
- **ez Share cards on firmware 4.4.0 are read without a directory listing**
  (#53, thanks to Darafei Praliaskouski). These cards answer a folder listing
  with their welcome page. After two such answers in a row, hms-cpap finds a
  ResMed card's nights from STR.edf and the files' FAT short names, checks
  each file by its EDF record count (bytes 236-243) or its `.crc`, and fetches
  in small ranges that resume after a stall. It tries the listing again every
  few refreshes and goes back to normal when the card lists. ResMed only, shown
  on an AirSense 11, not through a Mule & Miner. Known costs on this card are
  listed in SDD-076.

### Fixed
- **AI summaries use the prompt file set in Settings** (#77). The summary
  generator read only `LLM_PROMPT_FILE`, once at startup, so a path set in
  Settings, or a prompt saved in the Settings editor, was never used. The
  editor and the generator now use the same file (the Settings path, then
  `LLM_PROMPT_FILE`, then `llm_prompt.txt` in the data folder), read at every
  summary, so an edit takes effect with no restart. The log names the prompt
  each summary used, and the editor reports a failed save instead of "saved".
- **A Sleep Bridge install's first nights no longer close as partial.** An
  install reading a bridge's card folder told CpapDash its source was an ez
  Share card until the bridge's first rebuild, so CpapDash closed those first
  nights by the card rule and marked them incomplete. The bridge's folder now
  says bridge from the first connection.

## [6.4.4] - 2026-11-19

### Added
- **Record an AirSense 11 night for support** (SDD-071). A new switch in
  Settings, under AirSense 11 over Bluetooth, saves everything the machine
  sends during each night to a file under
  `<data folder>/as11/<serial>/capture/`, one line per message, to send with
  that night's SD card folder. Off by default; nights are read the same with
  it on. The night's stream also asks for the ASV fields (target ventilation,
  I:E ratio, backup rate, intervals) and asks again without them if the
  machine refuses. Nothing is recorded during pairing, and a connection that
  never streamed leaves no file. Settings shows the last file and its size.
- **A fresh install's dashboard says what to do next.** With no night yet the
  dashboard was a heading and a disabled "Regenerate AI summary" button. It
  now shows the CpapDash robot, "No nights yet", and two buttons: Upload a
  card, and Open Settings to choose how hms-cpap reads the machine. In all
  five languages.

## [6.4.3] - 2026-11-18

### Fixed
- **A restart from Settings no longer freezes hms-cpap** (Linux, macOS,
  Docker). After an in-place restart the new image wrote its log into a pipe
  nobody read, and stopped once the pipe filled. The log tee is stopped
  before the restart and opens nothing the new image inherits.
- **A restart from Settings on Windows leaves hms-cpap running.** The new
  process started while the old one still held the web port, refused to
  start, and left nothing running (every version since 5.2.0). It now waits
  for the old process to end before it checks or opens the port.
- **AI summaries name every apnea type and the counts add up** (#78). A night
  of 3 hypopneas and 3 unclassified apneas reached the model as "Total
  events: 6 (obstructive=0, central=0, hypopnea=3, RERA=0)" and came back as
  six hypopneas. The daily and the weekly/monthly summaries now list the
  events counted in the AHI by type (obstructive, central, clear airway,
  unclassified, hypopnea), then the other recorded events, which together
  make the total; and tell the model to report each type only under its own
  label. The weekly and monthly figures carry the unclassified apneas on
  every database.
- **A regenerated summary describes its own night.** It took the newest
  night's ResMed daily summary and today's O2 Ring figures; it now takes the
  night it is for.
- **A card with no identification file is still named.** The machine's
  serial is read from its EDF headers, so its files are no longer held back
  for want of a serial.

## [6.4.2] - 2026-11-17

### Fixed
- **SleepHQ: the O2 Ring night goes up as an O2 Ring, and a refusal is a
  failure** (#66). SleepHQ refused every ring CSV ("We couldn't find any
  CPAP machine data in this upload") while the log said "exported". The
  ring's import now names SleepHQ's O2 Ring device (69184); the card's
  import names none, as before. The CSV goes up under its own name, not its
  temp file's, and is named after the team's own ring when SleepHQ already
  knows one (`O2Ring <serial>_<stamp>.csv`). After the upload, SleepHQ's
  verdict is read back for up to three minutes: a refused import is logged
  as a FAILED oximetry export with SleepHQ's reason.
- **An AirSense 11 that BlueZ holds a stale object for recovers without a
  host reboot** (#67). The machine was found ("already known") and every
  connect ended "services not resolved in time" until the host rebooted:
  another scanner on the adapter (Home Assistant) kept the cached object
  looking live, so it was reused forever. Now each failed link with the
  machine in sight is counted, and only failures move it on: after two in a
  row the cached object is forgotten (RemoveDevice) and the machine is found
  again by a fresh advert under its own name; if the next attempt fails too,
  the Bluetooth adapter is powered off and on once, and the machine is found
  again. Never while a night streams or an O2 Ring transfer runs in
  hms-cpap; other devices linked on the adapter are named in the log before
  the reset. A link that comes up ends the streak. Nothing here runs on a
  timer, and a machine out of range, a radio that is off or no adapter never
  escalate.
- **Forget the pairing also drops BlueZ's object for the machine**, not only
  the saved keys.

### Added
- **"Bluetooth adapter not recovering"** on the Devices page, distinct from
  "Not connected", when the forget and the adapter reset did not bring the
  link back (`bluetooth_stuck` in the AirSense 11 status).
- **Reset Bluetooth** on the Devices page (`POST /api/airsense11/ble/reset`):
  forgets the machine's BlueZ object and power-cycles the adapter now. It
  answers 409 while a night streams, a pairing is open, or an O2 Ring
  transfer is in progress, with a `reason` code (`streaming`,
  `pairing_open`, `o2ring_transfer`) that the page shows in its own
  language.

## [6.4.1] - 2026-11-17

### Fixed
- **Send my nights to CpapDash: a burst that did not read a file to the end
  no longer ends a round.** When the ez Share stopped sending a file part way
  (or a file was set aside after failing), the burst still told CpapDash it
  had read the card, so CpapDash could judge a night from a copy shorter than
  the card's. Such a burst now ends no round, and the log says which session
  was not read to the end. The next burst that reads the file to the end ends
  its round as before.

## [6.4.0] - 2026-11-16

### Added
- **Send my nights to CpapDash.** A new switch in Settings,
  CpapDash Cloud, off by default, that uses the same long-term token as the
  equipment sync. When it is on, hms-cpap sends every card file it holds to
  your CpapDash account over one WebSocket, `wss://api.cpapdash.com/socket/v1/hms`,
  and nowhere else. CpapDash lists the install as a device named "HMS-CPAP",
  which you can rename or make your default.
  - Every source sends: the ez Share card's bursts, a Sleep Bridge's rebuilt
    files and an AirSense 11 or AirCurve 11 read over Bluetooth. A file is
    sent after it is on disk; collecting never waits on CpapDash, so the local
    night carries on as before when CpapDash cannot be reached.
  - A growing BRP or PLD goes from where the last send stopped; EVE, CSL, STR
    and the other files go whole.
  - What CpapDash has acknowledged is kept in a new `cpapdash_sent` table on
    SQLite, MySQL and PostgreSQL, so a reconnect or a restart resumes where it
    stopped. Turning the switch off or on clears it, and the next switch-on
    sends every night again; CpapDash keeps one copy of each.
  - Settings shows the stream's state, what was acknowledged, and why it
    stopped: a revoked or regenerated token closes the connection, and the
    server's own reason is shown.
  - `GET /api/cpapdash/stream` reports the same state.

### Changed
- **Settings, CpapDash Cloud:** each checkbox sits before its label.

## [6.3.1] - 2026-11-16

### Fixed
- **"Regenerate AI summary" says when no summary was written** (#74). The
  server answers `status: "failed"` when it will not write one, for example on
  a night that has only myAir data and no detailed session, but the dashboard
  said "Summary queued" anyway and nothing ever appeared. It now says no
  summary was written for that night, with the reason when the reply gives one.

### Changed
- **The dashboard leaves out a card it has no data for.** A card with nothing
  for the night or the source being viewed is no longer drawn as a frame of
  zeros, dashes or empty chart axes. On a myAir-only install that removes the
  key metrics that read "AHI 0.00 Excellent" for a night with no CPAP data,
  the "Not enough data" insight and the empty 30-day charts. A recorded zero,
  such as a night with no central apneas, still shows. The remaining cards
  close up so the layout has no gaps.

## [6.3.0] - 2026-11-15

### Restored
- **Settings: the CpapDash Cloud section**, which 6.2.1 removed by mistake
  (SDD-066 withdrawn). Equipment, supplies and cleaning schedules sync with
  your CpapDash account again, through the same `cpapdash` block in
  `config.json` and `POST /api/equipment/cloud-sync`.

### Added
- **A token that does not expire** (platform SDD-057). Create it at
  cpapdash.com, Settings, hms-cpap, and paste it in Settings, CpapDash Cloud.
  It keeps syncing until you revoke or regenerate it there; the old 24-hour
  login token is no longer needed. The sync now calls
  `/equipment/v1/hms/sync` and `/equipment/v1/hms/cleaning/sync`, the routes
  that take this token.

## [6.2.3] - 2026-11-13

### Added
- **`hms_cpap --as11-spool-probe <data_dir> <YYYY-MM-DD> [spool...]`**: a
  bench probe for an AirSense 11 over Bluetooth. It uses the data dir's
  pairing, pulls each named spool on its own link, saves it as
  `<data_dir>/spool-probe/<name>.bin` and prints one `### SPOOL` line per
  spool. It reads the first page of each spool only.

## [6.2.2] - 2026-11-12

### Fixed
- **A card session ends at its BRP's end, never on a timer** (SDD-068). The
  live mask went off after 135 s without growth, so a slow card or a dropped
  ezShare link ended the session mid night. Now the mask goes off only when
  two bursts in a row list the BRP at its end with the same size and stamp.
  A BRP still being downloaded, or a card that cannot be reached, leaves the
  mask as it is. A BRP that is only a header does not turn it on. After a
  reconnect, the changes are published in the order they happened.

## [6.2.1] - 2026-11-09

### Removed
- **Settings: the CpapDash Cloud section** (SDD-066). It only mirrored
  equipment and cleaning, never therapy nights, and its token could not be
  created. Your equipment and cleaning schedules keep working locally. Gone
  with it: the same group in the desktop configurator, the
  `/api/equipment/cloud-sync` route and the `cpapdash` block in
  `config.json`. An existing `config.json` that still has the block loads
  as before and drops it, token included, at the next save.


A BMC / React Health Luna charts its flow and pressure, live while the night
is written, and so does a Philips DreamStation card whose files are plain.
hms-cpap reads a Philips DreamStation 2 over Bluetooth after the
night, from this computer's own Bluetooth or through a Mule & Miner, and the
setup wizard opens on the Sleep Bridge.

### Added
- **Philips DreamStation 2 over this computer's Bluetooth.** Turn it on in
  Settings, DreamStation 2 over Bluetooth, then pair it from the Devices page.
  The machine shows a six-digit code and so does the page (macOS shows it in
  a window of its own): check they match and confirm on both, with the
  blower off. The DreamStation keeps one Bluetooth pairing, so pairing
  hms-cpap replaces DreamMapper on that machine. After each night the
  session's summary and events are read (Bluetooth carries no waveform) and
  imported like any other night. Linux, macOS and Windows; not in a build
  without Bluetooth.
- **When the DreamStation 2 is read is your choice**, in Settings: once a day
  at a time you pick (11:00 by default), or only when you press Read now. In
  both, a night's end reported by another source here (a Sleep Bridge, a Mule
  & Miner, the AirSense 11 over Bluetooth, the O2 ring) also starts a read.
  Nothing is read while a mask is on.
- **Nights from a day you pick.** The first read of a used machine imports
  only from the day of pairing, or a day you set on the Devices page; older
  sessions (a previous owner's) are skipped and never kept.
- **A DreamStation 2 through a Mule & Miner.** A Mule & Miner whose miner
  reads a DreamStation 2 over Bluetooth now shows it on its Devices card: a
  DreamStation 2 switch beside the AirSense 11 and O2 ring switches, pairing
  with the machine's code shown on the page, Read now, Forget the pairing,
  the last read and the import day. Its nights are imported the same way, on
  the same Settings choice. It needs Mule & Miner firmware with DreamStation
  2 support.
- **A card tree for OSCAR from a Mule & Miner's DreamStation 2.** Beside the
  nights, each read keeps the machine's files as the machine itself writes
  them to its card, in a card's layout, under the data folder's
  `ds2card/<serial>/P-SERIES/`. OSCAR 2.1.1 imports that folder like a card.
- **Sleep Bridge in the setup wizard.** The source step of the web wizard and
  of the desktop app's first-run wizard offers the CpapDash Sleep Bridge,
  first and selected. It needs nothing set up: the step says which address
  and port to point the bridge at.
- **A BMC / React Health Luna charts its flow and pressure.** Each minute of a
  Luna night now has its flow (your breathing, leak taken out, as for a
  ResMed), the pressure the machine measured, tidal volume, minute
  ventilation, Ti, Te and I:E. The scales were measured against the machine's
  own screen. The measured pressure is called Pressure, not the mask's: the
  card does not say where it is sensed.
- **A Philips DreamStation card with plain files, charted live.** Card
  format "Philips Respironics" in Settings reads a DreamStation card whose
  files are not encrypted, from a folder (a card reader, a card shared on the
  network, a folder a Mule & Miner fills) or through an ez Share or a Mule &
  Miner in proxy mode. While a session is being recorded the machine writes
  flow only, so the night shows live its flow, breathing rate, I:E, tidal
  volume and minute ventilation, and the pressure chart says "Pressure
  arrives when the session ends". When it ends, the session closes at once
  and the pressure the machine delivered (a 2-minute average) and its events
  appear.
- **A Luna night reads live while it is written.** A Luna session that grows
  while hms-cpap watches its folder (a Sleep Bridge Lite rebuilding the card)
  is shown as live, and the night page refreshes as for a ResMed. It closes
  on its own data five minutes after it stops growing.

### Fixed
- **A minute with no reading is stored empty, not as 0.** A Luna night drew
  flat lines at 0 for flow and pressure. A minute the machine did not
  measure is now empty on SQLite, MySQL and PostgreSQL, so the chart leaves
  a gap and the night's averages skip it.
- **No empty chart tiles.** A channel the machine does not record (a Luna has
  no flow limitation, snore index or mask pressure) no longer gets a tile.
- **A session saved again as it grows takes its new end.** A Luna session
  kept the end it had when first saved while its duration grew.
- **Every Luna night already stored is read again once.** After an update,
  each session on the card is read once more, not only the newest, so a
  night stored before this release gets its flow and pressure in place of
  the flat zeros, and its true end.
- **A minute saved again takes its new readings.** A growing session's last
  minute was stored as it stood when first saved, part of a minute, and kept
  that way. On PostgreSQL, a session that named one minute twice could not be
  saved at all.
- **A Bluetooth-only AirSense 11 no longer shows "Nothing is being
  imported"** (Fixes #59). With AirSense 11 over Bluetooth on and no local
  folder set, every page said no local folder was configured, while the
  nights were being imported. An empty folder with Bluetooth on is now a
  Bluetooth-only setup: no banner, nothing logged as an error. A folder that
  is set is still checked, and a folder changed in Settings is now seen by
  that check without a restart.

### Notes
- **A DreamStation 2 card is charted only when its files are plain.** A
  DreamStation 2 encrypts the files on its card, and hms-cpap does not
  decrypt them: a card read through a Sleep Bridge Lite, an ez Share or a
  Mule & Miner as the machine wrote it is reported as encrypted, and nothing
  is stored from it. Bluetooth gives a session only once it has ended, with
  its summary and events and no flow or pressure.
- The README's machine table now says a Luna G3 is live through a Sleep
  Bridge Lite, and after the night over an ez Share: both have carried real
  Luna nights into hms-cpap.
- A DreamStation card with plain files was tested on synthetic cards built
  from the format; no real card of that kind has been read yet, so the table
  says "Not tested yet" for it.
- DreamStation 2 nights read over Bluetooth are not sent to SleepHQ yet.
- Pairing a DreamStation 2 with this computer's Bluetooth has been tested
  against a simulated machine only, on all three systems; pairing with a real
  machine is not proven yet. The Mule & Miner path was checked against reads
  a real unit made from a real DreamStation 2.

## [6.1.1] - 2026-11-05

The end of a streamed night reaches Home Assistant in a minute or two instead
of an hour, the Mask sensor no longer flips off on a slow link, the session
page charts the pressure the machine delivered, and every data source has its
picture.

### Added
- **Pictures of the data sources.** Each card on the Devices page shows the
  device it is about (Mule & Miner, Sleep Bridge Lite, O2 ring, ez Share card,
  FlashAir card, AirSense 11) in place of the small icon, and the set-up
  wizard's source step and the Settings source picker show the device beside
  each choice. The pictures are on a transparent background with a soft
  violet glow, made for the dark theme.

### Fixed
- **Session end on MQTT for a streamed night** (Fixes #57).
  `session_active` and `session_status` only changed to `OFF` and `completed`
  when the whole night was announced, an hour after its files stopped
  growing, while the web page showed the session done right away. With a
  source that streams the night (Sleep Bridge Lite, Mule & Miner, AirSense 11
  over Bluetooth), they now change on the first check after the mask comes
  off and the files stop, usually within a minute or two. A night read from a
  card over WiFi or from a folder keeps the hour, which is how ResMed decides
  a night is over, so a mask back on within it is the same night.
- **AirSense 11 and AirCurve 11 over this computer's Bluetooth:
  `session_active` follows the night** (#50). The night was published only
  when its stream ended, with its start and its end at the same moment, so
  `session_active` read `OFF` all night. It now goes `ON` (`in_progress`)
  when the stream starts and `OFF` (`completed`) when it ends.
- **The Sleep Bridge's Mask sensor no longer goes off when the link stalls.**
  The "five minutes with no therapy" fallback fired when a weak WiFi link held
  back part of the night, and the mask came back on seconds later when the
  backlog arrived. The fallback now needs the bridge to be delivering data that
  has no therapy in it. A bridge gone completely silent is waited on for 15
  minutes. If the same session grows again after an off, the mask goes back on
  and the night's counts are kept.
- **Time zone in Docker.** The image now includes the time zone data, so
  `TZ` works. Without it a container ran on UTC: a night that started at 1 AM
  was stored and published as 1 AM UTC. Set `TZ` on the container (the compose
  file and the README show how). The startup log prints the zone in use and
  says so when it is UTC. The Home Assistant add-on needs nothing: it gets Home
  Assistant's own time zone.
- **The session page's pressure chart shows the pressure the machine
  delivered** (Fixes #56). 6.1.0 moved the dashboard and the trend to the
  delivered pressure; the session page still plotted the pressure measured at
  the mask, which with EPR drops on every breath out, so a minimum of 7 with
  EPR 3 sat around 5. The chart is now Therapy Pressure, with the mask's
  pressure as its own dashed line and a legend naming both. Compare Nights
  shows Therapy Pressure and Mask Pressure as two charts. A night imported
  before 5.2.8 has no delivered pressure and shows the mask's, titled Mask
  Pressure. Existing nights show the new chart on the first load after the
  update.
- **Windows: a summary request for a very long range returned no nights.**
  A request reaching back before 1970 (36500 days, for example) failed on
  Windows. The range now stops at 1970.

### Changed
- **The dashboard's "Refresh Summary" button is now "Regenerate AI
  summary"** (#50). It only writes the latest night's AI summary again, and
  its tooltip now says it does not fetch new data from the machine.

### Documentation
- **"Therapy active over MQTT"** in the README (#58): the Mask entity is the
  real-time signal for whether therapy is running, with its MQTT topics, a Home
  Assistant automation example, and how it differs from `session_active`.

## [6.1.0] - 2026-11-05

Direct Bluetooth works on macOS and Windows, not only on Linux, every device
has its own card on a new Devices page, and the dashboard shows the pressure
the machine delivered.

### Added
- **Direct Bluetooth on macOS, Windows and Linux.** The AirSense 11 and the
  O2 ring are read over this computer's own Bluetooth on macOS and on
  Windows 10 and 11, not only on Linux. The macOS and Windows downloads are
  built with it. Every connect starts from a fresh scan that finds the device
  by its advert. `hms_cpap --ble-scan [seconds]` lists what is advertising and
  never connects. On Windows, use the Bluetooth adapter maker's own driver:
  with Windows' generic driver some adapters (a Realtek combo, for one) find
  the device but never connect to it.
- **The computer stays awake while a night streams over Bluetooth**, and only
  then: it may idle-sleep again once the night ends or the link drops.
- **Windows switches its Bluetooth radio on** when it is off, and Settings
  says why when Windows refuses. macOS gives an app no way to do this, so
  Settings still tells you to switch it on there.
- **AirSense 11 settings over Bluetooth.** The machine's settings are kept on
  the first connect, and each day read over Bluetooth carries that day's
  mode, EPR and pressures, the same as a card's day.
- **Mask on and off in Home Assistant.** A "Mask" binary sensor is announced
  for every source: a Sleep Bridge, a Mule & Miner, an AirSense 11 over
  Bluetooth, and an ez Share, FlashAir or local folder (there about two
  minutes late, since the card only shows it once the file stops growing).
  The change carries when it happened and when it was seen.
- **Devices page.** Every device this hms-cpap reads or talks to on one page,
  one card each (Mule & Miner, Sleep Bridge Lite, an O2 ring, an ez Share or
  FlashAir card, an AirSense 11 over Bluetooth), with when it was last seen,
  its firmware, its own commands and the progress of an update. A command or
  update that could cost tonight's recording asks first while the machine
  records. Devices can be renamed, forgotten, or switched back to the
  CpapDash cloud.

### Changed
- **Therapy pressure shows the pressure the machine delivered, not the
  mask's** (#56). With EPR the mask pressure drops on every breath out, so a
  minimum of 7 with EPR 3 showed about 5. The dashboard's Therapy Pressure
  panel, the 30-day trend, the PDF report, the insights and the AI summary
  now use the machine's delivered pressure. The mask median stays as its own
  card. An existing install fills its history on the first start after the
  upgrade.
- **Live MQTT topics for the Sleep Bridge**: `realtime/event`'s source is now
  `sleep_bridge` (was `sleepbridge`), and `realtime/live_events` counts since
  the mask went on (was since start). The live MQTT client's id ends in
  `_live`.
- The CpapDash parser is updated to 2026.8.6.

### Fixed
- **The Mule & Miner update check finds new firmware again.** The file it
  read was no longer published, so the Devices page never saw a new version
  and only an upload from a file could update a unit. It now asks CpapDash
  for that unit's latest released firmware, using the pairing code printed on
  the unit, and checks every image before sending it.
- **Home Assistant names an AirSense 11 read over Bluetooth** by its model,
  not "ResMed ?".
- **An O2 ring read directly does one thing at a time.** A file pull from the
  web page while the live reading ran could lose the file.
- **Bluetooth on Linux outside Docker** finds the adapter: it looked on the
  wrong bus whenever a desktop or SSH session was open.
- **Phone layout.** The top menu wraps onto more rows instead of hiding
  pages off the side, and the "Nothing is being imported" banner wraps, so no
  page scrolls sideways on a phone.
- **Löwenstein event times and durations were ten times too long** (#54).
  A prisma card's event file counts in tenths of a second; it was read as
  seconds, so every event on the Events page lasted ten times its length and
  sat ten times further into the night, often past its end. Counts and the
  AHI were right. The fix is in cpapdash-parser. A night already imported
  keeps its old times, because an upload skips nights it already has: Remove
  night on the Sessions page, then upload the card again.
- **The session page's AHI for a night of several sessions counted every
  event** (#54): flow limitation, snore, RERA and large leak included. It now
  counts apneas and hypopneas, as the sessions list and the dashboard do.
- **The Upload page says what became of the zip** (#55). Since the import
  moved to the background worker it said "Imported 0 night(s)" for every zip,
  good or bad, and a refusal only reached the log. It now waits for this
  upload's own result and shows the nights found, or the reason it was
  refused.
- **A zip made by Windows PowerShell's `Compress-Archive` is read** (#55). It
  writes `\` between folders, which Linux and macOS took as part of one long
  file name, so the card's folders never appeared. A zip entry that would land
  outside the upload folder (`..`, an absolute path or a drive) is now skipped.

### Build
- The Windows build pins vcpkg to one commit and keys its package cache on
  that commit and the compiler, so a new runner image no longer forces a full
  rebuild of every dependency.

## [6.0.6] - 2026-11-05

A Sleep Bridge streams into hms-cpap on macOS and Windows, not only on Linux,
a card learned on a computer comes in one file, and Settings sends a Sleep
Bridge back to the CpapDash cloud.

### Fixed
- **The Sleep Bridge receiver is in the macOS and Windows builds.** Since
  6.0.0 only the Linux builds (Docker, the add-on, the Linux zips) carried the
  Sleep Bridge component, so the DMG, the Windows installer and the macOS and
  Windows zips refused every bridge ("not in this build"). The component is
  now built for macOS (arm64 and x86_64) and Windows x64 and linked into every
  release build. Its licence ships beside the binary on every platform.

### Added
- **A `.cpapcard` file carries a learned card into hms-cpap** (SDD-061): the
  card's layout and its nights in one upload, so a bridge on that card is
  understood from its first write. A layout that does not match its card is
  refused and the nights are still imported.
- **Settings: send a Sleep Bridge back to the CpapDash cloud.** One button
  per bridge streaming here; the bridge tests the cloud before it moves.

## [6.0.5] - 2026-11-03

A BMC / React Health Luna card is read over an ez Share, or through a Mule and
Miner in local mode, not only from a folder (SDD-060).

### Fixed
- **A Luna's card is read over an ez Share.** A Luna runs an ez Share in its
  slot, which hms-cpap did not offer: BMC was a local folder only. Each burst
  now copies the card's root files into `<archive>/bmc` and reads that copy as
  it reads a local card. A raw file that grew is appended once its last 4 KB
  still match, otherwise taken whole. A session shows once the mask comes off:
  the ez Share does not see the card change while the Luna is recording.
- **A file is judged by its size and its card stamp.** The copy's manifest
  keeps both, since an ez Share lists sizes in whole KB and misses a change
  under a KB.
- **Settings offers BMC / React Health Luna under ez Share**, and the setup
  wizard asks which machine sits behind an ez Share or a Mule and Miner instead
  of assuming ResMed.

## [6.0.4] - 2026-11-03

The log page follows the end and loads the past as you scroll, with the idea
from @rccoleman (#49).

### Changed
- **The Logs page opens at the latest line** and follows it while you are at
  the bottom; if you scroll up to read, it leaves you where you are (#49,
  thanks @rccoleman). Auto-refresh stays off until you turn it on.
- **A refresh asks only for what is new.** `GET /api/logs` takes a byte cursor:
  `after` (with `file_id`) answers the lines written since an earlier answer's
  `end`, and `before` answers the page that ends at an earlier answer's
  `start`. Every answer now carries `start`, `end`, `file_id` and `at_start`.
  Neither form reads the log from its beginning, so a 10,000-line view no
  longer refetches 10,000 lines every five seconds. A rotated log is noticed
  (`rotated`) and the page starts over at its end. A line still being written
  is held back until it is complete. A call with `lines` alone answers as
  before.
- **Scrolling to the top loads the lines before**, keeping your place. The
  line count you pick is the size of the first load and of each older page.
  The page holds up to 20,000 lines and lets the far end go past that.

## [6.0.3] - 2026-11-01

Three more steps toward an AirSense 11 night read over Bluetooth that OSCAR
reads like the card's, all from @rccoleman.

### Fixed
- **The Bluetooth STR.edf carries the machine's settings** (#47). The machine
  is asked for its settings with the Summary and they are kept as
  `SETTINGS/CurrentSettings.json` (a newer copy replaces an older one, never
  the other way round). Each day with usage from the day they were applied
  gets `Mode` and the `S.*` fields, where they were `-1`, so OSCAR knows the
  night's pressure mode and shows its pressure charts. Settings with no usable
  applied date are skipped rather than dated 1970.
- **The rebuilt night's files carry the card's checksums, model ids and header
  text** (#46). BRP, PLD and the oximetry file end each record with a `Crc16`,
  every file carries the card's header checksums, the recording field names
  the model (`MID`/`VID`), the oximetry file is `_SA2.edf` with `Pulse.1s` and
  `SpO2.1s` as the card's, and `Identification.crc` sits beside
  `Identification.json`.
- **An O2 Ring file pulled over Bluetooth is kept raw** (#48) in the archive's
  `DATALOG`, beside the readings stored from it, so the original file is there
  to import again.

## [6.0.2] - 2026-11-01

### Fixed
- **An AirSense 11 night rebuilt from Bluetooth is scaled as the card's files
  are** (#45, thanks @rccoleman). The BRP, PLD and SAD files spread every
  channel over the whole int16 range, so a reader that takes `raw * gain` with
  no offset read each value half a range low: a respiratory rate of 16 bpm came
  out as -14 and OSCAR dropped it as out of range. Each channel now has the
  card's own range with physical zero at digital zero. Flow is written in L/s
  as on the card; it was in L/min, which the reader multiplies by 60, so a
  Bluetooth night's flow was stored 60 times too large. Nights already imported
  keep the old flow until they are imported again.

## [6.0.1] - 2026-10-31

### Fixed
- **A chunk lost from a ranged ez Share read no longer lands in the file.** A
  reply can finish normally with a chunk missing from the middle, and the next
  read used to resume past the hole, leaving the wrong data behind it. A reply
  shorter than its `Content-Range` is now put back and asked for again. A
  transfer cut by the link is not, and keeps what landed. A range that starts
  anywhere but where it was asked is put back too, and a reply longer than its
  `Content-Range` (a file still being written) keeps the span it declared.
- **A checkpoint that didn't land is asked for again.** It used to get the
  listing's size in `checkpoint_files` when another file of the night landed,
  which read as unchanged from then on, so the night closed with it short.
- **One 200 to a range no longer turns ranges off on an ez Share.** It put the
  rest of the night on whole-file reads until the process restarted. It now
  takes three in a row with no 206 between, and falling back keeps the local
  copy until the full file lands.
- **Two AirSense 11 summaries saved within the same clock tick are read in
  date order.** They share a write time, so a day both carry could come from
  the older one, depending on how the folder listed them. The file name, which
  holds the summary's date, now breaks the tie.

## [6.0.0] - 2026-10-31

The Sleep Bridge component ships in the published builds, and the devices that
stream a night here now take their firmware from here too.

### Added
- **The Sleep Bridge component is in the published builds.**
  `cmake/sleepbridge-pins.cmake` pins Sleep Bridge component 0.3.0, as a
  versioned asset on this repository's releases, for Linux amd64, Linux
  arm64 and the 32-bit Raspberry Pi. The published Docker image (and so the
  Home Assistant add-on) and the Raspberry Pi zip are built with
  `BUILD_WITH_SLEEPBRIDGE=ON`, so they accept a Sleep Bridge instead of
  refusing every bridge with "not in this build". A build from source stays
  without it unless asked (`-DBUILD_WITH_SLEEPBRIDGE=ON`, or
  `--build-arg SLEEPBRIDGE=ON` for a Docker build of your own).
- **The Sleep Bridge's night is live.** While a bridge streams, hms-cpap
  reads the rebuilt card as it grows and pushes what is happening to its
  MQTT broker beside the burst cycle's own `cpap/<device_id>/realtime/*`
  topics: `realtime/mask` (ON when a session's therapy files grow, OFF when
  the machine writes its STR after therapy or nothing was written for five
  minutes; retained), `realtime/event` (one message per new apnea, hypopnea
  or other event as the machine scores it) and `realtime/live_events` (the
  counts per type; retained). Every rebuild that writes card files wakes the
  sync, so the night is read seconds after the bridge streamed it instead of
  at the next interval. When MQTT is configured but not connected, each
  dropped live message is logged. The night's record still comes from the
  sync parsing the files; this is the live view. "The live night" in
  `docs/SLEEP_BRIDGE_LOCAL_STREAM.md`.
- **A Mule & Miner's firmware updates from here.** A unit streaming to this
  host never hears from the cloud, so Settings, "Mule & Miner", lists each
  unit with the mule and miner versions it runs, says when the published
  manifest has a newer one, and offers an Update button (the mule first, then
  the miner) and a file input for an image you have. The image goes to the
  unit over the local network and the job is followed through the unit's
  restart. Only in the unit's downtime: while a night is open on it
  (streaming, or streamed and not yet landed here) the request is refused,
  and the job checks again before each image goes. Nothing is queued.
  `GET /api/mule/{serial}/firmware`, `POST /api/mule/{serial}/update`,
  `GET /api/mule/{serial}/update`; "Updating the unit's firmware" in
  `docs/MULE_LOCAL_STREAM.md`.
- **A Sleep Bridge's firmware updates from here.**
  `POST /api/sleepbridge/{bridge}/update` takes an image you have (raw body
  or a multipart file), checks that it is a Sleep Bridge image, and sends it
  to the bridge over its own stream connection. The bridge writes it as it
  comes, answers, and restarts into it only on success; its next hello
  carries the version it runs. Refused while a night is open on the bridge
  (a write landed in the last 15 minutes), while the bridge is offline, or
  while an update already runs. Nothing is queued. `GET /api/sleepbridge`
  gains `fw_version`, `night_open` and `update` per bridge, and
  `GET /api/sleepbridge/{bridge}/update` follows the job. Settings gains a
  "Sleep Bridge" section with a card per bridge: its firmware, a file input
  and the update as it runs. "Updating the bridge" in
  `docs/SLEEP_BRIDGE_LOCAL_STREAM.md`.
- **A Mule & Miner's two Bluetooth switches, from Settings.** The `config`
  command over the local stream now takes `as11_enabled` (the machine's own
  Bluetooth mode) and `o2_enabled` (the O2 ring) beside `hms_url` and
  `hms_port`, one switch at a time. Settings shows both switches as the
  unit's last state reports them, posts the command on a click, and says
  queued, sent or refused (with the unit's reason) beside the switch until
  the next state agrees with what was asked.
- **The Raspberry Pi build carries Bluetooth.** The Pi zip can pair an
  AirSense 11 or an O2Ring directly, as the Docker image and the add-on
  already could.

### Changed
- **Sleep Bridge: the card's geometry is kept in `batches/geometry.json`.**
  The layout that decides where every streamed sector belongs (sectors per
  cluster, where the data and the FATs begin, the root cluster), the card it
  describes, where it came from and what confirmed it, as a small readable
  file written durably when the layout is first trusted and whenever it
  changes, read at start before any batch is fed. A restart neither forgets
  the layout nor holds the session until the bank proves it again; a later
  boot sector that says otherwise wins and rewrites it. It replaces the
  opaque `rebuild.state`, which is read once and removed. The status shows
  it under each bridge's `rebuild.geometry`. A card statement that carries
  the bridge's layout (a stream that began after the bridge read the boot
  sector) is now handed to the rebuild as a hypothesis, tested on the writes,
  instead of being dropped. The pinned component carries what this needs.
- **Bluetooth: the adapter is switched on, rf-kill is named, and every link
  call has a timeout.** Before any scan or connect, for the AirSense 11 and
  the O2 ring alike, hms-cpap reads the adapter's state and switches it on
  when it is off. When the adapter is soft-blocked by rf-kill it lifts the
  block where it can; where it cannot, one log line names rf-kill and the
  command that lifts it, and Settings says "Bluetooth is switched off on
  this computer (rf-kill)" instead of telling you the machine is out of
  range. Every call on the link (connect, disconnect, a write, a
  subscription, discovery) carries a timeout: a write the machine never
  acknowledged used to hold the first summary pull after a pairing for
  minutes with nothing in the log; it now fails the pull with a clear note.
  After a pairing ends the device record is forgotten, so the next scan
  finds the machine under its own name, never a cached one under a generic
  name.
- **Settings: the AirSense 11 section no longer asks for a Bluetooth
  address** (discovery is automatic), and the pairing's Confirm and Cancel
  buttons sit in a spaced row, Confirm primary and Cancel secondary.

### Fixed
- **A local folder night growing by less than a KB is a change.** A Local
  folder source now lists each file's exact size, and the collector compares
  exact bytes where the source gives them. Before, a night file that grew by
  a few hundred bytes between two syncs read as unchanged, and a night still
  being written (a Sleep Bridge's rebuilt card, for one) could be closed
  early. A source change costs one re-read of the open night.
- **A Bluetooth night is a session.** A night hms-cpap streamed from an
  AirSense 11 (its own Bluetooth, or a Mule & Miner sending to it) was written
  under `<data dir>/as11/<serial>/DATALOG/` and nothing read it: the burst
  cycle walks only the configured source, so the night had no session row and
  the dashboard showed only a card's copy, when there was one. The night now
  goes through the same grouping and parser as a card folder when it ends
  (and at start-up for nights on disk the database does not hold), under the
  install's `device_id`, with its files recorded as `as11/<serial>/...`, its
  metrics, and the night's summary and MQTT publish. A card source reading
  the same machine wins the stretches it carries: a card session overlapping
  a Bluetooth one in time replaces it; elsewhere the Bluetooth session stays.

## [5.8.0] - 2026-10-31

Three new ways for a night to reach hms-cpap, none of them a WiFi SD card.

### Added
- **Sleep Bridge receiver.** A Sleep Bridge on the local network streams its
  card's sector writes to `ws://<host>:8894/sleepbridge/v1/device`
  (`sleep_bridge` in `config.json`, on by default, port 8894), and hms-cpap
  rebuilds the card's files under `<data dir>/sleepbridge/<bridge>/` in the
  machine's own layout, to be read as a Local folder. `GET /api/sleepbridge`
  lists every bridge with its folder, machine and card format;
  `POST /api/sleepbridge/command` sends `stream`, `reboot`, `logs`,
  `restate` or `config_reset`. The part that rebuilds files from the stream
  is a prebuilt component under its own licence, linked only with
  `-DBUILD_WITH_SLEEPBRIDGE=ON`; a build without it still listens and refuses
  every bridge, so a bridge's setup test fails rather than pointing at a
  receiver that cannot use its stream. Protocol in
  `docs/SLEEP_BRIDGE_LOCAL_STREAM.md`.
- **Mule & Miner local stream.** A Mule & Miner in AirSense 11 Bluetooth mode
  sends the machine's night to `ws://<host>:8894/mule/v1/device` instead of
  the cloud. The night is written live as a card under
  `<data dir>/as11/<machine serial>/`: BRP, PLD and SAD grow block by block,
  each a valid EDF at every moment, and the machine's own scored events go
  into EVE and CSL as they arrive. Every block and event wakes the sync at
  once; with MQTT on, each event and each therapy start and end is published
  live (`cpap/<device_id>/live/...`, discovered by Home Assistant). After the
  night the unit is asked for the machine's identification, summary and
  settings history. `GET /api/mule` lists the units, `POST /api/mule/command`
  sends `config` (`hms_url`, `hms_port`), `reboot`, `logs`, `restate`,
  `reset`, `as11_pair` or `as11_download`. Protocol in
  `docs/MULE_LOCAL_STREAM.md`.
- **AirSense 11 over the computer's own Bluetooth** (`airsense11_ble` in
  `config.json`; Linux with BlueZ, a build with `-DBUILD_WITH_BLE=ON`). Pair
  from Settings with the code on the machine's screen; the pairing is kept in
  `<data dir>/as11.json`. hms-cpap reads the machine's daily summary and its
  live night, into the same card folder as above. The O2Ring-S in direct
  Bluetooth mode shares the Bluetooth layer.
- **STR.edf and Identification.json for a Bluetooth night.** The machine's
  Summary days are laid into the STR layout of its model, with the recording
  field written for the machine, so the folder is a card root OSCAR and the
  parser open as one. The layouts of eight AirSense 11 and AirCurve 11
  models are built into the binary (`str-layouts/`, STR headers cut from a
  card of each model with the patient and recording fields blanked); a file
  of the same name under `<data dir>/str-layouts/` wins, which is how a new
  model gets one before the next release. The settings fields stay -1: the
  machine's settings history is kept but not read yet.
- **The Docker image is built with direct Bluetooth** (`BUILD_WITH_BLE=ON`);
  give the container the host's D-Bus (`-v /run/dbus:/run/dbus:ro`). Without
  it the feature reports no adapter and everything else runs.

### Changed
- **An existing STR.edf is appended to, never rewritten.** A folder that
  already holds an STR.edf, from a card copy or from earlier nights, keeps
  every record byte for byte: a new day is appended (an unreported day in
  between gets a day-off record, so the record index stays the date), the
  file's last day is revised in place on its own record when the Summary
  carries it, a day before the last is left as it is, and the record count is
  written after the records, so a reader never sees a count the file does not
  back. Nothing is appended into a file that names another machine or whose
  signals differ from the model's layout; that is said and the file is left
  alone.
- **The stream port is its own field** on a Sleep Bridge and a Mule & Miner,
  8894 unless changed. The `stream` command takes `port`, the mule `config`
  command takes `hms_port` (alone or with `hms_url`), and the start-up
  message for a port other than 8894 names the port the devices must be set
  to instead of saying no bridge will reach it.
- The image's Drogon (1.9.0, built from source) reads a fragmented WebSocket
  message to its end; the stock library stopped at the first fragment, so a
  bridge's hello was never answered.
- The web UI's page fallback answers on the web port only.
- The Pi package lists follow the Dockerfile.
- The parser pin moves to 8.9.2.

## [5.7.1] - 2026-10-30

### Fixed
- **Direct Bluetooth mode reads a newer O2Ring-S.** Newer O2Ring-S firmware
  (1.13.x) answers the handshake with a session key and encrypts everything
  after it, and hms-cpap read that ciphertext as SpO2, heart rate and file
  names. It now takes the key and decrypts the session; an older ring that
  never sends one stays in plaintext as before. The handshake runs once per
  connection, in the order the ring's own app uses.
- **The O2Ring-S's live reading is read from the right bytes.** Heart rate is
  two bytes, not one, and the byte read as motion is the perfusion index;
  motion is read from its own byte. Only a finger on the sensor counts as a
  reading, not a probe-off or a fault.
- The ring's Bluetooth connect honours its own timeout instead of a fixed one.

### Changed
- **The O2Ring-S is no longer experimental** in direct Bluetooth mode.
- **The BMC / React Health Luna is no longer labelled beta**, in Setup,
  Settings, the upload page, the desktop app and the docs.

## [5.7.0] - 2026-10-30

### Changed
- **A FlashAir night file is complete only at its exact size.** A FlashAir
  lists every file to the byte, where an ez Share lists whole KB. Held to the
  KB, a copy up to two KB short of a night's last write counted as complete
  and was never finished. Now, for a FlashAir, a night file is resumed until
  it is exactly the size the card lists, a copy longer than the card's file
  is fetched again from the start, and a whole file that arrives short is not
  kept. An ez Share and a local folder are unchanged.

## [5.6.4] - 2026-10-30

### Added
- **A Toshiba FlashAir WiFi SD card as a source.** The card sits in the
  CPAP's SD slot and joins your home WiFi itself (`APPMODE=5` in its
  `SD_WLAN/CONFIG`), so no bridge is needed. Pick "Toshiba FlashAir" in the
  setup wizard, in Settings or in the desktop installer; it is found as
  `http://flashair.local`, or give its address (`flashair_url`,
  `FLASHAIR_BASE_URL`, `CPAP_SOURCE=flashair`). Nights are listed and read
  as they are recorded, with ranged downloads. ResMed cards. Tested on a
  FlashAir W-02 in an AirSense 10, reading a session while it recorded.

## [5.6.3] - 2026-10-29

### Fixed
- **A ring file copied into a local folder is imported on the next burst**
  (#41, thanks @rccoleman). Since 5.6.0 the scan for an O2Ring's `.vld`
  files in a local card root ran at the SETTINGS pace, every 15 minutes
  during a night and every hour otherwise, so a file copied in by hand could
  wait up to an hour or a restart. It now runs every burst: it is a
  directory read, and it skips files already stored. ez Share cards are
  unchanged.

## [5.6.2] - 2026-10-24

### Fixed
- **A night copied into a local folder is imported again without a
  restart** (#39, thanks @rccoleman for the diagnosis and the fix in #40).
  Since 5.6.0 a local card root read its list of night folders only at
  start and once a day at the machine's noon, the same plan that spares an
  ez Share card its slow listings. A night copied in by hand after tonight's
  folder rolled over was not looked at until the next noon or a restart. A
  local folder now notices on the next burst when its night folders change,
  which is a plain directory read. ez Share cards are unchanged.

## [5.6.1] - 2026-10-17

The desktop app is now called HmsCpap Installer, so it is not confused with
other CpapDash software.

### Changed
- **New names.** Windows: `HmsCpapInstaller-Setup.exe` installs
  `HmsCpapInstaller.exe`, with a Start menu folder "HmsCpap Installer".
  macOS: `HmsCpap.dmg` holds `HmsCpap.app`. The tray, settings window and
  setup screens say HmsCpap.
- **Upgrading keeps working.** An install of 5.6.0 or earlier updates itself
  to 5.6.1 without any step from you:
  - on Windows the upgrade leaves a copy under the old name for the old
    updater to start, and the new tray deletes it on its first run; start at
    login is moved to the new program, and the old Start menu folder and
    desktop shortcut are removed;
  - on macOS the disk image also carries the old app name for the old
    updater, and the app keeps the folder it was installed in, so a Login
    Items entry stays valid.

### Fixed
- Uninstalling on Windows now also removes a start-at-login entry that was
  turned on from the tray rather than in the installer.

## [5.6.0] - 2026-10-17

A card is listed for a reason, not on every burst, and it survives an ez Share
that drops out.

### Changed
- **Listings on a reason.** Every burst used to list the DATALOG index twice,
  every date folder from the second-newest stored night on, and after a burst
  that downloaded, the card root and every directory as well: about 275
  listings an hour on an idle card and 550 to 700 during a night. Now:
  - the DATALOG index once per start (until one succeeds), once a day at the
    machine's noon, and on a reason (a card back after failures, a folder
    gone, Sync now);
  - tonight's folder by name every burst; a growing folder every burst;
    after growth stops, checkpoints at 5, 35 and 65 minutes; an 8 hour
    ceiling for recent folders; settled folders are left alone;
  - the machine's clock (drift and zone) is learned from fresh listings and
    stored, with the host's zone until it is known;
  - SETTINGS at start, at the therapy start, at the checkpoints, on a reason,
    every 15 minutes during a night and hourly when idle; the whole card's
    residue with the daily index;
  - a local folder follows the same plan: STR.edf and the ring's .vld scan
    move off every burst.
- **Folder listings are stored** (`cpap_folder_listing`), with a done mark
  per file and per folder. A folder that is complete is never listed again
  and a done file never fetched again, so a restart over a card with 300
  nights lists a handful of folders instead of 300, and a walk back that
  drops part way resumes where it stopped.
- **SETTINGS works like a night folder.** A file there (or in the card root,
  or any directory but DATALOG) is fetched when its size or its card stamp
  changed. Size alone never saw DLL.log, Journal.dat or a .crc change: each
  is rewritten in place at the same size, so the archive kept its first copy.
- **A .crc waits for the next burst** when the file it belongs to was
  fetched on this one: from the same listing, without listing again. A
  night's .crc is taken on a burst where its EDF stood still.
- **The night's working copies survive a restart.** They are written to
  `CPAP_TEMP_DIR`, else `<data dir>/work`, instead of the system temp
  directory, which a service manager may hand out empty on every start; a
  night complete in the archive gives its working folder back.

### Added
- **The card's health in Home Assistant:** Card reachable, Card last
  answered and Card health (OK / Not answering / for 1 h / for 12 h),
  published on a change and every 15 minutes, retained.

### Fixed
- **An ez Share that drops out.** A listing answered with an HTTP error is
  retried three times, then counted against that folder only, instead of
  reading as an empty folder or stopping the burst; a folder that had files
  never lists empty; three failures in a row park a folder or a file for an
  hour; whole-file downloads stall out at 1 KB/s for 30 s like ranged ones.
- **A whole file cut short is not kept.** It lands beside the copy held and
  replaces it only when it holds what the listing shows, and the archive
  never takes a shorter copy of a night's EDF. A transfer cut short used to
  replace the copy held and then the archive's.
- **Card paths with spaces.** A directory like `System Volume Information `
  (spaces, one trailing) failed as a malformed URL on every walk; card paths
  are now percent-encoded.
- **SETTINGS is listed once after a fault**, not twice.
- An old night the walk back imports is not listed again; names that are
  not valid text (a damaged card's 0xFF entries) are dropped from every
  listing; an idle burst is no longer reported as an error.

## [5.5.4] - 2026-10-07

STR.edf reaches the archive a minute after mask-off, not an hour.

### Fixed
- **The STR is read on the burst a session closes.** On an ez Share (or any
  card read over a transport), STR.edf was fetched only once the night had
  been quiet for an hour, so the archive's `STR.edf`, the dashboard's STR
  figures and the STR state on MQTT trailed mask-off by an hour. The machine
  writes STR.edf at mask-off, so the burst that sees a session close now reads
  it, once however many sessions closed. An OSCAR import from the archive no
  longer has to wait the hour for the night's settings. The hour of quiet
  still decides when the night is announced (outcome, SleepHQ export, range
  summaries) and reads the STR again first. A local folder is unchanged: it
  already reads its STR every burst.

## [5.5.3] - 2026-10-06

An AirSense 11 whose card cannot be read is read over its own Bluetooth.

### Added
- **AirSense 11 over Bluetooth, through the bridge** (`airsense11` in
  `config.json`, off by default). Some AirSense 11 machines cannot power a
  WiFi SD card in their slot, so there is nothing to collect from the card.
  The bridge pairs with the machine over the machine's own Bluetooth (once,
  with the code on its screen, on the bridge's page) and answers the
  machine's daily summary at `GET /airsense11/summary?from=YYYY-MM-DD`: one
  record per therapy day, the figures the machine writes to `STR.edf`.
  hms-cpap pulls it every `pull_hours` (default 6) and stores the days with
  usage exactly as STR days (`saveSTRDailyRecords`, minus removed nights), so
  the dashboard, the trends and the reports show them. The first pull asks
  for everything the machine keeps; each later one from two days before the
  newest day it has. No waveforms and no event list come this way. Needs
  cpapdash-parser 8.7.0 (`AirSense11SummaryParser`).

## [5.5.2] - 2026-10-05

Direct Bluetooth mode tells the two rings apart again.

### Fixed
- **Direct Bluetooth mode took an original O2Ring for an O2Ring-S** (since
  5.5.1). The O2Ring-S was also recognised by its manufacturer ID, which the
  original O2Ring advertises too, so an original ring went down the O2Ring-S
  path and was never read. The O2Ring-S is now recognised by its name or its
  service only.

## [5.5.1] - 2026-10-05

Direct Bluetooth mode finds the O2Ring-S (experimental).

### Added
- **Direct Bluetooth mode talks to the O2Ring-S, EXPERIMENTAL.** With
  `WITH_BLE`, hms-cpap reaches the ring itself over BlueZ instead of through a
  bridge. Until now it only knew the original O2Ring family's protocol and
  never found an O2Ring-S. It now recognises the O2Ring-S by its `S8-AW` /
  `T8520_` name, its manufacturer ID or its service, and speaks its own
  protocol: live SpO2 and heart rate, the file list (as `<YYYYMMDDhhmmss>.o2s`)
  and downloads, resuming a download after a reconnect when the ring caps one
  connection's transfer. The ring's clock is left as its app set it. Not yet
  confirmed against a real O2Ring-S; the label comes off once it has been.

## [5.5.0] - 2026-10-05

The O2Ring-S's recordings are read (experimental).

### Added
- **O2Ring-S (model T8520) recordings, EXPERIMENTAL.** Built from the ring's
  published protocol and synthetic recordings, not yet confirmed against a
  real O2Ring-S night; the label comes off once one has been. The O2Ring-S
  does not write `.vld` files: its recordings are one sample a second with the
  start time in the file name. hms-cpap now reads them wherever it reads a ring file: pulled
  from a bridge's `/o2ring/files`, found in a folder beside the card (named
  `.o2s`, or the ring's own bare `YYYYMMDDhhmmss` name, recognised by its
  header), and uploaded by hand. A recording the ring is still writing is
  left until it is finished, then read. Needs cpapdash-parser 8.6.0.

## [5.4.15] - 2026-10-04

The Raspberry Pi zip is built the way 32-bit Raspberry Pi OS is.

### Fixed
- **On a Raspberry Pi, hms-cpap could crash parsing a night, and aborted on
  every stop.** 32-bit Raspberry Pi OS is built for ARMv6, and its C++ library
  counts shared pointers with a lock; the zip was built with Debian's ARMv7
  headers, which count them atomically. Where a shared pointer crossed between
  hms-cpap and the system's libraries it was counted two ways, and memory was
  freed twice: "corrupted double-linked list" in the log while a night was
  being read, and an abort (exit 6/ABRT) each time the service stopped. Every
  Pi zip since the first had it.

### Changed
- The Pi zip is now cross-compiled against Raspberry Pi OS's own libraries and
  C++ headers, and the release refuses to ship one built against any other
  headers. Before it ships, the binary runs its preflight and reads a night
  under emulation with memory checking on. The zip's contents and install
  steps are unchanged; an install through Settings > Update or `install.sh`
  replaces the binary as before.
- `cmake/arm-toolchain.cmake` (cross-builds for a Pi) uses the sysroot's C++
  headers too, and takes the sysroot from `RASPBIAN_SYSROOT`.

## [5.4.14] - 2026-10-04

The shared library moves to hms-shared v1.6.18.

### Fixed
- **The MQTT client could hang for good on a subscribe.** It held its own lock
  across a subscribe while the incoming-message thread held the client
  library's lock to deliver into that same lock, so a subscribe made while
  retained messages were still arriving froze both: no more publishes, no more
  commands, until a restart. Home Assistant's retained `online` status is
  exactly such a message. Fixed in hms-shared v1.6.18.

### Changed
- The hms-shared pin moves from v1.6.10 to v1.6.18. Also in that range: the
  database pool reconnects missing connections on its own, and the Ollama
  agent sends tool-call arguments in the form Ollama expects on every round.

## [5.4.13] - 2026-10-04

Every install its own device id (#33).

### Changed
- **A new install generates its own device id**, `cpapdash_` and eight hex
  characters, instead of a fixed default. Two installs on one broker kept the
  same default and published under the same topics, fighting over one Home
  Assistant device.
- **An install on an old fixed default is moved to a generated id, once.** If
  your id is `cpap_resmed_23243570851` (the default until 5.4.11) or `cpapdash`
  (5.4.12), the first start of this version moves every night to a new
  `cpapdash_...` id in one transaction and removes the old Home Assistant
  device. **Home Assistant then shows a new device with new entities:
  dashboards, automations and history graphs built on the old ones must be
  pointed at the new ones, and their history does not carry over.** To keep
  your id, add `"device_id_pinned": true` to `config.json` before upgrading.
  The Home Assistant add-on pins any id typed into its `device_id` option, and
  leaves `cpapdash_addon` as it is.

## [5.4.12] - 2026-10-04

Home Assistant shows the machine you own (#33).

### Fixed
- **Every machine said it was an AirSense 10.** The Home Assistant device card
  carried a fixed model, firmware and manufacturer whatever wrote the card. They
  now come from the card: a ResMed's `Identification.json` (11 series) or
  `Identification.tgt`, and for a Prisma, an S.Box or a Luna what its parser
  read. So an AirCurve 11 VAuto shows as "AirCurve 11 VAuto", with its serial
  and software version. A field the card does not give is shown blank, never
  filled in, which also clears the "AirSense 10" an older release put on an
  existing device. A ResMed is corrected at startup; a Prisma, S.Box or Luna
  with its next session. Existing entity ids do not change.
- **A new install's default device id was a real machine's serial**, and its
  default name "ResMed AirSense 10". A new install now defaults to `cpapdash`
  and "CPAP". An existing install keeps its id and name, including one whose
  `config.json` never set them.

### Changed
- The cpapdash-parser pin moves to v8.5.4, which carries each machine's
  product name and firmware on the parsed session.

## [5.4.11] - 2026-10-03

BMC / React Health Luna cards (beta).

### Added
- **A BMC / React Health Luna card**, from a local folder (format "BMC / React
  Health Luna (beta)" in Setup and Settings) or by uploading a zip of the card.
  Every session on the card not yet stored is imported; the newest is read
  again while the machine is still writing it. Sessions, the machine's own
  obstructive and clear-airway apneas, the AHI, leak, respiratory rate and I:E
  per minute. On a bi-level Luna, IPAP, EPAP and pressure support are
  published as on an AirCurve, and `avg_pressure` is not. Not over an ez Share.
  Beta: it is built on one card, and flow, tidal volume and several of the
  machine's record types are not read yet.
- The cpapdash-parser pin moves to v8.5.3, which brings the BMC parser and only
  that.

## [5.4.10] - 2026-10-03

A re-parse now reaches Home Assistant (#33).

### Fixed
- **A re-parse changed the database and Home Assistant never heard of it.**
  A backfill (`POST /api/backfill`, the re-parse in Settings, or an uploaded
  card) re-read the nights and stored the new numbers, but published nothing,
  so every sensor kept its old value until the next new night. When a
  re-parse saves sessions, the newest night and the STR's daily sensors are
  now published again within one burst cycle. It does not regenerate the AI
  summary.
- **An AirCurve upgraded from before 5.2.8 showed IPAP, EPAP and pressure
  support as unknown.** The sensors were announced, but the nights stored
  before 5.2.8 hold no IPAP channel, and nothing re-reads a stored night on
  upgrade. **If your bi-level machine has been on hms-cpap since before
  5.2.8, run a re-parse once** (Settings, or `POST /api/backfill`): the three
  sensors fill as soon as it finishes.

### Changed
- **No `avg_pressure` on a bi-level.** On an AirCurve that sensor is the mean
  of a pressure waveform swinging between EPAP and IPAP (6.4 cmH2O on a
  5.3/9.3 night), a pressure the patient never receives. Use `hist_ipap` and
  `hist_epap` instead. The entity is removed when the machine is seen to be a
  bi-level and comes back if the machine changes. Every other machine still
  publishes it.

## [5.4.9] - 2026-10-01

A failed download no longer damages the archive (since 5.4.4).

### Fixed
- **An error reply was saved into the file being downloaded.** Since 5.4.4 a
  transfer that stops part way keeps what landed and the next burst resumes
  from it. But when an hms-mm bridge could not fetch a file from its card, it
  answered 502 with a short error text, and that text was appended to the
  partial file and kept as if it were data. Every failed burst grew every
  file by the error text, and the next burst resumed past it: a night that
  began during the failure held nothing but error text, and a finished small
  file grew far past its real end, so later bursts asked the card for ranges
  past the end of the file, which an ezShare card does not survive well. An
  error reply now leaves the file exactly as it was.
- **Copies damaged that way repair themselves.** Before resuming a BRP, PLD
  or SAD file, a copy longer than the card lists the file, or one that does
  not open with an EDF header, is discarded and fetched again from the start.
  A night already stored from such a copy (it shows next to no usage while
  its STR row shows the real hours) counts as not archived, so it is fetched
  and parsed again on the next burst, with nothing to delete by hand.
- **The log says why a download failed.** `HTTP 502 for <file>` is now
  followed by the reply's own text, which on an hms-mm bridge is the reason
  its miner gave (from miner 1.0.3, the card's HTTP status or the network
  error).
- **MySQL: the weekly and monthly summaries found no nights since 5.4.8.**
  The query that reads a range of nights grouped by one expression and
  selected another, which MySQL 8's default `ONLY_FULL_GROUP_BY` refuses, and
  the refusal was not checked, so it came back as "no nights". It now groups
  by the selected night, and both night queries log MySQL's own error if they
  ever fail.

## [5.4.8] - 2026-09-30

An event belongs to the stretch of the night it happened in (SDD-047).

### Fixed
- **A night's events could sit on the wrong session.** A ResMed machine does
  not write an EVE/CSL pair per mask-on. It opens a new pair at the first
  mask-on after the SD card is opened or put back, and every later mask-on
  appends to that same pair, however long the break. So on a day with an
  afternoon nap and a night, the one EVE can be named at the nap and hold
  every event of the night. Sessions were matched to EVE files by the file's
  name, which could give a short nap the night's apneas (a high AHI) and the
  night itself none (AHI 0). Each event now goes to the session whose time
  holds it; one in a gap between sessions stays with the session before it.
  The night's totals were already right, because they add the sessions up.
  The session list, per-session charts and anything built on a single
  session were not.
- **One AHI for a night.** The daily summary and the sessions list each took a
  duration-weighted mean of the sessions' own indexes, and the nightly figures
  published over MQTT added up the typed events but left out the machine's
  unclassified apneas. All three are now one computation: the night's apneas
  and hypopneas, unclassified included, over the night's hours, on SQLite,
  PostgreSQL and MySQL. The unclassified count is
  now stored per session; sessions stored before this upgrade are counted
  from their saved events at the first start. `uai` is now the unclassified
  apnea index, as on the machine's own summary.
- **The per-night SpO2 chart shows the whole night.** A night recorded in two
  parts charted only the longer one. It is now every recording of the night,
  the average weighted by duration and the low the lowest.
- **A session no longer counts as finished because its EVE file appeared.**
  The EVE is created near the start of the night, so the sleep-stage final
  pass waits for the night to be over: an hour with nothing new on the card.

### Removed
- **The Fysetc source.** The raw SD-sector transport (its TCP listener, the
  sector collector and its settings in the web page and the desktop app) is
  gone. The ez Share (through a Mule and Miner or an hms-mm bridge) and a local
  folder remain the ways to read a card.

### Upgrading
- **If your source was Fysetc,** the service still starts: it logs that the
  source was removed and uses ez Share, the default, until you choose a source
  in Settings. A `fysetc` block in `config.json` is ignored and dropped on the
  next save, and `CPAP_SOURCE=fysetc` or `CPAP_TRANSPORT=fysetc` in the
  environment reads the same way.
- Nights already stored keep their old per-session events until they are
  parsed again. To fix past nights, re-parse them from the card or archive:
  `hms_cpap --reparse <card_root> <start_date> [end_date]`, or, on a local
  source, `POST /api/backfill` with `{"start_date": "YYYY-MM-DD",
  "end_date": "YYYY-MM-DD"}`. Nothing is re-parsed automatically on upgrade.

### Tests
- The tests that need an MQTT broker use only one named by `HMS_TEST_MQTT`
  and skip without it, so a run can no longer write retained Home Assistant
  topics to a real home broker. `scripts/coverage.sh` starts a throwaway one.

## [5.4.1] - 2026-09-19

### Fixed
- **The Download button on a PDF report failed for Home Assistant add-on
  users** (hms-homelab/hms-cpap#35). The report itself was fine; the link
  pointed at Home Assistant's own root rather than at CpapDash, so it answered
  404. It now points where the app is actually served from, and works the same
  as before for every other install.
- **A report's two timestamps disagreed by your time zone.** The time a report
  was requested was written in local time and the time it finished in UTC, so
  the same instant appeared twice, hours apart. Both are now the machine's own
  clock, on every database.

## [5.4.0] - 2026-09-18

The app updates itself (SDD-041). It checks GitHub for a newer release once a
day, says so in one line on the dashboard, and installs it in one click. If the
new version does not come up, the old one is put back.

**This is the last version you install by hand.** Versions up to 5.3.0 have no
updater, so install this one the usual way; every release after it shows up in
the dashboard.

### Added
- **Update now, on the dashboard.** When a newer stable release exists, the
  dashboard says which one and offers to install it. Settings, Updates shows the
  version you run, the release notes, Check now, and the outcome of the last
  update.
- **Every download is checked before anything changes.** Each release now
  publishes a manifest with the size and SHA-256 of every file, and the file
  must match it. On macOS the new app must also carry CpapDash's own
  signature. On Windows the check is the checksum; the installer is not
  code-signed yet.
- **A failed update puts the old version back.** The whole install is replaced
  (the app on macOS, the installer on Windows), the new version must start and
  answer as itself within two minutes, and otherwise the previous one is
  restored and Settings says at which step it stopped.
- **Your database is copied before an update.** A SQLite database is backed up
  first. For PostgreSQL and MySQL, Settings says that rolling back any change to
  the data is yours.
- **Install updates automatically**, off by default. When on, an update waits
  until no night is being collected.
- **On a Raspberry Pi**, `install.sh` adds a small root service that applies an
  update from Settings. It downloads and checks the release itself rather than
  trusting a file from your home folder.
- Docker and the Home Assistant add-on update through their image, as before,
  and Settings says so.

### Fixed
- **Changing the Device ID in Settings emptied the sessions list** until a
  restart: nights were stored under the new ID while every page asked for the
  old one (CpapDash ticket 129). The Device ID now takes effect at the restart
  Settings offers, when every part of the app picks it up at once (SDD-042).
- **Some nights from a local folder stayed "live" for good.** A night first
  imported when it was two to five days old was never closed. Every cycle now
  closes a local night once it is five days old, at the end its own data gives
  (SDD-043, ticket 129).
- **"Restart now" under the desktop app stopped the service** instead of
  restarting it. The service now shuts down cleanly and the app brings it back.

## [5.3.0] - 2026-09-18

One collection cycle for every source (SDD-040). A local folder used to have its
own copy of the collector, and every local defect this month came from the two
copies drifting apart: nights that never closed (5.2.18) and history that was
never read (5.2.19). There is now one.

### Changed
- **A local folder is collected by the same cycle as an ez Share card.** It is
  read through the same interface, so a fix to one is a fix to both. Anything
  that only makes sense across a network is skipped for a folder, because the
  folder is already the copy: nothing is downloaded, nothing is mirrored into
  the Archive Directory, and the card's other files are not walked.
- **A night is parsed as a whole night.** A folder that holds one night is read
  where it lies, with no temporary copy, where the local path used to copy every
  night's files on every cycle.

### Fixed
- **A night split across two blocks in one folder could be stored twice.** On
  an ez Share, each block was parsed from the whole folder, so both came back as
  the same merged night and were saved under two start times. Each block is now
  read on its own. It needed a rare shape to happen, but it would have doubled
  that night's events.
- **Switching the source to Local Directory in Settings could stop the app.**
  Found while testing this release in Docker and fixed before it shipped: after
  a switch made while running, the next collection cycle had nothing to read
  from and the process exited. It now picks up the new source straight away.

## [5.2.19] - 2026-09-18

Two users, one card each, and the same sentence in both logs: "Scanning folders
from: …", followed by nothing (hms-homelab/hms-cpap#34, CpapDash ticket 129).

### Fixed
- **Nights older than the newest one already stored were never imported**
  (SDD-038). Collection asks for what is NEWER than the last session it has,
  which is right for a card that grows forward and blind to history that was
  already there: a rebuilt container kept its database and imported exactly one
  night, leaving thirteen on the card, on every cycle, for ever. Each cycle now
  also asks which nights on the card are missing from the database and imports
  them. A local folder catches up in one pass; an ez Share takes the three
  oldest per cycle, because there every folder is a request over the card's
  WiFi and tonight's data comes first. A night that has been removed on purpose
  stays removed, and a folder that holds nothing readable is tried once.
- **A failed query looked exactly like an empty history** (SDD-039). When a
  statement could not run, the page received the same empty answer it gets for
  an install with no nights: a 200 and an empty list. One user watched the
  sessions page go blank with 63 nights sitting in the database and nothing
  anywhere said why. A query that does not run now answers with the database's
  own message instead of silence.
- **Uploading a card could make the whole app stop answering** (SDD-039). The
  import ran on a web thread, so copying a card onto a slow or stalled network
  share held one of only two of them, and the dashboard never replied while a
  spinner turned. The upload is now handed to the worker that already does long
  imports and answers straight away; the page follows it through the progress it
  already polls. The server also takes its thread count from the machine (four
  to eight) rather than the two it had since the web UI was added.

## [5.2.18] - 2026-09-17

Everything here is the Local Directory source, from one report of a first import
against a folder of nights (CpapDash ticket 129, SDD-037).

### Fixed
- **A local import left every night but the newest two reading LIVE, forever.**
  The local source stored a night open and closed it on a later cycle, once its
  files stopped changing, but only the newest night and the one before it are
  ever looked at again, so the rest could never be closed. A local session older
  than 5 days is now closed when it is stored, the way the backfill and the card
  upload already did; newer ones keep the old behaviour, because a local folder
  can be a card still being written.
- **`session_end` said when the import ran, not when the night ended.** It was
  the wall clock, so every night closed in one pass carried one timestamp. An
  imported night now takes the end its own data carries (the parser's, else
  start plus duration) on all three databases. A live ez Share night still uses
  the clock, which is the right answer there: that is when its files stopped.
- **The Data Source picker could not change the source.** Settings edits the
  transport and the format, and the save handler read neither, so the source
  stayed whatever it was and only editing config.json by hand worked. It now
  reads both, derives the source, and applies it on the next cycle without a
  restart.
- **Settings promised an archive a local source never writes.** The Archive
  Directory hint described nights being written there as a card layout, which
  only the ez Share and Fysetc sources do. With a local folder it now says the
  folder is already the card and OSCAR should read it directly. Five languages.

## [5.2.17] - 2026-09-17

### Fixed
- **A removed night could not be brought back from the app** (SDD-036, CpapDash
  ticket 128). Remove night said "Reparse this date to bring it back", but
  Reparse lived on the night's row, which removing it deletes. The sessions
  page now lists removed nights below the table, each with a Restore button
  (the same reparse from the archive), backed by `GET /api/removed-nights`.
- **Uploading a card did nothing for a removed night it held** (SDD-036 D2).
  The ResMed zip copied the files and the backfill then skipped the folder
  without a word; a Sefam or Löwenstein zip counted it as removed. An uploaded
  card now restores the removed nights it holds, and only those, before the
  import, and the upload reply names them in `restored_nights`.

## [5.2.16] - 2026-09-16

No change to CpapDash itself; 5.2.14, 5.2.15 and this one are the same
application. This release carries a working check on the add-on images.

### Fixed
- **The add-on image check failed against images that were correct** (SDD-035).
  It read the architecture through a Go template, and named the field wrongly
  twice: `.Manifest` on 5.2.14, which is only a descriptor, and `.Image.Os` on
  5.2.15, where the field is `OS`. It now dumps the image config as JSON and
  reads it with jq, verified against both published 5.2.15 images before this
  release rather than on the next one.

## [5.2.15] - 2026-09-16

No change to CpapDash itself; 5.2.14's application code and this one's are the
same. The release exists to publish a correct pair of add-on images.

### Fixed
- **The add-on image job published only one architecture** (SDD-035). Its
  check read the architecture from the manifest DESCRIPTOR, which carries only
  a media type, a digest and a size, so it failed against an image that was
  correct; the matrix then cancelled the other architecture before it
  finished. The check now reads the image config, states the platform it
  expects, and additionally proves the published image runs the add-on
  entrypoint rather than the plain service, and one architecture failing no
  longer cancels the other.

## [5.2.14] - 2026-09-15

### Fixed
- **A database whose sessions table has no unique key now repairs itself**
  (SDD-034). 5.2.13 only reported the gap; this release closes it. On the
  first start after updating, an install missing
  `UNIQUE (device_id, session_start)` on `cpap_sessions` keeps one row per
  night, adds the key, and logs what it did. The copy kept is the longest one,
  because a session row only ever grows, so that is the most complete record
  of the night; the shorter copies go, and the metrics, events, breaths,
  vitals and file rows hanging off them go with them. All of that is derived
  from card files still on disk, so a Reparse rebuilds any of it. Nothing runs
  on a database that already has the key, which is every install created by a
  recent build, and nothing runs twice.

## [5.2.13] - 2026-09-15

### Added
- **A database whose sessions table has no unique key now says so** (SDD-034).
  Every backend declares `UNIQUE (device_id, session_start)` on
  `cpap_sessions`, and saving a session relies on it: without it a night that
  is still growing is stored again on every burst instead of being updated, so
  the night appears twice and its hours and events inflate. A table created
  before that declaration has no such key, and nothing added one. Startup now
  checks and logs one line naming how many nights are stored more than once.
  This release only reports it and changes nothing; the repair follows once
  the reports show who has the gap.

## [5.2.12] - 2026-09-15

### Fixed
- **A night of more than one session read as the average of its sessions**
  (#33, SDD-033). A three-minute mask-fit counted as much as a five-hour
  night: on an AirCurve 11 card the published IPAP read 9.40 where the night's
  minutes give 9.31. Every minute-averaged figure of such a night is now the
  mean over its minutes: pressures, leak, breathing rate, tidal volume, minute
  ventilation, timing, flow limitation and snore. A night of one session,
  which is most nights, does not change at all.
- **Such a night's events were the busiest session's, not the night's.** The
  night counted the highest single session per event type, so Home Assistant
  showed an AHI of 1.14 where the dashboard showed 1.36 for the same night.
  They are summed now, and the two agree.
- **A night of more than one session takes the machine's own percentiles.** A
  session's leak percentile cannot be combined with another's: on that card
  the night's true leak 95th is 15.6 L/min, its sessions' are 8.4 and 16.8,
  and no averaging of those finds it. Where the card's STR has the day, its
  leak 50/95, mask pressure and SpO2 are the night's. Löwenstein and Sefam
  cards have no STR and keep ours.
- **On MySQL a Sefam night was published as an AHI** (SDD-024). `index_kind`
  was neither written nor read on that engine, so an apnea-only index went out
  under the name AHI since 2026-09-06. SQLite and PostgreSQL were unaffected.

### Added
- **The 11 series' `TCV` files belong to their session** (#33). An AirCurve 11
  writes `*_TCV.edf` beside each BRP; hms-cpap treated them as loose card
  files and re-downloaded every one of them in full on every burst, about 1 MB
  a night over the ez Share. They are now fetched and resumed like the other
  session files, and reach the archive for OSCAR and SleepHQ.
- **`SA2` and `TCV` join the EDF record-count repair** (parser 2026.8.4): the
  11 series writes them like BRP/PLD/SAD, so a copy pulled mid-recording
  carried the same stale count that 5.2.11 fixed for the others.

## [5.2.11] - 2026-09-15

### Fixed
- **OSCAR showed only a minute or two of flow from the archive** (CpapDash
  support ticket 127, SDD-032). ResMed writes a signal file's EDF record count
  as `-1`, or too low, while it records, and the true count when it finalizes
  the file. hms-cpap resumes BRP/PLD/SAD with Range requests, so the header
  it held was always the mid-recording one, and a header-only change never
  reached the archive. The dashboard and SleepHQ compute the count from the
  file size; OSCAR trusts the field. The archive's BRP/PLD/SAD files now carry
  the real count: repaired as each night is archived and as a zip upload is
  copied, and once at startup for the archive already on disk. A repaired
  file is byte-identical to the card's finalized copy. Only ResMed signal
  files in hms-cpap's own archive are touched, never a card read in place.
  OSCAR keeps a night it already imported: purge it there to re-import it.
- Parser pinned to 2026.8.3 (the record-count repair).

## [5.2.10] - 2026-09-15

### Fixed
- **Ring files kept in a folder per night were never imported** (#32,
  SDD-028 §7). The `.vld` scan read the card root and each folder beside
  DATALOG. A tool that files every night in its own folder
  (`OXYMETRY/20260913/`) was one level too deep, and the scan's line said
  "OXYMETRY/ holds 2 folder(s), which are not searched". It now also reads
  each folder inside those, always, and still skips DATALOG and SETTINGS.

### Added
- **A ring file without the `.vld` extension is recognised by its header**
  (#32). Not every export keeps the extension. A file with no extension in
  those folders is imported when its header is a Wellue ring file's: version
  3, a real date, and its own size at offset 9. Any other file is left alone
  and not read again until it changes. A ring file still being written is
  imported once it is complete.

## [5.2.9] - 2026-09-15

### Added
- **A Sefam or Löwenstein card by upload** (#28, SDD-031). The upload page
  now works out what card it was given from its files, not the install's
  format. A Sefam S.Box/SleepBox or Löwenstein Prisma zip was refused with
  "No DATALOG date folders". Such a card is kept under
  `<data_dir>/uploads/<format>/`, and every session the database does not
  hold yet is imported, older nights included, then the daily summary is
  re-derived. Uploaded history is not published to MQTT and gets no AI
  summary. Checked on a real S.Box card zipped inside a wrapper folder (241
  sessions on 173 nights) and a real Prisma `therapy.pdat` (20 of 20,
  identical to the local-folder path).
- **A Sefam card through an ez Share** (#28, SDD-031). Settings offers the
  Sefam format for ez Share. The card is copied into the archive folder:
  all of it on the first burst, then only the card's last two nights, and a
  file is fetched only when it is new or has changed.

### Fixed
- **A Sefam night added after startup was never read.** The local-folder
  S.Box path scanned the folder once, at startup; it now rescans every burst.

## [5.2.8] - 2026-09-15

### Added
- **A bi-level machine shows its pressures** (#33, SDD-030). On an AirCurve
  (VAuto or S), Home Assistant gets `ipap`, `epap` and `pressure_support` per
  night, and the STR day's prescribed `str_max_ipap`, `str_min_epap`,
  `str_pressure_support` with the daily targets `str_tgt_ipap_95` and
  `str_tgt_epap_95`. The machine's pressure channels were read all along; the
  delivered one (IPAP on a bi-level) was never stored. Nights stored before
  the upgrade gain it on their next reparse. An AirSense gets no new entities,
  and a machine that stops being a bi-level has them removed. Checked on a real
  AirCurve 11 VAuto and a real AirCurve 10 VAuto: IPAP and EPAP match the
  files, and their difference is the prescribed pressure support.

### Fixed
- **The therapy mode sensor read 0 on every machine.** It now follows the
  standing rule, the session's value first and the STR's when that is 0, so a
  ResMed shows the mode its card reports. On a bi-level, 6 (AirCurve 10) and
  8 (AirCurve 11) are named VAuto, not ASV.
- **No oximeter no longer reads 0 % SpO2.** `str_spo2_50` is published as
  unknown instead, replacing a stale retained 0.00.
- An AirCurve 10's daily targets were dropped by the parser (cpapdash-parser
  2026.8.2).

## [5.2.7] - 2026-09-14

### Fixed
- **A `.vld` next to the card that changes is read again** (#32). 5.2.6 read
  each file once, by name. A file caught while the other tool was still
  writing it was stored short and never completed; it is now stored again
  whenever its size or modified time changes, as the collector does for the
  card's own files.
- **A `.vld` that would not read is retried when it changes**, instead of
  only after a restart.

### Changed
- **The folder scan says what it saw.** One log line with the card folder,
  how many `.vld` files it found, the folders it looked in, and any folder it
  does not search into, so "no files where it looked" no longer looks like
  "nothing new". Logged when it changes, not every burst.

## [5.2.6] - 2026-09-13

### Added
- **Remove night** (#31, SDD-029). The sessions menu can remove a whole night
  from the database: its sessions, daily summary, O2 ring data and transfer
  record, in one step, after a confirmation. It stays removed: the collector,
  the STR, the ring's files, SleepHQ auto-export and backfills all skip it.
  Reparse of the same date brings it back from the archive. Files on disk are
  never touched. `DELETE /api/sessions/{date}`.
- **The O2 ring's `.vld` files next to the card** (#32, SDD-028). A `.vld` in
  the card's root or in any folder beside `DATALOG` (another tool's
  `Oxymetry/`, say) is imported on the next pass, and the O2 upload page takes
  `.vld` as well as CSV. The same file from the ring, the card or the upload is
  one night, not three.
- `architecture/db.md` and `architecture/layers.md`: every table on the three
  databases and the code's layers, linked from the README.

### Fixed
- **Reparse works on ezShare installs.** It answered "Reparse not available"
  whenever no local folder was configured; it now reparses from the archive
  the collector fills. The Backfill page and the CPAP zip upload use the same
  root.
- **A backfilled history shows our numbers.** The backfill kept the STR's
  hours and index on every night it imported when the card had an STR; it now
  re-derives each night from its sessions, as the collector does (5.2.5).
- MySQL: reparsing a night no longer leaves orphaned session-file rows.
- A manual model training request starts at once instead of after up to a
  minute.

## [5.2.5] - 2026-09-13

### Fixed
- **A live night no longer freezes at its first mask-off.** 5.2.4 took the
  night's hours from the STR whenever one had been read, and the STR counts a
  mask-on period only once it ends. On a night with a break, the dashboard,
  the sessions list and the session cards stopped at the first mask-off (47
  minutes shown with 71 recorded and the mask on) and divided the night's
  events by those minutes, so the AHI read high as well. The night's hours
  are now the sum of our own sessions, they grow with the files, and every
  index divides by them. SDD-026 is amended accordingly.
- **Leak, mask pressure and SpO2 are ours.** The STR no longer overwrites
  the values our sessions measured. It fills one only where our sessions have
  none, and still supplies what we do not compute: mode, EPR level, mask pairs
  and the nights we have no session files for.
- The machine's own duration and index stay beside ours in the STR panel.
  Every night is recalculated on the first start after the upgrade.

## [5.2.4] - 2026-09-08

### Changed
- **Our numbers win, the STR stays official (SDD-026).** The dashboard, the
  30-day trends, the week index, compliance, the sessions list and the
  session cards all read the same night the same way: our exact event count
  over the machine's own therapy hours, the STR's `Duration`, or over our
  recorded span until the STR has been read. The STR's own index and
  duration are kept in their own columns and shown in the STR panel as the
  machine's report, which reads differently because the STR floors its
  index to one decimal. Nights with no session files keep the STR's figures,
  so history stays on the charts. The machine's leak and pressure percentiles
  are never replaced by session means once an STR has written the night.
  This is the same arithmetic cpapdash.com uses, so the two agree on a night.
- **The headline leak is the 95th percentile**, as on cpapdash.com. It was
  the median under a field named p95.
- **The STR is read first on a fresh run**, before any session file, so the
  first rows on the dashboard already carry the machine's hours. It used to
  wait behind every download on the card.

## [5.2.3] - 2026-09-08

### Fixed
- **Mask pressure, EPR and snore were missing from a night stored file by
  file.** 5.2.2 saves a session after every checkpoint file, so the first save
  of a minute can come from the BRP alone, before the PLD that carries those
  values has been downloaded. The per-minute insert ignored the later save and
  kept the half-empty row forever, and closing the session does not reparse.
  All three databases now complete the row on a later save and never erase
  what an earlier one knew.

### Added
- **A zip for the Raspberry Pi.** `hms-cpap-linux-armhf.zip` on the release
  page holds the service built for 32-bit Raspberry Pi OS (trixie), the web
  UI, a systemd unit and an install script. Unzip, `sudo ./install.sh`, open
  the address it prints. Running it again on a newer zip is the upgrade. See
  SDD-025.

## [5.2.2] - 2026-09-08

### Fixed
- **A first run stored nothing until the whole card was in.** The burst
  collector downloaded every session the card listed, then every sidecar,
  then archived the folders, and only then parsed and saved. Against a card
  holding ten nights over an ez Share, which serves about one file per
  second, the dashboard stayed empty for close to forty minutes and every
  night sat at Live. A session is now parsed and saved after every checkpoint
  file it downloads, the way a later burst already re-parses a growing night,
  so the first rows appear within seconds of the service starting.

- **The newest night comes first.** Sessions are now fetched from the latest
  night backwards, so the night worth looking at is the first one on the
  dashboard instead of the last.

## [5.2.1] - 2026-09-06

### Fixed
- **A Sefam S.Box card crashed the collector.** The card parsed correctly and
  the sessions were saved, then the worker thread dereferenced a null pointer
  looking for an `STR.edf` that Sefam machines do not write. The dashboard was
  empty for data the service had just read.

- **The sessions list was empty for everyone.** A column added to one half of
  the query and not the other made it fail when the statement was prepared.
  Nothing surfaced an error: the endpoint answered normally with an empty list
  while the dashboard beside it stayed full. Anyone on 5.2.0 was affected,
  whatever their machine.

- **A night's index no longer disagrees with itself.** The sessions list rebuilt
  it from the per-type event columns, which leaves out the apneas a machine
  reports without classifying. The same night read 0.00 in the list and 60.0 on
  the dashboard. ResMed nights carrying unclassified apneas were undercounted by
  the same route.

- **Reports named the wrong machine.** Every PDF cover said "ResMed AirSense 10"
  regardless of what recorded the data.

### Changed
- **An apnea index is no longer shown as an AHI.** The Sefam S.Box scores apneas
  and never marks hypopneas, so its events-per-hour is a different measurement
  on a different scale, and roughly a third of a real AHI is missing from it.
  Every surface that showed it now says which index it is, and none of them
  grade it against AHI severity bands: the dashboard, the sessions list, the
  session detail, the 30-day trend, and the PDF, in all five languages.

- **Counts a machine never measured are no longer shown as zero.** Obstructive,
  central, hypopnea and RERA are all zero on a machine that does not classify
  its events, and every one of these read that as a clean night. The hypopnea
  tile was even coloured green. Where there is no breakdown, there is now a
  sentence saying why, and the charts and panels that would have plotted flat
  lines along zero are gone. The event count itself is still shown.

- **The therapy score is withheld for a machine whose events cannot be graded**,
  rather than computed from the parts that remain. Scoring usage and leak alone
  rated a 17 apneas/hour night as good. Usage, leak and the apnea index are all
  still reported on their own.

## [5.2.0] - 2026-09-06

### Added
- **You can now pick your machine in the interface.** Löwenstein Prisma and
  Sefam S.Box have both been supported for a while and neither could be selected
  anywhere: not in Settings, not in the first-run wizard, not in the desktop
  configurator. Owners of both had to hand-edit `config.json`. Philips
  Respironics is offered too, marked experimental.

- **The data source is now two questions instead of one.** Where the files come
  from, and what wrote them:

  ```
  transport   ezshare | local | fysetc
  format      resmed | lowenstein | sefam | philips
  ```

  `local`, `lowenstein` and `sefam` were never three sources. They are one
  source, a folder on disk, read by three different parsers. Splitting them is
  what lets a question about *where* be answered by asking about where: the
  check for "did this arrive over a network, so must we write it down first?"
  used to work by listing machine brands, and was right about Sefam only because
  nobody had got round to breaking it.

  **Your existing configuration is migrated automatically** and keeps working
  untouched. The old `source` setting is still written for one release, so
  downgrading is safe. `CPAP_SOURCE` still works everywhere it did.

### Fixed
- **The folder picker was unreachable for Prisma and S.Box owners** in the
  desktop configurator. It appeared only for ResMed, so users of the two
  machines that *only* read from a folder could not choose the folder.

## [5.1.6] - 2026-09-06

### Fixed
- **The dashboard now says which night it is showing, and says so when it is
  old.** The subtitle rendered `Sep 6` — no year, hardcoded `en-US` at both call
  sites, and an untranslated `Last Session - ` label in a five-language app. It
  reads `Latest night: Sep 6, 2026` in the reader's own language, with the parts
  ordered the way that language orders them.

  The staleness is the substantive half. The headline query has **no date bound
  at all**, unlike the 30-day trend beside it, so a machine that stopped syncing
  three weeks ago showed a three-week-old AHI that looked exactly like last
  night's. The age is now called out once the night is no longer current.

  Two days, not one: a sleep day is a date *label* for a night that mostly runs
  past midnight, so this morning's therapy files under yesterday's date and an
  age of 1 is the healthy steady state. Flagging at 1 would mark a perfectly
  current dashboard stale every morning.

### Security
- **Angular 21.2.6 → 21.2.22**, clearing all 31 `npm audit` advisories. Patch
  level inside the existing `^21.2.0` range. Raised as issue #29, whose reported
  flaw does **not** apply — it needs SSR, and this is a client-only SPA with no
  hydration and no transfer cache — but one advisory does land
  (`GHSA-jj27-h5hq-8x99`, Angular i18n XSS via event-handler attributes), and 25
  of the 31 were build-time only.

### Added
- **SDD-022**, specifying the split of `config.source` into `transport` and
  `format` with a migration for existing installs. `local`, `lowenstein` and
  `sefam` are not three sources; they are one source read by three parsers.

### Internal
- **The agent test suites were skipping in CI, not missing.** 1742 lines of
  tests left `AgentMemory.cpp` at 1.9% and `AgentService.cpp` at 13.1% because
  the pgvector extension was never created in the test database and no MQTT
  broker was running. Neither needed new tests.

## [5.1.5] - 2026-09-06

5.1.4 was tagged but its build failed, so it never produced an image. This is
that release, with the two faults fixed. Everything in the 5.1.4 notes below
ships here.

### Fixed
- **The Windows build could not compile.** `<utime.h>` is POSIX; MSVC keeps its
  equivalent in `<sys/utime.h>` and spells both the struct and the call with a
  leading underscore. The card-stamp detector included it straight from a
  `.cpp`, so macOS and Linux built clean and only the Windows jobs failed — on
  a target this project supports. It now goes through `utils/TimeCompat.h`,
  which already absorbs the same split for `gmtime_r`, `localtime_r` and
  `timegm`, and no service names a platform header.

### Added
- **Tests for `SefamIngestion`, which had none** — 102 lines that took line
  coverage under its gate. Twelve cases; the one that matters is the 1200R
  day-folder layout, where one folder holds *every* recording of a day, so a
  walk assuming one session per directory would keep one night and silently
  drop the rest.
- **Tests that the sidecar skip is actually consulted.** The comparison was
  covered in isolation, but nothing asserted that the download path asks it —
  a different failure, and the one that matters: a correct comparator wired to
  nothing still re-downloads every CSL and EVE on every beat.

## [5.1.4] - 2026-09-06

### Fixed
- **The Sefam S.Box produced no events, and the release build could not have
  compiled at all.** The parser pin was left on `v2026.8.0`, which was cut
  before DET-bit apnea detection and before `SessionMetrics::index_kind`
  existed. A local build never exercises that line — CMake prefers the sibling
  checkout — so an S.Box card ingested correctly on a developer's machine and
  would have arrived at a tagged build with channel decoding, respiratory
  mechanics, and nothing else. `index_kind` appears zero times in `v2026.8.0`
  and this repo references it, so the tag build would have failed outright.
  Pinned to `v2026.8.1`.

  This is the second time a stale pin has bitten a release build (see v4.9.9).
  The pin is the only thing CI can catch and the only thing local work cannot.

## [5.1.3] - 2026-09-06

### Fixed
- **Every CSL and EVE was re-downloaded from the card on every beat, forever.**
  The ezShare listing rounds every size to a kilobyte and those files are under
  one, so size could never answer "has this changed?" for exactly the files that
  needed it asked — and both download paths gave up and re-pulled them
  unconditionally. Back-to-back full downloads is the shape that wedges an
  ezShare. They are now fetched only when the card's own per-file timestamp,
  which the listing has carried all along and we discarded, differs from the one
  on the copy we already hold.

  This is correctness, not thrift. Measured across 125 nights: an EVE is exactly
  808 + 40n bytes, one 40-byte record per scored event, and **46% of them sit
  inside the first kilobyte** — invisible to a size check from first byte to
  last. On a night with apneas the timestamp is the only signal that the events
  arrived. Two event-bearing EVEs were seen restamped 2h56m and 1h07m after
  creation while their CSL siblings, same session and same second, stayed at +2s.

  The comparison is equality, never ordering, and never against our own clock —
  only the card's stamp against the card stamp we recorded. The bench card's
  clock runs an hour behind local, so an ordering test would already be wrong
  before daylight saving is involved.

- **A faulty zero-byte file could have been adopted permanently.** A valid EDF
  always has a header, so zero bytes means the write was lost; one such file
  exists on the real card. It is now never stamped, because a stamped empty file
  would match forever and the good copy, written later, would never be fetched.

## [5.1.2] - 2026-09-05

### Added
- **Five languages across the whole interface.** English, Spanish, French,
  Portuguese and Hungarian, 649 keys each behind a build-time parity gate that
  fails the build if any language drifts from English.

### Fixed
- **5.1.1's frontend could not start.** `app.config.ts` registered the translate
  loader under the concrete class instead of the `TranslateLoader` token, so
  `TranslateService` never constructed and every route rendered a blank page.
  `npm run build` was green throughout.
- **Nothing fit a phone**, in any language including English. The nav bar needed
  1007px in English and 1148px in Hungarian, and the sessions and events tables
  dragged the page sideways. The bar is now two rows with a scrolling link strip
  below 768px; both tables scroll inside their own wrapper.
- **The release build itself was red.** Every job that builds the Angular UI ran
  `npx ng build`, which skips the npm `prebuild` hook that assembles the
  generated i18n dictionaries, so a clean checkout could not resolve them. The
  workflow, the Dockerfile and REFERENCE.md now use `npm run build`, and
  `.dockerignore` keeps the host's `node_modules` and dictionaries out of the
  image so the hook cannot be bypassed there either.

### Changed
- **`npm run check:narrow` walks 9 routes x 5 languages at 375px** and now fails
  a page that renders blank as well as one that overflows, because the first
  version of that check passed 45/45 against blank pages.

## [5.1.1] - 2026-08-29

### Changed
- **AHI is shown to two decimal places instead of one**, everywhere it appears:
  the dashboard AHI card and its events/hour subtitle, the STR AHI card, and the
  AHI column in the sessions list. All four moved together, so no view shows one
  decimal beside another showing two.

### Fixed
- **The I:E ratio was missing from two thirds of every night.** The shared
  parser's breath detector paired its zero-crossings half a breath out whenever
  a flow series opened mid-expiration, and the per-minute path re-ran detection
  on a slice starting at an arbitrary phase, so roughly half of all minutes hit
  it. The failure was silent: the tidal-volume sanity filter discarded the
  mispaired cycles, so the minute ended up with no breaths rather than wrong
  ones, and `inspiratory_time`, `expiratory_time` and `ie_ratio` were left NULL.

  Nothing else on the page moved, because PLD.edf overwrites respiratory rate,
  tidal volume, minute ventilation, leak and flow limitation with the machine's
  own values. Those three are the only per-minute columns the detector owns,
  which is why a broken detector left a dashboard that still looked full.

  Measured on this database before the fix: of 90,032 rows in
  `cpap_calculated_metrics`, `respiratory_rate` was present on all 90,032 and
  `inspiratory_time` on 30,367, or 33.73%. Re-parsing the same card with the
  fixed parser takes that to 99.98%.

  Fixed in `hms-cpapdash-parser` v2026.4.2, pinned here. Nights already stored
  keep their NULLs until they are re-parsed; the raw files in the archive are
  enough to backfill roughly 60,000 minutes.

## [5.1.0] - 2026-08-26

### Added
- **ResMed myAir, read only** (SDD-020). ResMed already scores every night on
  their own servers, from data their own machine uploaded over its own modem,
  and shows the patient a number. CpapDash now reads that number back, with the
  four sub-scores behind it, so it can sit next to ours per night and per
  component instead of neither side seeing the other. Nothing is ever written
  back to ResMed.

  Sign-in is Okta: authorization code with PKCE against a per-region tenant,
  with MFA as Okta's email factor. Two steps in an otherwise textbook flow are
  worth knowing, because both cost an afternoon: the authorization code comes
  back in the FRAGMENT of the redirect, not the query string, and the country
  header is a claim read unverified out of the id_token.

  **The account password is not stored.** ResMed's Okta application grants
  `offline_access`, so one sign-in yields a refresh token that is exchanged for
  access tokens from then on; the password is used once and erased from memory
  and from the file. That token reads one account's sleep data, is revocable
  from the myAir account without a password change, and cannot sign in as the
  user anywhere. If it is ever rejected it is discarded rather than retried
  forever, and the settings page says to sign in again.

  The dashboard panel is gated on `/api/capabilities` `features.myair`, so a
  user with no myAir account never sees it and never makes the request. It has
  two shapes: a comparison when there is card data to compare against, and a
  plain board of ResMed's summaries when there is not, which says what the SD
  card would add rather than showing a table with one side permanently blank.

  Region is `NA` or `EU`, and `NA` covers Australia: ResMed serves Australian
  accounts from the North American endpoints. `EU` is the region that emails a
  verification code, and the picker says so.

  Two things about the API that were measured against a real account rather
  than assumed. The window is whole months, not 30 days, because the parameters
  are `startMonth`/`endMonth` and ResMed serves from the first of the month.
  And a night returned entirely zero means ResMed HAS NO DATA for that date,
  not that the patient did not sleep; it is stored as such, and the comparison
  reports it as absent rather than as a night of zero usage.

### Changed
- **`config.json` is written owner-only (0600) instead of world-readable.** It
  holds the database password, the SleepHQ client secret, the cloud token and
  now a myAir refresh token, and on a multi-user machine every one of those was
  readable by anyone with an account.

## [5.0.5] - 2026-08-26

### Added
- **The CpapDash index** (SDD-019), a nightly therapy-quality number from usage,
  AHI and leak. It is defined once, in `hms-cpapdash-parser` (v2026.4.1), so the
  app, the cloud and this project cannot drift apart; the CSV tables in that
  repo are the contract, and the app runs its own implementation against the
  same two files.

  It is computed on read and never stored. The weights are tunable, and a stored
  index would be wrong the moment one of them moved, leaving two answers in the
  same database with one silently stale. `/api/daily-summary` gains
  `sleep_index` and `sleep_index_band` per night, `/api/dashboard` gains them for
  the latest night plus a 7-night average, MQTT gains a `sleep_index` sensor and
  its band, and the dashboard shows the headline.

  A night with none of the three inputs scores null rather than zero: zero is the
  worst night there is, null is a night we know nothing about.

- **`machine_hours`**, so `patient_hours` finally means one thing.

  `cpap_daily_summary.patient_hours` held two different quantities depending on
  which writer got there first. The session-derived path wrote the day's usage;
  the STR path wrote ResMed's `PatientHours` signal, which the machine's own
  STR.edf shows to be a LIFETIME COUNTER in hours whose per-day delta is the
  day's usage. On a real 230-row install the two disagreed twice, holding ~1050
  against nights of 80 and 89 minutes, and anything reading the column got a
  number four hundred times too large on those nights.

  `patient_hours` is now the day's usage from both writers, and the counter has
  its own column rather than being thrown away. A migration adds the column and
  repairs existing rows, guarded on `patient_hours > 24`, which no day's usage
  can reach; that guard also makes it idempotent, since after it runs the rows no
  longer match. The `str_patient_hours` MQTT sensor still publishes the counter
  it always published, so no dashboard changes meaning.

### Fixed
- **The web UI works underneath a Home Assistant Ingress prefix** (SDD-021).
  Home Assistant serves an add-on at `/api/hassio_ingress/<token>/` and rewrites
  nothing in the payload, so a page that assumes it lives at the root loads and
  then 404s every asset and every API call against Home Assistant's own root.
  The server now points `<base href>` at the prefix when `X-Ingress-Path` says
  there is one, and an Angular interceptor makes the root-absolute `/api` calls
  relative to it.

  With no such header nothing changes, byte for byte, so plain Docker, the
  desktop app and the native service are unaffected. The header is untrusted
  input and is refused unless it is an absolute path of unreserved URL
  characters, since reflecting it into an HTML attribute would otherwise be an
  injection.

- An unknown `/api` path now answers with the JSON error rather than the SPA
  page. The old 404 handler returned `index.html` for every 404 including API
  ones, which gave a caller a parse error instead of something it could act on.

## [5.0.4] - 2026-08-25

### Fixed
- **A full night's oximetry download no longer gives up at 60 seconds.** Measured
  on the bench against a real O2 Ring through the mule: about 620 B/s once
  streaming, plus ~15s of connect, service discovery and FILE_OPEN before the
  first byte. A real 37,995-byte overnight recording lands around 75-80s, so it
  was abandoned mid-transfer every time. The ceiling is now 300s.
  `CONNECTION_TIMEOUT` stays at 5s, since that only covers reaching the mule on
  the LAN and should still fail fast when the device is off.

### Changed
- Takes cpapdash-parser v2026.3.0, where a session's duration is the therapy time
  its checkpoints actually hold rather than the span from the first to the last.
  A night is not one file: ResMed opens a fresh checkpoint after every mask-off
  break, so the old span counted every break as therapy and deflated AHI by the
  same factor (support ticket 87).

## [5.0.3] - 2026-08-24

### Fixed
- The `hist_*` discovery configs now declare `state_class: measurement`, so Home
  Assistant builds long-term statistics for the trend sensors (AHI, usage hours
  and percent, leak, pressure percentiles, event counts). Without it HA kept the
  raw history but never the statistics, so any `statistics-graph` card or
  `apexcharts-card` statistics series sat on "No statistics found" no matter how
  many nights had been recorded. These are per-night snapshots, not counters, so
  `measurement` is the right class; textual `hist_therapy_mode` stays without one,
  as HA rejects a state_class there. (#25)

## [5.0.2] - 2026-08-23

### Changed
- O2 Ring CSV reading and writing now come from the shared cpapdash-parser
  (v2026.2.0) instead of this repo's own copies. Both this project and the cloud
  API had grown their own reader for the same Wellue export and the two had
  drifted apart, so a file that imported correctly in one could be filed on the
  wrong day by the other. There is one implementation now, and it carries the
  numeric-date handling both sides had learned separately.
- `O2RingCsvParser` and `O2RingCsvWriter` are gone, replaced by
  `cpapdash::parser::readO2RingCsv` / `writeO2RingCsv` / `o2RingCsvFilename`.
  Their test suites stayed, retargeted, as this repo's regression cover.

## [5.0.1] - 2026-08-15

### Fixed
- **CpapDash now runs on a Mac without installing anything else.** The macOS
  download was a bare program that quietly depended on twelve libraries a
  normal Mac does not have, so it could not start at all. It is now a single
  CpapDash.app containing everything it needs, signed and notarised by Apple,
  so it opens with a double-click like any other application.

  This has been true of every previous macOS release. Nobody reported it,
  which is its own answer about how far people got.

### Added
- **Start at Login**, in the menu. CpapDash starts the service, so the system
  only ever starts CpapDash.

## [5.0.0] - 2026-08-14

### Added
- **CpapDash Desktop is now one application, on every platform.** The Windows
  tray was 673 lines of C#; macOS and Linux had nothing at all, so the only way
  to configure the service there was to hand-write config.json. SDD-005
  specified the macOS half a year ago and it was never built, because each
  native shell was a separate project in a separate language. There is now one
  Qt application: a Windows tray icon, a macOS menu bar item, a Linux status
  icon.

  It OWNS hms_cpap. The operating system starts the supervisor at login and
  knows nothing else, so what used to be three service backends is one
  implementation, and "is it running?" is answered by the process handle rather
  than guessed from a service manager or a port probe -- which answer wrong on a
  machine with a stale process.

- **It checks before it launches.** On startup the supervisor reads config.json
  itself and decides whether the service can usefully run. Missing settings,
  unfinished setup or a folder that no longer exists open a setup window instead
  of starting a service that cannot work.

  The previous behaviour was to start it and report the exit code, which tells
  someone their software is broken when the real answer is "you have not chosen
  where your data comes from yet".

- **Setup and settings are native windows, not web pages.** The web wizard needs
  the service running to serve it, which is exactly what is not happening when
  nothing has been configured -- a first-time user was being sent to a URL that
  could not answer. The new setup window runs before anything starts, and the
  settings window covers everything the web page does, so nobody has to open
  config.json to change a setting.

  Folders are chosen with a picker rather than typed, and the folder you pick is
  checked immediately: choosing DATALOG instead of the card root is caught then
  and there, with what to do about it, instead of importing nothing and leaving
  you to work out why.

- **Start, Stop and Restart, from the menu.** The supervisor owns the process, so
  it is the one thing that can honestly offer to control it.

- **Start Over**, which clears your settings and runs setup again. It asks first
  whether to keep your therapy history, and deleting it takes a second, separate
  confirmation. Clearing settings and erasing years of recorded nights are very
  different things and were never going to share a button.

- **/health now reports whether the dashboard is actually available**, not just
  whether the service is alive. The two are different: a service whose interface
  files are missing answers perfectly and shows a 404 on every page.

### Fixed
- **The service no longer outlives the application that started it.** Ending
  CpapDash Desktop from Task Manager used to leave hms_cpap running and holding
  port 8893, so the next launch failed with a port conflict the application had
  caused itself. Now the service goes down with it, on all three platforms.

- **A second launch no longer starts a second service.** Two copies would each
  own a service, both would want the same port, and one would fail for no reason
  the user could see. Launching again now brings the running copy to your
  attention instead.

- **Pointing setup at a file that is not a database is reported as such.**
  It previously answered "the schema will be created on first start" and the
  service then refused to boot.

### Changed
- The Windows installer carries everything the desktop application needs. There
  is nothing extra to download or install.

## [4.10.0] - 2026-08-14

### Added
- **The ring's night goes to SleepHQ too.** SpO2 and heart rate from a Wellue or
  Viatom ring were collected, parsed, stored and charted, and then lost the
  moment the night was exported: the export ships what is on the card, and
  oximetry never was on the card. It now goes up as its own import, one CSV in
  the format the ring's own app writes.

  It is uploaded ALONE rather than bundled with the therapy files. The two
  settle on different clocks, a night's EDFs when the machine stops writing and
  a ring session when the ring finishes syncing, so bundling them would put one
  retry policy over both and let a failed CSV hold good therapy data hostage. A
  failed oximetry upload does not fail the night.

  Samples the ring could not read are written back as the sentinel rather than
  skipped, so a stretch with the ring off the finger stays a gap. Dropping those
  rows would heal the timeline over and make the night look shorter than it was.

### Fixed
- **AI summaries work on SQLite and MySQL** (issue 24). The lookup that finds a
  night for a given date was implemented only for PostgreSQL and returned
  nothing at all on the other two, so on the backend this project defaults to,
  every `generate-summary` request answered "failed" and force-completing a
  session could never find the night to close.

- **A summary generated for an old night is filed under that night.** The row
  was stamped with today's date regardless of which night was asked for, so
  generating a summary for the 12th on the 13th overwrote the 13th's row and
  left the 12th with none. Automatic end-of-night generation is unchanged.

### Changed
- **The LLM provider list says what it accepts.** `openai` has always meant any
  server speaking the OpenAI chat API, because the endpoint is used as a base
  URL, but the dropdown said "OpenAI" and left users with OpenRouter, LM Studio,
  vLLM, llama.cpp or Ollama's own `/v1` surface assuming it was not for them.
  Documented in the settings page, `config.json.example`, the README, and in
  hms-shared itself (v1.6.10), which is where the behaviour actually lives.

## [4.9.10] - 2026-08-14

### Fixed
- **A night keeps every EVE it has, so its events are counted** (issue 22). A
  ResMed night is several mask-on blocks and each one writes its own EVE, but a
  merged session kept only the first in filename order. First means earliest,
  which is routinely a seconds-long mask-fit check whose EVE is the empty
  832-byte stub, so every annotation the night actually recorded was left on the
  card. A reported night read **AHI 0.0** where OSCAR read 2.84 off the same
  bytes.

  Fixed in both matchers, the ezShare one as well as the local folder, and in
  the shared parser, which had the same defect and decided the winner by
  directory iteration order — unspecified, so it was not even the same file
  twice. Sidecars are now matched against the session's own time span rather
  than a flat 12-hour window, so a date folder holding several sessions still
  gives each one its own.

- **An uploaded card keeps everything that was on it** (issue 23).
  `/api/upload/cpap` kept only `YYYYMMDD` directories, so a zip of the card
  root — the natural thing to upload — lost `STR.edf`, `Identification.*` and
  `SETTINGS/` on the way in while the endpoint still answered "queued".
  Backfill then derived the daily summary from sessions, and with the EVE loss
  above the dashboard reported 0.0 against an STR record that said otherwise.

  The upload now mirrors the card: date folders under `DATALOG/`, everything
  else at its own path. `ezshare.cfg` is still refused, because it can hold WiFi
  credentials. The response reports what landed and what was skipped.

- **A Löwenstein card is no longer dropped for being one big file.** The
  residual sweep denied `.zip`/`.bin` outright and capped every file at 20 MB,
  which would have discarded `therapy.pdat` — the single container holding a
  Prisma's entire therapy history — once it outgrew the cap. Containers are now
  exempt from the cap, and extension is no longer treated as proof of junk. This
  affects the ezShare path as well as uploads.

- **PDF reports work on SQLite and MySQL, not just PostgreSQL.** 4.9.8 declared
  the `cpap_reports` table, which was the reason every report request died, but
  the statements around it were PostgreSQL-only three separate ways: `::text`,
  which SQLite and MySQL both reject; `NOW()`, which SQLite does not have; and
  `$1` placeholders with `RETURNING id`, neither of which MySQL accepts. A
  report request on either of those engines still had nowhere to go.

  The queries now build through the `sql::` dialect helpers, with a new
  `sql::tsText()` for rendering a timestamp as text, and a new
  `IDatabase::insertReturningId()` so an insert can hand back its new id on a
  backend that has no `RETURNING` at all. PostgreSQL appends its own clause,
  SQLite reads `last_insert_rowid` and MySQL reads `mysql_insert_id`; both of
  those are per-connection, so the insert and the read are held in one critical
  section rather than left open to a concurrent insert returning the wrong id.

  The table is also created at runtime by the SQLite and MySQL backends now.
  The schema files added in 4.9.8 only help an install built from script; an
  existing database gets its tables from the backend creators.

### Added
- **A support log on every platform, not just Windows.** A macOS or Raspberry Pi
  user asked to send their log had no more access to `journalctl` than a Windows
  user has to a console. The log is now written to a file everywhere. Windows
  keeps redirecting its streams, since there is no console to preserve;
  everywhere else it tees, so a terminal, `journalctl` and `docker logs` all
  keep working exactly as before.

- **A Logs page in the web UI**, with a copy button, so sending a log needs
  neither a shell nor a file manager. It shows where the file lives, how big it
  is, and lets you pick how much to read.

- **`cpap_session_files`**, recording which files a night is actually made of.
  The `cpap_sessions.*_file_path` columns hold one path per kind and cannot
  describe a night of several blocks. Existing rows are backfilled from those
  columns. The SleepHQ export reads the table, and still ships the sidecars in
  the date folder that the table does not track.

- **`tests/database/test_ReportBackends.cpp`** — the report job table across all
  three engines, 7 tests each. Every PostgreSQL-only construct listed above is
  exercised on every backend, because compiling says nothing about whether the
  statement parses on the engine actually in use. This is the same gap that hid
  four oximetry stubs on SQLite and MySQL for months in 4.6.3.

## [4.9.9] - 2026-08-13

### Fixed
- **A per-minute row is kept for any value it carries** (issue 15). All three
  backends gated `cpap_calculated_metrics` on respiratory rate, tidal volume,
  minute ventilation, flow limitation, mask pressure, snore index or target
  ventilation. Leak rate, I:E ratio, EPR pressure and therapy pressure were
  missing from that list, so a minute holding only those was dropped.

  That is every minute a Löwenstein records. Those machines report no
  respiratory rate and no tidal volume — a Prisma declares the channels and
  writes zero to every sample — so their per-minute leak and EPR were computed
  and then discarded. Measured on real nights: a Prisma lost 191 EPR values out
  of 191, a SMART max 631 leak and 808 flow-limitation values out of 814.

  Carries parser v2026.1.10, which reads the SMART max's `PressureMeasured` as
  mask pressure and its unsuffixed `EPAP` as EPR, and which stops a substring
  match from binding minute ventilation to the unrelated `rRMV` channel.

  What these machines do not record, and this release does not invent: SpO2,
  heart rate, snore, respiratory rate and tidal volume. A Prisma declares those
  channels and fills them with zeros; a SMART max omits them.

## [4.9.8] - 2026-08-12: a night with a break in it, and reports that were never going to work

### Fixed
- **A night with a mask-off break in it now looks like one.** The machine opens
  a fresh flow checkpoint every few minutes and again after any break, so a
  session routinely arrives as several files separated by real gaps. Every one
  of them was being placed on the clock at the session's start rather than its
  own, which stacked them from the same instant: the break disappeared because
  each segment restarted at the beginning, and the flow chart finished early by
  the total of the gaps it had swallowed.

  Reported as issue #21 by todd3835, who saw a 2:20am bathroom break that OSCAR
  drew and this did not, and a flow rate that stopped around 4am while every
  other metric covered the whole night. Reproduced on a real card whose night
  carried six checkpoints, four of them empty: 70 minutes of genuine flow were
  written at the *empty* first checkpoint's timestamp, 2m21s early and a minute
  short. They now land where they belong.

  The fix is in the shared parser (cpapdash-parser 2026.1.8), so the cloud gets
  it too. A checkpoint's filename is now trusted ahead of its header, because an
  AirSense 10 was observed writing a header a full week behind the name on the
  same file.

- **PDF reports could never have worked.** `cpap_reports` was read and written
  in six places and created in none, so every report request died on
  `ERROR: relation "cpap_reports" does not exist` — a failure that only ever
  appeared in the database log, never to the user who asked for the report.
  Found in the logs todd3835 attached to #21. The table and its per-device index
  are now created with the rest of the schema.

  Note this fixes the PostgreSQL backend only. The report queries cast with
  `created_at::text`, which SQLite does not accept, so reports remain
  unavailable there whether or not the table exists.

## [4.9.7] - 2026-08-09: a pool that heals itself, and a Fysetc source that stops going quiet

### Fixed
- **The connection pool leaked a slot on every failed reconnect (hms-shared
  v1.6.7 → v1.6.9).** In v1.6.7 `DbPool::acquire()` popped a connection whose
  `SELECT 1` health check failed and then threw without returning the slot, so
  each failed reconnect permanently shrank the pool. A database outage drained
  it completely: once every slot was gone the queue stayed empty and all queries
  blocked the full 10s before reporting `DB pool exhausted — no connection
  available after 10s`, **even after PostgreSQL came back**. Only a restart
  recovered it.

  For a service that writes therapy sessions this is the bad failure: during
  the 2026-08-06 outage the logs carry 4,536 × `Failed to save session to DB`.
  hms-firetv and hms-portal hit the equivalent bug in the same outage, and
  hms-portal stayed degraded for nine days because nothing restarted it.

  The single-line fix returns the slot before rethrowing, so the pool refills
  itself once the database returns. It runs only when a health check *and* the
  reconnect both fail — on a healthy database the path is never reached.
- **`--preflight` no longer starts the support log, because the Windows
  installer blocks on it.** `installer.iss` runs `hms_cpap.exe --preflight` as
  its last step with `Exec(..., ewWaitUntilTerminated)`, so anything that can
  delay our exit hangs Setup rather than failing it. 4.9.6 started a pipe and a
  pump thread at the top of `main()`, before `--preflight` was even parsed, and
  `windows-desktop-test` went from passing on v4.9.5 to hanging on v4.9.6 with
  no change to the installer or the workflow: Setup and Setup.tmp alive, no
  output, killed as orphans after five minutes.

  Teeing gained nothing on that path anyway, since the caller already redirects
  our output to a file it reads back. Also `_O_NOINHERIT` on the pipe, as
  defence: without it the handles are inheritable, so a child keeps the write
  end open, the pump never sees EOF, and `stop()` blocks forever on the join.

  Guarding only the first `start()` was not sufficient, and the half-fix was
  worse than the bug: the config-apply block started a logger anyway, and with
  no `atexit` handler registered the still-joinable pump thread reached
  `~thread()` and aborted the process (SIGABRT) instead of merely hanging.
- **One FAT init that found no DATALOG silenced the Fysetc source permanently.**
  `FysetcDataSource::ensureFat()` returned early whenever `fat_` was non-null,
  without re-checking the connection, and `datalog_cluster_` was only ever set
  during the first successful init. So a single init that resolved no DATALOG
  left that cluster at 0 for the life of the process, and every subsequent
  `listDateFolders()` short-circuited at `if (!ensureFat() || !datalog_cluster_)`
  and returned nothing **without issuing a single sector read**, behind a log
  line reading "No date folders found", which looks exactly like an empty card.

  Observed in the field: the board was momentarily in a USB card reader, which
  is itself an SD host competing for the bus, the init succeeded but resolved no
  DATALOG, and the service then reported an empty card for 45 minutes with the
  device sitting healthy and connected. Restarting the service was the only cure,
  which is not a thing anyone remembers to do at 2am.

  `ensureFat()` now drops the parser when the device is not connected, discards
  it when the device reconnects under a new session id (the Fysetc has no USB,
  so it is power-cycled by hand routinely and can come back describing a
  different card), and retries the DATALOG lookup instead of treating a single
  miss as permanent. A missing DATALOG is now also logged rather than silent.
- **The device-reboot signal was computed and never consumed.** The protocol has
  said since v1.0.0 that "if `boot_count` differs from the server's last-known
  value, a full FAT re-sync follows", and `FysetcTcpServer` has always set
  `needs_full_sync` on that condition. Nothing ever read the flag. That is why a
  power cycle did not already invalidate the cached FAT: the mechanism was
  specified, the detection was built, and the wire between them was missing.
  New `takeFullSyncFlag()` reads and clears it, and `ensureFat()` consumes it.

  Read-and-clear rather than a getter on purpose: the flag stays set for the life
  of a connection, so a consumer that only peeked would discard a perfectly good
  FAT on every burst cycle instead of once on reconnect.

  Kept alongside the session check because they are different signals.
  `boot_count` means the board rebooted or lost power. `session_id` means the
  connection is new, which also covers a WiFi blip or a card swapped while the
  board kept running. Re-reading costs milliseconds, so the safer superset is
  effectively free.
- `FAT32 initialized (@ sectors/cluster)` printed the sectors-per-cluster
  `uint8_t` as a character rather than a number. 64 rendered as `@`.

## [4.9.6] - 2026-08-07: a log the user can actually send, and a card you can reconfigure without pulling it

### Added
- **A support log the user can actually send.** Until now there was no log file
  anywhere. `hms_cpap` wrote to stdout and stderr, and on Windows the tray
  starts it with `CreateNoWindow`, redirects stderr only, and keeps the last 40
  lines in memory purely to fill the crash dialog. So a user asked for "the log"
  had nothing to send: the output had already been discarded by the time anyone
  thought to ask. Everything printed is now also written to `hms-cpap.log`,
  rotated at 5 MB with 3 kept, next to the program when that folder is writable
  (which is the normal Windows per-user install, `%LOCALAPPDATA%\Programs\HMS-CPAP`)
  and otherwise beside `config.json`. New `logging` config block
  (`enabled`, `file`, `max_mb`, `keep`) with a Settings section, and the path is
  printed at startup so it never has to be guessed.

  Implemented as a file descriptor tee rather than by swapping the `std::cout`
  streambuf, because this program logs three different ways: most of it through
  `std::cout`/`std::cerr`, the MQTT module through spdlog, and the web server
  through trantor, and the latter two write to the stdout `FILE*` directly. A
  streambuf swap would have captured one of the three and produced a log that
  looks complete while missing the web server's complaints, which is worse than
  having none. Console output is left untouched, so running in a terminal still
  shows output and journald still receives it on a systemd install.

- **Device settings can be pushed to a Fysetc over TCP** (`MSG_CONFIG` 0x60 /
  `MSG_CONFIG_ACK` 0x61, `FysetcTcpServer::setConfig`). The SD WiFi Pro has no
  USB, so once the card is in the machine there was no way to change a setting
  without pulling it out, putting it in a reader and reflashing, which costs a
  night per value tried. One setting per message, so the device never applies a
  half-understood batch. The first key is `SD_FREQ_KHZ`: the firmware hardcoded
  40 MHz, which is aggressive across an analog MUX and a glued-on SD adapter,
  and there was no evidence about where it stops being reliable under
  contention with the CPAP. The device stores the value and reboots to apply
  it, because during a session the SDMMC host is initialised and the card handle
  is live, so re-clocking in place would mean tearing that down while the CPAP
  may be mid-write. Purely additive: the device only ever sends `CONFIG_ACK` in
  reply to a `CONFIG` it received, so an install that never calls `setConfig()`
  sees exactly the traffic it saw before.

## [4.9.5] - 2026-08-06: a setting written outside the braces is an error, not a silence

### Fixed
- **A key written past the closing brace was accepted and discarded.** Reported
  by a customer who was told to add `archive_dir` "inside the outer { }" and put
  it one line too low, just after the root object ended. `AppConfig::loadFile()`
  read the file with `f >> j`, and nlohmann's `operator>>` parses ONE value and
  leaves the rest of the stream alone, so the file loaded cleanly, the setting
  simply did not exist, and nothing logged a word about it. He restarted into
  the same empty archive folder and reasonably concluded the program was
  broken. Now parsed with `nlohmann::json::parse()`, which requires the whole
  file to be the object and reports the offending line and column. Worth stating
  plainly because the failure was invisible from the inside: the config looked
  valid, because it was valid, and the user's edit was not in it.
- **An unreadable config is no longer mistaken for a first run.** `load()`
  returned the same `false` for "no file" and "file I cannot parse", and
  `main.cpp` then ran `if (!config_existed) config.save(config_path)` beneath a
  comment reading "don't overwrite user's config". One stray character was
  therefore enough to replace a working configuration with defaults, taking
  `device_id` and the entire wizard result with it. New
  `AppConfig::LoadStatus { Ok, Missing, Invalid }` and
  `loadFile(path, config, &error)` separate them; `load()` remains as a wrapper
  for callers that only ask whether they got a config. Startup refuses on
  `Invalid`, naming the path, the parser's message and the fact that the file
  was left untouched, and returns before reaching the save. The Windows tray
  runs `--preflight` before every launch and shows its report, so this arrives
  as a dialog naming the line rather than as a program that will not start.

## [4.9.4] - 2026-08-05: every setting, for every mode, in the Settings page

### Added
- **The Settings page now covers the whole configuration** (SDD-012). 26 of the
  63 settable keys had no field, so changing them meant editing
  `~/.hms-cpap/config.json` by hand. The one that hurt most was `archive_dir`:
  the Mule and Miner path requires it, and it was reachable only during the
  first-run wizard, so an onboarded user could not move where their nights land.
  It now appears for every source, alongside four sections that previously had
  no UI at all (Fysetc, Agent, Sleep Stage, CpapDash Cloud) and the loose keys
  `llm.max_tokens`, `llm.prompt_file`, `mqtt.client_id`, `sleephq.quiet_minutes`,
  `web_port` and `static_dir`.
- **Saved and "in effect" are now told apart.** `PUT /api/config` only ever
  re-applied the burst collector and the cloud mirror; everything else reached
  the file and never the running service, with no hint that a restart was owed.
  Fields that require one are marked, and a save that touches one raises a
  banner naming what changed, with a Restart now button. New endpoint
  `POST /api/config/restart` performs it, reusing the wizard's existing
  supervised/re-exec logic rather than a second copy. Where the process cannot
  restart itself, it says so instead of spinning.
- Changing the web port moves the open tab to the new port once the service
  answers there, rather than leaving a dead page behind.

### Fixed
- **A downloading source with no archive directory now says so** (ticket 67).
  `PreflightService::run()` only validated `archive_dir` when a value was
  already set, so the empty case, which is the one that breaks things, produced
  no check and no log line. `main.cpp` skips exporting `CPAP_ARCHIVE_DIR` for an
  empty value, so OSCAR archiving and SleepHQ export both switched themselves
  off while the dashboard kept filling in normally, which reads as data loss
  rather than a missing setting. Startup, `--preflight`, the desktop shell and
  the systemd `ExecStartPre` now all report it with the cause and the remedy,
  and the Settings field is marked required and explains itself when empty.
  Warning, not fatal: a bad path stops ingestion, never the dashboard that
  explains it. `local` and `lowenstein` read files in place and are exempt.
- **`archive_dir` changes now apply without a restart.** It is not part of the
  burst collector's config snapshot, so `markConfigDirty()` could not carry it;
  consumers read `CPAP_ARCHIVE_DIR` through ConfigManager, which `main.cpp` set
  once at startup. It is now re-exported on change and applies on the next burst.
- **`static_dir`, `mqtt.client_id` and `llm.prompt_file` are returned by
  `GET /api/config`.** `save()` had always written them but `toJson()` never
  emitted them. Harmless while nothing rendered them; once Settings did, they
  would have read back empty and saving the form would have overwritten real
  values.
- **Changing only the MQTT client ID now takes effect.** It was copied into the
  rebuilt client but left out of the comparison that decides whether to rebuild,
  so it did nothing until some other MQTT field also changed.
- **A database change no longer half-applies.** `reloadConfig()` swapped the
  burst collector's handle while `main.cpp` hands a separate connection to each
  other subsystem, none of which were rebuilt. Nights were written to the new
  database while the dashboard still read the old one, which looks like data
  loss rather than a misconfiguration. Every consumer now stays on the same
  database until the process restarts, which is what the Settings page says.

## [4.9.3] - 2026-08-05: the night that finally reaches the disk

### Fixed
- **A settled night now reaches the archive** (SDD-011, ticket 67). Skipping the
  download for a session whose files had stopped changing also skipped the
  archive step, because that step sits below the "nothing downloaded" early
  return. A session that went stable while still missing from disk could
  therefore never be archived, on any future burst: the only code that writes
  the archive was behind a branch that would never be taken for it again. The
  night stayed visible in the dashboard, because it was in SQLite, while OSCAR,
  the zip export and SleepHQ export all silently had nothing to read. The skip
  now requires the files to be present and non-empty under
  `<CPAP_ARCHIVE_DIR>/DATALOG/<date>`, and a settled night that is missing is
  fetched once to repair it. `captureCardResidue` (Identification.*, SETTINGS/,
  Journal.dat) was stranded by the same return and is fixed with it. Affects
  ezShare and Fysetc; local mode reads from disk and never archived.

## [4.9.2] - 2026-08-04: the card root, and local nights that can settle

### Changed
- **`local_dir` now means the SD card ROOT, not `DATALOG`** (SDD-010). `STR.edf`
  and `DATALOG/` are siblings at the root of a ResMed card, so that is the one
  layout the code depends on. STR is resolved at the root and nowhere else; the
  old fallback that searched inside `DATALOG` is gone, because ResMed never
  writes STR there and all it ever did was make a misconfigured path look like
  missing data. Applies everywhere, including `--reparse`.

  **This is a breaking configuration change.** A `local_dir` pointed at
  `DATALOG` is now refused rather than silently repaired: hms-cpap imports
  nothing, keeps serving the nights already in the database, and shows a red
  banner naming the folder to switch to. `--backfill` takes a path to a file and
  is unaffected. Lowenstein/Prisma trees are exempt, since they have no
  `DATALOG` at all.

### Added
- **Partial nights in local mode** (SDD-010, extending SDD-008). Local and SMB
  nights now join the folder ledger, so a night whose transfer settles without
  its `STR.edf` reports **Partial** instead of Complete-with-short-metrics, and
  its metrics and LLM summary are suppressed until the STR arrives. Previously
  `isNightPartial()` opted local mode out entirely on the assumption that a
  filesystem source cannot stall, which is untrue for amanuense: it streams from the
  CPAP into the share long after therapy ends. Lowenstein stays out of the
  ledger deliberately: it has no `STR.edf`, so an armed debt could never clear.
- `GET /api/capabilities` reports `config_error` (layout, path, problem, remedy)
  when the local folder is misconfigured, and the UI carries an app-wide banner.
- **The two most recent stored sessions are always re-checked**, on every source.
  Re-checking used to be anchored entirely on the current date: today's folder,
  or a session started within 48 hours. On a card that stops being written to, or
  an archive copied once off an old SD card, nothing matches either test, so no
  folder is ever observed a second time. Settling needs two observations of the
  same signature, so those nights sat at `Live` forever and could never resolve
  to Complete or Partial. Anchoring on what is persisted rather than on the clock
  is how hms-cpapdash keeps its dashboard populated regardless of data age. New
  `IDatabase::getNthLatestSessionStart()`; the change is additive, so the
  existing today/48h rules are untouched.

## [4.9.1] - 2026-08-04: the events table that cannot disappear

### Added
- **Events page** (SDD-009, support ticket 67). A searchable table of every
  respiratory event across all nights, read straight from `cpap_events`:
  filter by date range, event type, and minimum duration; rows link to the
  night's detail page. Unlike the dashboard's breakdown card this does not
  depend on `cpap_daily_summary`, so a missing STR cannot make it disappear.
  New endpoint: `GET /api/events`.

## [4.9.0] - 2026-08-04: O2-only nights are visible, and numeric dates land on the right month

### Added
- **Nights that exist only as an O2 recording now appear in the sessions
  list** (support ticket 67). A CSV upload for a night with no CPAP session
  used to import successfully and then have no UI surface at all: the
  sessions list is built from CPAP sessions and is the only route to the
  detail page, so the recording was invisible and the upload looked
  rejected. Those nights now get their own row, marked "O2 only" with SpO2
  and heart rate but no machine columns, and the detail page renders the
  oximetry charts without a CPAP session behind them.
- A golden-corpus convention for oximetry CSV exports
  (`tests/fixtures/oximetry_csv/README.md`): the Wellue apps have no stable
  export format, so real user files get pinned as fixtures instead of
  re-deriving the contract from memory each time it breaks.

### Fixed
- **Two more signals for ambiguous numeric CSV dates.** A US export where
  every date component is 12 or below and the filename stamp is gone parsed
  day-first, so `07/05/2026` filed under the 7th of May and July uploads
  looked like they were being refused (support ticket 67, follow-up to
  [issue #17](https://github.com/hms-homelab/hms-cpap/issues/17)). A
  midnight crossing inside the file now settles the order (only the day can
  tick up by one overnight), and failing that, a 12-hour AM/PM clock implies
  a US-style locale and therefore month-first. Files that resolve by the
  existing rules are unaffected.
- **Re-uploading a corrected O2 CSV now corrects the night on PostgreSQL.**
  The upsert kept the originally stored `start_time` (and `sample_interval`,
  `cpap_session_date`) on conflict, and 4.7.3 made `start_time` the source
  of the night assignment, so a misfiled recording could never be fixed by
  uploading again. SQLite and MySQL already updated those columns.
- **The dashboard and session-detail LIVE banners now follow the same
  night state as the sessions list.** SDD-008 tightened the list's live
  test to the transfer ledger but left both banners on the old
  open-session test, so they could keep blinking green after the list had
  moved on to Partial or Done.

## [4.8.2] - 2026-08-03: PostgreSQL can read its own data again

### Fixed
- **Every read the web layer makes was returning nothing on PostgreSQL, since
  4.6.3** ([issue #18](https://github.com/hms-homelab/hms-cpap/issues/18)).
  `IDatabase::executeQuery` is the one method on that interface with a default
  body rather than being pure virtual, and its default returns an empty array.
  4.6.3 switched every database handle in `main.cpp` from `PostgresDatabase`
  (which implements it) to the shared factory, which builds `DatabaseService`
  (which did not). So the collector kept writing correctly while every reader
  got `[]`, and nothing logged an error because nothing failed.
  - This was never a data problem. The rows were in PostgreSQL the whole time
    and are visible again on upgrade. There is nothing to re-import and no
    migration; if you deleted and re-added data trying to fix this, that was
    not the cause.
  - SQLite and MySQL were never affected. Both implement the method.
  - It is wider than the dashboard. On PostgreSQL this also silently emptied
    **PDF reports**, **CpapDash cloud sync**, **ML training data** and **live
    sleep staging**, all of which read through the same call. Worth re-checking
    anything you concluded from those between 4.6.3 and 4.8.1.
- **Wellue O2 Ring exports with numeric dates imported as "no O2 data found"**
  ([issue #17](https://github.com/hms-homelab/hms-cpap/issues/17)). The parser
  accepted only month-name timestamps (`06:53:07 Apr 12 2026`), but the Wellue
  app follows the phone's locale and also writes `21:56:34 02/08/2026`. Every
  row failed to parse, the session came out empty, and the upload was rejected
  as unreadable, for a file other tools accept.
  - Day-first vs month-first is resolved in the only order that can be right:
    a component above 12 settles it outright; otherwise the export filename's
    own timestamp is checked against the first row, since Wellue names the file
    after the first sample; failing both, day-first.

### Changed
- The oximetry `device_id` is now a single named constant instead of the same
  string literal written out at nine call sites in eight files. A mismatch
  between any writer and any reader would have produced an empty chart with
  nothing logged, which is the same silent-empty failure as #18. Deliberately
  NOT merged with the BLE name-match list (which matches what a ring
  advertises) or the `o2ring` key in config.json (a file-format contract).

## [4.8.1] - 2026-08-02: your configuration survives a restart, and the dashboard stops going blank

Both halves of [issue #16](https://github.com/hms-homelab/hms-cpap/issues/16),
where Docker setup was completed, data imported, and then the next start came
back to the setup wizard with an empty dashboard. They turned out to be two
unrelated bugs that happened to land on the same user.

### Fixed
- **`config.json` no longer lives in the container's writable layer.** It
  resolved under `$HOME`, which in an image is not a volume, so
  `docker compose down` destroyed it, along with `setup_complete` and every
  answer given to the setup wizard. The next start came up with defaults and
  demanded setup again. The image now keeps it in `/config` and declares that a
  volume, and `docker-compose.yml` mounts a named volume there.
  - The location is `HMS_CPAP_DATA_DIR` if set, otherwise `~/.hms-cpap` as
    before, so native installs are unaffected.
  - An existing `~/.hms-cpap/config.json` is migrated into the new location
    once, rather than being ignored in favour of a fresh one. Anyone who
    bind-mounted the home directory to work around this keeps their setup.
- **The dashboard is populated even when `STR.edf` is not reachable.**
  `cpap_daily_summary` is the only table the dashboard reads, and for ResMed the
  only thing that ever wrote it was `STR.edf`. Mount `DATALOG` instead of the SD
  card root that holds `STR.edf` beside it, an easy and reasonable mistake,
  and every session parsed, saved and listed correctly while the dashboard
  stayed empty. That reads as "it imported my data and then lost it".
  - When STR is unavailable the summary is now derived from the sessions
    themselves, via the aggregation that Lowenstein devices (which have no STR
    at all) already used.
  - STR remains preferred and upserts over the derived rows the moment it
    appears: it carries the machine's own nightly aggregates (mask on/off
    pairs, leak percentiles, therapy mode) that sessions alone cannot supply.
  - The same gap existed in the backfill, which logged "dashboard will be empty"
    and finished reporting success.
  - Both log lines now say what is being done about it, and name the SD card
    root as the mount that gives full detail.

## [4.8.0] - 2026-07-31: a desktop app for Windows, and configuration that fails honestly

### Added
- **CpapDash Desktop for Windows (SDD-005 phase 3).** An installer and a tray
  icon, so a private local install no longer means a zip and a terminal. The
  shell supervises `hms_cpap`, opens the dashboard, triggers a sync, and offers
  Start at Login. Per-user install, so nothing prompts for elevation.
  - The child runs inside a Windows **Job Object**, so it cannot outlive the
    tray even when the tray is force-killed. Without that, an orphan holds port
    8893 and the NEXT launch fails blaming a conflict we caused ourselves.
  - Uninstalling removes the program and the Run key and **never touches
    `~/.hms-cpap`**, which is the user's entire therapy history.
- **Start automatically, on every platform.** A LaunchAgent or LaunchDaemon on
  macOS, systemd user and system units on Linux, and the Run key on Windows.
  The boot services pin both the account and `HOME`: without that a daemon runs
  as root, resolves `~/.hms-cpap` somewhere the user cannot see, and builds a
  second empty database that looks exactly like data loss.
- **`hms_cpap --preflight`.** Validates the data directory, the web port, the
  database credentials and the source folder, and reports what is wrong AND what
  to change. Startup refuses to boot on a fatal failure, systemd runs it as
  `ExecStartPre`, and the installer runs it as its last step, so one
  implementation answers for every launcher.

### Changed
- **Configuration errors are found up front, not through retries.** A busy port,
  a wrong password and an unwritable folder do not become correct on a second
  attempt, so nothing retries them. The tray and both systemd units now report
  the cause and stop. The systemd units previously retried a failing
  `ExecStartPre` ELEVEN times in 27 seconds and kept going, because attempts
  spaced 5s apart never fill the default 10s start-limit window.

### Fixed
- **PostgreSQL could not open its own database from the wizard.** Utility
  statements take no bind parameters, so `CREATE ROLE ... PASSWORD $1` was a
  syntax error; the password is now escaped by the driver. `CREATEROLE` is also
  checked before existence, so pointing at an existing user no longer fails.
- **MSVC build breaks** that no macOS or Linux build could catch:
  `CpapController::sync_` declared inside a POSIX-only block, and a bare
  `<mysql.h>` where the client headers live in three different places.

### Testing
- The Windows installer is now **run**, not merely built: install, layout, Run
  key, preflight passing and failing, the tray serving `/health`, no orphaned
  child after either a force-kill or a normal close, and an uninstall that
  leaves the data directory intact.
- `QueryService` gained cover for all thirteen read paths, including every one
  against an empty database, which is what a fresh install actually hits.
  Coverage 78.0% to 80.3%.

## [4.7.3] - 2026-07-30: cover the oximetry night assignment

### Added
- **`QueryService` is now in the test binary.** It was excluded along with the
  rest of `src/web`, but it pulls in no Drogon, only `IDatabase`, `SqlDialect`
  and jsoncpp, so its read queries run against a temp SQLite file exactly like
  the database tests do. It hand-builds SQL for three dialects, which is
  precisely the code that should not be uncovered: that is how an unnarrowed
  `OR` shipped and served every recording on two consecutive nights.
- **Seven tests for oximetry night assignment**
  (`tests/web/test_QueryService_oximetry.cpp`), pinning the rule that a
  recording belongs to exactly one night, `date(start_time - 12 hours)`:
  an after-midnight recording files under the previous evening and is *not*
  also served for its own calendar date; recordings either side of midnight
  group into one night; noon is the boundary; the filename no longer
  influences the night; and a night with no recordings stays empty instead of
  borrowing from a neighbour.

  Verified as real regression cover rather than assumed: rebuilt against the
  pre-fix query, four of the seven fail, including the after-midnight case.

## [4.7.2] - 2026-07-30: an oximetry recording belongs to one night, not two

### Fixed
- **Every SpO2 recording was shown on two consecutive nights.** Opening one
  night and then the next showed the identical trace on both, so an imported
  CSV looked like it had been imported twice. Reported by an owner against the
  CSV upload, but it was never CSV-specific: BLE `.vld` sessions duplicated the
  same way, and it affected every session rather than an edge case.

  `getSessionOximetry` matched a session if *any* of six predicates held:
  `cpap_session_date` equal to the requested night **or the next one**, plus
  four `filename LIKE` patterns against both dates, one of which matched the
  date anywhere in the name. The widening was there because the ring labels a
  night with the morning's date, but nothing ever narrowed it back down, so a
  session dated the 6th was returned for both the night of the 5th and the
  night of the 6th.

  It now derives the night the same way everything else does,
  `date(start_time - 12 hours)` via `sql::sleepDay`, which yields exactly one
  night per recording and the same one the therapy chart uses. A 04:56 AM
  recording files under the previous evening, as it should. Verified against a
  real database: the session that previously returned its 4,964 samples for
  both the 5th and the 6th now returns them only for the 5th.

  This also drops the filename matching entirely, which mattered because
  `cpap_session_date` is empty on every `live_*.vld` row — those sessions were
  relying on `LIKE` alone to be found.

## [4.7.1] - 2026-07-30: first-run wizard database step, and the BLE scan stops being O2Ring-only

### Added
- **First-run wizard: database step and apply/restart (SDD-006 phase 2).**
  Setting up a private install no longer needs a text editor. The wizard now
  asks where the data should live before asking where it comes from, defaulting
  to the built in file and expanding to PostgreSQL or MySQL only if asked.
  - `POST /api/setup/test-db` connects and reports whether the target already
    holds sessions, so the wizard can say "this database already holds 412
    sessions, they will be reused" instead of leaving someone to guess whether
    they are merging into another person's data. It does NOT go through
    `IDatabase::connect()`, which creates and migrates the schema as a side
    effect: a typo in the database name would otherwise silently create twenty
    tables in whatever the user actually pointed at.
  - `POST /api/setup/create-db` provisions the database and its owner using
    administrator credentials that are request-scoped, never written to
    `config.json`, never returned and never logged. It then reconnects as the
    ordinary user, because a successful `CREATE DATABASE` followed by a failed
    `GRANT` otherwise looks like success and fails at first boot.
  - Identifiers are whitelisted (`letters, digits, underscore, not starting with
    a digit, at most 63 characters`) before interpolation, because neither
    engine accepts a bound parameter for the target of `CREATE DATABASE`.
    Passwords are always bound, never inlined. The MySQL grant is `@'%'` rather
    than `@'localhost'`: the whole point of the step is pointing at a database on
    another box, and a localhost grant authenticates during setup and then fails
    from the app host.
  - `POST /api/setup/apply` writes the config, marks setup complete, answers
    `202` and only THEN restarts, so the response is not lost with the process.
    A database change cannot be hot-reloaded, and pretending otherwise is the
    single biggest source of "it says configured but shows nothing".
  - All three refuse once `setup_complete` is true, so a finished install does
    not leave database provisioning exposed on the LAN forever.
  - The wizard only ever offers backends this build was actually compiled with.

### Fixed
- **The BLE scan only ever recognised one oximeter model.** `O2RingBleClient`
  matched a hardcoded `"O2Ring"` substring in two duplicated places, so every
  other device in the same family was invisible even though they all speak the
  identical GATT profile we already implement. It now matches the whole
  Viatom/Wellue line (`o2ring`, `checkme`, `checko2`, `viatom`, `wellue`,
  `sleepu`, `oxyring`, `band-wu`) case-insensitively, with a fallback to the
  advertised service UUID from BlueZ's `Device1.UUIDs` for models that drop
  their name from adverts once paired. Both call sites now share one
  `deviceMatches()` helper instead of carrying the same predicate twice.

  `band-wu` is the Checkme O2 Ultra. Confirmed from an owner's nRF Connect
  dump that it advertises as `Band-WU NNNN`, matching neither "checkme" nor
  anything else we looked for, and that its advertisement carries only 16-bit
  Heart Rate (`180D`) — the Viatom 128-bit service is a *connected* service
  and never appears in the advert, so the UUID fallback cannot see it either
  and the name is the only hook. Kept specific rather than a bare `band`,
  which would match any fitness tracker in range and have us connect to a
  stranger's device only to fail GATT discovery against it.

  Whether the Ultra's command set above that transport matches our block
  reads is still unverified against real hardware.

- **PostgreSQL never created its own core schema.** SQLite and MySQL both build
  their whole schema in `connect()`; this backend only ran incremental
  migrations, and its core tables lived in `scripts/schema.sql`, which nothing
  ships and nothing applies. Pointing at a FRESH PostgreSQL database therefore
  produced an install that connected happily, answered every read endpoint, and
  had no `cpap_sessions` to write to. That stayed invisible for as long as every
  PostgreSQL user ran that file by hand; the wizard's "create it for me" removes
  that step, so the gap would have become the default experience.

- **Cloud sync settings never reached the running service.**
  `CpapDashSyncService` took its settings once, in `main.cpp`, and nothing
  re-applied them. A token pasted into the Settings page updated the file and
  the in-memory config but not the live service, so the next sync still used the
  old one. The first-run wizard's restart hid this; the Settings page does not
  restart, so it did not.

- **First-run wizard: advanced options and start at login (SDD-006 phases 3-4).**
  The wizard is now the whole setup path, not just the database half.
  - `archive_dir` is a real config field with a `CPAP_ARCHIVE_DIR` env fallback,
    so anyone already exporting that keeps working. Choosing the Mule and Miner
    REQUIRES it, because the bridge hands over raw files that have to land
    somewhere before anything can parse them, and until now it was reachable
    only as an env var the wizard could not write.
  - An advanced step for MQTT, the LLM summaries, ML insights and the optional
    CpapDash mirror. Every group defaults OFF and is sent only when switched on,
    so an untouched section never overwrites what an upgrading user already has.
  - **Start at login**, which is the piece that makes a local install survive a
    reboot: a LaunchAgent on macOS, a systemd USER unit on Linux
    (`WantedBy=default.target`, because a user unit wanted by
    `multi-user.target` silently never runs). It starts at LOGIN, not at boot,
    and the wizard says so rather than implying otherwise. Under the SDD-005
    desktop shell the wizard reports "managed by CpapDash Desktop" and refuses,
    instead of installing a second entry racing the first.

- **Partial sessions (SDD-008).** A transfer from the Mule and Miner that starts
  and does not finish used to leave the night showing as live forever:
  `BurstCollectorService` closed a session exactly one way, when the checkpoint
  files stopped changing, and had no branch for the TRANSFER failing rather than
  the therapy continuing. The night is now reported honestly as **partial**.
  - New `cpap_sync_folders` ledger on **all three backends**, one row per date
    folder, plus every column in `MySQLDatabase::migrateSchema()`. The
    transition logic is a pure state machine with no DB, no clock and no I/O.
  - **No grace windows anywhere**, by decision. State advances only on observed
    facts: a stable signature, files stored, an STR parsed. An unreachable card
    simply does not advance the state, which is the honest answer.
  - Re-arming the STR/sidecar debt is **bounded** at the same signature. Upstream
    measured 339 re-pulls of one folder in three days without that bound.
  - Metrics and the LLM summary are **suppressed** for an incomplete night, which
    publishes only the partial fact. A truncated night's AHI and usage hours are
    wrong rather than uncertain, MQTT values are retained so Home Assistant keeps
    them in history, and both are hard to retract.
  - Partial nights are **excluded from compliance and trend aggregates** and shown
    with a badge instead. A stalled transfer undercounts usage hours, so
    including one can report someone below the 4-hour threshold on a night they
    actually met it.
  - Partial is never terminal: the night clears itself when its STR arrives.

- **The close edge never refetched the sidecars.** When every checkpoint file was
  unchanged the collector marked the session complete and returned without
  downloading anything, so an EVE or CSL file that grew inside a single KB
  bucket after the last checkpoint change was never pulled again and its events
  were lost silently. ezShare listings are KB-rounded, so a size comparison
  cannot see that growth. The sidecars are now refetched on close, in full from
  offset 0 -- never a ranged request, because an offset at or past the card's
  real EOF hangs the ezShare.

## [4.7.0] - 2026-07-30

### Added
- **Cleaning schedules (SDD-007).** Supplies answer when to *replace* a mask;
  nothing answered when to *wash* one, which is the daily and weekly half of
  CPAP care and the part people actually skip. Replacement and cleaning stay
  separate concepts on purpose: a mask is replaced every 90 days and wiped every
  day, and one interval cannot mean both.
  - Two tables and seven seeded presets on **all three backends**, with the
    catalog and the task keys taken verbatim from the cloud's SDD-043 so a user
    running both stacks sees one vocabulary.
  - `computeCleaningStatus` is ported from `hms-cpapdash-api` unchanged apart
    from the namespace, and its tests are that suite's vectors copied verbatim.
    Three implementations of this function now exist (the cloud's, this one, the
    Dart port in the phone app) and nothing but shared vectors stops them
    drifting into disagreeing about when a mask is dirty.
  - Seven local routes under `/api/cleaning`, mirroring the equipment surface.
    `status` is computed on read and never stored, exactly like supply wear.
    `/suggest` only offers what the setup actually holds, so a profile with no
    humidifier gets no water-tub tasks, and is idempotent on
    `(profile, task_key)`.
  - **Home Assistant sensors.** There is no phone and no notification planner
    here, so HA entities *are* the reminder mechanism: one retained sensor per
    enabled task plus a household-wide "Cleaning Due" binary sensor. This
    deliberately does less than the cloud spec, which fires notifications from
    the app's scheduler. hms-cpap publishes state and stops; when to be nudged
    is an automation the user owns.
  - **Optional cloud mirror**, against the new `POST /v1/cleaning/sync`
    (hms-cpapdash-api v2026.12.0). A second exchange with its own cursor, run
    after the equipment one because a task references a profile and the only
    shared handle is `client_uuid`, which the profile acquires during that pass.
  - A **Cleaning section** on the equipment page, below Accessories inside the
    selected setup's panel, reusing the existing wear colours so "due" reads in
    the same red as an overdue supply.

- **The first-run wizard is reachable (SDD-006 phase 1).** It had shipped a
  while ago and almost nobody could get to it.
  - `static_dir` defaulted to `./static/browser`, relative to the working
    directory, so double-clicking the binary anywhere other than its own folder
    served no UI at all. That one default made every other part of setup
    unreachable. It now resolves beside the executable, with the old value kept
    as a fallback and an explicit config value still winning.
  - `setup_complete` had been written since the wizard landed and was never read
    by anything, so a first-run user got an empty dashboard and no hint that
    configuration existed. A route guard now sends them to `/setup`.
  - On a genuine first run the binary opens the wizard rather than printing a
    URL to a terminal nobody is reading. Suppressed by `--no-browser`, under a
    supervising shell, and when not attached to a user session, so Docker and
    systemd never try.
  - `GET /api/capabilities` reports which storage backends the build actually
    has. Since 4.6.3 a config naming an uncompiled backend refuses to boot,
    which is correct and a miserable way to end a wizard.

### Fixed
- **`auto_sync` never fired, for anything.** `markDirty()` existed, was
  documented, and was called by nothing, so the debounce could never trigger and
  the only working path was the explicit `POST /api/equipment/cloud-sync`. Every
  mutation that changes mirrored data now marks the mirror stale. This affected
  equipment too, not only the tables this release adds.
- **Cleaning tasks were pushed to the cloud without a `client_uuid`.** The
  backfill covered profiles and items and silently skipped the new table, so a
  task went up with an empty uuid, came back with one, and the apply loop had
  nothing to match it to. Pushing looked perfectly healthy while nothing the
  cloud changed could ever come back down. Found by running the two services
  against each other over real HTTP, which no unit test could have done.
- **MSVC could not compile `DeviceDiscoveryService`**: it cast a `select()`
  timeout through `suseconds_t`, which Windows does not have.
- **`requestSyncNow` and `syncNowOutcomeString` were stranded** inside the
  `#ifndef _WIN32` block that exists for the Fysetc TCP server, so they vanished
  on MSVC and the controller failed to link. Their own unit tests could not
  catch it: they only ever ran where the guard was satisfied.
- **The Docker image build missed `third_party/`**, so it failed on a missing
  `mdns.h` while the native build, which has a full checkout, succeeded.
- MySQL on MSVC now links through vcpkg's exported target rather than a bare
  library path, which left ten `ZSTD_*` symbols unresolved.

## [4.6.3] - 2026-07-29

### Fixed
- **`database.type = "mysql"` wrote to MySQL and read from SQLite.** `main.cpp`
  hand-rolled backend selection in five places (the collector's DB, plus the
  separate connections for the web layer, reports, ML and backfill) and every
  one had only a `postgresql` branch, so `mysql` fell through to the SQLite
  default. Meanwhile `BurstCollectorService` used `makeDatabaseFromConfig()`,
  which honours `DB_TYPE` correctly. The collector therefore filled MySQL while
  every reader looked at a SQLite file it had just created, and the dashboard
  stayed permanently empty. All five sites now go through the factory, and
  startup refuses to continue when a requested non-SQLite backend silently
  downgraded, rather than logging therapy data somewhere the user never looks.

- **Saving any setting from the web UI destroyed the CpapDash sync token and
  the whole Fysetc block.** `AppConfig::save()` emitted the `cpapdash` object
  twice, the second time with the token masked to `"********"`, so the mask
  landed on disk and the next load read it back as the literal token. The same
  function never wrote the `fysetc` block that `load()` reads, so a UI save
  silently discarded it. Redaction now happens only in `toJson()`, which
  answers the API; `save()` persists secrets verbatim.

- **`GET /api/config` hid the `cpapdash` and `fysetc` sections entirely**, and
  `PUT /api/config` could not write `agent`, `sleep_stage`, `cpapdash`,
  `fysetc` or `web_port`. Cloud sync and Fysetc TCP were unreachable from the
  UI even though both were fully implemented.

- **Oximetry timestamps were shifted by the host's UTC offset.** Every
  timestamp column in this schema holds bare local wall clock, reached by a
  matched parse/render pair: CPAP goes `mktime` → `localtime`, and the oximetry
  parsers deliberately read the ring's printed time *as if* UTC (`timegm`), so
  they need a `gmtime` render. They were being written with `localtime`
  instead, so on an EDT host a ring row reading `23:00` was stored as `19:00`.
  Aggregates, MQTT sensors, PDF reports and range summaries were unaffected
  (delta-based, and oximetry is correlated to CPAP by date, not by timestamp),
  but the session-detail view drew the SpO2 and heart-rate charts four hours
  (five in winter) away from the flow and pressure charts for the same night.
  On PostgreSQL the samples disagreed with their own session header inside one
  table, because the header used `gmtime` and the sample loop used `localtime`.
  SQLite's live path had the mirror-image bug: `datetime('now')` is UTC there,
  so live samples were skewed the other way.
  This never showed up in the cloud because `mktime` and `timegm` are identical
  on a UTC host; it only affected local, non-UTC installs.
  **Existing oximetry rows written before this release stay shifted.** The
  offset in force at ingest was never recorded, so DST makes a blind arithmetic
  correction unreliable. Re-upload the original Wellue CSV or `.vld` files via
  `/upload`, which upserts on filename and so replaces rather than duplicates.

- **MySQL never gained columns added by later releases.** The backend's only
  schema management was `CREATE TABLE IF NOT EXISTS`, which is a no-op on a
  table that already exists, and it had no `ALTER TABLE` anywhere. An install
  created by an older build kept its original shape forever and every read of a
  newer column failed at runtime — the same failure class as 4.4.10. Added a
  `migrateSchema()` pass that runs on every connect, guarded by
  `information_schema` rather than `ADD COLUMN IF NOT EXISTS` (MariaDB supports
  that syntax, Oracle MySQL does not). Verified against a real four-column
  `cpap_sessions`: eleven columns restored, existing rows preserved, and a
  second start applies nothing.

- **MySQL truncated `checkpoint_files` at 256 bytes.** The JSON column was
  fetched with a binder capped to its inline buffer, so any night carrying more
  than a handful of files came back cut mid-key and parsed into garbage.

- **MySQL could not be built on macOS at all, and was silently disabled when
  it could not be found.** `MySQLDatabase.h` probed only `<mysql/mysql.h>` and
  `<mariadb/mysql.h>`, but pkg-config points `-I` straight at the directory
  holding `mysql.h`, so neither resolved under Homebrew; Debian only worked
  because `/usr/include` is always searched. Added a bare `<mysql.h>` probe, a
  `my_bool` shim for Oracle MySQL 8+ (which removed the typedef), and replaced
  a `std::vector<my_bool>` whose `vector<bool>` specialisation has no
  addressable element for `MYSQL_BIND::is_null`. On the CMake side, a missing
  client used to leave `BUILD_WITH_MYSQL=ON` in the cache while `WITH_MYSQL`
  went undefined, producing a binary that accepted `database.type = "mysql"`
  and then refused to start; that is now a hard configure error.

- **The test binary linked a different MySQL client than the shipped binary.**
  `run_tests` used bare `-l` names and resolved to MariaDB Connector/C while
  `hms_cpap` linked `libmysqlclient`. The two have different TLS defaults, so
  the suite validated a library that does not ship and failed against a server
  the real binary connects to.

### Added
- **MySQL oximetry support.** `oximetry_sessions` and `oximetry_samples` were
  missing from the MySQL schema entirely, and `saveOximetrySession`,
  `oximetrySessionExists` and `saveLiveOximetrySample` were stubs that returned
  failure. `POST /api/upload/oximetry` now works on MySQL.
- **`getOximetrySummary`, `getOximetryRangeSummary`, `getOximetryNightlySpo2`
  and `getCheckpointFilesByFolder` on SQLite and MySQL.** All four were
  inline header stubs returning `{}` on both backends; only PostgreSQL
  implemented them. On SQLite — the default backend — this meant O2 Ring data
  was written and then never reached the oximetry MQTT sensors, the PDF
  reports or the daily aggregation, and the SleepHQ export guard treated every
  folder as unparsed and queued it. PostgreSQL's `DISTINCT ON` has no
  equivalent elsewhere, so MySQL ranks with a window function and SQLite relies
  on its bare-column-with-`MAX()` rule.
- **MySQL enabled in the native macOS and Windows CI builds**, with a
  find_path/find_library fallback for MSVC and vcpkg where pkg-config is absent.
- 54 new tests (1233 total): oximetry and checkpoint parity across SQLite and
  MySQL, a MySQL schema-drift guard, and `AppConfig` secret-redaction and
  section round-trip regressions.
- **LAN discovery of Mule and Miner units** (`GET /api/discover/devices`) plus
  **`POST /api/sync/now`** to force a single burst cycle, wired into the setup
  page so a new install can find its unit instead of being told to type in an
  IP. First step of SDD-005 (docs/SDD-005-desktop-app.md); the installer and
  menu-bar pieces of that spec are still to come.

### Changed
- MySQL no longer logs a deprecation warning and three duplicate-key errors on
  every single connect. `MYSQL_OPT_RECONNECT` is version-guarded (Oracle removed
  it in 8.4) and indexes are declared inline as `KEY`, since MySQL has no
  `CREATE INDEX IF NOT EXISTS`. Two of those indexes were dropped outright as
  redundant against `UNIQUE KEY uq_device_session`.

## [4.6.2] - 2026-07-23

### Fixed
- **Lowenstein dashboard trends (AHI, usage) were always empty (#14).**
  `cpap_daily_summary` — the table `getDashboard`/`getTrend`/`getStatistics`
  query exclusively, with no fallback — was only ever populated by
  `processSTRFile()` (`STR.edf`, ResMed-only). Lowenstein has no `STR.edf`, so
  the table was never written for that source: `ahi_trend`/`usage_trend` came
  back `[]` and `compliance_pct` was always `0`, even though `cpap_sessions` /
  `cpap_session_metrics` had full data all along (the session list worked
  fine, since it reads those tables directly).
  Added `IDatabase::aggregateDailySummaryFromSessions()` (SQLite, PostgreSQL,
  MySQL) — an idempotent upsert that re-derives `cpap_daily_summary` from
  `cpap_sessions` + `cpap_session_metrics`, grouped by sleep day
  (`session_start - 12h`), same self-healing philosophy as
  `saveSTRDailyRecords`. Wired into the Lowenstein burst cycle after sessions
  are saved each pass.
  `ahi` is a **duration-weighted average of each session's own stored `ahi`**,
  not re-derived by summing the typed event columns: the shared parser counts
  a further generic "unclassified apnea" event type that is folded into
  `ahi` but never persisted to any typed column, so reconstructing it from
  `obstructive_apneas + central_apneas + hypopneas + clear_airway_apneas`
  alone silently undercounts it (confirmed against real production data — a
  real session came back 15.31 vs. the true 25.25). `ai` is then `ahi - hi`
  so `AHI = AI + HI` still holds for the row.
  Pressure/leak/SpO2/EPR columns store `NULL` rather than `0` for now
  (`avg_mask_pressure`/`avg_spo2`/`avg_epr_pressure` are always `0` in
  `cpap_session_metrics` until #15 — WMEDF signal aggregation — lands).
  6 new SQLite tests, including a direct regression test for the AHI
  undercount above.

## [4.6.1] - 2026-07-23

### Fixed
- **AHI aggregation double-counted non-apnea events (#13).** The per-session
  `ahi` computed by the shared `cpapdash-parser` library (apneas + hypopneas
  only, fixed in parser v2026.1.3) was already correct, but every SQL
  aggregation query that groups multiple mask-on/off segments into one
  sleep-night row — `QueryService::getSessions` (`/api/sessions`) and the
  nightly/trend queries in all three DB backends (PostgreSQL, MySQL, SQLite)
  — recomputed AHI itself as `total_events * 3600 / duration`, reintroducing
  the same bug one layer up. This inflated AHI badly on Löwenstein Prisma
  SMART max sessions, which flag many non-apnea `RespEvent` types (snoring,
  flow limitation, Cheyne-Stokes). Fixed to sum
  `obstructive_apneas + central_apneas + hypopneas + clear_airway_apneas`
  instead of `total_events` in all affected queries. Self-healing: the
  affected event-type counters were always correct, so this corrects
  historical sessions automatically on next query — no reparse needed.

## [4.6.0] - 2026-07-19

### Added
- **SDD-004: equipment profiles and supply reminders.** A profile is a named
  setup that owns exactly one machine plus its accessories; wear is COMPUTED
  from the in-use date and the replacement interval, never stored. Ships across
  all three database engines (PostgreSQL, SQLite, MySQL) with matching schema
  scripts and a parameterised drift guard that fails the build when an engine
  and its `scripts/schema*.sql` disagree. The one-machine-per-profile rule is a
  partial unique index on PostgreSQL and SQLite; MySQL has no partial indexes,
  so there it rests on the controller guard.
- **Supply state in Home Assistant.** Each tracked accessory publishes retained
  `days_left` and `wear_percent` sensors plus a household-wide `supplies_due`
  binary sensor, via MQTT discovery, on the existing burst cycle. Machines and
  undated accessories are deliberately skipped: a sensor pinned at 0 forever is
  worse than no sensor.
- **Supply transition events.** Retained state cannot express "this just went
  overdue" — the value looks identical on the cycle it crossed and on every
  cycle after. State changes now also emit a non-retained message on
  `cpap/<device>/supplies/event` carrying `from`, `state`, `days_left` and
  `replace_by`, so an automation fires once per crossing instead of once per
  burst. Crossings back to `fresh` are emitted too, so an automation can clear
  what it raised. A first sighting is silent when fresh but announced when
  already overdue. The last state per entity persists to
  `~/.hms-cpap/supply_events.json` (write-then-rename) because the publisher is
  rebuilt every cycle; without it every cycle would look like a first sighting.
  The ledger is kept out of the database on purpose: it is local notification
  bookkeeping, and a column would sync it to the cloud and fight last-write-wins.
- **Optional CpapDash cloud mirror.** Off by default. When enabled with a token,
  equipment syncs against the CpapDash API with uuid-matched last-write-wins;
  local stays the source of truth either way. `POST /api/equipment/cloud-sync`
  triggers it on demand.
- **Equipment page** in the web UI: profile chips, per-item wear bars, inline
  editing, and a catalog-driven add row.

### Fixed
- **Windows build broke on the supply publisher.** `SupplyPublisher.cpp` calls
  `gmtime_r`, which does not exist on MSVC; every other caller includes
  `utils/TimeCompat.h` for the `gmtime_s`-backed shim and this one did not.
  Linux and the tests never noticed. Include added.
- **Cloud sync could silently discard a genuine edit.** Applying a row from the
  CpapDash cloud stamped `updated_at = now()` — the moment we MIRRORED the row,
  not the moment the user CHANGED it. That makes a copy outrank its own original
  under last-write-wins: device A edits at T1, device B mirrors it at T2, then A
  makes a real edit at T3 where T1 < T3 < T2, and B's untouched copy beats A's
  genuine edit, which is dropped with no error. Mirrored rows now carry the
  origin row's timestamp. The server already worked this way
  (`COALESCE(NULLIF($7,'')::timestamptz, NOW())` guarded by `updated_at <= $7`),
  so the two sides are now symmetric.
- **Sync never settled.** The push watermark advanced only as far as the newest
  row PUSHED, so rows APPLIED from the cloud stayed above it permanently and were
  pushed straight back on every sweep — a standing loop with `auto_sync` on.
  Applied rows now advance the watermark too. Preserving the timestamp alone did
  not fix this; both changes are required.
- **Malformed timestamps behaved differently on every engine.** Given a bad
  override string, SQLite stored it verbatim (`NULLIF(?,'')` only catches the
  EMPTY string), PostgreSQL threw on the `::timestamptz` cast and failed the whole
  write, and MySQL silently fell back to `NOW()`. All three now gate through one
  shared `IDatabase::sanitizeUpdatedAtOverride()`, so they accept and reject
  exactly the same inputs.
- **SleepHQ export shipped no machine.** `BackfillService` passed the DATALOG
  directory as the card root, so `STR.edf` and `Identification.*` were never
  uploaded. SleepHQ received a therapy folder with no summary and no machine and
  processed it into nothing visible. It now passes the card root.
- **Nights that never parsed were never exported.** Export was only triggered
  from the parsed-session path, so a folder that failed to parse was never
  offered to SleepHQ. The burst cycle now also walks the archive and queues
  unparsed nights, skipping today and folders already checkpointed.
- **EDFParser accepted negative durations,** yielding sessions that ended before
  they started.

- **Windows build.** libpqxx 7.10+ yields `pqxx::row_ref` when iterating a result
  rather than `pqxx::row`, and the three equipment row-mapping helpers named
  `pqxx::row` concretely. MSVC rejected the conversion (Linux accepted it), so
  this failed only on the Windows runner. The helpers are templated on the row
  type and work with either.

### Tests
- **The PostgreSQL equipment implementation had no tests at all.** The
  `EquipmentBackend` fixture was hardcoded to SQLite, leaving roughly 450 lines of
  PG equipment code unexecuted by any test — which is what put the coverage
  ratchet under its 80% threshold. The fixture is now parameterized over SQLite
  and PostgreSQL, so all 20 cases run against both (40 total) with no assertion
  changed. PG runs against a uniquely-named throwaway schema whose `search_path`
  has NO `public` fallback, so a failed migration errors instead of silently
  pointing write-heavy tests at real user data, and skips cleanly when no server
  is reachable. MySQL is excluded on purpose: it cannot express the partial unique
  index behind the one-machine-per-profile rule.

### Changed
- Equipment UI says "profile" throughout; "setup" is gone from all user-facing
  copy. Rename and delete are compact icon buttons aligned right of the profile
  header, so they no longer compete visually with the profile chips themselves.
- README no longer describes the charts as "clinical-grade". The software is not
  cleared as anything of the sort, and the phrase contradicted the disclaimer.
- `AppConfig` example comment no longer carries a real private LAN address.
- README test count corrected from 425 to the actual suite size.
- README documents equipment profiles and supply reminders: a feature entry, a
  table-of-contents link, and a section covering profiles, why wear is computed
  rather than stored, the retained-sensor vs event distinction, and a worked
  Home Assistant automation.
- `upsertEquipmentProfile`, `upsertEquipmentItem`, `tombstoneEquipmentProfile`
  and `tombstoneEquipmentItem` take an explicit `updated_at_override` with **no
  default value**, so the compiler forces every call site to declare whether it
  is a local write (`""`, stamps now) or a mirror of a remote row (the origin
  timestamp). A defaulted argument would let a future apply-path silently
  reintroduce the bug above.

### Legal
- **`DISCLAIMER.md`** — not a medical device, not regulator-cleared, not a
  monitoring system; do not change therapy based on it, and the specific ways
  parser output can be wrong. Summarised in a banner at the top of the README.
- **`TERMS.md`** — terms of use covering permitted use, the not-a-medical-device
  condition, third-party services, warranty, liability, and contribution terms
  (including: do not contribute GPL-derived or manufacturer-proprietary code).
- **`PRIVACY.md`** — no telemetry, no analytics, no phone-home; what is stored
  and where; and an exhaustive list of every outbound path (MQTT broker, SleepHQ
  export, CpapDash sync, LLM endpoint), all off by default. Notes that tokens are
  stored in plaintext and that the service ships with no authentication and must
  not be exposed to the internet.
- **`NOTICE`** — trademark attribution and an explicit statement of independence
  from ResMed, Philips, Lowenstein, SleepHQ and others; a clean-room statement
  recording that OSCAR (GPLv3) was consulted for format understanding only and
  that no OSCAR code was copied or derived from, which is why MIT applies; and a
  full third-party dependency list with licenses, including the MySQL client's
  GPL-with-FOSS-exception caveat.

## [4.5.1] - 2026-07-19

> Version jumps past 4.4.11 on purpose. A stray `v4.5.0` tag already sits on an
> older commit (it points at "set version 4.4.1"), so 4.5.1 is the first number
> unambiguously ahead of everything published.

### Fixed
- **Unreachable-device log storm.** When the ez Share / Mule device is offline the
  poll loop retries about once a minute, and every attempt logged a full error —
  three identical lines per cycle, because `O2RingClient::getLive()` also re-logged
  the failure `httpGet()` had already reported. A single offline device produced
  hundreds of identical lines a day (102 for the `A:DATALOG` listing, 101 each for
  the O2Ring live read and its duplicate), burying real signal in the journal and
  keeping the health summary red with no added information. HTTP failures now go
  through a `FailureLogThrottle`: the first failure is logged in full (an outage
  stays immediately visible), identical repeats are counted and suppressed, one
  summary line is emitted per 15 minutes ("still failing: N consecutive failures
  over M min; K identical errors suppressed"), and recovery is announced with the
  streak length. A *different* error still logs immediately, so new information is
  never hidden. Measured: 2 lines per outage instead of ~15 per five minutes.
- **Startup banner reported the wrong version.** It hardcoded `Version: 2.2.0` and
  had drifted years behind the `VERSION` file, so startup logs were actively
  misleading about what was deployed. The banner now reads `HMS_CPAP_VERSION`.

## [4.4.11] - 2026-07-14

### Fixed
- **SleepHQ auto-export no longer ships partial nights.** Exports fired the
  moment any session was marked completed, which happens 1-2 minutes after
  ANY mask-off, including mid-night breaks: a 1-minute mask-on fragment could
  be uploaded as the entire night, and a single failed file upload silently
  killed the full-night export with no retry. Exports are now debounced
  (SDD-003): a completed session marks its date folder dirty, and the export
  runs only once the archive folder has been quiet for
  `sleephq.quiet_minutes` (default 15, `SLEEPHQ_QUIET_MINUTES`), so late EVE/
  CSL files and the delayed STR flush are included. Failed exports retry with
  exponential backoff, and a folder that changes mid-upload is re-exported in
  full. The manual per-night "Upload to SleepHQ" button still exports
  immediately.

## [4.4.10] - 2026-07-13

### Fixed
- **Schema scripts caught up with the runtime migrations.** The checked-in
  `scripts/schema{,_mysql,_sqlite}.sql` had drifted behind the v2.2.0 in-code
  migrations, so databases created from the scripts (e.g. an external
  PostgreSQL where the app user cannot ALTER) failed session saves with
  `column "spo2_drops" of relation "cpap_session_metrics" does not exist`.
  `spo2_drops` is now present with the integer type the code expects, and the
  also-missing `odi` column and `cpap_breaths` table were added to all three
  dialects. Thanks to @ToasterDEV for the report and initial fix (#10).
- Windows (MSVC) build portability: `O2RingCsvParser` used POSIX `timegm`, which
  MSVC lacks. Added a uniquely named `timegm_utc` helper to `utils/TimeCompat.h`
  (POSIX `timegm` / Win32 `_mkgmtime`), avoiding both the missing-identifier error
  and an `LNK2005` clash with Drogon's own `timegm`. No effect on Linux/macOS.

### Added
- CI: newly opened GitHub issues are auto-assigned to the maintainer.

## [4.4.9] - 2026-07-10

### Fixed
- **Session grouping now measures mask-off gaps end-to-start.** Gaps between
  checkpoint blocks were measured start-to-start from filename prefixes, so any
  recording block longer than `SESSION_GAP_MINUTES` looked like a gap: a 4-hour
  evening block followed by a 9-minute mask-off break split one night into two
  sessions, halving durations and doubling apparent AHI. Each checkpoint now
  carries an estimated write-close time (BRP size at ~6 KB/min, plus the file's
  modified time when plausible), and the split compares the next block's start
  against the running end of the current group. Applies to both ezShare and
  local-folder grouping. Re-run affected nights with a reparse to regroup them.
- **Card-root residue no longer re-downloads every burst.** The full-card
  residue sweep re-fetched every `SETTINGS/`, `Identification.*` and `Journal.dat`
  file on each session-bearing burst (40+ extra ezShare round-trips per cycle
  during an active night). Files already archived at the listed size are skipped.

## [4.4.6] - 2026-06-29

### Added
- Full-card OSCAR residue capture (SDD-002): the per-night `.crc` plus root
  `Identification.*`, `SETTINGS/`, and `JOURNAL` are now pulled into the OSCAR
  archive (ezShare transport), so `~/.hms-cpap/` is a complete, OSCAR-importable
  card image and SleepHQ uploads include the residue.

### Fixed
- SQLite / local-directory dashboard freeze (#8): in local-directory mode the STR
  daily summary (`cpap_daily_summary`, the dashboard's source) was only written on
  session completion, which never fires for static local sessions — so the
  dashboard froze on an old date. STR is now processed every burst cycle in local
  mode (idempotent upsert; self-healing).
- STR `--backfill` and `--reparse` honored `DB_TYPE` instead of hardcoding
  PostgreSQL (#8): they failed for SQLite users (Synology Docker) trying to reach
  `localhost:5432`. Backend selection now goes through a shared `DatabaseFactory`.
- `processSTRFile` persists the full STR history instead of only a trailing
  7-day window.

### Changed
- Coverage gate restored to 80% (test backfill); the unit CI gate skips the
  flaky / broker-dependent integration suites.

## [4.4.5] - 2026-06-27

### Added
- **Web upload page** (`/upload`, plus an "Upload" nav link) with two drop zones,
  mirroring the cpapdash-api upload UX:
  - **CPAP Data (.zip)** — `POST /api/upload/cpap`. Extracts the zip's `DATALOG`
    date folders into the configured archive and reparses them via the existing
    backfill pipeline (async; the page polls `/api/backfill/status`).
  - **O2 Ring Oximetry (.csv)** — `POST /api/upload/oximetry`. Parses a Wellue /
    Viatom "O2 Ring" CSV server-side and stores it under the `o2ring` device,
    returning the parsed summary synchronously.
- **`O2RingCsvParser`** — handles both Wellue export dialects (24-hour
  `06:53:07 Apr 12 2026` and the O2 Ring S 12-hour quoted, comma-after-day
  `"11:20:29PM Jun 19, 2026"`), auto-detects the sample interval from the
  timestamps, and maps sentinel "no reading" values (SpO₂ 255 / HR 65535) to
  `0xFF` so `OximetrySample::valid()` excludes them. Emits the shared
  `OximetrySession` and reuses `VLDParser::calculateMetrics`. 5 unit tests.

### Changed
- Raised the Drogon client max body size to 512 MB so multi-MB zip / CSV uploads
  aren't rejected with `413` (default was 1 MB).
- `PrismaIngestion::extractZip` is now public so the CPAP zip upload reuses it.

## [4.4.4] - 2026-06-22

### Changed
- **Sessions list is now recency-paginated instead of date-windowed.**
  `GET /api/sessions` takes `limit` + `offset` (was `days` + `limit`) and no
  longer filters by a 30-day window, so the full night history is reachable.
  The Sessions page loads the latest 20 nights with a "Load more" button that
  walks back through every night; the 30s auto-refresh keeps however many pages
  are already expanded. Dashboard "latest night" tile and the realtime
  live-session probe now fetch the most recent night regardless of its age.

## [4.4.3] - 2026-06-21

### Fixed
- **Green CI.** `CPAPModelsTest.Metrics_EventCounting_MixedEvents` still asserted
  the pre-fix AHI (counted a RERA). Updated to the correct apnea+hypopnea-only
  value (1.32) that the parser (2026.1.3) now computes. No code change — the AHI
  fix already shipped via the shared parser; this only realigns the stale test.

## [4.4.2] - 2026-06-21

### Fixed
- **SMART max events now parse + correct AHI** via the shared parser bump to
  2026.1.3: tolerate spaced `RespEvent` attributes (`RespEventID = "101"`, was 0
  events), and AHI counts apneas + hypopneas only (was inflated by flow
  limitation / RERA / snore / leak). Added an hms-cpap test covering both.
- **CI green again.** `PostgresEdgesTest` fixture was missing the `spo2_drops` /
  `odi` columns the metrics insert writes (failed only in the fresh-schema
  coverage job). Excluded the SleepHQ network glue (`SleepHqClient`,
  `SleepHqExportService`) from the coverage denominator, matching the existing
  Fysetc transport exclusion.

## [4.4.1] - 2026-06-21

### Added
- **Löwenstein Prisma SMART max support** (GitHub #6). Newer firmware (e.g.
  3.17) drops the split events//signals trees and nests everything under
  `<serial>/<YYYYMMDD>/<NNNN>/` with events, signals, and trendCurves together
  and 3-digit sequence numbers. `PrismaIngestion` now auto-detects this combined
  layout (root may be the SD root or the serial folder) and pairs event/signal
  by sequence within each session subfolder. Verified against a real SMART max
  sample (21/21 sessions discovered and parsed).

### Changed
- Prisma sequence-number matching relaxed from exactly 6 digits to any width, so
  both Prisma Smart (6-digit) and SMART max (3-digit) parse.

## [4.4.0] - 2026-06-21

### Added
- **SleepHQ auto-export.** Forward completed therapy nights to SleepHQ via their
  public API (OAuth password grant, create import, multipart upload with MD5
  content_hash, process_files). Shared design with the cloud (SDD-009).
  - Auto-triggers, each toggleable: on session complete (live collector) and on
    local-mode/backfill import.
  - Manual per-night export: "Upload to SleepHQ" item in the Sessions row menu
    (`POST /api/sleephq/export/{date}`), shown only when enabled.
  - Settings "SleepHQ Sync" card (enabled, client ID/secret, the two auto
    toggles); creds persist via the existing config save.
  - Verified end-to-end against the live SleepHQ API.

### Fixed
- **Build break:** `BackfillService::Config` referenced a `sleephq` field it
  never declared (the SleepHQ C++ had not been compiled until now). Added the
  nested gate, populated from `AppConfig`.

## [4.3.3] - 2026-06-03

### Added
- **Test coverage 27.4% → 75.0%** — ~470 new deterministic tests across parsers,
  DB layers (SQLite + Postgres via throwaway-schema fixtures), services, agent
  subsystem, ML training, and the burst-collector orchestration. Coverage CI job
  with a Postgres service + ratchet gate.
- **BurstCollectorService DI seam** — `injectDependenciesForTest()` /
  `runBurstCycleForTest()` (production-inert) make the orchestration unit-testable.

### Fixed
- **GnuplotService injection** — chart title/ylabel are now sanitized before
  entering the single-quoted gnuplot script piped to gnuplot (`sanitizeLabel`).
- **PG test schema isolation** — the DatabaseService Postgres suite now runs on a
  fresh DB in CI (create schema first, then connect with `search_path=<schema>,public`).

## [4.3.2] - 2026-06-03

### Added
- **Code coverage (gcov/lcov)** — `ENABLE_COVERAGE` CMake flag + `scripts/coverage.sh`
  (instrumented build → tests → lcov HTML report + ratchet gate). New CI
  `coverage` job (with a Postgres service so the pqxx suite runs) enforcing a
  ratchet `COVERAGE_MIN`.
- **Test coverage 27.4% → 60.6%** — ~330 new tests across SessionDiscovery,
  Fat32Parser, DataPublisher, SleepStageClassifier, a SQLite DB CRUD suite,
  InsightsEngine, EzShare/Prisma parsing, a Postgres DatabaseService suite
  (throwaway-schema, skips without PG), O2Ring decode, DiscoveryPublisher,
  the agent subsystem, and BurstCollectorService lifecycle. All deterministic
  (temp dirs, fakes, fixed epochs; no live broker/device/clock).

## [4.3.1] - 2026-06-03

### Fixed
- **Per-session reparse now works for sessions of any age** — the UI reparse button previously only cleared checkpoint sizes and reopened the session, relying on the next burst cycle to re-download and reparse. But the burst collector only revisits the last ~2 nights, so reparsing an older session silently never ran (and could leave the row stuck open). Reparse now delegates to a single-day archive backfill (group → delete that day's rows → parse → save → mark completed), which works regardless of session age.

### Changed
- **BackfillService wired in all source modes** — previously only `local`/`ezshare`. It reparses from the permanent archive, so it must be available in every mode; the per-session reparse depends on it.
- Reparse stays scoped to exactly one night's folder (`sleep_day → YYYYMMDD`), never touching the adjacent night, guarded by a new unit test (`SingleDayReparseTouchesOnlyThatFolder`).

### Removed
- Dead `BurstCollectorService::reparseSession()` (the broken clear-checkpoints-and-defer path that caused stale open sessions).

## [4.3.0] - 2026-05-18

### Added
- **Lowenstein Prisma support** — full session parsing for Prisma Line and Prisma Smart machines (WMEDF signals + XML events). Auto-detects raw directory trees (Prisma Smart) and therapy.pdat ZIP archives (Prisma Line). AHI, event metrics, breathing summaries, device info, and pressure/flow/SpO2 signal extraction.
- **PrismaIngestion service** — session discovery, file pairing (event+signal by sequence number), staging, ZIP extraction via miniz, and WMEDF header timestamp parsing. Integrated into BurstCollectorService as `CPAP_SOURCE=lowenstein`.
- **Manufacturer-aware session completion** — `processSessionSummary()` dispatches by source: ResMed runs STR.edf processing, Lowenstein stub ready for statistics_year.bin (future).
- **14 new tests** — PrismaIngestion unit tests (11) + PrismaE2E integration tests (3, 43/43 real sessions verified)
- **Updated screenshots** — refreshed dashboard, sessions, session-detail; new reports and settings page screenshots
- **Supported Devices table in README** — ResMed (live + import), Philips DreamStation 2 (import), Lowenstein Prisma (import)

### Changed
- **README overhaul** — multi-manufacturer framing, architecture diagram with shared data source paths, Lowenstein setup docs, generic feature descriptions, updated test count (425)
- **BurstCollectorService** — Lowenstein branch in `executeBurstCycle()` and `reloadConfig()`, hot-reload support for source switching

## [4.2.1] - 2026-05-11

### Added
- **O2Ring avg HR MQTT** — `publishOximetrySummary()` publishes retained `cpap/{device_id}/oximetry/avg_spo2` and `cpap/{device_id}/oximetry/avg_heart_rate` after each session completes; two new HA discovery sensors (65 total)
- **Sessions HR column** — sessions table shows avg heart rate with machine HR first, O2Ring fallback; fetches O2Ring data for all recent sessions (not just those missing machine SpO2)

## [4.2.0] - 2026-05-06

### Added
- **PDF Report Generation** — OOP class hierarchy: `BaseReportGenerator` + `RangeReportGenerator` (multi-night) + `DailyReportGenerator` (single-night per-minute detail)
- **Daily Detail Report** — 8 charts with data tables: mask pressure, respiratory rate, tidal volume, minute ventilation, leak rate, snore index, SpO2 and heart rate from O2Ring (only rendered when ring data exists for that session)
- **Range Report SpO2 chart** — O2Ring nightly SpO2 trend via `getOximetryNightlySpo2()` on `IDatabase`
- **Reports page** (`/reports`) — date range form, generate button, auto-refreshing status table with download
- **Sessions "Day PDF" action** — generates single-day report from session dropdown and auto-downloads on ready
- **Nav bar** split to separate `.html`/`.css` files; Reports link added between Sessions and Settings

### Fixed
- **30-min bucket averaging** — daily charts bucket per-second/per-minute signals into 30-min averages; `extractCol30` now correctly parses numeric-as-string JSON values from DB (was falling through to `0.0`)
- **Spurious zero filtering** — `vmin` threshold per signal skips invalid zero readings for pressure, RR, tidal volume, SpO2, HR
- **GnuplotService** — deletes partial output file when gnuplot exits non-zero, preventing libharu `ec=4155` stream overflow on corrupt PNG load
- **`std::isfinite` guards** — both in data extraction and before gnuplot data write to prevent NaN propagation
- **Windows MSVC build** — `FysetcDataSource.cpp` now excluded alongside `FysetcTcpServer.cpp`; `libhpdf`/gnuplot/report services gated behind `#ifndef _WIN32` / MSVC CMake exclusions

## [4.1.2] - 2026-05-04

### Refactored
- **BurstCollectorService lifecycle** — constructor is now minimal (device ID/name only); all subsystem init (data source, DB, MQTT, LLM, O2Ring) moved into explicit `initialize(AppConfig*)` method called after construction. Fixes `app_config_` being null during EzShareClient creation, which caused range config to never apply.

## [4.1.1] - 2026-05-04

### Fixed
- **Live session not shown in realtime API** — `has_live` is a count, not a boolean; fixed comparison from `== "1"` to `> 0` so nights with multiple open sessions display correctly
- **Range downloads ignored config** — `EZSHARE_SUPPORTS_RANGE=false` env var and `ezshare_range: false` config were set but stale binary still attempted range requests; rebuild enforces correct behavior
- **ezShare URL pointed at Fysetc** — the service's `EZSHARE_BASE_URL` named the Fysetc card's address instead of the ez Share's

## [4.0.6] - 2026-04-26

### Fixed
- **Dashboard crash on SQLite/Docker** -- `getRealtime()` null guard prevents `Cannot read properties of null (reading 'session')` error when no live device exists. Charts now render correctly in local/Docker mode.
- **Config file overwritten on startup** -- binary no longer overwrites user-provided config.json with defaults. Only creates config on first run.
- **MSVC C4456 warning** -- renamed shadowed lock variable in MLTrainingService
- **Local mode STR processing** -- processSTRFile() was not called after session completion in local/Docker mode, leaving daily_summary empty and trend charts blank

## [4.1.0] - 2026-04-25

### Added
- **HA-style dashboard** -- full redesign with 10 new section components matching Home Assistant Mushroom card layout
- **Key Metrics row** -- AHI score, usage, mask leak, total events, session status with color-coded FA icons
- **O2 Ring Oximetry section** -- SpO2, heart rate, ODI, ring status from Wellue O2Ring
- **AI Session Summary** -- LLM-generated markdown analysis with Overall/Events/Recommendations
- **Therapy Insights** -- InsightsEngine analysis (AHI trend, leak correlation, compliance, best/worst nights)
- **STR Daily Metrics** -- official ResMed indices (OAI/CAI/HI/RERA) from STR.edf
- **Sleep Events Breakdown** -- obstructive, central, hypopneas, RERAs with color coding
- **Therapy Pressure section** -- half-doughnut gauges for avg and P95 pressure
- **Respiratory Metrics** -- rate, tidal volume, minute ventilation
- **Real-Time Status** -- session info and pressure range
- **ML Intelligence section** -- predicted AHI, trend, hours, mask fit risk, anomaly detection
- **`/api/insights` endpoint** -- exposes InsightsEngine analysis via REST (QueryService + CpapController)
- **Font Awesome 6.5** -- all icons replaced with FA for consistency
- **O2Ring fallback in session detail** -- SpO2/HR cards pull from O2Ring when machine values are 0
- **O2Ring SpO2 in sessions table** -- fetches oximetry for recent sessions without machine SpO2
- **Sleep stage classification** -- HMM-smoothed 4-stage classifier (Wake/Light/Deep/REM) from CPAP signals
- **`/api/sessions/{date}/sleep_stages` endpoint** -- per-session hypnogram data
- **`/api/sleep-stages/status` endpoint** -- model status and configuration

### Changed
- **Dashboard Key Metrics** -- now uses session-aggregated data (matching sessions table) instead of STR for AHI/usage/events
- **MetricCardComponent** -- added optional FA icon and iconColor inputs
- **Session detail cards** -- FA icons with dynamic color coding (AHI, events, SpO2)

### Fixed
- **Insights query** -- removed non-existent `leak_70` column that caused silent SQL failure
- **JSON string-to-double parsing** -- added `jdouble()` helper for safe conversion of DB string values

## [4.0.4] - 2026-04-21

### Added
- **Range request toggle in settings UI** — checkbox under Data Source to enable/disable HTTP Range downloads for ezShare and Fysetc Poll modes
- **`ezshare_range` config field** — persisted to config.json, env fallback `EZSHARE_SUPPORTS_RANGE`, hot-reloadable

### Changed
- **BurstCollectorService** — reads range support from `AppConfig.ezshare_range` instead of environment variable

## [4.0.0] - 2026-04-21

### Added
- **Fysetc raw-sector TCP protocol** — new data acquisition path that reads raw SD sectors over TCP from the Fysetc WiFi SD Pro. No FAT mount on ESP32, no HTTP server. Device becomes a thin sector I/O service with <10ms bus hold times.
- **IDataSource interface** — extracted from EzShareClient. Both EzShareClient and FysetcDataSource implement it. SessionDiscoveryService and BurstCollectorService work through IDataSource, making data source swappable.
- **FysetcDataSource adapter** — translates FAT32 sector reads into IDataSource interface. Existing session discovery, checkpoint comparison, and download pipeline runs unchanged.
- **Fat32Parser** — read-only FAT32 parser with bulk 64-sector prefetch cache. BPB, cluster chains, LFN entries, byte-offset sector ranges.
- **FysetcTcpServer** — TCP listener (port 9000). HELLO handshake, SECTOR_READ request/response, LOG forwarding, TCP keepalive.
- **FysetcProtocol.h** — binary wire format codec, 10 message types, length-prefixed.
- **Firmware log forwarding** — ESP_LOG ring buffer drained over TCP. Crash diagnostics survive reboots.
- **WiFi RSSI + stats monitoring** — logged every 30s via forwarded LOG messages.
- **32 new tests** — Fat32Parser (17), FysetcTcpServer (8), FysetcProtocol (5), FysetcCollector (2).

### Changed
- **SessionDiscoveryService** — takes `IDataSource&` instead of `EzShareClient&`.
- **BurstCollectorService** — uses `unique_ptr<IDataSource>`. Source selected by config: `"ezshare"`, `"fysetc"`, or `"local"`.
- **EzShareClient** — inherits from `IDataSource`, `override` on 5 methods.

## [3.3.1] - 2026-04-18

### Added
- **ODI metric on dashboard** — replaces motion with Oxygen Desaturation Index (3% drops/hr)
- **SpO2 color coding** — green >=95%, orange 85-94%, red <85%
- **BLE adapter detection** — `/api/config/test-ble` endpoint, Angular settings shows adapter status
- **Service log warning** — clear message when no BLE adapter found

## [3.3.0] - 2026-04-18

### Added
- **Wellue O2 Ring oximetry integration** — overnight SpO2/HR/motion data correlated with CPAP therapy
- **Direct BLE mode** — native C++ BlueZ D-Bus client (sdbus-c++) connects directly to O2 Ring via USB Bluetooth adapter, no mule needed. Build with `-DBUILD_WITH_BLE=ON`
- **HTTP mule mode** — polls O2 Ring data via mule ESP32-C3 at `/o2ring/live` and `/o2ring/files`
- **State machine** — detects ring active/inactive transitions, polls live SpO2 when on finger, downloads .vld files when session ends (active→inactive edge)
- **VLD v3 parser** — shared C++ library (hms-cpapdash-parser) parses O2 Ring binary files: header, 5-byte records, timestamp reconstruction, ODI calculation
- **PostgreSQL storage** — `oximetry_sessions` + `oximetry_samples` tables (v2.2.0 migration), live samples with `source='live'` overwritten by VLD import
- **MQTT discovery** — 6 new HA sensors: spo2, heart_rate, motion, active (binary), last_spo2, last_heart_rate (retained)
- **Angular charts** — O2Ring SpO2 and Heart Rate in session detail overview grid + dashboard metric cards
- **LLM correlation** — daily/weekly/monthly summaries include oximetry metrics (ODI, time below 90%, SpO2 baseline), LLM detects AHI vs ODI discrepancies
- **Settings UI** — O2 Ring section: enabled toggle, mode selector (HTTP/BLE), mule URL, all persisted via config API
- **IO2RingClient interface** — abstract base for HTTP and BLE clients, swappable at runtime
- **28 unit tests** — state machine (9), VLD parser integration (4), LiveReading (4), Viatom BLE protocol (11): CRC-8, command building, frame reassembly, MTU chunking

### Changed
- **README** — removed misleading micro SD card references, updated ezShare description

## [3.2.5] - 2026-04-11

### Fixed
- **Session gap truncation** — `duration_cast<hours>` silently truncated sub-hour
  gaps to zero, preventing session splits when `SESSION_GAP_MINUTES` < 60. Now
  casts to minutes correctly (both ezShare and local code paths).
- **CSL/EVE file cross-assignment** — Matched CSL/EVE entries were never erased
  from the lookup map, causing the last session in a multi-session night to steal
  the first session's CSL file. Iterator-based erase after match (both code paths).
- **Docker timezone mismatch** — `is_today` folder check used `localtime()` which
  defaults to UTC in Docker containers, breaking live session polling for US/EU
  timezones. Now checks both local and UTC dates.
- **Frontend polling race conditions** — `trainNow()` and `pollBackfillStatus()`
  used `setInterval` + raw `subscribe`, allowing overlapping HTTP requests that
  could resolve out-of-order under Docker load. Replaced with RxJS
  `timer` + `switchMap` + `takeWhile`.
- **ezShare `<DIR>` regex** — Parser only matched HTML-entity `&lt;DIR&gt;`,
  failing silently on older/cheaper ezShare clones that send literal `<DIR>`.
  Now accepts both formats.
- **Deploy scripts hardcoded Pi IP** — `deploy_to_pi.sh` and
  `deploy_to_pi_native.sh` had hardcoded IP and password. Now read from
  `PI_HOST`/`PI_PASSWORD` env vars or `.env` file, with clear error if unset.

### Added
- **`build_and_deploy.sh`** — Single script to build frontend + backend, run
  tests, and optionally deploy. Supports `--deploy` and `--skip-fe` flags.
- **15 new unit tests** (309 total) — Session gap splitting (3), CSL/EVE map
  assignment (3), ezShare HTML parser firmware compatibility (9).

## [3.2.4] - 2026-04-08

### Fixed
- **Config loader ignores source/db type** — `BurstCollectorService` always
  defaulted to ezShare + PostgreSQL regardless of `config.json`. Root causes:
  `std::to_string().c_str()` dangling pointer UB in env var bridge, `DB_TYPE`
  env var never set, and `BurstCollectorService` hardcoded `DatabaseService`
  (PostgreSQL) instead of using `IDatabase` interface.
- **MQTT connects even when disabled** — `mqtt.enabled: false` in config now
  fully skips MqttClient creation. All `DataPublisherService` methods are
  null-safe (8 unit tests).
- **STR.edf not found in local mode** — `local_dir` points to DATALOG but
  STR.edf lives one level up at the SD root. Now checks parent directory first
  with case-insensitive fallback.
- **Windows MSVC** — `setenv` -> `_putenv_s`, `localtime_r` -> `localtime_s`.

### Added
- **Hot-reload config from web UI** — Settings page changes take effect on the
  next burst cycle without restart. Dirty-flag mechanism compares config
  snapshots and reinitializes only changed clients (DB, MQTT, LLM, source).
- **MySQL/MariaDB backend** — `database.type: "mysql"` now wired into
  `BurstCollectorService` via `IDatabase`. Docker image includes `libmariadb3`.
  CMake falls back to `mariadb` pkg-config when `mysqlclient` is unavailable.
- **STR.edf archival** — HTTP mode archives downloaded STR.edf to
  `CPAP_ARCHIVE_DIR` for persistence across container restarts.

### Changed
- **Renamed sleeplink -> cpapdash** — `SleeplinkBridge.h` -> `CpapdashBridge.h`,
  include paths `sleeplink/parser/` -> `cpapdash/parser/`, namespace
  `sleeplink::parser` -> `cpapdash::parser`, CMake target `sleeplink_parser`
  -> `cpapdash_parser`.
- **DatabaseService inherits IDatabase** — all methods marked `override`,
  `rawConnection()` returns `void*` (typed accessor via `pgConnection()`).
- **CI** — enabled `-DBUILD_WITH_MYSQL=ON` in Linux build + tests.

## [3.2.1] - 2026-04-02

### Fixed
- **Local mode crash** — `processSTRFile()` dereferenced null `ezshare_client_`
  when running with `CPAP_SOURCE=local`, causing a segfault after session
  completion. Now reads `STR.EDF` directly from the local directory.
- **Windows MSVC linker error** — added `PAHO_MQTTPP_IMPORTS` compile definition
  to `hms_mqtt` target so `mqtt::message::EMPTY_STR` resolves correctly from
  the Paho DLL.
- **GHCR package visibility** — CI workflow now sets the container package to
  public after Docker push (fixes unauthorized/404 on `docker pull`).

### Changed
- **Database schema files** — updated `scripts/schema.sql` (PostgreSQL) to v3.2.0
  with all 9 tables. Added `scripts/schema_sqlite.sql` and
  `scripts/schema_mysql.sql` reference files.

## [3.2.0] - 2026-04-02

### Added
- **Full OSCAR/SleepHQ-grade charting** — 12 overnight signal charts with
  per-minute resolution from `cpap_breathing_summary` and `cpap_calculated_metrics`:
  Flow Rate (with min/max band), Pressure (with min/max band), Mask Pressure,
  Leak Rate, Flow Limitation, Snore Index, Respiratory Rate, Tidal Volume,
  Minute Ventilation, I:E Ratio, EPR Pressure, Target Ventilation.
- **SpO2 and Heart Rate charts** — downsampled from per-second `cpap_vitals`
  (auto-hidden when no pulse oximeter data).
- **OSCAR-style overview + detail layout** — clickable thumbnail grid expands
  each signal into a large zoomable detail panel.
- **Time-range controls** — 30m / 1h / 2h / All range buttons with a slider
  to pan through the night. Mouse wheel zoom and drag pan via
  `chartjs-plugin-zoom`.
- **Event markers** — respiratory events (OA, CA, H, RERA) overlaid as colored
  dashed vertical lines on waveform charts.
- **Event distribution doughnut chart** on session detail page.
- **Date navigation** — prev/next day buttons and date picker on session detail.
- **Dashboard: 7 new charts** (was 2, now 9):
  - Pressure Trend (P50/P95, 30 days)
  - Leak Trend (L50/L95, 30 days)
  - Event Breakdown (stacked bar: OA/CA/H/RERA, 30 days)
  - Respiratory Trends (dual-axis: Resp Rate, Min Ventilation, Tidal Volume)
  - Cheyne-Stokes Respiration (bar chart, minutes per night)
  - EPR Level (stepped line, 30 days)
  - Therapy Mode card (CPAP/APAP/ASV/ASVAuto)
- **Mode-based chart visibility** — CSR and EPR charts hidden in CPAP mode;
  Target Ventilation only shown in ASV/ASVAuto mode (7/8). Mode sourced from
  `cpap_daily_summary.mode`.
- **3 new REST API endpoints**:
  - `GET /api/sessions/{date}/signals` — column-oriented per-minute signal data
  - `GET /api/sessions/{date}/vitals?interval=N` — server-side downsampled SpO2/HR
  - `GET /api/sessions/{date}/events` — event markers for chart annotations
- **2 new trend metrics**: `events` (oai/cai/hi/rin) and `respiratory`
  (resp_rate_50/tid_vol_50/min_vent_50) for `/api/trends/{metric}`.
- **4 database indexes** on timestamp columns for `cpap_calculated_metrics`,
  `cpap_vitals`, `cpap_breathing_summary`, and `cpap_events`.
- **Reusable SignalChartComponent** — standalone Angular component for
  Chart.js line charts with dark theme, annotation support, and configurable
  height/scales.
- **chart-helpers.ts** — utility functions for timestamp formatting, event-to-
  annotation conversion, dataset factory, and fill band generation.

### Added (Live Session Support)
- **Live session indicator** on sessions list — pulsing green "LIVE" badge with
  running duration for in-progress sessions. List auto-refreshes every 30s.
- **Live session detail view** — green banner showing start time, running
  duration (updates every 10s), and "Refreshing every 65s" indicator.
  Signal charts auto-refresh via 65s polling to match the burst collection
  interval. Polling stops automatically when session completes.
- **Sessions query** now includes in-progress sessions (removed
  `session_end IS NOT NULL` filter from sessions, signals, vitals, events).

### Dependencies
- Added `chartjs-plugin-annotation` (event markers on charts)
- Added `chartjs-plugin-zoom` (wheel zoom, pinch zoom, drag pan)

## [3.1.1] - 2026-03-29

### Fixed
- **Settings page**: Add all 4 source modes to dropdown (ezShare WiFi SD, Local Directory, Fysetc Poll HTTP, Fysetc MQTT) — previously only ezShare and Local were listed.

## [3.1.0] - 2026-03-29

### Added
- **Fysetc HTTP poll client**: New data source mode `fysetc_poll` replaces the
  MQTT-based FysetcReceiverService with a diff/ack HTTP protocol. The Fysetc
  device announces itself via `POST /fysetc/announce`, then hms-cpap polls it
  periodically for new/changed EDF files. Avoids SD bus corruption caused by
  WiFi radio interference during MQTT transmit.
- **FysetcHttpClient**: HTTP client for the 5 poll server endpoints
  (`/init`, `/poll`, `/file`, `/ack`, `/api/status`) with SD-busy retry logic.
- **FysetcPollService**: Worker thread with state machine
  (wait for announce -> init -> poll -> fetch -> ack -> session processing).
  Session completion detected via 2 consecutive stable polls.
- **`POST /fysetc/announce` endpoint**: Drogon route on port 8893 that receives
  the Fysetc device's IP and triggers the poll loop.
- **`fysetc_file_offsets` DB table**: Byte-exact offset persistence for
  incremental EDF transfers. Auto-migrated on connect.

## [3.0.1] - 2026-03-29

### Fixed
- **Cross-compile SEGV in getMetricsForDateRange**: Weekly/monthly AI summaries
  crashed with SIGSEGV (signal 11) when the binary was cross-compiled for ARM
  (Pi Zero 2 W). Root cause: pqxx `field::as<T>()` template instantiations in
  `libpqxx.so` (compiled natively on Pi) had ABI incompatibilities with code
  generated by the x86 cross-compiler — both GCC 14.2.0 but targeting different
  architectures. The cross-compiled code jumped to NULL (address 0x00000000) when
  calling into libpqxx's template code. Fix: bypass pqxx for result parsing in
  `getMetricsForDateRange`, using `libpq` C API directly (`PQexec`, `PQgetvalue`,
  `PQgetisnull`) with `stoi`/`stod` for type conversion. Debugged by reproducing
  the SEGV locally under QEMU user-mode emulation (`qemu-arm-static -L sysroot`).
- **AppConfig burst_interval default**: Changed from 300s to 65s. The v3.0.0
  `config.json` auto-generation overwrote the systemd `BURST_INTERVAL=65` env var,
  silently extending session detection from ~2 min to ~10 min.
- **Config.json as single source of truth**: Added `AppConfig::applyEnvFallbacks()`
  so env vars fill empty config fields on first run. Auto-detects PostgreSQL from
  `DB_HOST`/`DB_NAME` env vars, auto-enables MQTT from `MQTT_BROKER`.
- **Misleading log messages**: "Re-downloading" changed to "Checking" for session
  discovery (no download occurs during checkpoint comparison).

### Added
- **15 unit tests** for AppConfig precedence, env var fallback, and auto-detection
  logic (251 total).
- **QEMU-based local testing**: Cross-compiled ARM binaries can be tested on x86
  with `qemu-arm-static -L sysroot ./build-arm/hms_cpap`. Sysroot refreshed via
  rsync from Pi.

## [3.0.0] - 2026-03-28

### Added
- **Drogon Web Server**: hms-cpap now serves a REST API + Angular SPA on
  port 8893 alongside data collection. 12 endpoints: /health, /api/dashboard,
  /api/sessions, /api/sessions/:date, /api/daily-summary, /api/trends/:metric,
  /api/statistics, /api/summaries, GET/PUT /api/config, POST /api/setup,
  GET /api/config/test-ezshare.
- **Multi-database support**: IDatabase interface with 3 backends:
  - SQLite (default, embedded, zero dependencies)
  - MySQL/MariaDB (optional, compile-time flag BUILD_WITH_MYSQL)
  - PostgreSQL (optional, compile-time flag BUILD_WITH_POSTGRESQL)
  Runtime DB selection via config.json `database.type` field.
- **SqlDialect helpers**: Header-only SQL dialect functions for portable
  queries across all 3 databases (round, sleepDay, daysAgo, castDate, etc.)
- **AppConfig**: JSON-based config system at ~/.hms-cpap/config.json,
  replaces environment variables. Load/save/toJson with password redaction.
  Env var bridge for backward compatibility with existing services.
- **QueryService**: Multi-DB query service using IDatabase::executeQuery()
  + SqlDialect. All 7 data queries work across SQLite/MySQL/PostgreSQL.
- **cpap_summaries table**: Persists all AI-generated daily/weekly/monthly
  summaries with metrics for future UI display.
- **Angular SPA** (separate repo hms-cpap-ui): Dashboard with Chart.js
  (AHI trend + usage bars), sessions table, session detail with events,
  settings page (5 collapsible sections), setup wizard (3-step first-run).
- **deploy_to_pi_native.sh**: Native Pi build script (workaround for
  cross-compiler codegen bug).

### Changed
- BUILD_WITH_WEB replaces BUILD_WITH_HEALTHCHECK (default ON).
- Structured markdown LLM prompts for daily/weekly/monthly summaries.
- Weekly/monthly auto-trigger days configurable via WEEKLY_SUMMARY_DAY
  and MONTHLY_SUMMARY_DAY env vars.
- Dockerfile: added libsqlite3, BUILD_WITH_WEB=OFF until Drogon in image.

### Fixed
- **Session resume SEGV**: reopenSession() clears session_end when
  checkpoint files resume growing after mask re-wear.
- **Cross-compiler SEGV**: arm-linux-gnueabihf-g++ 14.2.0 produces
  NULL zview pointers for new DatabaseService methods. Native Pi build
  works perfectly. Root cause: cross-compiler codegen bug (not ABI mismatch).

## [2.1.0] - 2026-03-28

### Added
- **Weekly and monthly AI summaries**: LLM-generated trend analysis over
  7 or 30 days. Includes per-night breakdown, period averages, compliance
  rate, best/worst nights, and actionable recommendations.
- `DatabaseService::getMetricsForDateRange(days_back)` — queries per-night
  metrics across a date range (one row per sleep-night, oldest first).
- `DataPublisherService::publishRangeSummary(period, summary)` — publishes
  to `cpap/{device}/weekly/summary` or `cpap/{device}/monthly/summary`.
- HA discovery for weekly and monthly summary sensors (calendar-week/month icons).
- MQTT commands for on-demand generation:
  - `cpap/{device}/command/generate_weekly_summary` (default 7 days)
  - `cpap/{device}/command/generate_monthly_summary` (default 30 days)
  - Both accept optional JSON payload `{"days": N}` to override the range.
- Auto-trigger: weekly summary configurable via `WEEKLY_SUMMARY_DAY` env
  (0=Sun..6=Sat, default 0), monthly via `MONTHLY_SUMMARY_DAY` (default 1).
- `SummaryPeriod` enum (DAILY, WEEKLY, MONTHLY) in CPAPModels.
- `sleep_day` field on `SessionMetrics` for date-labeled range queries.
- `deploy_to_pi_native.sh` — builds natively on Pi instead of cross-compiling.
- Worker-thread queueing for MQTT-triggered range summaries (pqxx thread safety).
- n8n workflows: CPAP Weekly Summary - Discord (`detNx9TfVvp5lxnN`),
  CPAP Monthly Summary - Discord (`IDne0iIIay0dNakU`). Both active.
- 9 unit tests for range summary logic (236 total).

### Fixed
- **Cross-compiler SEGV**: Any new `DatabaseService` method SEGVs when
  cross-compiled with `arm-linux-gnueabihf-g++` 14.2.0 on x86, but works
  fine when built natively on Pi with the same GCC version. Same headers,
  same libs, same ABI — suspected cross-compiler codegen bug. Workaround:
  use `deploy_to_pi_native.sh` for Pi deployments.

## [2.0.4] - 2026-03-28

### Fixed
- **Second summary not sent after mask re-wear**: When user removes mask
  (session completes, summary sent), puts mask back on (checkpoint files
  grow), then removes mask again, the second completion never fired.
  Root cause: `session_end` was set on first completion but never cleared
  when files resumed growing. Added `reopenSession()` to clear `session_end`
  back to NULL when checkpoint files change on an already-completed session.

### Added
- `DatabaseService::reopenSession()` — clears `session_end` when a completed
  session resumes (checkpoint files grow again after mask re-wear).
- 5 unit tests for the completed → resumed → completed cycle (227 total).

## [2.0.3] - 2026-03-26

### Fixed
- **LLM summary never firing on session completion**: `saveSession()` UPSERT
  was writing `session_end` from EDF-parsed data on every re-download cycle.
  When files finally stabilized, `markSessionCompleted()` found `session_end`
  already set (IS NULL guard failed), returned false, and `generateAndPublishSummary()`
  was never called. Fixed by removing `session_end` from the UPSERT entirely —
  `markSessionCompleted()` is now the sole writer of `session_end`.

## [2.0.2] - 2026-03-25

### Fixed
- **Session completion summary not firing**: After parser refactoring (v2.0.1),
  the post-parse COMPLETED branch was dead code (parser always returns
  IN_PROGRESS). Summary generation now fires correctly from the checkpoint
  path when file sizes stop changing.
- **Local mode missing summary**: Local source mode checkpoint never called
  `generateAndPublishSummary()`. Added full completion sequence matching
  ezShare mode, plus `newly_completed` guard to prevent repeated marking.
- **STR data missing from LLM summary**: `processSTRFile()` was called before
  summary generation but STR record was not passed. Now passes latest STR
  record to enrich the summary with ResMed official daily metrics.

### Changed
- `publishMqttState` / `publishRealtimeState` simplified: always publishes
  `in_progress` + `session_active=ON` during parsing. Completion status
  is handled by `publishSessionCompleted()` from the checkpoint path.
- Removed dead `if (status == COMPLETED)` branch from post-parse flow.

## [2.0.1] - 2026-03-25

### Fixed
- **Multi-BRP session_start override bug**: Flow detection in `parseBRPFile`
  unconditionally overwrote `session_start` on each checkpoint. For multi-BRP
  sessions parsed after-the-fact (both files present), the second BRP's EDF
  start time replaced the first, causing a timestamp mismatch with discovery
  (which uses the first BRP's filename). This made `sessionExists()` fail on
  every cycle, triggering an infinite re-download/re-parse/re-publish loop.
  Fix: removed flow-based session boundary overrides entirely. Session
  timestamps now come from the filename (session_start) and EDF data
  (session_end = last BRP's start + data duration). Session completion is
  determined by the burst cycle's checkpoint size comparison, not the parser.
- **session_end NULL for archived sessions**: The parser's IN_PROGRESS/staleness
  logic (`records=-1` in EDF header) was nullifying `session_end` after it was
  correctly calculated from EDF data. Removed staleness check from parser —
  session completion is the burst cycle's responsibility.

### Changed
- Parser no longer sets session status (always defaults to IN_PROGRESS).
  Session completion is determined by the burst cycle (checkpoint file sizes
  stop changing), not the parser. EVE file is not reliable for this since
  it gets updated during the session.
- `session_end` is always calculated as last BRP's EDF header start time +
  (actual_records * record_duration), giving correct results for both single
  and multi-BRP sessions.

## [2.0.0] - 2026-03-24

### Added
- **PLD file parsing**: Machine's own 2-second summaries now parsed for all
  users. Extracts mask pressure, EPR/EPAP pressure, leak rate, respiratory
  rate, tidal volume, minute ventilation, snore index, and flow limitation.
  PLD values overwrite BRP-derived estimates (machine calculations are
  authoritative).
- **SA2 file support**: ResMed ASV and newer devices use `_SA2.edf` instead
  of `_SAD.edf` for oximetry data. Both recognized via `isOximetryFile()`.
- **ASV device support**: Full support for ResMed AirCurve ASV (Mode=7/8).
  Extracts ASV settings from STR.edf (S.AV.EPAP, pressure support min/max,
  S.AA.* for ASVAuto) and target percentiles (TgtIPAP, TgtEPAP, TgtVent).
- **ASV target ventilation**: PLD `TgtVent.2s` channel parsed on ASV devices,
  published via MQTT. NULL on CPAP/APAP devices.
- **New MQTT sensors** (57 total, up from 48): `current_mask_pressure`,
  `current_snore`, `current_target_ventilation` (realtime); `avg_mask_pressure`,
  `avg_epr_pressure`, `avg_snore`, `leak_p50`, `avg_target_ventilation`,
  `therapy_mode` (historical).
- **LLM summary enriched**: AI summary now includes mask pressure, EPR, snore,
  leak percentiles, and ASV-specific data (target ventilation, pressure support).
- **DB schema v2.0.0**: Auto-migration adds PLD/ASV columns to session_metrics
  and calculated_metrics tables.
- **37 new tests** (210 total): PLD parser, SA2 parser, ASV STR parser,
  ASV integration E2E, session discovery SA2.
- **Test fixtures**: Real ASV data from community contributor.

## [1.9.0] - 2026-03-18

### Added
- **Agentic AI module**: Conversational CPAP therapy assistant via MQTT
  - Natural language queries: `cpap/{device}/agent/query` -> `agent/response`
  - LLM tool-use loop with 7 read-only SQL tools (sessions, daily summary,
    trends, comparisons, vitals, statistics)
  - Multi-provider support: OpenAI, Ollama, Anthropic, Gemini for chat;
    separate Ollama endpoint for embeddings (nomic-embed-text 768-dim)
  - pgvector conversation memory: multi-turn context, summary embeddings,
    similar conversation retrieval, long-term fact storage
  - Parallel sub-agents: memory search runs concurrently with tool-use loop
  - Retained status topic: `cpap/{device}/agent/status` (idle/processing/error)
  - 26 unit tests (AgentTools, AgentMemory, AgentService with mock LLM)
  - 4 DB integration tests (schema, conversations, messages, expiry cleanup)
- **hms-shared v1.6.5**: Pinned tag with `generateWithTools()`, `embed()`,
  `toVectorLiteral()`, `DbPool` connection pool
- **Agent schema**: `scripts/agent_schema.sql` (3 tables: agent_conversations,
  agent_messages, agent_memory with pgvector indexes)
- **AGENT_ENABLED env var**: Opt-in activation (default false)

## [1.8.2] - 2026-03-18

### Added
- **force_complete MQTT command**: `cpap/{device}/command/force_complete` to
  manually mark a stuck session as completed, publish status, process STR,
  and generate LLM summary.
- **force_completed DB flag**: Sessions flagged `force_completed=TRUE` are
  skipped entirely in burst cycles (no download, no parse, no MQTT overwrite).
  Prevents parser's growing flag from undoing the force_complete.
- **Auto-migration**: `force_completed` column added to `cpap_sessions` on
  connect via `ALTER TABLE ADD COLUMN IF NOT EXISTS`.

## [1.8.0] - 2026-03-15

### Added
- **InsightsEngine**: Automated therapy trend analysis published to MQTT
  - AHI trend (30-day vs prior period comparison)
  - Leak-AHI correlation (median split, actionable if >0.5 AHI diff)
  - Pressure trend (auto-adjusting direction detection)
  - Therapy compliance (4-hour threshold, usage frequency)
  - Best vs worst night comparison with all metrics
  - 7-day rolling summary
  - MQTT topic: `cpap/{device_id}/insights/state` (retained JSON array)
  - HA discovery sensor: `therapy_insights` with JSON attributes
  - On-demand: `cpap/{device_id}/command/regenerate_insights`
- **MQTT discovery on startup**: Discovery messages now published on service
  start, not just on HA restart. Prevents missing entities after deploy.

### Fixed
- **Session summary**: Published as JSON `{"summary": "..."}` instead of plain
  text to work within HA's 255-char state limit. Full text accessible via
  `summary` attribute. Dashboard uses `state_attr()`.
- **regenerate_insights**: Auto-downloads STR.edf if cache is empty (e.g. after
  service restart with no new sessions).

## [1.7.0] - 2026-03-15

### Added
- **FysetcReceiverService**: New `CPAP_SOURCE=fysetc` mode that receives EDF data
  from FYSETC SD WiFi Pro via MQTT push instead of polling ezShare over HTTP.
  Manifest-driven protocol where hms-cpap controls file management:
  - `sync/request` + `sync/response` for realtime delta sync during therapy
  - `manifest` from FYSETC lists all files after therapy, hms-cpap diffs and
    sends `cmd/fetch` for missing/incomplete files (CSL, EVE, etc.)
  - `cmd/rescan` forces FYSETC to publish manifest + STR (sent on startup)
  - Base64-encoded chunks written to disk at correct byte offsets
  - STR.edf fetched from SD root (not in date folders) for daily therapy summary
  - Full session processing pipeline: EDFParser, DataPublisher, DB, nightly metrics
  - LLM session summary generation (same as ezShare mode, requires `LLM_ENABLED=true`)
  - Upload retry after bus yield interruption (`s_upload_pending` flag)
- **BRP-validated therapy detection** (FYSETC firmware): Bus activity alone no longer
  triggers session ON. Prescan must confirm BRP file exists -- prevents false
  positives from CPAP boot, settings changes, or STR updates.
- **8 new unit tests** for FysetcReceiverService: sync response, chunk write (new file
  + append at offset), manifest diff logic, root file handling, base64 round-trip.
- **Documentation**: `docs/FYSETC_RECEIVER.md` -- comprehensive protocol docs, MQTT
  topics, ResMed write timing, FSM states, configuration, ezShare vs FYSETC comparison.

### Changed
- `POST_THERAPY_IDLE_SEC` reduced from 120s to 65s -- empirically verified that
  STR.edf is written ~50s after mask-off, and BRP write interval is exactly 60s.
- FYSETC `session_active=OFF` deferred until post-therapy upload + manifest complete,
  ensuring hms-cpap has all data before triggering session processing.
- FYSETC FSM: new `FETCHING` state for `cmd/fetch` fulfillment with yield safety.
  New `fsm_on_rescan_request` + `fsm_on_fetch_request` callbacks from MQTT.

## [1.6.1] - 2026-03-14

### Fixed
- **LLM prompt missing pressure data**: `avg_pressure` was never queried from DB —
  data lives in `cpap_breathing_summary` but `getNightlyMetrics()` only joined
  `cpap_calculated_metrics`. Added LEFT JOIN on `cpap_breathing_summary` to pull
  avg/min/max pressure. Also: omit pressure/leak lines entirely when data is
  unavailable instead of showing `0.00 cmH2O`.

### Changed
- LLM prompt now includes min/max pressure and max leak rate for richer context.

## [1.6.0] - 2026-03-14

### Added
- **On-demand summary regeneration via MQTT**: Publish any message to
  `cpap/{device_id}/command/regenerate_summary` to refire the LLM session summary
  for the latest completed session. Queries DB for most recent session metrics and
  calls the configured LLM provider. Requires `LLM_ENABLED=true`.
- **10 new tests** (125 total): 7 unit tests for regeneration decision logic
  (happy path, no-sessions, no-metrics, LLM-disabled, MQTT-down, topic format,
  payload-ignored) and 3 E2E integration tests (MQTT command -> DB query -> summary
  publish round-trip, empty-DB graceful abort).
- **OpenAI GPT-5.2 support**: Updated hms-shared to v1.5.1 which uses
  `max_completion_tokens` instead of deprecated `max_tokens` for OpenAI chat
  completions (required by GPT-5.2+).

### Fixed
- **DST bug in `getLastSessionStart()`**: `std::tm` initialized with `tm_isdst=0`
  caused `mktime` to interpret timestamps as standard time during DST, shifting
  session lookups by 1 hour. Fixed with `tm_isdst=-1` (auto-detect), matching
  every other `mktime` call in the codebase.

## [1.5.2] - 2026-03-14

### Fixed
- **Session completion not firing**: v1.5.1 fix was too aggressive — when the latest
  session's files stopped growing, it was skipped entirely (no download = no parse = no
  completion path). Now completion fires in the unchanged-files path, gated on two guards:
  `newly_completed` (DB dedup, fires once) AND `is_most_recent` (by timestamp, not scan order).
  Old sessions never trigger completion actions.

### Added
- **9 completion decision unit tests**: covers latest-first-time, latest-already-done,
  old-session, single-session, scan-order-independence, multi-session dedup, second-cycle
  no-fire scenarios.

## [1.5.1] - 2026-03-14

### Fixed
- **Session active bug**: Old completed sessions were calling `publishSessionCompleted()`
  every burst cycle, setting `session_active=OFF` even when a newer session was actively
  running. Now unchanged sessions only update the DB without touching MQTT state, and
  session completion is gated on `status == COMPLETED` after parsing.

## [1.5.0] - 2026-03-14

### Added
- **LLM session summaries**: After each CPAP session completes, generates a
  natural language summary via configurable LLM provider (Ollama, OpenAI,
  Gemini, or Anthropic Claude). Summary published to MQTT as retained message
  at `cpap/{device_id}/daily/session_summary` with HA MQTT discovery.
- **Multi-provider LLM client** from `hms-shared` library (`hms::LLMClient`):
  supports Ollama `/api/generate`, OpenAI `/v1/chat/completions`, Google Gemini
  `/v1beta/models/:generateContent`, and Anthropic `/v1/messages`.
- **Prompt template file** (`LLM_PROMPT_FILE`): customizable prompt with
  `{metrics}` placeholder substitution. Ships with default `llm_prompt.txt`.
- **Model eviction** (`keep_alive: 0`): Ollama unloads model from VRAM
  immediately after generating, freeing GPU memory between nightly sessions.
- **n8n workflow** (`C7VJL3y93XXNv8Cw`): MQTT trigger on session summary
  pushes notification to iPhone via Home Assistant.

### Configuration (env vars)
- `LLM_ENABLED` — `true`/`false` (default: `false`)
- `LLM_PROVIDER` — `ollama`, `openai`, `gemini`, `anthropic` (default: `ollama`)
- `LLM_ENDPOINT` — API base URL (default: `http://127.0.0.1:11434`)
- `LLM_MODEL` — model name (default: `llama3.1:8b-instruct-q4_K_M`)
- `LLM_API_KEY` — API key (not needed for Ollama)
- `LLM_PROMPT_FILE` — path to prompt template file
- `LLM_KEEP_ALIVE` — seconds to keep model loaded, 0 = evict (default: `0`)

### Changed
- CMakeLists.txt: added `hms_llm` static library from `hms-shared` (nlohmann_json + curl)
- DataPublisherService: 47 sensors (was 46), added `session_summary` to STR discovery

## [1.4.1] - 2026-03-07

### Changed
- **Session gap threshold**: Default changed from 2 hours to 1 hour (60 minutes),
  matching confirmed ResMed behavior (session ends 1 hour after last file close).
- **Configurable session gap**: New `SESSION_GAP_MINUTES` env var to override the
  default. Shown in startup configuration output.

## [1.4.0] - 2026-03-06

### Added
- **Local source mode** (`CPAP_SOURCE=local`): Run HMS-CPAP against a local directory
  instead of an ezShare WiFi SD card. Set `CPAP_LOCAL_DIR=/path/to/DATALOG` and the
  burst cycle reads EDF files from the filesystem (SMB mount, USB, manual SD copy).
  Same session grouping, change detection, parsing, DB, and MQTT pipeline — no ezShare
  or WiFi dongle needed. Docker example:
  ```
  docker run -v /mnt/sd-card:/data/DATALOG \
    -e CPAP_SOURCE=local -e CPAP_LOCAL_DIR=/data/DATALOG \
    -e DB_HOST=postgres -e MQTT_BROKER=mqtt \
    ghcr.io/hms-homelab/hms-cpap:latest
  ```
- `SessionDiscoveryService::discoverLocalSessions()` — static method for local filesystem
  session discovery with same date filtering and 48-hour recent session logic.
- Change detection in local mode uses file sizes from `std::filesystem::file_size()`
  stored in KB (same format as ezShare mode) for consistent comparison.

## [1.3.0] - 2026-03-06

### Added
- **`--reparse` CLI mode**: Re-parse sessions from local archive for a date range.
  Usage: `hms_cpap --reparse /mnt/public/cpap_data/DATALOG 2025-08-18 2025-09-09`.
  Scans date folders, groups files into sessions (same 2-hour gap logic), deletes
  old DB records (cascade), and saves freshly parsed data. Works with archived files
  that are no longer on the ezShare SD card.
- `SessionDiscoveryService::groupLocalFolder()` — static method for local filesystem
  session grouping (no EzShareClient dependency). Replicates the 2-hour gap splitting
  and CSL/EVE matching logic using `std::filesystem`.
- `DatabaseService::deleteSessionsByDateFolder()` — deletes sessions by `brp_file_path`
  date folder match with FK cascade to all child tables.

## [1.2.0] - 2026-03-06

### Added
- **STR.edf daily therapy summaries**: Parse ResMed STR.edf (81 signals, 1 record/day) for
  official AHI, mask timing, pressure/leak/SpO2 percentiles, device settings, and cumulative
  patient hours. Data unavailable from BRP/EVE/CSL parsing alone.
- **13 new MQTT sensors** under `cpap/{device_id}/daily/`: str_ahi, str_oai, str_cai, str_hi,
  str_rin, str_csr, str_usage_hours, str_mask_events, str_leak_95, str_press_95, str_spo2_50,
  str_patient_hours, ahi_delta (cross-validation of STR vs calculated AHI)
- **`cpap_daily_summary` PostgreSQL table**: 30-column schema with UPSERT for idempotent writes,
  JSONB mask_pairs with on/off timestamps
- **`--backfill` CLI mode**: `hms_cpap --backfill /path/to/STR.edf` parses and saves all records
- **Python backfill script** (`scripts/str_backfill.py`): Custom lenient EDF parser (pyedflib
  rejects ResMed's non-standard Physical Dimension), bulk upsert with deduplication
- **STR download in burst cycle**: Downloads STR.EDF from ezShare root via `downloadRootFile()`,
  saves last 7 days to DB, publishes latest to MQTT (non-fatal on failure)
- `EDFFile::findSignalExact()` for unambiguous signal lookup (MaskOn vs MaskOff)
- `EzShareClient::downloadRootFile()` for DATALOG root files
- 21 new tests: 11 STR parser tests, 10 integration tests (DB upsert, MQTT publish, end-to-end)
- HA discovery count updated from 33 to 46 sensors

### Fixed
- **`HAStatusOffline_DoesNotRepublish` test flaky failure**: Retained MQTT messages from prior
  runs were counted as new. Fix: drain retained messages before asserting.
- **DST-safe date computation in STR parser**: Uses calendar arithmetic (mktime with tm_mday
  overflow) instead of epoch + seconds, preventing 1-hour offset when crossing DST boundaries.

### Changed
- Project cleanup: removed stale files from root (async_client.cpp.o, mosquitto.conf,
  REPO_STRUCTURE.txt, CMakeLists.txt.backup), moved docs to docs/, ARM toolchain to cmake/,
  schema to scripts/

## [1.1.8] - 2026-03-06

### Fixed
- **Stale nightly metrics from previous nights overwriting current**: Old completed sessions
  (re-discovered every cycle via 48-hour window) published their nightly metrics to MQTT,
  overwriting current night's values. Fix: sleep-day comparison skips publish for sessions
  outside the current noon-to-noon window.
- **Nightly metrics only published on session completion**: Historical MQTT topics (usage hours,
  AHI, events) were never updated during an active session — only when "stopped" was detected.
  Fix: publish nightly metrics after every active session parse, so HA stays current in real time.

### Changed
- ARM cross-compilation uses toolchain file instead of CMakeLists.txt swap hack
- Removed hardcoded `/usr/local/include` from native CMakeLists.txt

## [1.1.7] - 2026-03-05

### Fixed
- **MQTT subscriptions lost after reconnect**: `set_connected_handler` restored `connected_` flag
  but did not re-subscribe topics (wiped by `clean_session=true`). The `homeassistant/status`
  subscription was silently lost, so HA restarts no longer triggered discovery republish. Fix:
  re-subscribe all stored callbacks in the connected handler.

## [1.1.6] - 2026-03-05

### Fixed
- **Historical metrics based on single BRP session instead of full night**: `publishHistoricalState()`
  was called with metrics from one BRP session only. Nights with multiple therapy periods (CPAP
  turned off and back on) showed partial duration and wrong AHI, because each BRP file creates its
  own session row. Fix: new `getNightlyMetrics()` aggregates all sessions in the same sleep day
  (noon-to-noon window), sums `duration_seconds` for total usage hours, uses `MAX` for event counts
  (all sessions share the same EVE file so events are identical), and recomputes AHI as
  `total_events / total_hours`. All historical MQTT metrics now reflect the full night's therapy.

## [1.1.5] - 2026-03-04

### Fixed
- **Historical MQTT never published on session completion**: When BRP files stopped changing
  (session complete), code called `publishSessionCompleted()` which only published
  `session_status=completed` and `session_active=OFF` — AHI, event counts, and all other
  historical metrics were never sent to Home Assistant. HA showed stale zeros for every session.
- Fix: on session completion, load `SessionMetrics` from DB via new `getSessionMetrics()` and
  call `publishHistoricalState(const SessionMetrics&)` before the status publish.

### Added
- `DatabaseService::getSessionMetrics()` — loads aggregated session metrics from
  `cpap_session_metrics` + `cpap_calculated_metrics` for MQTT republishing
- `DataPublisherService::publishHistoricalState(const SessionMetrics&)` — public overload
  that publishes historical MQTT topics directly from a metrics struct (no full CPAPSession needed)
- Unit tests: `SessionMetrics_DefaultValues_AreZero`, `SessionMetrics_PopulatedFromSession`,
  `PublishHistoricalState_PublishesAHIAndEvents`, `PublishHistoricalState_ZeroEvents_PublishesZeros`

## [1.1.4] - 2026-02-25

### Fixed
- **Docker build**: Added missing build dependencies (libjsoncpp-dev, libpqxx-dev, Paho MQTT C/C++ from source)
- **libpqxx 6.x compatibility**: Replaced `conn_->close()` with `conn_.reset()` in DatabaseService (close() is protected in libpqxx 6.x)

### Added
- `.dockerignore` to exclude sysroot (220 MB), build dirs, and unnecessary files from Docker context
- `curl` in runtime image for health check endpoint

### Changed
- Restored native CMakeLists.txt (was accidentally overwritten with ARM cross-compilation config)
- Docker image reduced to 99 MB with proper dependency management

## [1.1.3] - 2026-02-21

### Fixed
- **Event Metrics Publishing**: Fixed obstructive apneas, central apneas, and hypopneas not being published to Home Assistant
- **Database Schema**: Added missing event count columns to `cpap_session_metrics` table (obstructive_apneas, central_apneas, hypopneas, reras, clear_airway_apneas)
- **Data Integrity**: Event counts now correctly stored and retrieved from PostgreSQL database

### Added
- Unit tests for event counting in calculateMetrics() function
- Database migration script for backfilling event counts from cpap_events table
- Tests for mixed event types, high AHI scenarios, and zero-event sessions

### Changed
- Updated DatabaseService.insertSessionMetrics() to include all event type columns
- Improved SessionMetrics structure documentation

## [1.1.2] - 2026-02-15

### Fixed
- **MQTT auto-reconnection**: Fixed `connected_` flag not updating after successful auto-reconnect, causing publish failures even when connection was restored
- **Home Assistant integration**: Added subscription to `homeassistant/status` topic to automatically republish discovery messages when Home Assistant restarts
- **Connection reliability**: Improved resilience to network interruptions and broker restarts

### Added
- Unit tests for MQTT reconnection behavior (`tests/mqtt/test_MqttClient.cpp`)
- Unit tests for Home Assistant status subscription (`tests/services/test_DataPublisherService.cpp`)

## [1.1.1] - 2026-02-13

### Added
- Pi Zero 2 W support and optimization
- Improved session grouping logic
- Health check HTTP endpoint
- 52 unit tests with 95% coverage

### Changed
- Migrated from hardcoded config to environment variables
- Optimized memory footprint (6.5 MB)
- Improved EDF parsing performance

### Fixed
- Session boundary detection accuracy
- File locking race conditions
- MQTT reconnection stability

## [1.1.0] - 2026-02-10

### Added
- Session discovery service
- PostgreSQL archival with file path tracking
- 34 comprehensive metrics (real-time + summary)
- Active file writing detection
- Burst collection mode

### Changed
- Refactored service architecture
- Improved error handling
- Enhanced logging

## [1.0.0] - 2026-02-03

### Added
- Initial C++ implementation
- ez Share WiFi SD client
- EDF file parser (OSCAR algorithms)
- MQTT publishing
- Home Assistant auto-discovery
- PostgreSQL storage
- Basic session grouping

### Features
- ResMed AirSense 10/11 support
- Bridge and direct WiFi modes
- Configurable collection intervals
- Systemd service integration

---

## Version History Summary

- **1.6.0** - On-demand LLM summary via MQTT, OpenAI GPT-5.2 support, DST bug fix
- **1.5.2** - Session completion fix (v1.5.1 too aggressive), 9 completion tests
- **1.5.1** - Session active bug fix (old sessions overwriting active state)
- **1.5.0** - LLM session summaries (Ollama/OpenAI/Gemini/Anthropic), n8n notifications
- **1.4.1** - Configurable session gap threshold (SESSION_GAP_MINUTES)
- **1.4.0** - Local source mode (CPAP_SOURCE=local), no ezShare needed
- **1.3.0** - --reparse CLI for local archive re-parsing
- **1.2.0** - STR.edf daily therapy summaries, 13 new MQTT sensors, backfill CLI, project cleanup
- **1.1.8** - Stale nightly metrics fix, ARM toolchain cleanup
- **1.1.4** - Docker build fixes, libpqxx 6.x compatibility
- **1.1.3** - Event metrics publishing fixes
- **1.1.2** - MQTT reconnection fixes, Home Assistant status subscription
- **1.1.1** - Pi Zero 2 W optimization, comprehensive testing
- **1.1.0** - Session discovery, archival, 34 metrics
- **1.0.0** - Initial release with core functionality

[Unreleased]: https://github.com/hms-homelab/hms-cpap/compare/v1.6.0...HEAD
[1.6.0]: https://github.com/hms-homelab/hms-cpap/compare/v1.5.2...v1.6.0
[1.5.2]: https://github.com/hms-homelab/hms-cpap/compare/v1.5.1...v1.5.2
[1.5.1]: https://github.com/hms-homelab/hms-cpap/compare/v1.5.0...v1.5.1
[1.5.0]: https://github.com/hms-homelab/hms-cpap/compare/v1.4.1...v1.5.0
[1.4.1]: https://github.com/hms-homelab/hms-cpap/compare/v1.4.0...v1.4.1
[1.4.0]: https://github.com/hms-homelab/hms-cpap/compare/v1.3.0...v1.4.0
[1.3.0]: https://github.com/hms-homelab/hms-cpap/compare/v1.2.0...v1.3.0
[1.2.0]: https://github.com/hms-homelab/hms-cpap/compare/v1.1.8...v1.2.0
[1.1.8]: https://github.com/hms-homelab/hms-cpap/compare/v1.1.4...v1.1.8
[1.1.4]: https://github.com/hms-homelab/hms-cpap/compare/v1.1.3...v1.1.4
[1.1.3]: https://github.com/hms-homelab/hms-cpap/compare/v1.1.2...v1.1.3
[1.1.2]: https://github.com/hms-homelab/hms-cpap/compare/v1.1.1...v1.1.2
[1.1.1]: https://github.com/aamat09/hms-cpap/compare/v1.1.0...v1.1.1
[1.1.0]: https://github.com/aamat09/hms-cpap/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/aamat09/hms-cpap/releases/tag/v1.0.0
