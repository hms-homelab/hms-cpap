#include "services/ResventIngestion.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <utility>

namespace hms_cpap {

namespace fs = std::filesystem;

namespace {

// A day folder's files as one line each: name, size, time. A file that
// appears, grows or is rewritten changes it (size AND mtime, never size alone).
std::string signatureOf(const std::string& day_dir) {
    std::vector<std::string> lines;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(day_dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::error_code e1, e2;
        const auto size = e.file_size(e1);
        const auto time = e.last_write_time(e2);
        std::ostringstream line;
        line << e.path().filename().string() << ' ' << (e1 ? 0 : size) << ' '
             << (e2 ? 0 : std::chrono::duration_cast<std::chrono::milliseconds>(
                              time.time_since_epoch()).count());
        lines.push_back(line.str());
    }
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const auto& l : lines) out += l + '\n';
    return out;
}

bool holdsRecord(const fs::path& dir) {
    std::error_code ec;
    return fs::is_directory(dir / "THERAPY" / "RECORD", ec);
}

std::optional<std::string> findBelow(const fs::path& dir, int depth) {
    if (holdsRecord(dir)) return dir.string();
    if (depth <= 0) return std::nullopt;
    std::error_code ec;
    std::vector<fs::path> children;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_directory(ec)) children.push_back(e.path());
    std::sort(children.begin(), children.end());
    for (const auto& c : children)
        if (auto found = findBelow(c, depth - 1)) return found;
    return std::nullopt;
}

}  // namespace

ResventIngestion::ResventIngestion(std::string card_root) : root_(std::move(card_root)) {}

std::optional<std::string> ResventIngestion::findCardDir(const std::string& root, int max_depth) {
    std::error_code ec;
    if (root.empty() || !fs::is_directory(root, ec)) return std::nullopt;
    return findBelow(root, max_depth);
}

ResventIngestion::Read ResventIngestion::read(const std::string& device_id,
                                              const std::string& device_name,
                                              std::map<std::string, std::string>* seen) const {
    Read out;
    const auto card = findCardDir(root_);
    if (!card) {
        out.error = "no Resvent card (a THERAPY/RECORD folder) under " + root_;
        return out;
    }
    out.card_dir = *card;
    const auto days = ResventParser::listDays(*card);
    out.days_on_card = static_cast<int>(days.size());
    for (const auto& day : days) {
        std::string signature;
        if (seen) {
            signature = signatureOf(day);
            const auto known = seen->find(day);
            if (known != seen->end() && known->second == signature) continue;
        }
        std::vector<std::string> problems;
        auto sessions = ResventParser::parseDay(day, device_id, device_name, &problems);
        const std::string label = fs::path(day).parent_path().filename().string() + "/" +
                                  fs::path(day).filename().string();
        for (const auto& p : problems) out.problems.push_back(label + "/" + p);
        for (auto& s : sessions)
            if (s && s->session_start) out.sessions.push_back(std::move(s));
        ++out.days_read;
        if (seen) (*seen)[day] = signature;
    }
    std::sort(out.sessions.begin(), out.sessions.end(),
              [](const auto& a, const auto& b) { return *a->session_start < *b->session_start; });
    out.ok = true;
    return out;
}

ResventIngestion::Read ResventIngestion::readSessions(const std::string& device_id,
                                                      const std::string& device_name) {
    return read(device_id, device_name, &seen_);
}

ResventIngestion::Read ResventIngestion::readAll(const std::string& device_id,
                                                 const std::string& device_name) const {
    return read(device_id, device_name, nullptr);
}

}  // namespace hms_cpap
