#include "services/CpapDashStream.h"

#include "services/CardFileFeed.h"
#include "services/CpapDashSyncService.h"
#include "utils/MachineClocks.h"
#include "services/OximetryOutbox.h"
#include "utils/MachineIdentity.h"

#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace hms_cpap {

namespace cdstream {

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<std::string> segments(const std::string& rel) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : rel) {
        if (c == '/' || c == '\\') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

bool isDate8(const std::string& s) {
    return s.size() == 8 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

/// "P0" .. "P99": a Philips card's folder of session files.
bool isPFolder(const std::string& s) {
    return s.size() >= 2 && (s[0] == 'P' || s[0] == 'p') &&
           std::all_of(s.begin() + 1, s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

/// An md5 fed piece by piece; copyable, so a prefix's digest can be carried
/// on into the rest of the file.
class Md5 {
public:
    Md5() : ctx_(EVP_MD_CTX_new()) { EVP_DigestInit_ex(ctx_, EVP_md5(), nullptr); }
    Md5(const Md5& o) : ctx_(EVP_MD_CTX_new()) { EVP_MD_CTX_copy_ex(ctx_, o.ctx_); }
    Md5& operator=(const Md5& o) {
        if (this != &o) EVP_MD_CTX_copy_ex(ctx_, o.ctx_);
        return *this;
    }
    ~Md5() { EVP_MD_CTX_free(ctx_); }
    void update(const char* p, std::size_t n) {
        if (n) EVP_DigestUpdate(ctx_, p, n);
    }
    /// The digest so far, lowercase hex; this one can still be fed.
    std::string hex() const {
        Md5 done(*this);
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int  len = 0;
        EVP_DigestFinal_ex(done.ctx_, digest, &len);
        std::ostringstream o;
        for (unsigned int i = 0; i < len; ++i)
            o << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest[i]);
        return o.str();
    }

private:
    EVP_MD_CTX* ctx_;
};

std::atomic<std::size_t> g_largest_read{0};

void noteRead(std::size_t n) {
    std::size_t cur = g_largest_read.load();
    while (n > cur && !g_largest_read.compare_exchange_weak(cur, n)) {}
}

/// Reads bytes [from, to) of [in] in pieces of at most [piece], handing each
/// to [f](data, n, at). false when the stream ends before [to].
template <class F>
bool readPieces(std::istream& in, uint64_t from, uint64_t to, std::size_t piece, F&& f) {
    piece = std::clamp<std::size_t>(piece, 1, kReadPieceBytes);
    if (from >= to) return true;
    in.seekg(static_cast<std::streamoff>(from));
    if (!in) return false;
    std::string buf;
    for (uint64_t at = from; at < to;) {
        const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(piece, to - at));
        buf.resize(n);
        noteRead(n);
        in.read(buf.data(), static_cast<std::streamsize>(n));
        if (static_cast<std::size_t>(in.gcount()) != n) return false;
        if (!f(buf.data(), n, at)) return false;
        at += n;
    }
    return true;
}

/// The plan for a file of [size] whose EDF header is [header] bytes, the
/// acked prefix's md5 asked of [prefix_md5](acked).
template <class PrefixMd5>
Plan planWith(const std::string& name, uint64_t size, std::size_t header, PrefixMd5&& prefix_md5,
              const std::optional<IDatabase::CpapDashSent>& row) {
    Plan p;
    if (!row) {
        if (size == 0) {
            p.why = "empty";
            return p;
        }
        p.send = true;
        p.whole = true;
        p.why = "new";
        return p;
    }
    const uint64_t acked = row->acked_to < 0 ? 0 : static_cast<uint64_t>(row->acked_to);
    const bool prefix_same = acked <= size && prefix_md5(acked) == row->acked_md5;

    if (prefix_same && acked == size) {
        p.why = "acked";
        p.held = true;
        return p;
    }
    if (prefix_same && isGrowingName(name) && acked > 0 && acked >= header) {
        p.send = true;
        p.offset = acked;
        p.why = "grew";
        return p;
    }
    if (size == 0) {
        p.why = "empty";
        return p;
    }
    p.send = true;
    p.whole = true;
    p.why = prefix_same ? "changed" : (acked > size ? "shorter" : "rewritten");
    return p;
}

/// planSendFile, also handing back the acked prefix's digest (to carry on
/// into the rest of the file) and the EDF header length.
Plan planFile(const std::string& name, const std::string& path, uint64_t size,
              const std::optional<IDatabase::CpapDashSent>& row, Md5* prefix_out,
              std::size_t* header_out) {
    const std::size_t header = edfHeaderBytesOfFile(path);
    if (header_out) *header_out = header;
    return planWith(
        name, size, header,
        [&](uint64_t acked) -> std::string {
            const uint64_t from = isEdfName(name) ? std::min<uint64_t>(header, acked) : 0;
            std::ifstream in(path, std::ios::binary);
            Md5 m;
            if (!in || !readPieces(in, from, acked, kReadPieceBytes, [&](const char* d, std::size_t n, uint64_t) {
                    m.update(d, n);
                    return true;
                }))
                return "\x01unreadable";   // matches no md5 the index keeps
            if (prefix_out) *prefix_out = m;
            return m.hex();
        },
        row);
}

}  // namespace

std::string md5Hex(const std::string& bytes, std::size_t from, std::size_t to) {
    to   = std::min(to, bytes.size());
    from = std::min(from, to);
    Md5 m;
    m.update(bytes.data() + from, to - from);
    return m.hex();
}

std::size_t largestFileRead() { return g_largest_read.load(); }
void resetLargestFileRead() { g_largest_read = 0; }

std::optional<std::string> md5FileHex(const std::string& path, uint64_t from, uint64_t to) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    Md5 m;
    if (!readPieces(in, from, to, kReadPieceBytes, [&](const char* d, std::size_t n, uint64_t) {
            m.update(d, n);
            return true;
        }))
        return std::nullopt;
    return m.hex();
}

std::size_t edfHeaderBytesOfFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return 0;
    std::string head(256, '\0');
    noteRead(head.size());
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    if (in.gcount() != 256) return 0;
    return edfHeaderBytes(head);
}

Plan planSendFile(const std::string& name, const std::string& path, uint64_t size,
                  const std::optional<IDatabase::CpapDashSent>& row) {
    return planFile(name, path, size, row, nullptr, nullptr);
}

bool isEdfName(const std::string& name) { return endsWith(lower(name), ".edf"); }

bool isGrowingName(const std::string& name) {
    const auto n = lower(name);
    return endsWith(n, "_brp.edf") || endsWith(n, "_pld.edf") || endsWith(n, "_sad.edf") ||
           endsWith(n, "_sa2.edf") ||
           // SDD-080, platform SDD-061 D10: a DreamStation 2 appends the open
           // session's .B05 as it records.
           endsWith(n, ".b05") ||
           isGrowingOximetryName(name);   // SDD-079 D5: the live spool is append-only too
}

