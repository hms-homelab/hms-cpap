#pragma once
//
// SDD-103: ring recordings are saved as oximetry files.
//
// Every stored ring recording is written to <data_dir>/oximetry/, the folder
// OSCAR and other sleep apps can import from:
//
//   O2Ring_<YYYYMMDDHHMMSS>.csv   the CSV the ring's own app exports (the
//                                 parser's writeO2RingCsv, the same bytes
//                                 SleepHQ gets), for every source
//   O2Ring_<YYYYMMDDHHMMSS>.vld   the ring's own file, byte for byte, beside
//   (or .o2s)                     the CSV, when the recording came off the
//                                 ring as its own file
//
// Written at the store sites, right after the save succeeds, never on a timer,
// and a live sample writes nothing. Storing a recording again rewrites its
// files. Nothing here is sent anywhere: the CpapDash outbox is a separate
// store and is unchanged. With download_oximetry.enabled off nothing is
// written, and files already written stay.
//
#include "database/IDatabase.h"

#include <cpapdash/parser/VLDParser.h>

#include <string>

namespace hms_cpap::oximetry_files {

/// <data_dir>/oximetry
std::string rootFor(const std::string& data_dir);

/// Where the files go ("" = nowhere: nothing is written).
void setRoot(const std::string& root);
std::string root();

/// download_oximetry.enabled. Off until set, so nothing is written by default
/// in a build or a test that never sets it.
void setEnabled(bool on);
bool enabled();

/// The CSV's name for [row]: <device>_<start>.csv, device "O2Ring" (the
/// parser's o2RingCsvFilename, which names it from the recording's start).
std::string csvName(const cpapdash::parser::OximetrySession& row);

/// A recording [row] was stored with [origin]. [raw] is the ring's own file
/// when the recording came off the ring as one (written byte for byte beside
/// the CSV), else empty. Returns the CSV's name, "" when nothing was written:
/// the setting is off, there is no folder, the recording is a live session or
/// an Apple Watch's readings (SDD-098), or it has no samples.
std::string stored(const cpapdash::parser::OximetrySession& row,
                   const IDatabase::OximetryOrigin& origin, const std::string& raw);

/// "Write past recordings" (SDD-103 D5): every recording in the database,
/// once. [archive_dir] is the archive whose DATALOG keeps a ring's own file,
/// read for a recording whose file is there and parses to the same start.
/// Returns how many recordings were written; 0 when the setting is off.
int writePast(IDatabase& db, const std::string& archive_dir);

}  // namespace hms_cpap::oximetry_files
