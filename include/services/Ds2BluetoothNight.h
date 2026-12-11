#pragma once
//
// A DreamStation 2's Bluetooth night stays the night.
//
// A DreamStation 2 encrypts its card, and hms-cpap holds no way to decrypt it:
// its card is read only through the user's own OSCAR (OscarCardReader), or by
// the plain Philips path when a card happens to be unencrypted. The night the
// machine sends over Bluetooth (Ds2NightImport, files of source "ble-ds2") is
// the one DreamStation 2 night hms-cpap decodes itself. So, unlike an AirSense
// 11 (SDD-077 D2, where the card wins), a card copy of a DreamStation 2 night
// never replaces the Bluetooth one: the Bluetooth night is kept and shown, and
// the card's files stay beside it, in the card archive on disk, where OSCAR
// and the backups read them.
//
// Card paths call bluetoothNightHolds before they store a session: when it is
// true they store nothing and delete nothing.

#include "database/IDatabase.h"
#include "services/As11NightImport.h"

#include <chrono>
#include <string>

namespace hms_cpap {

/// A Bluetooth-built night (constructed files) is stored for [device_id] over
/// any part of [start, end]: a card session there is kept beside it, not
/// stored over it.
inline bool bluetoothNightHolds(IDatabase& db, const std::string& device_id,
                                std::chrono::system_clock::time_point start,
                                std::chrono::system_clock::time_point end) {
    for (const auto& span : As11NightImport::storedSpansOverlapping(db, device_id, start, end))
        if (span.constructed) return true;
    return false;
}

}  // namespace hms_cpap