std::size_t edfHeaderBytes(const std::string& bytes) {
    // EDF: an 8-byte version "0       ", then the header's own length as 8
    // ASCII digits at 184.
    if (bytes.size() < 256 || bytes[0] != '0') return 0;
    std::string field = bytes.substr(184, 8);
    field.erase(std::remove(field.begin(), field.end(), ' '), field.end());
    if (field.empty() || !std::all_of(field.begin(), field.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return 0;
    const unsigned long long n = std::stoull(field);
    if (n < 256 || (n - 256) % 256 != 0) return 0;
    return static_cast<std::size_t>(n);
}

std::string ackedMd5(const std::string& name, const std::string& bytes, std::size_t upto) {
    const std::size_t from = isEdfName(name) ? std::min(edfHeaderBytes(bytes), upto) : 0;
    return md5Hex(bytes, from, upto);
}

Plan planSend(const std::string& name, const std::string& bytes,
              const std::optional<IDatabase::CpapDashSent>& row) {
    return planWith(name, bytes.size(), edfHeaderBytes(bytes),
                    [&](uint64_t acked) { return ackedMd5(name, bytes, static_cast<std::size_t>(acked)); },
                    row);
}

namespace {

/// The card-relative path's segments when it is a finished, visible file;
/// nothing otherwise.
std::optional<std::vector<std::string>> visibleSegments(const std::string& rel) {
    if (rel.empty()) return std::nullopt;
    auto segs = segments(rel);
    for (const auto& s : segs) {
        if (s.empty() || s[0] == '.') return std::nullopt;
    }
    const auto name = lower(segs.back());
    if (endsWith(name, ".tmp") || endsWith(name, ".part")) return std::nullopt;
    return segs;
}

/// The files a ResMed machine writes at its card's root.
bool isResMedRootName(const std::string& name) {
    const auto n = lower(name);
    return n == "str.edf" || n == "identification.tgt" || n == "identification.crc" ||
           n == "identification.json" || n == "journal.jnl";
}

/// "22B39570.EVT" -> {"22B39570", "evt"}.
std::pair<std::string, std::string> stemAndExt(const std::string& name) {
    const auto dot = name.find_last_of('.');
    if (dot == std::string::npos) return {name, ""};
    return {name.substr(0, dot), lower(name.substr(dot + 1))};
}

bool isNumberedExt(const std::string& ext) {
    return ext.size() == 3 && std::all_of(ext.begin(), ext.end(), [](char c) { return c >= '0' && c <= '9'; });
}

/// The extensions of a Luna's card files (ingest's isBmcCardFile).
bool isBmcExt(const std::string& ext) {
    return isNumberedExt(ext) || ext == "evt" || ext == "idx" || ext == "log" || ext == "usr";
}

}  // namespace

/// ingest SDD-067 D6: Ds2Store's files of one machine, as written: PROP.TXT,
/// P0/<8 hex>.B01|.B02, D/<x>.B03, E/<x>.B04.
static bool isDs2BlePath(const std::vector<std::string>& segs) {
    if (segs.size() == 1) return lower(segs[0]) == "prop.txt";
    if (segs.size() != 2) return false;
    const auto dir = lower(segs[0]);
    const auto [stem, ext] = stemAndExt(segs[1]);
    const auto e = lower(ext);
    if (dir == "p0")
        return (e == "b01" || e == "b02") && stem.size() == 8 &&
               std::all_of(stem.begin(), stem.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
    if (dir == "d") return e == "b03" && !stem.empty();
    if (dir == "e") return e == "b04" && !stem.empty();
    return false;
}

bool isCardPath(const std::string& rel, const CardLayout& layout) {
    const auto segs = visibleSegments(rel);
    if (!segs) return false;
    const auto top = lower((*segs)[0]);
    switch (layout.kind) {
        case CardKind::ResMed:
            if (segs->size() == 1) return isResMedRootName((*segs)[0]);
            if (top == "settings") return true;
            if (top == "datalog") return segs->size() == 3 && isDate8((*segs)[1]);
            return false;
        case CardKind::Philips:
            // SDD-080, platform SDD-061 D10: a DreamStation 2's card, exactly
            // as the machine wrote it (encrypted, never opened here):
            // P-SERIES/<folder>/PROP.BIN, LOG.SEQ ..., and
            // P-SERIES/<folder>/Pn/<session>.B01|B02|B05.
            if (top != "p-series") return false;
            if (segs->size() == 3) return true;
            if (segs->size() == 4) return isPFolder((*segs)[2]);
            return false;
        case CardKind::Bmc: {
            if (segs->size() != 1 || layout.bmc_stem.empty()) return false;
            const auto [stem, ext] = stemAndExt((*segs)[0]);
            return lower(stem) == lower(layout.bmc_stem) && isBmcExt(ext);
        }
        case CardKind::Ds2Ble:
            return isDs2BlePath(*segs);
    }
    return false;
}

bool isCardPath(const std::string& rel) {
    if (isCardPath(rel, {CardKind::ResMed, ""}) || isCardPath(rel, {CardKind::Philips, ""}) ||
        isCardPath(rel, {CardKind::Ds2Ble, ""}))
        return true;
    const auto segs = visibleSegments(rel);
    if (!segs || segs->size() != 1) return false;
    const auto [stem, ext] = stemAndExt((*segs)[0]);
    return !stem.empty() && isBmcExt(ext);
}

CardLayout cardLayoutOf(const std::string& root, const std::string& format) {
    bool resmed = false, philips = false;
    std::set<std::string> raw, evt;   // a Luna's stems: numbered files, .evt files
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        const std::string n = lower(name);
        std::error_code e2;
        if (it->is_directory(e2)) {
            if (n == "datalog") resmed = true;
            else if (n == "p-series") philips = true;
            continue;
        }
        if (n == "str.edf" || n.rfind("identification.", 0) == 0) {
            resmed = true;
            continue;
        }
        const auto [stem, ext] = stemAndExt(name);
        if (stem.empty()) continue;
        if (isNumberedExt(ext)) raw.insert(stem);
        else if (ext == "evt") evt.insert(stem);
    }
    std::string bmc_stem;
    for (const auto& s : raw)
        if (evt.count(s)) {
            bmc_stem = s;
            break;
        }
    const auto f = lower(format);
    // ingest SDD-067 D6: a DreamStation 2 Bluetooth root is listed as one;
    // its folder holds no card to tell it by.
    if (f == kFormatDs2Ble) return {CardKind::Ds2Ble, ""};
    if (f == "resmed" && resmed) return {CardKind::ResMed, ""};
    if (f == "philips" && philips) return {CardKind::Philips, ""};
    if (f == "bmc" && !bmc_stem.empty()) return {CardKind::Bmc, bmc_stem};
    if (resmed) return {CardKind::ResMed, ""};
    if (philips) return {CardKind::Philips, ""};
    if (!bmc_stem.empty()) return {CardKind::Bmc, bmc_stem};
    if (f == "philips") return {CardKind::Philips, ""};
    if (f == "bmc") return {CardKind::Bmc, ""};   // no stem yet: nothing until its card is there
    return {CardKind::ResMed, ""};
}

std::optional<CardHeaders> cardHeadersFor(const std::string& rel) {
    if (rel.empty()) return std::nullopt;
    const auto segs = segments(rel);
    for (const auto& s : segs) {
        if (s.empty() || s == "." || s == "..") return std::nullopt;
    }
    CardHeaders h;
    h.filename = segs.back();
    if (segs.size() == 1) {
        h.date_folder = "STR";
        if (lower(h.filename) == "str.edf") h.filename = "STR.edf";
        else h.rel_dir = "\\";
        return h;
    }
    if (segs.size() == 3 && lower(segs[0]) == "datalog" && isDate8(segs[1])) {
        h.date_folder = segs[1];
        return h;
    }
    h.date_folder = segs[segs.size() - 2];
    for (std::size_t i = 0; i + 1 < segs.size(); ++i) {
        if (i) h.rel_dir += "\\";
        h.rel_dir += segs[i];
    }
    return h;
}

std::optional<CardHeaders> cardHeadersFor(const std::string& rel, const CardLayout& layout,
                                          const std::string& machine) {
    if (layout.kind != CardKind::Ds2Ble) return cardHeadersFor(rel);
    if (machine.empty() || rel.empty()) return std::nullopt;
    return cardHeadersFor("DS2/" + machine + "/" + rel);
}

std::string binaryHeader(uint32_t req_id, uint32_t seq, bool last, uint16_t kind) {
    std::string h(12, '\0');
    auto put32 = [&](std::size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i) h[at + i] = static_cast<char>((v >> (8 * i)) & 0xff);
    };
    auto put16 = [&](std::size_t at, uint16_t v) {
        h[at]     = static_cast<char>(v & 0xff);
        h[at + 1] = static_cast<char>((v >> 8) & 0xff);
    };
    put32(0, req_id);
    put32(4, seq);
    put16(8, last ? 1 : 0);
    put16(10, kind);
    return h;
}

std::string helloFrame(const std::string& version, const std::string& source,
                       const std::string& machine_clock, const Json::Value& health,
                       bool support_logs) {
    Json::Value v;
    v["t"]      = "hello";
    v["mode"]   = "hms";
    v["fw"]     = version;
    // In `state`: the socket passes the hello's state to ingest unchanged
    // (device.connected), and ingest reads the source from there.
    v["state"]["source"] = source;
    if (!machine_clock.empty()) v["state"][kMachineClockField] = machine_clock;   // SDD-074
    if (health.isObject()) v["state"]["health"] = health;                        // SDD-084
    // Only when on: an install that has not allowed it says nothing new.
    if (support_logs) v["state"]["support_logs"] = true;
    return compact(v);
}

std::string stateFrame(const std::string& source, const std::string& machine_clock,
                       const Json::Value& health, bool support_logs) {
    Json::Value v;
    v["t"] = "state";
    v["state"]["source"] = source;
    if (!machine_clock.empty()) v["state"][kMachineClockField] = machine_clock;
    v["state"]["health"] = health;
    if (support_logs) v["state"]["support_logs"] = true;
    return compact(v);
}

std::string roundFrame() {
    Json::Value v;
    v["t"]    = "round";
    v["done"] = true;
    return compact(v);
}

std::string sourceKind(bool bluetooth_on, bool bridge_receiver_on, const std::string& data_dir,
                       const std::string& local_dir) {
    if (bluetooth_on) return "ble";
    if (bridge_receiver_on && !data_dir.empty()) {
        std::error_code ec;
        const fs::path base = fs::path(data_dir) / "sleepbridge";
        // The local folder read is a bridge's own card folder: a bridge, even
        // before its first rebuild put a DATALOG there.
        if (!local_dir.empty()) {
            const fs::path b = fs::weakly_canonical(base, ec);
            const fs::path l = fs::weakly_canonical(fs::path(local_dir), ec);
            const auto rel = l.lexically_relative(b);
            if (!ec && !rel.empty() && *rel.begin() != ".." && rel != ".") return "bridge";
        }
        if (fs::is_directory(base, ec)) {
            for (const auto& e : fs::directory_iterator(base, ec)) {
                const auto name = e.path().filename().string();
                if (!e.is_directory(ec) || name.empty() || name[0] == '.') continue;
                // A sender's folder holds its card once a rebuild wrote one.
                if (fs::exists(e.path() / "DATALOG", ec) || fs::exists(e.path() / "STR.edf", ec) ||
                    fs::exists(e.path() / "P-SERIES", ec))   // SDD-080: a DreamStation 2's card
                    return "bridge";
            }
        }
    }
    return "ezshare";
}

namespace {

// The frames are written key by key, in the contract fixtures' order
// (platform SDD-061 section 7: the same bytes in both repos), not through
// jsoncpp, which sorts an object's keys.
std::string q(const std::string& s) { return Json::valueToQuotedString(s.c_str()); }
std::string n(uint64_t v) { return std::to_string(v); }

// offset .. md5: the part every file_ready shares.
std::string rangeKeys(uint64_t offset, uint64_t total_size, uint32_t chunks, uint64_t size,
                      const std::string& md5) {
    // eof: these bytes reach the file's end as it stands on disk now.
    return "\"offset\":" + n(offset) + ",\"total_size\":" + n(total_size) +
           ",\"eof\":" + (offset + size == total_size ? "true" : "false") + ",\"chunks\":" + n(chunks) +
           ",\"size\":" + n(size) + ",\"md5\":" + q(md5);
}

}  // namespace

std::string fileReadyFrame(uint32_t req_id, const CardHeaders& h, uint64_t offset,
                           uint64_t total_size, uint32_t chunks, uint64_t size,
                           const std::string& md5, const std::string& machine_serial,
                           const std::string& source) {
    std::string s = "{\"t\":\"file_ready\",\"req_id\":" + n(req_id) + ",\"date_folder\":" + q(h.date_folder) +
                    ",\"rel_dir\":" + q(h.rel_dir) + ",\"filename\":" + q(h.filename) + "," +
                    rangeKeys(offset, total_size, chunks, size, md5) +
                    ",\"machine_serial\":" + q(machine_serial);
    if (!source.empty()) s += ",\"source\":" + q(source);   // SDD-079 D2
    return s + "}";
}

std::string sourceNoteFrame(uint32_t req_id, const CardHeaders& h, uint64_t acked_to,
                            const std::string& machine_serial, const std::string& source) {
    // md5 of the empty string: a whole, empty read.
    return fileReadyFrame(req_id, h, acked_to, acked_to, 0, 0, md5Hex("", 0, 0), machine_serial, source);
}

std::string oximetryReadyFrame(uint32_t req_id, const OxiHeaders& oxi, uint64_t offset,
                               uint64_t total_size, uint32_t chunks, uint64_t size,
                               const std::string& md5) {
    std::string o = "{\"name\":" + q(oxi.name) + ",\"format\":" + q(oxi.format);
    if (!oxi.source.empty()) o += ",\"source\":" + q(oxi.source);
    if (!oxi.device_name.empty()) o += ",\"device_name\":" + q(oxi.device_name);
    o += "}";
    return "{\"t\":\"file_ready\",\"req_id\":" + n(req_id) + ",\"kind\":\"oximetry\"," +
           rangeKeys(offset, total_size, chunks, size, md5) + ",\"oxi\":" + o + "}";
}

bool isGrowingOximetryName(const std::string& name) {
    const auto l = lower(name);
    return l.rfind("live-", 0) == 0 && endsWith(l, ".jsonl");
}

std::string isoNowUtc() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

}  // namespace cdstream

