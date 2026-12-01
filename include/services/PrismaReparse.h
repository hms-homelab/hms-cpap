#pragma once
//
// SDD-086 P15 (D6): stored prisma nights read again after a parser change.
//
// `hms_cpap --reparse <card_root> <from> [to]` on a Löwenstein card lists the
// prisma runs whose nights fall in the range, each parsed again from the card
// beside what is stored for it (events, AHI): a dry run, nothing written.
// With `--apply` the owner asks for it: the rows of those nights' sessions
// (cpap_sessions with their metrics and events) are written to a backup file
// first, then each night is stored again in one transaction (replaceNight),
// its run cursors dropped (the next burst adopts the runs again) and the daily
// summary re-derived. Nothing runs unless the owner runs it.
//
#include "database/IDatabase.h"
#include "services/PrismaIngestion.h"

#include <string>
#include <vector>

namespace hms_cpap::prisma_reparse {

struct RunReport {
    std::string run;            ///< "<YYYYMMDD>/<run folder>/<NNN>" (prisma_runs::runKey)
    std::string night;          ///< YYYYMMDD
    std::string start;          ///< "YYYY-MM-DD HH:MM:SS"
    bool stored{false};         ///< a session with this start is in the database
    int stored_events{-1};      ///< its stored total_events, -1 when none
    double stored_ahi{-1};
    int events{-1};             ///< the parse now; -1 when it did not parse
    double ahi{-1};
};

struct Plan {
    std::vector<RunReport> runs;
    std::vector<std::string> nights;   ///< YYYYMMDD, oldest first
};

/// [from] / [to]: YYYYMMDD, both included. Reads only.
Plan plan(IDatabase& db, PrismaIngestion& ing, const std::string& device_id,
          const std::string& device_name, const std::string& from, const std::string& to);

struct Applied {
    bool ok{false};
    std::string backup;    ///< the backup file written first
    int nights{0};         ///< nights stored again
    int saved{0};          ///< sessions saved
    std::string why;       ///< when not ok
};

/// The plan's nights stored again, after their rows are written to a backup
/// file in [backup_dir]. Nothing is written to the database when the backup
/// could not be.
Applied apply(IDatabase& db, PrismaIngestion& ing, const std::string& device_id,
              const std::string& device_name, const std::string& from, const std::string& to,
              const std::string& backup_dir);

}  // namespace hms_cpap::prisma_reparse
