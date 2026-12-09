#pragma once
//
// SDD-096 D10: the whole copy of STR.edf a Sleep Bridge's rebuild lays its
// captured sectors over.
//
// A ResMed machine rewrites only its STR's header and the day's record, so a
// bridge that came after the card never sees the rest of that file and the
// rebuild holds it. Given a whole copy from before (an ez Share read the same
// machine, the bridge's own folder kept one), the rebuild returns the file as
// it stands now (IRebuilder::baseFile), and the mask-off is read from it the
// moment the machine writes it.
//
// The copy must be this machine's: the serial in its header (SRN=) against
// the card's own identification. A card that has not named its machine yet
// gets no base; it is looked for again at the next step.
//
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::sleepbridge {

/// A copy put beside the bank by hand, or by whatever read the card before.
constexpr const char* kStrBaseFile = "str-base.edf";

/// The machine's serial in an STR's header: the digits after "SRN=" in the
/// recording field (bytes 88..168). "" when the bytes carry none.
std::string strSerial(const std::string& edf);

/// The machine's serial as the rebuilt card says it: "#SRN <digits>" in
/// Identification.tgt, or "SerialNumber" in Identification.json. "" while the
/// card has neither.
std::string cardSerial(const std::string& card_root);

struct StrBase {
    std::string path;    ///< where it was found
    std::string bytes;
};

/// The first of `candidates` that is an STR of the machine `serial`: readable,
/// at least a header, its SRN the same. Nullopt when `serial` is empty or none
/// is; `why`, when given, says what became of each candidate that exists.
std::optional<StrBase> findStrBase(const std::vector<std::string>& candidates,
                                   const std::string& serial, std::string* why = nullptr);

/// D10's order for one bridge: the STR its folder already holds (the newest,
/// a merge of an earlier run), the copy beside its bank, the install's
/// archive.
std::vector<std::string> strBaseCandidates(const std::string& card_root,
                                           const std::string& batches_dir,
                                           const std::string& archive_dir);

}  // namespace hms_cpap::sleepbridge
