#pragma once

#include "database/IDatabase.h"
#include "services/PrismaStore.h"

#include <json/json.h>

#include <set>
#include <string>

namespace hms_cpap::prisma_import {

/**
 * SDD-085 D4 and section 8: a prisma night read over Bluetooth goes into
 * hms-cpap's night list as a SUMMARY-ONLY night.
 *
 * It is one cpap_daily_summary row with index_source 'prisma_ble' (never
 * 'str', never 'computed': it is not card data), index_kind 'ungraded', and
 * the AHI and every event index empty (NULL, never 0: no events come over
 * Bluetooth). It holds usage, the therapy runs as mask on/off pairs, pressure
 * (converted from hPa to cmH2O as the card parser does), the breath rate, and
 * the machine's leak figure in leak_raw_50/95/max: its unit is not
 * confirmed, so the L/min columns (leak_50/95/max) stay NULL and nothing that
 * labels or rates leak in L/min ever reads it. There are no cpap_sessions and no session
 * files; the night reaches OSCAR (never SleepHQ) as reduced card files written
 * beside it (parser SDD-015 W10, services/PrismaCardTree.h), never as sessions.
 *
 * The card stays the full source: a night that has sessions is never
 * written, and a row another source owns is never touched. When the card's
 * sessions arrive later, the session aggregate takes the row over.
 *
 * Written with portable SQL through IDatabase::executeQueryChecked, so the
 * same code runs on SQLite, MySQL and PostgreSQL.
 */

inline constexpr const char* kSource = "prisma_ble";
inline constexpr double kHpaToCmH2O = 1.0197;

enum class Outcome {
    Imported,      // a new row
    Updated,       // its own row, rewritten
    HasSessions,   // the night has sessions (the card's): left alone
    OtherSource,   // another source owns the day's row: left alone
    Removed,       // SDD-029: the user removed this night
    Invalid,       // no sleep day, or no usage
    Failed,        // the database refused
};
const char* outcomeName(Outcome o);

Outcome writeNight(IDatabase& db, const std::string& device_id, const Json::Value& night,
                   const std::set<std::string>& removed = {});

struct Result {
    int imported = 0, updated = 0, skipped = 0, failed = 0;
};

/// Every summary-only night the store holds, written (idempotent).
Result importAll(IDatabase& db, const std::string& device_id, const PrismaStore& store,
                 const std::set<std::string>& removed);

}  // namespace hms_cpap::prisma_import