// ── the uploader ─────────────────────────────────────────────────────────────

namespace {

const char* kTag = "[cpapdash-stream] ";
// The gateway's close reason when the token is revoked (D7): "hms token
// revoked: <revoked|regenerated|password_changed|account_deleted>".
const char* kRevokedPrefix = "hms token revoked";

std::string keyOf(const std::string& root, const std::string& rel) { return root + "\n" + rel; }
// A round's queue key: no card path starts with a control character.
std::string roundKeyOf(const std::string& root) { return root + "\n\x01round"; }

bool readFile(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return static_cast<bool>(in) || in.eof();
}

constexpr uint32_t kChunksLost  = UINT32_MAX;
constexpr uint32_t kChunksShort = UINT32_MAX - 1;

// Bytes [from, size) of the file at [p] as binary frames under [req_id], read
// a chunk at a time (7.1.2: never the whole file in memory): how many,
// kChunksLost when the link dropped, kChunksShort when the file no longer
// holds them (cut or replaced since it was looked at; its next note or walk
// sends it again). [frame_md5] is fed every byte sent; [index_md5] every byte
// at or past [index_from], the bytes the index's md5 covers.
uint32_t sendFileChunks(CpapDashLink& link, uint32_t req_id, const fs::path& p, uint64_t from,
                        uint64_t size, std::size_t chunk_bytes, cdstream::Md5& frame_md5,
                        cdstream::Md5& index_md5, uint64_t index_from) {
    const std::size_t chunk = std::clamp<std::size_t>(chunk_bytes, 1, cdstream::kReadPieceBytes);
    const uint64_t len = size > from ? size - from : 0;
    const uint32_t chunks = static_cast<uint32_t>((len + chunk - 1) / chunk);
    std::ifstream in(p, std::ios::binary);
    if (!in) return kChunksShort;
    bool lost = false;
    uint32_t seq = 0;
    std::string frame;
    const bool read = cdstream::readPieces(in, from, size, chunk, [&](const char* d, std::size_t n, uint64_t at) {
        frame_md5.update(d, n);
        if (at + n > index_from) {
            const uint64_t skip = at >= index_from ? 0 : index_from - at;
            index_md5.update(d + skip, n - static_cast<std::size_t>(skip));
        }
        frame = cdstream::binaryHeader(req_id, seq, seq + 1 == chunks, cdstream::kKindFileBytes);
        frame.append(d, n);
        ++seq;
        if (!link.sendBinary(frame)) {
            lost = true;
            return false;
        }
        return true;
    });
    if (lost) return kChunksLost;
    if (!read) return kChunksShort;
    return chunks;
}

// Where a live spool's last whole line ends, at or before [size]: 0 when it
// holds none. Read back from the end a piece at a time.
uint64_t lastLineEnd(const fs::path& p, uint64_t size) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return 0;
    uint64_t end = size;
    while (end > 0) {
        const uint64_t from = end > cdstream::kReadPieceBytes ? end - cdstream::kReadPieceBytes : 0;
        uint64_t found = 0;
        bool hit = false;
        if (!cdstream::readPieces(in, from, end, cdstream::kReadPieceBytes,
                                  [&](const char* d, std::size_t n, uint64_t at) {
                                      for (std::size_t i = n; i-- > 0;)
                                          if (d[i] == '\n') {
                                              found = at + i + 1;
                                              hit = true;
                                              break;
                                          }
                                      return true;
                                  }))
            return 0;
        if (hit) return found;
        end = from;
    }
    return 0;
}

// Root files first, then SETTINGS, then the nights oldest first.
int groupOf(const std::string& rel) {
    if (rel.find('/') == std::string::npos) return 0;
    std::string top = rel.substr(0, rel.find('/'));
    for (auto& c : top) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return top == "SETTINGS" ? 1 : 2;
}

}  // namespace

Json::Value CpapDashStreamer::Status::toJson() const {
    Json::Value v;
    v["stream"]      = stream;
    v["state"]       = state;
    v["http_status"] = http_status;
    v["reason"]      = reason;
    v["since"]       = since;
    v["last_ack_at"] = last_ack_at;
    v["files_acked"] = static_cast<Json::Int64>(files_acked);
    v["bytes_acked"] = static_cast<Json::Int64>(bytes_acked);
    v["queued"]      = static_cast<Json::UInt64>(queued);
    v["install_id"]  = install_id;
    v["oximetry_acked"] = static_cast<Json::Int64>(oximetry_acked);   // SDD-079 D8
    v["oximetry_state"] = oximetry_state;
    return v;
}

