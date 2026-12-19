#include "services/CardTree.h"

#include "services/CpapDashStream.h"
#include "utils/CardNames.h"
#include "utils/TimeCompat.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <limits>
#include <system_error>

namespace hms_cpap::cardtree {

namespace fs = std::filesystem;

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool hasControl(const std::string& s) {
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f) return true;
    }
    return false;
}

/// A file's time on the system clock, the way C++17 allows it.
std::chrono::system_clock::time_point toSystemTime(fs::file_time_type t) {
    return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
}

/// `p` lies under `root` (both canonical). The root itself counts.
bool within(const fs::path& root, const fs::path& p) {
    const fs::path rel = p.lexically_relative(root);
    if (rel.empty()) return false;
    return *rel.begin() != "..";
}

/// The ez Share's percent-encoding for a card path in a URL: everything
/// outside the unreserved set, the backslash included (as %5C).
std::string pct(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out += ch;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0f];
        }
    }
    return out;
}

std::string childPath(const std::string& card_path, const std::string& name) {
    return card_path.empty() ? name : card_path + "\\" + name;
}

std::string parentPath(const std::string& card_path) {
    const auto at = card_path.rfind('\\');
    return at == std::string::npos ? std::string() : card_path.substr(0, at);
}

std::string dirHref(const std::string& card_path) { return "/dir?dir=A:" + pct(card_path); }
std::string fileHref(const std::string& card_path) { return "/download?file=" + pct(card_path); }

/// The backslash-separated card path split into names, each one checked. False
/// for anything the root will not answer. "" is the root: no names, true.
bool segmentsOf(const std::string& card_path, std::vector<std::string>& out) {
    out.clear();
    if (card_path.empty()) return true;
    if (card_path.find('/') != std::string::npos) return false;
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = card_path.find('\\', start);
        const std::string seg = card_path.substr(start, at == std::string::npos ? std::string::npos : at - start);
        if (!isServableName(seg)) return false;
        out.push_back(seg);
        if (at == std::string::npos) break;
        start = at + 1;
    }
    return true;
}

/// A decimal number, saturating at the largest value, so a huge Range header
/// reads as past the end rather than wrapping. False when not all digits.
bool parseDigits(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    out = 0;
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        const auto d = static_cast<uint64_t>(c - '0');
        out = (out > (kMax - d) / 10) ? kMax : out * 10 + d;
    }
    return true;
}

/// The first folder under `base` by name, skipping dot names and any name in
/// `skip`. Empty when there is none.
std::string firstChildDir(const fs::path& base, const std::string& skip) {
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return {};
    std::vector<fs::path> dirs;
    for (const auto& e : fs::directory_iterator(base, ec)) {
        std::error_code e2;
        if (!e.is_directory(e2)) continue;
        const std::string name = e.path().filename().string();
        if (name.empty() || name[0] == '.' || name == skip) continue;
        dirs.push_back(e.path());
    }
    std::sort(dirs.begin(), dirs.end());
    return dirs.empty() ? std::string() : dirs.front().string();
}

/// The first sender folder under the Sleep Bridge's tree that holds a card.
std::string bridgeCardDir(const fs::path& base) {
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return {};
    std::vector<fs::path> dirs;
    for (const auto& e : fs::directory_iterator(base, ec)) {
        std::error_code e2;
        if (!e.is_directory(e2)) continue;
        const std::string name = e.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        dirs.push_back(e.path());
    }
    std::sort(dirs.begin(), dirs.end());
    for (const auto& d : dirs) {
        std::error_code e3;
        if (fs::exists(d / "DATALOG", e3) || fs::exists(d / "STR.edf", e3) || fs::exists(d / "P-SERIES", e3))
            return d.string();
    }
    return {};
}

}  // namespace

bool isHiddenName(const std::string& name, bool is_dir) {
    const std::string n = lower(name);
    if (is_dir) return n == "batches" || n == "stream" || n == "cards" || n == "bmc" || n == "ds2" ||
                       n == "oximetry";
    if (n == "cursor.json" || n == "gaps.jsonl" || n == "tree.json") return true;
    return n.size() >= 4 && n.compare(n.size() - 4, 4, ".cys") == 0;
}

