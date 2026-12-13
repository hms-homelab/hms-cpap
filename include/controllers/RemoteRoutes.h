#pragma once
//
// hms-cpap SDD-100 R10: the remote access routes. They read the request and
// write RemoteService's answers; nothing else lives here.
//
//   GET    /api/remote                     switch, state, address, phones, waiting pairings
//   POST   /api/remote/pair                {phone_key, name}: start a pairing (home only)
//   GET    /api/remote/pair/{id}           waiting, paired, declined or expired (home only)
//   POST   /api/remote/pair/{id}/confirm   the card's Confirm
//   POST   /api/remote/pair/{id}/decline   the card's Decline
//   DELETE /api/remote/phones/{id}         Remove: forgets the key, closes its channels
//
// The switch itself is cpapdash.remote, saved with PUT /api/config.
//
#include "remote/RemoteService.h"

#include <memory>

namespace hms_cpap {

void installRemoteRoutes(std::shared_ptr<remote::RemoteService> service);

}  // namespace hms_cpap