CpapDashStreamer::CpapDashStreamer(std::shared_ptr<IDatabase> db, LinkFactory factory,
                                   std::string install_id, std::string version)
    : db_(std::move(db)), factory_(std::move(factory)), install_id_(std::move(install_id)),
      version_(std::move(version)) {
    status_.install_id = install_id_;
    status_.since = cdstream::isoNowUtc();
    // Ingest keeps chunks per (serial, req_id) until they go stale; starting
    // from the clock means a restart never reuses a req_id it may still hold.
    next_req_ = static_cast<uint32_t>(std::time(nullptr));
    if (next_req_ == 0) next_req_ = 1;
}

CpapDashStreamer::~CpapDashStreamer() { stop(); }

void CpapDashStreamer::setTiming(const Timing& t) {
    std::lock_guard<std::mutex> lk(mu_);
    timing_ = t;
}

void CpapDashStreamer::setRootsProvider(RootsProvider p) {
    std::lock_guard<std::mutex> lk(mu_);
    roots_provider_ = std::move(p);
}

void CpapDashStreamer::setSourceProvider(std::function<std::string()> p) {
    std::lock_guard<std::mutex> lk(mu_);
    source_provider_ = std::move(p);
}

void CpapDashStreamer::setOximetryBackfill(std::function<void()> f) {
    std::lock_guard<std::mutex> lk(mu_);
    oximetry_backfill_ = std::move(f);
}

void CpapDashStreamer::setHealthProvider(std::function<Json::Value()> p) {
    std::lock_guard<std::mutex> lk(mu_);
    health_provider_ = std::move(p);
}

void CpapDashStreamer::healthChanged() {
    // The worker sees it at its next turn; nothing here takes a lock.
    health_pending_.store(true);
}

void CpapDashStreamer::apply(const Settings& s) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (applied_) {
            // The index is cleared when the switch goes off or on.
            if (s.stream != settings_.stream) clear_pending_ = true;
            if (s.stream != settings_.stream || s.token != settings_.token) ++gen_;
        }
        applied_ = true;
        // The owner's leave to read the log changed: the state says so on the
        // same connection (a state frame), and a stream that is running ends
        // at its next tick. No reconnect for it.
        if (s.support_logs != settings_.support_logs) health_pending_.store(true);
        support_logs_on_.store(s.support_logs);
        settings_ = s;
        status_.stream = s.stream;
    }
    cv_.notify_all();
}

void CpapDashStreamer::setPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (paused_ == paused) return;
        paused_ = paused;
        ++gen_;   // the open link ends and the worker reads the flag again; the index stays
    }
    cv_.notify_all();
}

void CpapDashStreamer::setDiagnosticsSource(DiagSource source) {
    std::lock_guard<std::mutex> lk(mu_);
    diag_source_ = std::move(source);
}

void CpapDashStreamer::setSupportLogSource(std::function<std::string()> path,
                                           std::function<std::vector<std::string>()> secrets) {
    std::lock_guard<std::mutex> lk(mu_);
    log_path_    = std::move(path);
    log_secrets_ = std::move(secrets);
}

bool CpapDashStreamer::sendLogFrames(CpapDashLink& link, const std::vector<std::string>& frames) {
    for (const auto& f : frames)
        if (!link.sendText(f)) return false;
    return true;
}

void CpapDashStreamer::start() {
    if (worker_.joinable()) return;
    stop_ = false;
    worker_ = std::thread([this] { run(); });
}

void CpapDashStreamer::stop() {
    stop_ = true;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void CpapDashStreamer::fileWritten(const std::string& root, const std::string& rel,
                                   const std::string& machine, const std::string& source) {
    // The oximetry outbox is flat: its own file names, never a card path.
    if (source == card_feed::kSourceOximetry ? !oximetry_outbox::metaFor(root, rel)
                                             : !cdstream::isCardPath(rel))
        return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto& m = roots_[root];
        if (!machine.empty()) m.machine = machine;
        if (!source.empty()) m.source = source;
        if (!settings_.stream) return;   // the index is walked in full at switch-on
    }
    Work w{root, rel, machine};
    w.source = source;
    enqueue(std::move(w), false);
}

void CpapDashStreamer::rootWritten(const std::string& root, const std::string& machine,
                                   const std::string& source) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto& m = roots_[root];
        if (!machine.empty()) m.machine = machine;
        if (!source.empty()) m.source = source;
        if (!settings_.stream) return;
    }
    Work w{root, "", machine};
    w.source = source;
    enqueue(std::move(w), false);
}

void CpapDashStreamer::burstEnded(const std::string& root) {
    std::function<std::string()> source_of;
    {
        std::lock_guard<std::mutex> lk(mu_);
        roots_[root];
        if (!settings_.stream) return;
        source_of = source_provider_;
    }
    // Only an ez Share install's bursts end a round; a bridge or Bluetooth
    // night closes by its own source's rules.
    if ((source_of ? source_of() : std::string("ezshare")) != "ezshare") return;
    Work w;
    w.root = root;
    w.round = true;
    enqueue(std::move(w), false);
}

CpapDashStreamer::Status CpapDashStreamer::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    Status s = status_;
    s.queued = queue_.size();
    return s;
}

std::string CpapDashStreamer::loadOrCreateInstallId(const std::string& data_dir) {
    const fs::path p = fs::path(data_dir) / "cpapdash_install_id";
    std::string id;
    if (readFile(p, id)) {
        id.erase(std::remove_if(id.begin(), id.end(), [](unsigned char c) { return std::isspace(c); }),
                 id.end());
        if (id.size() == 36) return id;
    }
    id = CpapDashSyncService::makeUuid();
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << id << "\n";
    }
    fs::rename(tmp, p, ec);
    if (ec) std::cerr << kTag << "could not keep the install id in " << p << ": " << ec.message() << std::endl;
    return id;
}

std::vector<std::string> CpapDashStreamer::cardRootsFor(const std::string& transport,
                                                        const std::string& archive_dir,
                                                        const std::string& local_dir) {
    // A local folder is read in place: it is the card root, and the archive
    // beside it is not one (a local source writes no card there).
    if (transport == "local") return {local_dir};
    // ez Share and FlashAir write the card into the archive.
    return {archive_dir};
}

std::vector<CpapDashStreamer::Root> CpapDashStreamer::discoverRoots(
    const std::string& data_dir, const std::vector<std::string>& card_roots,
    const std::string& card_format) {
    std::vector<Root> out;
    std::error_code ec;
    std::set<std::string> seen;
    for (const auto& r : card_roots) {
        if (r.empty() || !fs::is_directory(r, ec) || !seen.insert(r).second) continue;
        out.push_back({r, "", card_feed::kSourceCard, card_format});
    }
    if (data_dir.empty()) return out;
    for (const char* sub : {"as11", "sleepbridge"}) {
        const fs::path base = fs::path(data_dir) / sub;
        if (!fs::is_directory(base, ec)) continue;
        for (const auto& e : fs::directory_iterator(base, ec)) {
            if (!e.is_directory(ec)) continue;
            const std::string name = e.path().filename().string();
            if (name.empty() || name[0] == '.' || name == "unknown") continue;
            const std::string root = e.path().string();
            if (!seen.insert(root).second) continue;
            // as11/<serial>: the folder is the machine, and every file in it
            // was built from Bluetooth (SDD-079 D1). A Sleep Bridge rebuilds
            // the machine's own card: card.
            const bool as11 = std::string(sub) == "as11";
            out.push_back({root, as11 ? name : "", as11 ? card_feed::kSourceBleAs11 : card_feed::kSourceCard,
                           as11 ? "resmed" : ""});
        }
    }
    // ingest SDD-067 D6: ds2/<serial>, a DreamStation 2 read over Bluetooth
    // (this install's own reader, or a local Mule & Miner): the folder is the
    // machine, its files the plaintext records, sent under DS2/<serial>/.
    {
        const fs::path base = fs::path(data_dir) / "ds2";
        if (fs::is_directory(base, ec)) {
            for (const auto& e : fs::directory_iterator(base, ec)) {
                if (!e.is_directory(ec)) continue;
                const std::string name = e.path().filename().string();
                if (name.empty() || name[0] == '.') continue;
                const std::string root = e.path().string();
                if (!seen.insert(root).second) continue;
                out.push_back({root, name, card_feed::kSourceBleDs2, cdstream::kFormatDs2Ble});
            }
        }
    }
    // SDD-079 D5: the oximetry outbox, after every card root.
    const std::string outbox = oximetry_outbox::rootFor(data_dir);
    if (fs::is_directory(outbox, ec) && seen.insert(outbox).second)
        out.push_back({outbox, "", card_feed::kSourceOximetry, ""});
    return out;
}

// ── queue ────────────────────────────────────────────────────────────────────

