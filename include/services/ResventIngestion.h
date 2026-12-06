#pragma once

#include "parsers/CpapdashBridge.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap {

// A Resvent iBreeze card in a folder (SDD-095): a card reader, a folder a Sleep
// Bridge rebuilds, or an uploaded card. The machine writes a session's files
// only when the session has ended, so every session read here is closed.
class ResventIngestion {
public:
    explicit ResventIngestion(std::string card_root);

    /// The folder that holds THERAPY/RECORD, at [root] or up to [max_depth]
    /// folders below it. Empty when there is none.
    static std::optional<std::string> findCardDir(const std::string& root, int max_depth = 3);

    struct Read {
        bool ok = false;
        std::string error;                 ///< set when !ok
        std::string card_dir;
        int days_on_card = 0;
        int days_read = 0;                 ///< day folders parsed this time
        std::vector<std::unique_ptr<CPAPSession>> sessions;   ///< oldest first
        std::vector<std::string> problems;                    ///< files left out, by name
    };

    /// The sessions of every day folder that changed since the last call (its
    /// files' names, sizes and times); the first call reads them all. A day
    /// that did not change is not parsed again and returns nothing.
    Read readSessions(const std::string& device_id, const std::string& device_name);

    /// Every session of the card, whatever was read before. For an import.
    Read readAll(const std::string& device_id, const std::string& device_name) const;

private:
    Read read(const std::string& device_id, const std::string& device_name,
              std::map<std::string, std::string>* seen) const;

    std::string root_;
    std::map<std::string, std::string> seen_;   // day folder -> its files' signature
};

}  // namespace hms_cpap
