#include "sleepbridge/StrBase.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace hms_cpap::sleepbridge {

namespace {

// An STR is about 100 KB after years of nights; nothing this large is one.
constexpr std::uintmax_t kMaxStr = 64u * 1024u * 1024u;

bool readFile(const std::string& path, std::string& out) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || size > kMaxStr) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return out.size() == size;
}

/// The run of digits in `text` right after `key`, skipping spaces and quotes.
std::string digitsAfter(const std::string& text, const std::string& key) {
    const auto p = text.find(key);
    if (p == std::string::npos) return "";
    std::size_t i = p + key.size();
    while (i < text.size() && (text[i] == ' ' || text[i] == '"' || text[i] == ':' || text[i] == '\t')) ++i;
    std::size_t e = i;
    while (e < text.size() && std::isdigit(static_cast<unsigned char>(text[e]))) ++e;
    return text.substr(i, e - i);
}

}  // namespace

std::string strSerial(const std::string& edf) {
    if (edf.size() < 256) return "";
    return digitsAfter(edf.substr(88, 80), "SRN=");
}

std::string cardSerial(const std::string& card_root) {
    std::string text;
    if (readFile((fs::path(card_root) / "Identification.tgt").string(), text)) {
        const auto srn = digitsAfter(text, "#SRN ");
        if (!srn.empty()) return srn;
    }
    if (readFile((fs::path(card_root) / "Identification.json").string(), text))
        return digitsAfter(text, "\"SerialNumber\"");
    return "";
}

std::optional<StrBase> findStrBase(const std::vector<std::string>& candidates,
                                   const std::string& serial, std::string* why) {
    auto note = [&](const std::string& line) {
        if (!why) return;
        if (!why->empty()) *why += "; ";
        *why += line;
    };
    if (serial.empty()) {
        note("the card has not named its machine yet");
        return std::nullopt;
    }
    for (const auto& path : candidates) {
        if (path.empty()) continue;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) continue;
        StrBase b;
        b.path = path;
        if (!readFile(path, b.bytes)) {
            note(path + " could not be read");
            continue;
        }
        const auto have = strSerial(b.bytes);
        if (have.empty()) {
            note(path + " is not an STR");
            continue;
        }
        if (have != serial) {
            note(path + " is machine " + have + "'s, not " + serial + "'s");
            continue;
        }
        return b;
    }
    return std::nullopt;
}

std::vector<std::string> strBaseCandidates(const std::string& card_root,
                                           const std::string& batches_dir,
                                           const std::string& archive_dir) {
    std::vector<std::string> out;
    out.push_back((fs::path(card_root) / "STR.edf").string());
    out.push_back((fs::path(batches_dir) / kStrBaseFile).string());
    if (!archive_dir.empty()) out.push_back((fs::path(archive_dir) / "STR.edf").string());
    return out;
}

}  // namespace hms_cpap::sleepbridge