void CpapDashStreamer::enqueue(Work w, bool front) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (w.round) {
            // Bursts that end while CpapDash is away fold into one: the
            // round still waiting moves behind whatever was queued since.
            const std::string key = roundKeyOf(w.root);
            if (!queued_keys_.insert(key).second) {
                queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
                                            [&](const Work& q) { return q.round && q.root == w.root; }),
                             queue_.end());
            }
            if (front) queue_.push_front(std::move(w));
            else queue_.push_back(std::move(w));
            cv_.notify_all();
            return;
        }
        const std::string key = keyOf(w.root, w.rel);
        if (!queued_keys_.insert(key).second) {
            if (!w.machine.empty()) {
                for (auto& q : queue_)
                    if (q.root == w.root && q.rel == w.rel && q.machine.empty()) q.machine = w.machine;
            }
            return;
        }
        if (front) queue_.push_front(std::move(w));
        else queue_.push_back(std::move(w));
    }
    cv_.notify_all();
}

std::optional<CpapDashStreamer::Work> CpapDashStreamer::popWork() {
    std::lock_guard<std::mutex> lk(mu_);
    if (queue_.empty()) return std::nullopt;
    Work w = std::move(queue_.front());
    queue_.pop_front();
    queued_keys_.erase(w.round ? roundKeyOf(w.root) : keyOf(w.root, w.rel));
    return w;
}

void CpapDashStreamer::markAllRootsDirty() {
    std::vector<Root> roots;
    RootsProvider provider;
    std::function<void()> backfill;
    {
        std::lock_guard<std::mutex> lk(mu_);
        provider = roots_provider_;
        backfill = oximetry_backfill_;
    }
    // SDD-079 D7: recordings stored before 7.0.0 into the outbox first, so
    // this walk sends them.
    if (backfill) {
        try {
            backfill();
        } catch (const std::exception& e) {
            std::cerr << kTag << "oximetry backfill: " << e.what() << std::endl;
        }
    }
    if (provider) {
        // 7.1.2: the provider's roots are the whole list. A root only a
        // collector's note named (an archive the configured source no longer
        // writes, after a source switch) is not walked.
        listed_roots_.clear();
        for (auto& r : provider()) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto& m = roots_[r.path];
                if (!r.machine.empty()) m.machine = r.machine;
                if (!r.source.empty()) m.source = r.source;
                m.format = r.format;
            }
            listed_roots_.insert(r.path);
            roots.push_back(std::move(r));
        }
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [r, info] : roots_) roots.push_back({r, info.machine, info.source, info.format});
    }
    // SDD-079 D5: the oximetry outbox after every card root, so a night's
    // card files are ahead of its oximetry on every walk.
    std::stable_partition(roots.begin(), roots.end(),
                          [](const Root& r) { return r.source != card_feed::kSourceOximetry; });
    for (auto& r : roots) {
        Work w{r.path, "", r.machine};
        w.source = r.source;
        enqueue(std::move(w), false);
    }
}

void CpapDashStreamer::doPendingClear() {
    bool clear = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::swap(clear, clear_pending_);
        if (clear) {
            queue_.clear();
            queued_keys_.clear();
        }
    }
    if (!clear) return;
    settled_.clear();
    told_no_serial_.clear();
    noted_roots_.clear();   // SDD-079 D3: the source marks go with the index
    if (db_ && !db_->clearCpapDashSent("")) std::cerr << kTag << "the index could not be cleared" << std::endl;
    else std::cout << kTag << "index cleared (the switch changed)" << std::endl;
}

bool CpapDashStreamer::changed(uint64_t gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    return gen_ != gen;
}

void CpapDashStreamer::waitForChange(uint64_t gen, std::optional<std::chrono::milliseconds> at_most) {
    std::unique_lock<std::mutex> lk(mu_);
    auto done = [&] { return stop_.load() || gen_ != gen || clear_pending_; };
    if (at_most) cv_.wait_for(lk, *at_most, done);
    else cv_.wait(lk, done);
}

void CpapDashStreamer::setState(const std::string& state, int http_status, const std::string& reason) {
    bool changed = false;
    std::function<void(const Status&)> listener;
    Status now;
    {
        std::lock_guard<std::mutex> lk(mu_);
        changed = status_.state != state || status_.http_status != http_status || status_.reason != reason;
        if (changed) status_.since = cdstream::isoNowUtc();
        status_.state = state;
        status_.http_status = http_status;
        status_.reason = reason;
        listener = state_listener_;
        now = status_;
        now.queued = queue_.size();   // as status() says it
    }
    // SDD-073 D6: the change goes out as it happens (the setup watch socket).
    if (changed && listener) listener(now);
}

void CpapDashStreamer::setStateListener(std::function<void(const Status&)> l) {
    std::lock_guard<std::mutex> lk(mu_);
    state_listener_ = std::move(l);
}

// ── the worker ───────────────────────────────────────────────────────────────

void CpapDashStreamer::run() {
    std::chrono::milliseconds backoff{0};
    while (!stopping()) {
        doPendingClear();
        Settings s;
        uint64_t gen = 0;
        Timing t;
        bool refused = false;
        bool paused = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            s = settings_;
            gen = gen_;
            t = timing_;
            refused = refused_gen_ == gen_;
            paused = paused_;
        }
        if (backoff.count() == 0) backoff = t.backoff_min;
        if (paused) {
            // SDD-105: Disconnect is asking the cloud; nothing dials meanwhile.
            waitForChange(gen, std::nullopt);
            continue;
        }
        if (!s.stream) {
            setState("off");
            waitForChange(gen, std::nullopt);
            continue;
        }
        if (s.token.empty()) {
            setState("no_token");
            waitForChange(gen, std::nullopt);
            continue;
        }
        if (refused) {
            // A 401 stops the uploader until the token or the switch changes
            // (D9). The collectors carry on regardless.
            waitForChange(gen, std::nullopt);
            continue;
        }
        auto link = factory_ ? factory_() : nullptr;
        if (!link) {
            setState("unavailable", 0, "this build has no WebSocket client");
            waitForChange(gen, std::nullopt);
            continue;
        }

        setState("connecting");
        const auto c = link->connect(s.token, install_id_, "hms-cpap/" + version_, t.connect_timeout);
        if (!c.ok) {
            if (c.http_status == 401 || c.http_status == 403) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    refused_gen_ = gen;
                }
                std::cerr << kTag << "CpapDash refused the token (HTTP " << c.http_status
                          << "); nothing is sent until it changes" << std::endl;
                setState("refused", c.http_status, c.error);
                continue;
            }
            std::cerr << kTag << "CpapDash unreachable: " << c.error
                      << (c.http_status ? " (HTTP " + std::to_string(c.http_status) + ")" : "")
                      << "; trying again in " << backoff.count() / 1000 << " s" << std::endl;
            setState("unreachable", c.http_status, c.error);
            waitForChange(gen, backoff);
            backoff = std::min(backoff * 2, t.backoff_max);
            continue;
        }

        const SessionEnd end = session(*link, gen);
        link->close();
        if (end.connected) backoff = t.backoff_min;
        switch (end.end) {
            case End::Stop:
            case End::SettingsChanged:
                break;
            case End::Bye: {
                // Two kinds, both waited out exactly as asked: a socket
                // deploy's bye (no reason; back within seconds, resuming from
                // the index), and CpapDash turning this install away (ingest
                // refused it, 300 s, or did not answer, 5 s; then a 1008
                // close), whose reason goes to Settings.
                const auto wait = std::chrono::milliseconds(
                    std::max<long long>(end.retry_in_s, 1) * 1000);
                std::cout << kTag << "CpapDash said bye" << (end.reason.empty() ? "" : ": " + end.reason)
                          << "; back in " << wait.count() / 1000 << " s" << std::endl;
                setState(end.reason.empty() ? "connecting" : "closed", 0, end.reason);
                waitForChange(gen, wait);
                break;
            }
            case End::Closed:
                if (end.reason.rfind(kRevokedPrefix, 0) == 0) {
                    // The gateway closes every socket of a revoked token
                    // (D7). As a 401: nothing more is sent until the token or
                    // the switch changes; the collectors carry on.
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        refused_gen_ = gen;
                    }
                    std::cerr << kTag << "CpapDash closed the connection: " << end.reason
                              << "; nothing is sent until the token changes" << std::endl;
                    setState("revoked", 0, end.reason);
                    break;
                }
                [[fallthrough]];
            default:
                std::cerr << kTag << "connection lost" << (end.reason.empty() ? "" : ": " + end.reason)
                          << "; trying again in " << backoff.count() / 1000 << " s" << std::endl;
                // A close CpapDash gave a reason for (a revoked token, D7) is
                // said in Settings as its own; the rest is the network.
                setState(end.end == End::Closed && !end.reason.empty() ? "closed" : "unreachable", 0,
                         end.reason);
                waitForChange(gen, backoff);
                backoff = std::min(backoff * 2, t.backoff_max);
                break;
        }
    }
    setState("off");
}

