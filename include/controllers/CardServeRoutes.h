#pragma once
//
// hms-cpap SDD-104: this install's card, served the way an ez Share serves it.
//
//   GET /dir?dir=A:<path>     a folder, as the card's HTML listing (D1)
//   GET /download?file=<path> a file's bytes, with Range (D1)
//   GET /api/status           {serial, fw, mode: "hms-cpap"} (D2)
//
// All three answer 404 unless serve_cards.enabled is on, and 404 for a request
// that came through the paired-phone relay (D3). The paths and the bytes are
// cardtree's (services/CardTree.h); this file is the thin Drogon layer.
//
#include <functional>
#include <string>

namespace Json {
class Value;
}

namespace hms_cpap {

struct AppConfig;

/// What the routes read on each request. Providers, not values, so a Settings
/// change or a card that appears later is seen without a restart.
struct CardServe {
    std::function<bool()> enabled;         ///< serve_cards.enabled
    std::function<std::string()> root;     ///< the served card root, "" when none yet
    std::function<std::string()> serial;   ///< the machine's serial, "" when not known
    std::string version;                   ///< hms-cpap's version, for /api/status
};

/// Registers the three routes on drogon::app(). Call before app().run().
void installCardServeRoutes(CardServe serve);

/// The switch from a settings body, {"serve_cards": {"enabled": bool}}, into
/// `config`. The Settings save and the wizard's finish both call it. A body
/// without the switch leaves it as it was.
void applyCardServeSetting(const Json::Value& body, AppConfig& config);

}  // namespace hms_cpap
