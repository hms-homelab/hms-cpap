#pragma once
//
// SDD-086 P8, P9 (D3, D4): a Löwenstein prisma's run read as it grows, and
// its night closed on the machine's own stop write, as CpapDash's ingest reads
// the same files (ingest SDD-064).
//
// A prisma appends whole records to the open run's signal_NNN.wmedf and whole
// elements to its event_NNN.xml while it records. Before this, the burst
// parsed a run once, at whatever size it had at the first look, marked it
// completed and never read it again. Now every run file has a cursor
// (IDatabase::PrismaCursor, one table on every engine): the signal's whole
// records read and complete minutes, the event file's consumed bytes and
// events kept, and the file's size and mtime when it was read.
//
// Each look (one burst):
//   - a run whose files moved (size or mtime, never size alone) is read from
//     its cursors with the parser's parseSignalTail / parseEventTail;
//   - it is parsed whole again (the staged pair, the stored session
//     replaced) when the cloud would: its first sight, a restart (the file got
//     shorter), a minute newly complete, or a new named event. A
//     meaning-open RespEventID (330, 1230, 1240, 1241) counts toward nothing
//     here: it is stored with the next parse;
//   - otherwise only the cursor moves;
//   - an event file whose signal has not arrived is not listed as a run, so
//     it waits (its times count from the signal's start), as ingest's
//     no_signal_yet.
//
// *** THE NIGHT CLOSES ON THE MACHINE'S STOP WRITE, NEVER A TIMER (D3, P9). ***
// A SMART max writes statistic.psstat at the card root before a run and after
// its stop, never during it (ingest SDD-064, the bench run of 2026-11-30). So a
// run is closed when statistic.psstat was written at or after the run's last
// growth (its files' newest mtime): it is parsed once more, completed with the
// end its data carries, and its night is announced (night_landed). A run that
// grows after that is open again, and the next stop write closes it again and
// announces the night again (the listeners take a repeat). Nothing here looks
// at a clock.
//
// A card with no statistic.psstat at its root at all (a copy of a card whose
// layout does not write one) keeps the rule it had: each parse of a run
// completes it.
//
// A run stored before cursors existed, outside the newest night folder, is
// given its cursors without a parse (adopted), so an upgrade does not read the
// whole history again.
//
#include "database/IDatabase.h"
#include "parsers/CpapdashBridge.h"
#include "services/PrismaIngestion.h"

#ifdef CPAPDASH_WITH_LOWENSTEIN
#include <cpapdash/parser/PrismaParser.h>
#endif

#include <chrono>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap::prisma_runs {

/// What one read of a run file completed, and whether the run parses.
struct Step {
    bool parse{false};
    std::string why;            ///< first_sight | restarted | minute | event | waiting
    long long position{0};      ///< the next cursor: whole records, or bytes consumed
    long long done{0};          ///< complete minutes, or RespEvents kept
    long long grew{0};          ///< records (signal) or bytes (events) past the cursor
    int named_events{0};        ///< new RespEvents the parser names
    int unnamed_events{0};      ///< new meaning-open ones (kept, never a reason to parse)
    bool restarted{false};
};

#ifdef CPAPDASH_WITH_LOWENSTEIN
/// [before]: the file's cursor, nullptr at its first sight.
Step signalStep(const IDatabase::PrismaCursor* before, const cpapdash::parser::PrismaSignalTail& t);
Step eventStep(const IDatabase::PrismaCursor* before, const cpapdash::parser::PrismaEventTail& t);
#endif

/// The run's key on the card: "<YYYYMMDD>/<run folder>/<NNN>".
std::string runKey(const PrismaSessionFile& run);

/// The machine's stop write, at the card root.
inline constexpr const char* kStopWrite = "statistic.psstat";

/// What one look did.
struct Look {
    bool ok{true};
    int runs{0};          ///< runs on the card (removed nights left out)
    int read{0};          ///< runs whose files moved and were read from their cursors
    int parsed{0};        ///< runs parsed whole and stored
    int waiting{0};       ///< runs read whose growth completed nothing
    int adopted{0};       ///< stored runs given cursors without a parse
    int closed{0};        ///< runs closed this look (their nights landed)
    int reopened{0};      ///< closed runs that grew again
    bool any_open{false}; ///< a run is open after this look
    /// The sessions stored this look, oldest first: published as they are.
    std::vector<CPAPSession> saved;
    /// Whether each of `saved` was closed this look.
    std::vector<bool> saved_closed;
    /// The starts of the runs closed this look: their nights landed.
    std::vector<std::chrono::system_clock::time_point> landed;
};

/// One look at [ing]'s card for [device_id]: read, parse, store and close as
/// above. [removed]: the nights an operator removed (SDD-029), never read.
Look look(IDatabase& db, PrismaIngestion& ing, const std::string& device_id,
          const std::string& device_name, const std::set<std::string>& removed);

}  // namespace hms_cpap::prisma_runs
