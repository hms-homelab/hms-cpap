#pragma once
//
// SDD-098 4.1, 4.3: one upload from an iPhone, from its bytes to its answer.
//
// POST /api/health/apple is the one route an app outside the browser pushes
// data into, so it is the one route that asks for a token:
// "Authorization: Bearer <token>", the token made on the Apple Watch card.
//
//   - no token made yet: 404, as if the route were not there;
//   - no token sent, or another one: 401;
//   - a body that is not the format: 400, with words a person can be shown;
//   - otherwise 200 with counts: per kind what was new, what was already
//     held and what was skipped, and the sleep days touched.
//
// The same body sent again answers 200 and stores nothing new. Nothing here
// logs a token, a value or a source name; the answer carries counts and
// dates only.
//
#include <json/json.h>

#include <string>

#include "database/IDatabase.h"
#include "services/WatchNight.h"

namespace hms_cpap::apple_health {

/// A new token: 32 random bytes as 64 hex characters.
std::string makeToken();

/// The Shortcut's name. iOS names an imported Shortcut after its file, and
/// the Connect link finds it by this name, so the file is served under it.
inline constexpr const char* kShortcutName = "Send my night to hms-cpap";

/// The link that runs the Shortcut once with [address] and [token] as its
/// input, two lines; the Shortcut keeps them and uses them on every later run.
std::string connectLink(const std::string& address, const std::string& token);

/// The phone's page (SDD-098 4.4): "Add the Shortcut" and "Connect it to this
/// hms-cpap". [token] empty: the page says to set it up on the card first.
/// The address is the page's own, as the phone reached it, worked out in the
/// page; connectLink's encoding is repeated there.
std::string phonePage(const std::string& token);

/// Whether [authorization] carries [token]: "Bearer <token>", the token
/// alone, or "Bearer Bearer <token>", with spaces or a line break around it.
/// The person only ever handles the token; the word is ours. Compared in
/// constant time. False when [token] is empty.
bool bearerMatches(const std::string& authorization, const std::string& token);

struct Answer {
    int         status = 200;
    Json::Value body{Json::objectValue};
};

/// The whole of one upload. [token] is the configured one ("" = not set up).
Answer takeUpload(IDatabase& db, const std::string& token, const std::string& authorization,
                  const std::string& body, const watch_night::WallOffset& wall_offset);

}  // namespace hms_cpap::apple_health