std::optional<CpapDashStreamer::SessionEnd> CpapDashStreamer::handle(CpapDashLink& link,
                                                                     const CpapDashLink::Frame& f) {
    using Kind = CpapDashLink::Frame::Kind;
    if (f.kind == Kind::Ping || f.kind == Kind::Binary) return std::nullopt;   // CpapDash sends none
    if (f.kind == Kind::Closed) {
        SessionEnd e;
        e.end = End::Closed;
        e.reason = f.close_reason;
        return e;
    }
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream in(f.text);
    if (!Json::parseFromStream(rb, in, &v, &errs) || !v.isObject()) {
        std::cerr << kTag << "unreadable frame from CpapDash" << std::endl;
        return std::nullopt;
    }
    const std::string t = v.get("t", "").asString();
    if (t == "ping") {
        link.sendText(R"({"t":"pong"})");
    } else if (t == "bye") {
        SessionEnd e;
        e.end = End::Bye;
        e.retry_in_s = v.get("retry_in_s", 5).asInt();
        e.reason = v.get("reason", "").asString();
        return e;
    } else if (t == "error") {
        std::cerr << kTag << "CpapDash: " << v.get("error", "").asString() << std::endl;
    } else if (t == "file_ack") {
        // An ack for a file this connection no longer waits on: nothing moves.
    } else if (t == "logs" || t == "logs_stop") {
        // CpapDash support asks for the support log. Answered only with the
        // owner's setting on; off, the answer is a refusal and no line.
        std::function<std::string()> path_of;
        std::function<std::vector<std::string>()> secrets_of;
        {
            std::lock_guard<std::mutex> lk(mu_);
            path_of    = log_path_;
            secrets_of = log_secrets_;
        }
        const bool allowed = support_logs_on_.load();
        std::vector<std::string> frames;
        if (t == "logs_stop") {
            frames = log_stream_.onStop(v);
        } else {
            frames = log_stream_.onRequest(v, allowed, path_of ? path_of() : std::string(),
                                           secrets_of ? secrets_of() : std::vector<std::string>(),
                                           std::chrono::steady_clock::now());
            std::cout << kTag << "CpapDash support asked for the log: "
                      << (allowed ? (log_stream_.following() ? "sent, and followed" : "sent")
                                  : "refused (the setting is off)")
                      << std::endl;
        }
        if (!sendLogFrames(link, frames)) {
            SessionEnd e;
            e.end = End::Closed;
            return e;
        }
    } else if (t == "diagnostics") {
        // CpapDash support asks for a Sleep Bridge's diagnostics file: the
        // same setting as the log. Off, the answer is a refusal and no file
        // is made.
        DiagSource source;
        std::function<std::vector<std::string>()> secrets_of;
        {
            std::lock_guard<std::mutex> lk(mu_);
            source     = diag_source_;
            secrets_of = log_secrets_;
        }
        const bool allowed = support_logs_on_.load();
        support_logs::DiagAnswer answer;
        answer.reason = "no_bridge";
        if (allowed && source)
            answer = source(v.get("sender", "").asString(),
                            secrets_of ? secrets_of() : std::vector<std::string>());
        std::cout << kTag << "CpapDash support asked for a Sleep Bridge's diagnostics file: "
                  << (!allowed ? "refused (the setting is off)"
                               : answer.ok ? "sent " + answer.name
                                           : "none (" + answer.reason + ")")
                  << std::endl;
        if (!sendLogFrames(link, support_logs::diagnosticsFrames(v.get("req_id", 0).asUInt64(),
                                                                allowed, answer))) {
            SessionEnd e;
            e.end = End::Closed;
            return e;
        }
    }
    return std::nullopt;
}

CpapDashStreamer::SessionEnd CpapDashStreamer::session(CpapDashLink& link, uint64_t gen) {
    Timing t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        t = timing_;
    }
    SessionEnd end;
    std::function<std::string()> source_of;
    std::function<Json::Value()> health_of;
    {
        std::lock_guard<std::mutex> lk(mu_);
        source_of = source_provider_;
        health_of = health_provider_;
    }
    const auto source_now = [&] { return source_of ? source_of() : std::string("ezshare"); };
    const auto clock_now = [] { return machine_clocks::zoneFor(machine_clocks::primaryDevice()).setting(); };
    // Asked on every hello: a change of source shows on the next connect.
    // SDD-074: so is a change of the machine's clock setting. SDD-084: and
    // the health as it is now, so a change made while away is in it and no
    // state frame is owed for it.
    health_pending_.store(false);
    // A log stream belongs to the connection it was asked on.
    log_stream_.reset();
    link.sendText(cdstream::helloFrame(version_, source_now(), clock_now(),
                                       health_of ? health_of() : Json::Value(),
                                       support_logs_on_.load()));
    const auto hello_by = std::chrono::steady_clock::now() + t.hello_timeout;
    bool acked = false;
    while (!acked) {
        if (stopping()) return {End::Stop};
        if (changed(gen)) return {End::SettingsChanged};
        if (std::chrono::steady_clock::now() > hello_by) {
            end.end = End::HelloFailed;
            end.reason = "no answer to hello";
            return end;
        }
        auto f = link.next(std::chrono::milliseconds(100));
        if (!f) continue;
        if (f->kind == CpapDashLink::Frame::Kind::Text) {
            Json::Value v;
            Json::CharReaderBuilder rb;
            std::istringstream in(f->text);
            if (Json::parseFromStream(rb, in, &v, nullptr) && v.isObject() &&
                v.get("t", "").asString() == "ack") {
                acked = true;
                continue;
            }
        }
        if (auto e = handle(link, *f)) return *e;
    }

    end.connected = true;
    std::cout << kTag << "connected to CpapDash" << std::endl;
    setState("connected");
    // SDD-079 D6: a new connection is the next event a held oximetry waits for.
    oxi_held_ = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.oximetry_state = "sending";
    }
    // D8, D9: every connection starts from the index, over every root held.
    markAllRootsDirty();

    auto last_rx = std::chrono::steady_clock::now();
    while (true) {
        if (stopping()) return {End::Stop, 0, "", true};
        if (changed(gen)) return {End::SettingsChanged, 0, "", true};
        while (auto f = link.next(std::chrono::milliseconds(0))) {
            last_rx = std::chrono::steady_clock::now();
            if (auto e = handle(link, *f)) {
                e->connected = true;
                return *e;
            }
        }
        if (std::chrono::steady_clock::now() - last_rx > t.silence) {
            return {End::Silence, 0, "CpapDash went silent", true};
        }
        // SDD-084: the health changed since the last frame: one state frame,
        // the whole state, the health as it is as it goes.
        if (health_of && health_pending_.exchange(false)) {
            if (!link.sendText(cdstream::stateFrame(source_now(), clock_now(), health_of(),
                                                    support_logs_on_.load()))) {
                health_pending_.store(true);
                SessionEnd lost;
                lost.end = End::Closed;
                lost.connected = true;
                return lost;
            }
        }
        // A followed log stream: what was written since its last answer, or
        // its end (the owner turned the setting off, or its time ran out).
        if (log_stream_.following()) {
            std::function<std::string()> path_of;
            std::function<std::vector<std::string>()> secrets_of;
            {
                std::lock_guard<std::mutex> lk(mu_);
                path_of    = log_path_;
                secrets_of = log_secrets_;
            }
            const auto frames = log_stream_.tick(
                support_logs_on_.load(), path_of ? path_of() : std::string(),
                secrets_of ? secrets_of() : std::vector<std::string>(),
                std::chrono::steady_clock::now());
            if (!sendLogFrames(link, frames)) {
                SessionEnd lost;
                lost.end = End::Closed;
                lost.connected = true;
                return lost;
            }
        }
        auto w = popWork();
        if (!w) {
            if (auto f = link.next(std::chrono::milliseconds(250))) {
                last_rx = std::chrono::steady_clock::now();
                if (auto e = handle(link, *f)) {
                    e->connected = true;
                    return *e;
                }
            }
            continue;
        }
        if (w->round) {
            // Everything queued ahead of it has been sent and acked (or
            // refused, which ingest has answered too).
            if (!link.sendText(cdstream::roundFrame())) {
                enqueue(*w, true);
                SessionEnd lost;
                lost.end = End::Closed;
                lost.connected = true;
                return lost;
            }
            continue;
        }
        // 7.1.2: only the roots the configured source holds are read at all.
        if (!rootListed(w->root)) {
            if (told_unlisted_.insert(w->root).second)
                std::cerr << kTag << w->root << " is not a card root of the configured source; not sent"
                          << std::endl;
            continue;
        }
        if (w->rel.empty()) {
            scanRoot(*w);
            continue;
        }
        SessionEnd lost;
        const bool oxi = sourceFor(w->root, w->source) == card_feed::kSourceOximetry;
        if ((oxi ? sendOximetry(link, *w, gen, lost) : sendFile(link, *w, gen, lost)) == SendResult::Lost) {
            // Not acked: it goes again first on the next connection, from
            // the index, so nothing past the last ack is lost.
            enqueue(*w, true);
            lost.connected = true;
            return lost;
        }
        last_rx = std::chrono::steady_clock::now();
    }
}

