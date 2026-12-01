#pragma once

#include "services/PrismaStore.h"

#include <cpapdash/parser/PrismaCardWriter.h>

#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::prisma_tree {

/**
 * Parser SDD-015 (W10 amends SDD-085 D4): a prisma night read only over
 * Bluetooth is ALSO written as the card files a prisma SMART max writes, so
 * OSCAR can open it from the archive folder and SleepHQ can take it.
 *
 * Everything comes from what the reader already keeps (W12): the 1 Hz live
 * runs (<data>/prisma/<serial>/live/*.csv), and the after-night answers as
 * they came (<data>/prisma/<serial>/raw/): the sd2cloud bundle, whose
 * configuration and statistics strings are written byte for byte, the
 * configuration, and base_datetime, the machine's own clock (W6).
 *
 * The tree is REDUCED (no flow, no events with times) and says so; the
 * parser's PrismaCardWriter decides every byte. A card night of the same
 * machine and sleep day always wins: nothing is written beside it.
 *
 * Root: <archive_dir>/prisma/, a machine root of its own (as Philips and BMC
 * cards get one under the archive folder), holding config.pscfg,
 * statistic.psstat and <10-digit serial>/<YYYYMMDD>/9000/.
 *
 * For OSCAR only. SleepHQ refused every Bluetooth-written variant (Albin,
 * 2026-12-01): a night whose only source is this writer is never sent to
 * SleepHQ; the skip is recorded with kSleepHqSkipReason. Card nights go to
 * SleepHQ as before.
 */

inline constexpr const char* kSleepHqSkipReason = "Bluetooth-only night: SleepHQ needs the card";

/// The archive's date folder (YYYYMMDD) holds only a Bluetooth-written prisma
/// night: written runs under <archive_dir>/prisma/<serial>/<date>/9xxx, no
/// card run of a prisma there, and no ResMed DATALOG/<date> files.
bool bluetoothOnlyNight(const std::string& archive_dir, const std::string& date_folder);

/// The archive folder's prisma root ("" when no archive folder is set).
std::string treeRoot(const std::string& archive_dir);

/// The machine's wall clock minus the reader's UTC, in ms, from the newest
/// base_datetime answer kept; nullopt when none was read.
std::optional<int64_t> clockShiftMs(const PrismaStore& store, const std::string& serial);

/// The newest sd2cloud bundle kept whose statistics carry `sleep_day`
/// ("YYYY-MM-DD"), padding removed; "" when none.
std::string bundleFor(const PrismaStore& store, const std::string& serial, const std::string& sleep_day);

/// The newest configuration answer kept, padding removed; "" when none.
std::string newestConfiguration(const PrismaStore& store, const std::string& serial);

/// The night as the parser's writer takes it. `fallback_shift_ms` is used when
/// no base_datetime was read (the host's own zone offset, with a warning in
/// `why`).
cpapdash::parser::PrismaBleNight nightFrom(const PrismaStore& store, const std::string& serial,
                                           const std::string& sleep_day, int64_t fallback_shift_ms,
                                           std::string* why = nullptr);

/// A card night of `serial` on `sleep_day` ("YYYY-MM-DD") sits under one of
/// `roots`: <root>/<10-digit serial>/<YYYYMMDD>/<NNNN>/signal_*.wmedf with a
/// folder the writer does not use (not 9xxx).
bool cardNightExists(const std::vector<std::string>& roots, const std::string& serial,
                     const std::string& sleep_day);

enum class Outcome { Written, TherapyOn, CardWins, NoRoot, NothingToWrite, Failed };
const char* outcomeName(Outcome o);

struct Result {
    Outcome outcome = Outcome::Failed;
    std::string night_dir;               // <root>/<serial folder>/<YYYYMMDD>, when written
    std::vector<std::string> files;      // paths relative to the root, when written
    std::vector<std::string> warnings;
    std::string error;
};

/// Writes (or rewrites) the Bluetooth night of `sleep_day`. Never while
/// therapy is on; never when `card_wins`. A rewrite replaces the night's
/// earlier written runs (a second run the same night, a newer bundle).
Result writeNight(const PrismaStore& store, const std::string& serial, const std::string& sleep_day,
                  const std::string& root, bool therapy_on, bool card_wins, int64_t fallback_shift_ms);

/// The host's zone offset now, in ms (the fallback clock).
int64_t hostOffsetMs();

}  // namespace hms_cpap::prisma_tree
