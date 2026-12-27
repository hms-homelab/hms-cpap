#include "sleepbridge/BridgeSource.h"

#include "parsers/CpapdashBridge.h"    // ResventParser::listDays
#include "services/SefamIngestion.h"   // SefamIngestion::holdsCard

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace hms_cpap::sleepbridge {

namespace fs = std::filesystem;

namespace {

std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

}  // namespace

std::string formatForBrand(const std::string& brand) {
    std::string b = brand;
    std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (b.find("resmed") != std::string::npos) return "resmed";
    if (b == "bmc" || b.find("luna") != std::string::npos || b.find("react") != std::string::npos) return "bmc";
    // SDD-080 D1: a DreamStation's card.
    if (b.find("philips") != std::string::npos || b.find("respironics") != std::string::npos ||
        b.find("dreamstation") != std::string::npos)
        return "philips";
    // A Sefam card learned on a computer (the upload page's name for it).
    if (b.find("sefam") != std::string::npos) return "sefam";
    // SDD-095: a Resvent iBreeze.
    if (b.find("resvent") != std::string::npos || b.find("ibreeze") != std::string::npos)
        return "resvent";
    // SDD-086 P12: a Löwenstein prisma, spelled with or without the umlaut.
    if (b.find("lowenstein") != std::string::npos || b.find("l\xc3\xb6wenstein") != std::string::npos ||
        b.find("l\xc3\x96wenstein") != std::string::npos || b.find("prisma") != std::string::npos)
        return "lowenstein";
    return {};
}

bool holdsPrismaCard(const std::string& dir) {
    std::error_code ec;
    if (dir.empty() || fs::exists(fs::path(dir) / "DATALOG", ec) || fs::exists(fs::path(dir) / "STR.edf", ec))
        return false;
    const fs::path root(dir);
    // A prisma LINE card can hold only its config.pcfg for a while: the bridge
    // writes therapy.pdat once every sector of it has been read.
    if (fs::is_regular_file(root / "config.pscfg", ec) || fs::is_regular_file(root / "config.pcfg", ec) ||
        fs::is_regular_file(root / "therapy.pdat", ec))
        return true;
    auto digits = [](const std::string& s, size_t n) {
        return s.size() == n && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    auto anyDigits = [](const std::string& s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    // <10 digits>/<YYYYMMDD>/<run>/signal_NNN.wmedf: one look per level, the
    // first date and run that hold a signal answer.
    for (fs::directory_iterator s(root, ec), end; !ec && s != end; s.increment(ec)) {
        if (!s->is_directory(ec) || !digits(s->path().filename().string(), 10)) continue;
        for (fs::directory_iterator d(s->path(), ec); !ec && d != end; d.increment(ec)) {
            if (!d->is_directory(ec) || !digits(d->path().filename().string(), 8)) continue;
            for (fs::directory_iterator r(d->path(), ec); !ec && r != end; r.increment(ec)) {
                if (!r->is_directory(ec) || !anyDigits(r->path().filename().string())) continue;
                for (fs::directory_iterator f(r->path(), ec); !ec && f != end; f.increment(ec)) {
                    const std::string n = f->path().filename().string();
                    if (n.rfind("signal_", 0) == 0 && n.size() > 13 &&
                        n.compare(n.size() - 6, 6, ".wmedf") == 0 && anyDigits(n.substr(7, n.size() - 13)))
                        return true;
                }
            }
        }
    }
    return false;
}

bool holdsSefamCard(const std::string& dir) {
    // A ResMed card is not walked: the bridge status asks this on every
    // answer, and a DATALOG holds hundreds of night folders.
    std::error_code ec;
    if (dir.empty() || fs::exists(fs::path(dir) / "DATALOG", ec) ||
        fs::exists(fs::path(dir) / "STR.edf", ec))
        return false;
    return SefamIngestion::holdsCard(dir);
}

bool holdsResventCard(const std::string& dir) {
    // THERAPY/RECORD/<yyyymm>/<dd>/ with a day in it: two folder listings, no
    // file is opened.
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(fs::path(dir) / "THERAPY" / "RECORD", ec)) return false;
    return !ResventParser::listDays(dir).empty();
}

bool holdsResmedCard(const std::string& dir) {
    std::error_code ec;
    return !dir.empty() && fs::is_regular_file(fs::path(dir) / "STR.edf", ec) &&
           fs::is_directory(fs::path(dir) / "DATALOG", ec);
}

bool holdsPhilipsCard(const std::string& dir) {
    // P-SERIES/<machine>/ with its identity file, any case, as the Philips
    // card reader finds one (PhilipsCardIngestion::findCardDir).
    std::error_code ec;
    for (fs::directory_iterator top(dir, ec), end; !ec && top != end; top.increment(ec)) {
        if (!top->is_directory(ec) || upper(top->path().filename().string()) != "P-SERIES") continue;
        for (fs::directory_iterator m(top->path(), ec); !ec && m != end; m.increment(ec)) {
            if (!m->is_directory(ec)) continue;
            for (fs::directory_iterator f(m->path(), ec); !ec && f != end; f.increment(ec)) {
                const auto n = upper(f->path().filename().string());
                if (n == "PROP.BIN" || n == "PROP.TXT") return true;
            }
        }
    }
    return false;
}

std::optional<BridgeSource> bridgeSource(const Json::Value& status, const std::string& sender, std::string* why) {
    if (!status.isObject() || !status["bridges"].isArray()) {
        if (why) *why = "The Sleep Bridge receiver is off.";
        return std::nullopt;
    }
    for (const auto& b : status["bridges"]) {
        if (b.get("sender", "").asString() != sender) continue;
        BridgeSource s;
        s.local_dir = b.get("card_root", "").asString();
        if (s.local_dir.empty()) {
            if (why) *why = "This bridge has no folder yet.";
            return std::nullopt;
        }
        s.format = b.get("card_format", "").asString();
        if (s.format.empty() && b["learned"].isObject()) s.format = formatForBrand(b["learned"].get("brand", "").asString());
        // SDD-080 D1: the rebuild names ResMed and Luna cards only; a
        // DreamStation 2's folder holds P-SERIES/, read as a Philips card
        // (which gives no night when encrypted), never as the ResMed default.
        if (s.format.empty() && holdsPhilipsCard(s.local_dir)) s.format = "philips";
        if (s.format.empty() && holdsSefamCard(s.local_dir)) s.format = "sefam";
        // SDD-086 P12 (D2): a prisma's card, by its files.
        if (s.format.empty() && holdsPrismaCard(s.local_dir)) s.format = "lowenstein";
        // SDD-095 D8: a Resvent iBreeze's, by its THERAPY/RECORD tree.
        if (s.format.empty() && holdsResventCard(s.local_dir)) s.format = "resvent";
        if (s.format.empty() && holdsResmedCard(s.local_dir)) s.format = "resmed";
        if (s.format.empty() && status["learned_card"].isObject())
            s.format = formatForBrand(status["learned_card"].get("brand", "").asString());
        s.format_known = !s.format.empty();
        if (s.format.empty()) s.format = "resmed";
        return s;
    }
    if (why) *why = "No Sleep Bridge called " + sender + " has been heard here.";
    return std::nullopt;
}

std::string bridgeWatchFrame(const std::string& event, const std::string& sender, const Json::Value& status) {
    Json::Value v(Json::objectValue);
    v["t"]      = "sleepbridge";
    v["event"]  = event;
    v["sender"] = sender;
    v["status"] = status;
    return compact(v);
}

std::string streamWatchFrame(const std::string& event, const Json::Value& stream) {
    Json::Value v(Json::objectValue);
    v["t"]      = "cpapdash";
    v["event"]  = event;
    v["stream"] = stream;
    return compact(v);
}

}  // namespace hms_cpap::sleepbridge