std::string CpapDashStreamer::machineFor(const std::string& root, const std::string& given) {
    if (!given.empty()) return given;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = roots_.find(root);
        if (it != roots_.end() && !it->second.machine.empty()) return it->second.machine;
    }
    auto it = machines_.find(root);
    if (it != machines_.end() && !it->second.empty()) return it->second;
    const auto id = readIdentification(root);
    if (!id.serial.empty()) machines_[root] = id.serial;
    return id.serial;
}

std::string CpapDashStreamer::sourceFor(const std::string& root, const std::string& given) {
    if (!given.empty()) return given;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = roots_.find(root);
    if (it != roots_.end() && !it->second.source.empty()) return it->second.source;
    // A root no collector named: what absent means on the wire (SDD-061 D1).
    return card_feed::kSourceCard;
}

cdstream::CardLayout CpapDashStreamer::layoutFor(const std::string& root) {
    std::string format;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = roots_.find(root);
        if (it != roots_.end()) format = it->second.format;
    }
    // Asked of the disk each time: a bridge's folder says which card it is
    // only once its first files are there.
    return cdstream::cardLayoutOf(root, format);
}

bool CpapDashStreamer::rootListed(const std::string& root) {
    RootsProvider provider;
    {
        std::lock_guard<std::mutex> lk(mu_);
        provider = roots_provider_;
    }
    if (!provider) return true;
    if (listed_roots_.count(root)) return true;
    // A root made since the last walk (a new bridge, a new AirSense 11): the
    // provider is asked again before a root is refused.
    listed_roots_.clear();
    for (auto& r : provider()) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& m = roots_[r.path];
            if (!r.machine.empty() && m.machine.empty()) m.machine = r.machine;
            if (!r.source.empty() && m.source.empty()) m.source = r.source;
            m.format = r.format;
        }
        listed_roots_.insert(r.path);
    }
    return listed_roots_.count(root) > 0;
}