bool isServableName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    if (name.front() == ' ' || name.back() == ' ') return false;
    if (name.find_first_of("/\\<>\":|?*") != std::string::npos) return false;
    if (hasControl(name)) return false;
    return isCardNameUsable(name);
}

std::optional<std::string> dirParameter(const std::string& value) {
    if (value.size() < 2 || std::toupper(static_cast<unsigned char>(value[0])) != 'A' || value[1] != ':')
        return std::nullopt;
    std::string rest = value.substr(2);
    if (!rest.empty() && rest.front() == '\\') rest.erase(0, 1);
    std::vector<std::string> names;
    if (!segmentsOf(rest, names)) return std::nullopt;
    return rest;
}

Lookup lookup(const fs::path& root, const std::string& card_path) {
    Lookup out;
    std::vector<std::string> names;
    if (!segmentsOf(card_path, names)) return out;   // Refused

    // No card root yet: nothing is there. An empty path must not name the
    // working folder, which is what canonical("") would resolve to.
    if (root.empty()) {
        out.kind = Found::Missing;
        return out;
    }

    std::error_code ec;
    const fs::path canon_root = fs::canonical(root, ec);
    if (ec || !fs::is_directory(canon_root, ec)) {
        // No card here yet: every name is missing, the root itself too.
        out.kind = Found::Missing;
        return out;
    }

    fs::path cur = canon_root;
    for (const auto& want : names) {
        if (!fs::is_directory(cur, ec)) {   // a file has no names under it
            out = Lookup{};
            return out;
        }
        fs::path exact, loose;
        bool exact_hit = false, loose_hit = false;
        bool exact_dir = false, loose_dir = false;
        for (const auto& e : fs::directory_iterator(cur, ec)) {
            const std::string name = e.path().filename().string();
            if (!isServableName(name)) continue;
            if (name == want) {
                exact = e.path();
                exact_hit = true;
                std::error_code e2;
                exact_dir = e.is_directory(e2);
                break;
            }
            if (!loose_hit && lower(name) == lower(want)) {
                loose = e.path();
                loose_hit = true;
                std::error_code e2;
                loose_dir = e.is_directory(e2);
            }
        }
        const fs::path hit = exact_hit ? exact : loose;
        const bool hit_dir = exact_hit ? exact_dir : loose_dir;
        if (!exact_hit && !loose_hit) {
            out.kind = Found::Missing;
            return out;
        }
        if (isHiddenName(hit.filename().string(), hit_dir)) {
            out = Lookup{};
            return out;
        }
        std::error_code e3;
        const fs::path canon = fs::canonical(hit, e3);
        if (e3 || !within(canon_root, canon)) {   // a link out of the root
            out = Lookup{};
            return out;
        }
        cur = canon;
    }

    std::error_code e4;
    const bool dir = fs::is_directory(cur, e4);
    if (!dir && !fs::is_regular_file(cur, e4)) {   // a socket, a device: not a card file
        out = Lookup{};
        return out;
    }
    out.kind = Found::Yes;
    out.path = cur;
    out.is_dir = dir;
    return out;
}

