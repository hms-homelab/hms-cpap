#pragma once

#include "clients/PrismaBleReader.h"

#include <json/json.h>

#include <string>
#include <vector>

namespace hms_cpap::prismaapi {

/**
 * The Devices page's prisma endpoints (SDD-085), as plain functions over
 * PrismaBleReader so the answers are tested without a web server or
 * Bluetooth. CpapController only routes to them.
 *
 *   GET    /api/prisma/ble/status
 *          {compiled, enabled, backend, paired, pairing_running,
 *           pairing: {state, seconds_left, machine_name, error},
 *           machine: {name, address, serial, device_type, firmware,
 *                     firmware_before, firmware_changed_at} | null,
 *           link: {state, detail, connected_since, last_heard, therapy},
 *           read_pending, last_read: {at, attempt_at, files, error} | null,
 *           nights: [summary-only nights, newest first],
 *           trigger: "night_end" | "manual", night_sources: [...],
 *           read_mode: "daily" | "manual", read_at: "HH:MM", next_read_at}
 *   POST   /api/prisma/ble/pair/start   {understood: true} -> {ok, state};
 *                                       400 without the tick (D3), 409 while pairing
 *   POST   /api/prisma/ble/pair/code    {code: "1234"} -> {ok}; 400 not four digits,
 *                                       409 when no code is asked for
 *   POST   /api/prisma/ble/pair/cancel  {ok, state: "cancelled"}
 *   POST   /api/prisma/ble/read         202 {ok, result: "asked"}; 409 not paired or pairing
 *   DELETE /api/prisma/ble/pairing      {ok, unpaired_os}
 *   GET    /api/prisma/live             the live figures (PrismaLiveStats::toJson)
 *
 * `state` and `result` are stable codes the page translates; `error` and
 * `detail` are English, for the log.
 */
struct Reply {
    int status = 200;
    Json::Value body;
};

/// The read schedule (SDD-064's rule, D2) and what else can start a read.
struct Trigger {
    std::vector<std::string> sources;
    std::string read_mode = "daily";
    std::string read_at = "11:00";
    long long next_read_at = 0;
};

Reply status(const PrismaBleReader* r, bool compiled, bool enabled, const Trigger& trigger);
Reply pairStart(PrismaBleReader* r, bool compiled, bool enabled, const Json::Value& body);
Reply pairCode(PrismaBleReader* r, const Json::Value& body);
Reply pairCancel(PrismaBleReader* r);
Reply read(PrismaBleReader* r, bool compiled, bool enabled);
Reply forget(PrismaBleReader* r);
Json::Value live(const PrismaBleReader* r, bool enabled);

}  // namespace hms_cpap::prismaapi
