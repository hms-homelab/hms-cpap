#include "utils/ActiveTherapy.h"

#include "services/As11StrWriter.h"
#include "utils/MachineZone.h"

#include <cctype>

namespace hms_cpap {

namespace {

using Family = STRDailyRecord::Family;

// What a record's therapy fields hold, to tell whether a pass changed them.
bool samePressures(const STRDailyRecord& a, const STRDailyRecord& b) {
    return a.bl_max_ipap == b.bl_max_ipap && a.bl_min_epap == b.bl_min_epap && a.bl_ps == b.bl_ps &&
           a.bl_ipap == b.bl_ipap && a.bl_epap == b.bl_epap && a.asv_start_press == b.asv_start_press &&
           a.asv_epap == b.asv_epap && a.asv_max_ps == b.asv_max_ps && a.asv_min_ps == b.asv_min_ps &&
           a.asvauto_min_epap == b.asvauto_min_epap && a.asvauto_max_epap == b.asvauto_max_epap;
}

}  // namespace

std::optional<Family> familyOfModel(const std::string& model) {
    std::string m;
    for (const char c : model) m += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto has = [&](const char* s) { return m.find(s) != std::string::npos; };
    if (m.empty()) return std::nullopt;
    if (has("asv") || has("adapt")) return Family::Asv;
    if (has("aircurve") || has("vpap") || has("lumis") || has("bilevel")) return Family::BiLevel;
    if (has("autoset")) return Family::AutoSet;
    if (has("cpap") || has("elite")) return Family::Cpap;
    return std::nullopt;
}

int64_t strDayOf(const STRDailyRecord& r) {
    const long long s = wall::seconds(r.record_date);
    return s >= 0 ? s / 86400 : (s - 86399) / 86400;
}

int keepActiveTherapy(std::vector<STRDailyRecord>& records, const MachineIdentity& machine,
                      const std::map<int64_t, cpapdash::parser::ResMedTherapy>& bluetooth) {
    namespace p = cpapdash::parser;
    const auto family = familyOfModel(machine.model);
    if (!family && bluetooth.empty()) return 0;
    int changed = 0;
    for (auto& r : records) {
        const STRDailyRecord before = r;
        if (const auto it = bluetooth.find(strDayOf(r)); it != bluetooth.end()) {
            // The settings record names the therapy: its own pressures only,
            // read from the labels the day carries (ingest applyStrSettings).
            p::applyTherapySettings(r, Family::Unknown, it->second, r.settings);
        } else if (family) {
            p::applyTherapySettings(r, *family, p::therapyOfStrMode(*family, r.mode, r.settings), r.settings);
        }
        if (!samePressures(before, r)) ++changed;
    }
    return changed;
}

int keepActiveTherapyAt(std::vector<STRDailyRecord>& records, const std::string& str_root,
                        const MachineIdentity& machine) {
    return keepActiveTherapy(records, machine, bluetoothTherapies(str_root));
}

}  // namespace hms_cpap
