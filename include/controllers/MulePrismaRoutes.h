#pragma once
#ifdef BUILD_WITH_WEB
//
// SDD-085 through a Mule & Miner: the Devices page's "Read now" for a unit's
// prisma (web port). The mode and the pairing are plain unit commands on
// POST /api/mule/command (config {"ble_machine": "prisma"}, prisma_bond).
//
//   POST /api/mule/{serial}/prisma/read   202 {ok, result: "reading", req_id};
//                                         409 {ok: false, result: offline |
//                                         mode_off | not_paired | therapy | busy}
//
#include "mule/MulePrisma.h"

namespace hms_cpap::mule {

/// Registers the route above; `prisma` outlives the app. Null: nothing.
void installPrismaRoutes(MulePrisma* prisma);

}  // namespace hms_cpap::mule

#endif  // BUILD_WITH_WEB