void CpapDashStreamer::scanRoot(const Work& w) {
    std::error_code ec;
    if (!fs::is_directory(w.root, ec)) return;
    std::vector<std::string> rels;
    const fs::path base(w.root);
    const std::string source = sourceFor(w.root, w.source);
    // 7.1.2: the card this root holds; only its files go.
    const auto layout = layoutFor(w.root);
    if (source == card_feed::kSourceOximetry) {
        // The outbox is flat (SDD-079 D4): every file it would send, by name.
        for (const auto& e : fs::directory_iterator(base, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const std::string name = e.path().filename().string();
            if (oximetry_outbox::metaFor(w.root, name)) rels.push_back(name);
        }
        std::sort(rels.begin(), rels.end());
    }
    for (auto it = source == card_feed::kSourceOximetry
                       ? fs::recursive_directory_iterator()
                       : fs::recursive_directory_iterator(base, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const auto rel = fs::relative(it->path(), base, ec).generic_string();
        if (ec) continue;
        if (it->is_directory(ec)) {
            // Only the card's own folders are walked into.
            if (it.depth() == 0) {
                std::string top = rel;
                for (auto& c : top) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                // SDD-080: a DreamStation 2's is P-SERIES (platform SDD-061 D10).
                const bool card_folder =
                    layout.kind == cdstream::CardKind::ResMed
                        ? (top == "DATALOG" || top == "SETTINGS")
                    : layout.kind == cdstream::CardKind::Ds2Ble   // ingest SDD-067 D6
                        ? (top == "P0" || top == "D" || top == "E")
                        : layout.kind == cdstream::CardKind::Philips && top == "P-SERIES";
                if (!card_folder) it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(ec) || !cdstream::isCardPath(rel, layout)) continue;
        rels.push_back(rel);
    }
    std::sort(rels.begin(), rels.end(), [](const std::string& a, const std::string& b) {
        const int ga = groupOf(a), gb = groupOf(b);
        return ga != gb ? ga < gb : a < b;
    });
    std::vector<Work> changed;
    for (const auto& rel : rels) {
        const fs::path p = base / rel;
        Stamp now;
        now.size = fs::file_size(p, ec);
        if (ec) continue;
        now.mtime = static_cast<long long>(fs::last_write_time(p, ec).time_since_epoch().count());
        auto s = settled_.find(keyOf(w.root, rel));
        if (s != settled_.end() && s->second == now) continue;
        Work f{w.root, rel, w.machine};
        f.source = source;
        changed.push_back(std::move(f));
    }
    // In place of the scan, in path order: ahead of anything queued after it,
    // a burst's end above all, so that end goes once these are acked.
    for (auto it = changed.rbegin(); it != changed.rend(); ++it) enqueue(*it, true);
}

CpapDashStreamer::SendResult CpapDashStreamer::sendFile(CpapDashLink& link, const Work& w,
                                                       uint64_t gen, SessionEnd& end) {
    Timing t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        t = timing_;
    }
    // 7.1.2: a file of the card this root holds, or nothing is read of it.
    const auto layout = layoutFor(w.root);
    if (!cdstream::isCardPath(w.rel, layout)) return SendResult::Done;
    const fs::path p = fs::path(w.root) / w.rel;
    std::error_code ec;
    Stamp stamp;
    stamp.size = fs::file_size(p, ec);
    if (ec) return SendResult::Done;   // gone since it was noted
    stamp.mtime = static_cast<long long>(fs::last_write_time(p, ec).time_since_epoch().count());

    const std::string machine = machineFor(w.root, w.machine);
    if (machine.empty()) {
        if (told_no_serial_.insert(w.root).second)
            std::cerr << kTag << w.root << " names no machine serial yet; its files wait" << std::endl;
        return SendResult::Done;
    }
    const auto headers = cdstream::cardHeadersFor(w.rel, layout, machine);
    if (!headers) return SendResult::Done;
    const std::string source = sourceFor(w.root, w.source);

    // SDD-079 D3: a constructed root's files acked before 7.0.0 say their
    // source first, before any new bytes of that root go, or a night still
    // growing could have its constructed bytes taken as the card's.
    if (source != card_feed::kSourceCard && !noted_roots_.count(w.root)) {
        switch (sendSourceNotes(link, w.root, source, machine, gen, end)) {
            case NotesResult::Lost: return SendResult::Lost;
            case NotesResult::Refused: return SendResult::Done;   // waits for the next event
            case NotesResult::Done: break;
        }
    }

    // 7.1.2: the file is read a piece at a time, as it stood when looked at
    // ([size]), never whole into memory.
    const uint64_t size = stamp.size;
    const std::string name = fs::path(w.rel).filename().string();
    const auto row = db_ ? db_->getCpapDashSent(w.root, w.rel) : std::nullopt;
    cdstream::Md5 prefix;
    std::size_t header = 0;
    const auto plan = cdstream::planFile(name, p.string(), size, row, &prefix, &header);
    const std::string key = keyOf(w.root, w.rel);
    if (!plan.send) {
        settled_[key] = stamp;
        return SendResult::Done;
    }

    const uint32_t req_id = nextReq();
    const uint64_t from = plan.offset;
    const uint64_t len = size - from;
    // The index's md5 covers the bytes after an EDF's header (all of any
    // other file): a range carries on from the acked prefix's digest.
    const uint64_t index_from = cdstream::isEdfName(name) ? std::min<uint64_t>(header, size) : 0;
    cdstream::Md5 frame_md5;
    cdstream::Md5 index_md5 = from > 0 ? prefix : cdstream::Md5();
    const uint32_t chunks =
        sendFileChunks(link, req_id, p, from, size, t.chunk_bytes, frame_md5, index_md5, index_from);
    if (chunks == kChunksShort) {
        std::cerr << kTag << w.rel << " changed while it was read; it goes on its next note" << std::endl;
        settled_.erase(key);
        return SendResult::Done;
    }
    if (chunks == kChunksLost ||
        !link.sendText(cdstream::fileReadyFrame(req_id, *headers, plan.offset, size, chunks, len,
                                                frame_md5.hex(), machine, source))) {
        end.end = End::Closed;
        end.reason = "";
        return SendResult::Lost;
    }

    const auto acked = awaitAck(link, req_id, gen, end);
    if (!acked) return SendResult::Lost;
    // ok:true is a complete read that landed, or bytes ingest already holds:
    // the index advances (D6). ok:false is nothing kept: an incomplete read,
    // or a range starting past what ingest holds (a purge, say). Then the
    // file's row is reset so its next attempt goes WHOLE from 0; sending the
    // same range again would be refused forever.
    if (!*acked) {
        std::cerr << kTag << w.rel << " not kept by CpapDash (from byte " << plan.offset
                  << "); it goes again whole" << std::endl;
        if (db_) {
            IDatabase::CpapDashSent reset;
            reset.root = w.root;
            reset.path = w.rel;
            reset.machine = machine;
            reset.acked_to = 0;
            reset.acked_md5 = "";   // matches nothing: the plan is whole
            reset.updated_at = cdstream::isoNowUtc();
            reset.source = row ? row->source : "";   // not an ok ack: the source mark stays
            db_->upsertCpapDashSent(reset);
        }
        settled_.erase(key);
        // A refused range is tried again whole straight away; a refused whole
        // file waits for its next note or the next connection, so a file
        // CpapDash keeps refusing never loops.
        if (plan.offset > 0) enqueue(w, false);
        return SendResult::Done;
    }
    IDatabase::CpapDashSent r;
    r.root = w.root;
    r.path = w.rel;
    r.machine = machine;
    r.acked_to = static_cast<long long>(size);
    r.acked_md5 = index_md5.hex();
    r.updated_at = cdstream::isoNowUtc();
    r.source = source;   // SDD-079 D3: the source this ack delivered
    if (db_ && db_->upsertCpapDashSent(r)) {
        settled_[key] = stamp;
    } else {
        std::cerr << kTag << "the index did not take " << w.rel << std::endl;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.files_acked++;
        status_.bytes_acked += static_cast<long long>(len);
        status_.last_ack_at = r.updated_at;
    }
    return SendResult::Done;
}

uint32_t CpapDashStreamer::nextReq() {
    const uint32_t req_id = next_req_++;
    if (next_req_ == 0) next_req_ = 1;
    return req_id;
}

std::optional<bool> CpapDashStreamer::awaitAck(CpapDashLink& link, uint32_t req_id, uint64_t gen,
                                               SessionEnd& end) {
    Timing t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        t = timing_;
    }
    const auto by = std::chrono::steady_clock::now() + t.ack_timeout;
    while (true) {
        if (stopping()) {
            end.end = End::Stop;
            return std::nullopt;
        }
        if (changed(gen)) {
            end.end = End::SettingsChanged;
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() > by) {
            end.end = End::AckTimeout;
            end.reason = "no file_ack";
            return std::nullopt;
        }
        auto f = link.next(std::chrono::milliseconds(100));
        if (!f) continue;
        if (f->kind == CpapDashLink::Frame::Kind::Text) {
            Json::Value v;
            Json::CharReaderBuilder rb;
            std::istringstream in(f->text);
            if (Json::parseFromStream(rb, in, &v, nullptr) && v.isObject() &&
                v.get("t", "").asString() == "file_ack" && v.get("req_id", 0).asUInt64() == req_id)
                return v.get("ok", false).asBool();
        }
        if (auto e = handle(link, *f)) {
            end = *e;
            return std::nullopt;
        }
    }
}

CpapDashStreamer::NotesResult CpapDashStreamer::sendSourceNotes(CpapDashLink& link,
                                                                const std::string& root,
                                                                const std::string& source,
                                                                const std::string& machine,
                                                                uint64_t gen, SessionEnd& end) {
    if (!db_) return NotesResult::Done;
    bool all_taken = true;
    for (auto row : db_->listCpapDashSent(root)) {
        // A row that already says its source, or one acked at 0 (a note at
        // offset 0 would make ingest discard the file: SDD-061 D2), needs none.
        if (!row.source.empty() || row.acked_to <= 0) continue;
        const auto headers = cdstream::cardHeadersFor(row.path, layoutFor(root),
                                                      row.machine.empty() ? machine : row.machine);
        if (!headers) continue;
        const uint32_t req_id = nextReq();
        if (!link.sendText(cdstream::sourceNoteFrame(req_id, *headers,
                                                     static_cast<uint64_t>(row.acked_to),
                                                     row.machine.empty() ? machine : row.machine,
                                                     source))) {
            end.end = End::Closed;
            end.reason = "";
            return NotesResult::Lost;
        }
        const auto ok = awaitAck(link, req_id, gen, end);
        if (!ok) return NotesResult::Lost;
        if (!*ok) {
            // Not taken: the row is left as it is (no reset, the bytes are
            // held), and the note goes again on the next event.
            std::cerr << kTag << row.path << ": CpapDash did not take its source note" << std::endl;
            all_taken = false;
            continue;
        }
        row.source = source;
        row.updated_at = cdstream::isoNowUtc();
        if (!db_->upsertCpapDashSent(row)) {
            std::cerr << kTag << "the index did not take the source of " << row.path << std::endl;
            all_taken = false;
        }
    }
    if (!all_taken) return NotesResult::Refused;
    noted_roots_.insert(root);
    return NotesResult::Done;
}

CpapDashStreamer::SendResult CpapDashStreamer::sendOximetry(CpapDashLink& link, const Work& w,
                                                           uint64_t gen, SessionEnd& end) {
    // D6: CpapDash did not take oximetry on this connection. The outbox and
    // the index stay as they are; the next connection sends it.
    if (oxi_held_) return SendResult::Done;
    Timing t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        t = timing_;
    }
    const auto meta = oximetry_outbox::metaFor(w.root, w.rel);
    if (!meta) return SendResult::Done;
    const fs::path p = fs::path(w.root) / w.rel;
    std::error_code ec;
    Stamp stamp;
    stamp.size = fs::file_size(p, ec);
    if (ec) return SendResult::Done;
    stamp.mtime = static_cast<long long>(fs::last_write_time(p, ec).time_since_epoch().count());

    // 7.1.2: read a piece at a time, never whole into memory.
    uint64_t size = stamp.size;
    // The live spool goes in whole lines only (SDD-061 D5): a line being
    // appended right now waits for the next note.
    if (meta->format == "live-jsonl") size = lastLineEnd(p, size);
    const auto row = db_ ? db_->getCpapDashSent(w.root, w.rel) : std::nullopt;
    cdstream::Md5 prefix;
    std::size_t header = 0;
    const auto plan = cdstream::planFile(w.rel, p.string(), size, row, &prefix, &header);
    const std::string key = keyOf(w.root, w.rel);
    if (!plan.send) {
        if (size == stamp.size) settled_[key] = stamp;
        return SendResult::Done;
    }

    cdstream::OxiHeaders oxi{meta->name, meta->format, meta->source, meta->device_name};
    const uint32_t req_id = nextReq();
    const uint64_t from = plan.offset;
    const uint64_t len = size - from;
    const uint64_t index_from = cdstream::isEdfName(w.rel) ? std::min<uint64_t>(header, size) : 0;
    cdstream::Md5 frame_md5;
    cdstream::Md5 index_md5 = from > 0 ? prefix : cdstream::Md5();
    const uint32_t chunks =
        sendFileChunks(link, req_id, p, from, size, t.chunk_bytes, frame_md5, index_md5, index_from);
    if (chunks == kChunksShort) {
        std::cerr << kTag << w.rel << " changed while it was read; it goes on its next note" << std::endl;
        settled_.erase(key);
        return SendResult::Done;
    }
    if (chunks == kChunksLost ||
        !link.sendText(cdstream::oximetryReadyFrame(req_id, oxi, plan.offset, size, chunks, len,
                                                    frame_md5.hex()))) {
        end.end = End::Closed;
        end.reason = "";
        return SendResult::Lost;
    }
    const auto acked = awaitAck(link, req_id, gen, end);
    if (!acked) return SendResult::Lost;
    if (!*acked) {
        // D6: not a failure. Oximetry is held for the rest of this connection,
        // card files carry on, and the index does not move.
        std::cerr << kTag << "CpapDash did not take oximetry (" << meta->name
                  << "); held until the next connection" << std::endl;
        oxi_held_ = true;
        settled_.erase(key);
        std::lock_guard<std::mutex> lk(mu_);
        status_.oximetry_state = "held";
        return SendResult::Done;
    }
    IDatabase::CpapDashSent r;
    r.root = w.root;
    r.path = w.rel;
    r.machine = "";
    r.acked_to = static_cast<long long>(size);
    r.acked_md5 = index_md5.hex();
    r.updated_at = cdstream::isoNowUtc();
    r.source = card_feed::kSourceOximetry;
    if (db_ && db_->upsertCpapDashSent(r)) {
        if (size == stamp.size) settled_[key] = stamp;
    } else {
        std::cerr << kTag << "the index did not take " << w.rel << std::endl;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.oximetry_acked++;
        status_.bytes_acked += static_cast<long long>(len);
        status_.last_ack_at = r.updated_at;
    }
    return SendResult::Done;
}

}  // namespace hms_cpap
