# Web Upload — CPAP zip + O2 Ring CSV (4.4.5)

hms-cpap serves a web upload page so data can be brought in by hand, without the
SD-card sync loop. It mirrors the cpapdash-api upload UX (two drop zones) but
stays on the trusted LAN (no auth).

Page: `frontend/.../pages/upload/` → nav "Upload" → route `/upload`.

## Endpoints (no auth — trusted LAN)

| Endpoint | Method | Body | Behaviour |
|----------|--------|------|-----------|
| `/api/upload/cpap` | POST | multipart `file` (.zip) | Extract → reparse (async) |
| `/api/upload/oximetry` | POST | multipart `file` (.csv) | Parse → store (sync) |

Both raise nothing on their own; they only run when a file is posted. The Drogon
client max body size is set to 512 MB (`main.cpp`) so multi-MB uploads aren't
rejected with `413`.

### CPAP zip — `/api/upload/cpap`

Wired only when an archive (`config.local_dir`) is configured. The handler:

1. Writes the upload to a temp file, then `PrismaIngestion::extractZip` into a
   staging dir.
2. **Reads what the card is** (`classifyUploadedCard`, `services/CardUpload.h`,
   SDD-031), by its files, not by the install's configured format. A **Sefam**
   S.Box/SleepBox card is merged into `<data_dir>/uploads/sefam/`, and a **BMC
   / React Health Luna** card into `<data_dir>/uploads/bmc/`, and a **Resvent
   iBreeze** card (its `THERAPY/RECORD` tree) into `<data_dir>/uploads/resvent/`. A
   **Löwenstein** card has each `.pdat` opened into
   `<data_dir>/uploads/lowenstein/<file stem>/`, and a Prisma Smart tree is
   copied. The backfill worker then imports every session on the card the
   database does not hold yet, older nights included, and re-derives the daily
   summary. There is no MQTT and no AI summary for uploaded history. The reply
   is `{status: "queued", format, sessions_found, dates[], message}`, and the
   counts come through `/api/backfill/status`. Steps 3 to 5 are the ResMed
   path.
3. **Mirrors the card** into the archive (`mirrorCardInto`, `utils/CardImport.h`):
   eight-digit date folders land under `DATALOG/`, and everything else keeps its
   path relative to the card root, so uploads are permanent and the archive looks
   like the card did. The card root is found inside the extraction, so a zip that
   wraps its contents in a folder works the same as one that does not.
4. Triggers `BackfillService::trigger(minDate, maxDate, "")` to reparse those
   nights from the archive — **async**. The page polls `/api/backfill/status`.
5. Returns `{status: "queued", sessions_found, dates[], files_copied,
   files_skipped, str_found}`.

**Upload the card ROOT**, the folder holding both `STR.edf` and `DATALOG`. That
is the layout SDD-010 pins and the one this handler expects.

**A `.cpapcard`** (CpapDash Desktop's Export for HMS CPAP, SDD-061) is such a
zip with the card's layout in a `baseline.cbl1` entry. Before the card is
queued, the handler reads that entry (`readCardLayout`, `services/CpapCard.h`;
over 32 MB unpacked is refused before it is inflated), and hands it to the
Sleep Bridge, which checks it by content and keeps it
(`docs/SLEEP_BRIDGE_LOCAL_STREAM.md`, "A card learned on a computer"). The
reply gains `card_layout`: what was kept and which bridges take it, or
`{error}` when it was refused; the nights import either way. The importer
removes the entry from the extracted card before step 2, so it never reaches
the archive.

`STR.edf` is no longer out of scope: if it is in the zip it is archived at the
card root and backfill picks it up, so the daily summary comes from the machine's
own record instead of being derived from sessions. It used to be dropped silently
while the endpoint still answered `queued`, which is issue #23 — a night then
reported AHI 0.0 against an STR that said otherwise. `hms_cpap --backfill
<STR.edf>` still works and is no longer the only way, which matters because a
web-upload user has no shell.

The only filter is `residualSkip` (`utils/CardResidue.h`): OS junk, media, office
documents, anything over 20 MB, and `ezshare.cfg`, which can hold WiFi
credentials. Whole-card containers (`.pdat`, `.pcfg`) are exempt from the size
cap — a Löwenstein card is one compressed blob, and capping it would drop the
only file there is. Real card files nothing would think to allowlist
(`Identification.tgt`, `*.crc`, `Journal.dat`) are kept.

### O2 Ring CSV — `/api/upload/oximetry`

The round trip goes both ways now. `O2RingCsvWriter` renders a stored session
back into the same CSV, and the SleepHQ export ships it as its own import,
separate from the night's therapy files (SDD-015). The reader stays permissive
about dialects; the writer emits one.


`O2RingCsvParser::parse(content, filename)` → `saveOximetrySession("o2ring", …)`,
synchronous. Returns `{samples, valid_samples, avg_spo2, min_spo2,
sample_interval, duration_seconds}`.

`O2RingCsvParser` (`src/services/O2RingCsvParser.cpp`) yields the shared
`cpapdash::parser::OximetrySession` and reuses `VLDParser::calculateMetrics`, so
the upload path produces the same metrics/storage as the BLE/VLD path. Notes:

- Timestamp dialects: 24-hour `06:53:07 Apr 12 2026` **and** the O2 Ring S
  12-hour, quoted, comma-after-day form `"11:20:29PM Jun 19, 2026"`.
- Sample interval is **auto-detected** (smallest positive gap) — per-second
  exports aren't duration-inflated.
- Sentinels (SpO₂ 255 / HR 65535) → `0xFF` + invalid (also keeps the 16-bit HR
  sentinel from overflowing the `uint8_t` field).

## Wiring

Controller methods `uploadCpapZip` / `uploadOximetryCsv` (`CpapController`) read
the multipart file and delegate to static callbacks set in `main.cpp`
(`cpap_zip_import_` / `oxi_csv_import_`) where the DB + archive + backfill service
are in scope — the same static-callback pattern used by `backfill_trigger_`.

## Validated

Against real data in `/mnt/public/cpap_data` on a throwaway instance: a 2-night
zip → 3 sessions parsed (0 errors), and a Wellue CSV → 5462 samples (interval
auto-detected). Unit: `tests/services/test_O2RingCsvParser.cpp` (5 tests).
