#pragma once
//
// SDD-086 P3, P4 (D7): a ResMed day's bi-level and ASV pressures are its
// active therapy's, set on the parsed STR record the way CpapDash's ingest
// sets them. The STR.edf itself is never rewritten for this: it stays shaped
// like a card's, for OSCAR.
//
// An AirSense or AirCurve writes every therapy profile on every day, and an
// AirSense 11's STR lists every profile's labels, ASV's too. So the parser's
// own pass, which reads the family from the labels, can file an AirSense 11
// AutoSet as ASV and leave another therapy's pressures on its day. Two things
// name the therapy better, and are used here:
//
//   - the machine's own identity (Identification.json / .tgt: its model): the
//     family, in which the day's Mode is read (parser therapyOfStrMode). An
//     AutoSet or CPAP machine keeps no bi-level pressure at all;
//   - for an AirSense 11 read over Bluetooth through a mule, the settings
//     history record in force that day (As11StrWriter bluetoothTherapies): its
//     active profile names every therapy, ST, Timed, ASV and ASVAuto included,
//     which the STR's Mode does not (SDD-057 D11: Mode is still never guessed).
//
// With neither, the parser's own reading stands.
//
#include "parsers/CpapdashBridge.h"
#include "utils/MachineIdentity.h"

#include <cpapdash/parser/TherapyProfile.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap {

/// The family a machine's model names, as CpapDash's ingest reads it:
/// "ASV" or "Adapt" an ASV, "AirCurve" / "VPAP" / "Lumis" / "BiLevel" a
/// bi-level, "AutoSet" an AutoSet, "CPAP" / "Elite" a CPAP. nullopt for a model
/// that names none (or no model).
std::optional<STRDailyRecord::Family> familyOfModel(const std::string& model);

/// The STR day a parsed record is filed under (days since 1970-01-01), read
/// from its record_date label (SDD-074 D4).
int64_t strDayOf(const STRDailyRecord& r);

/// Each of [records] keeps only its active therapy's pressures: a day in
/// [bluetooth] takes that therapy's (as ingest's applyStrSettings); any other
/// day, when [machine]'s model names a family, its Mode read in that family
/// (as ingest's STR parse). Returns how many records changed.
int keepActiveTherapy(std::vector<STRDailyRecord>& records, const MachineIdentity& machine,
                      const std::map<int64_t, cpapdash::parser::ResMedTherapy>& bluetooth = {});

/// The same for an STR read from the card root [str_root]: the Bluetooth
/// therapies kept there, and [machine].
int keepActiveTherapyAt(std::vector<STRDailyRecord>& records, const std::string& str_root,
                        const MachineIdentity& machine);

}  // namespace hms_cpap