std::vector<Row> listFolder(const fs::path& root, const fs::path& folder, const std::string& card_path,
                            bool with_dots) {
    std::vector<Row> rows;
    if (root.empty()) return rows;   // no card root: no rows, never the working folder
    std::error_code ec;
    const fs::path canon_root = fs::canonical(root, ec);
    if (ec) return rows;

    std::vector<Row> named;
    for (const auto& e : fs::directory_iterator(folder, ec)) {
        const std::string name = e.path().filename().string();
        if (!isServableName(name)) continue;
        std::error_code e2;
        const fs::path canon = fs::canonical(e.path(), e2);
        if (e2 || !within(canon_root, canon)) continue;
        const bool dir = fs::is_directory(canon, e2);
        if (!dir && !fs::is_regular_file(canon, e2)) continue;
        if (isHiddenName(name, dir)) continue;
        Row r;
        r.name = name;
        r.is_dir = dir;
        r.size = dir ? 0 : fs::file_size(canon, e2);
        r.stamp = toSystemTime(fs::last_write_time(canon, e2));
        const std::string child = childPath(card_path, name);
        r.href = dir ? dirHref(child) : fileHref(child);
        named.push_back(std::move(r));
    }
    std::sort(named.begin(), named.end(), [](const Row& a, const Row& b) { return a.name < b.name; });

    if (with_dots) {
        std::error_code e3;
        Row self;
        self.name = ".";
        self.is_dir = true;
        self.stamp = toSystemTime(fs::last_write_time(folder, e3));
        self.href = dirHref(card_path);
        Row up;
        up.name = "..";
        up.is_dir = true;
        const fs::path parent = folder == canon_root ? folder : folder.parent_path();
        up.stamp = toSystemTime(fs::last_write_time(parent, e3));
        up.href = dirHref(parentPath(card_path));
        rows.push_back(std::move(self));
        rows.push_back(std::move(up));
    }
    rows.insert(rows.end(), named.begin(), named.end());
    return rows;
}

namespace {

/// `YYYY- M- D   HH:MM:SS`, in this computer's local time.
std::string stampText(std::chrono::system_clock::time_point tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d- %d- %d   %02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

}  // namespace

uint64_t sizeKb(uint64_t bytes) { return bytes / 1024 + (bytes % 1024 != 0 ? 1 : 0); }

std::string renderRow(const Row& row) {
    std::string size = row.is_dir ? std::string("&lt;DIR&gt;") : std::to_string(sizeKb(row.size)) + "KB";
    const std::size_t width = row.is_dir ? 20 : 14;
    if (size.size() < width) size.insert(0, width - size.size(), ' ');
    return stampText(row.stamp) + size + "   <a href=\"" + row.href + "\"> " + row.name + "</a>";
}

std::string renderPage(const std::vector<Row>& rows) {
    std::string out = "<html>\n<body>\n<pre>\n";
    for (const auto& r : rows) out += renderRow(r) + "\n";
    out += "</pre>\n</body>\n</html>\n";
    return out;
}

Span planSpan(uint64_t size, const std::string& range_header) {
    const Span whole{200, 0, size, size, false};
    if (range_header.compare(0, 6, "bytes=") != 0) return whole;
    const std::string spec = range_header.substr(6);
    const auto dash = spec.find('-');
    if (dash == std::string::npos || spec.find(',') != std::string::npos) return whole;
    const std::string a = spec.substr(0, dash);
    const std::string b = spec.substr(dash + 1);
    uint64_t first = 0;
    if (!parseDigits(a, first)) return whole;   // "-n" (a suffix) and anything malformed
    uint64_t last = 0;
    const bool has_last = !b.empty();
    if (has_last && !parseDigits(b, last)) return whole;
    if (first >= size) return Span{416, 0, 0, size, true};
    if (has_last && last < first) return whole;   // RFC 9110: not a valid range
    if (!has_last || last > size - 1) last = size - 1;
    return Span{206, first, last - first + 1, size, true};
}

std::string servedRoot(const SourceTrees& t) {
    const fs::path data(t.data_dir);
    if (t.source == "ble") {
        // SDD-079 / SDD-080: the Bluetooth machine's tree, AS11 or DS2.
        const std::string as11 = firstChildDir(data / "as11", "unknown");
        const std::string ds2 = firstChildDir(data / "ds2card", "");
        if (t.as11_ble) return as11.empty() ? ds2 : as11;
        return ds2.empty() ? as11 : ds2;
    }
    // The configured local folder is the card root, read in place.
    if (t.transport == "local" && !t.local_dir.empty()) return t.local_dir;
    if (t.source == "bridge") return bridgeCardDir(data / "sleepbridge");
    const auto roots = CpapDashStreamer::cardRootsFor(t.transport, t.archive_dir, t.local_dir);
    return roots.empty() ? std::string() : roots.front();
}

}  // namespace hms_cpap::cardtree
