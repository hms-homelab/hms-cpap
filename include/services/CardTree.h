#pragma once
//
// hms-cpap SDD-104: the card this install holds, answered the way an ez Share
// answers it. Pure: std::filesystem and strings only, no Drogon and no sockets,
// so the listing bytes, the path rules and the range rules are tested directly.
// The Drogon routes that call these are in controllers/CardServeRoutes.h.
//
// What a client reads (SDD-104 D1): `GET /dir?dir=A:<path>` answers the folder
// as an HTML page of rows in the card's own spacing, and `GET /download?file=`
// answers the file's bytes, with Range support. Paths are backslash-separated
// and never leave the root. The layout comes from the public client side
// (hms-cpap's EzShareClient and its tests), not from any other server's code.
//
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::cardtree {

/// One row of a listing: a file or a folder, as the card shows it.
struct Row {
    std::string name;
    bool is_dir = false;
    uint64_t size = 0;                              ///< bytes; a file's
    std::chrono::system_clock::time_point stamp{};  ///< the modification time
    std::string href;                               ///< what the anchor points at
};

/// True for a name the card's own files never carry and hms-cpap keeps for
/// itself (SDD-104 D7): a Sleep Bridge's batches, cards, cursor and gap log, an
/// AS11's stream, a DreamStation 2's tree.json, a Sleep Bridge's .cys, a BMC
/// card under the archive, the DS2 records and the oximetry outbox. Never
/// listed, and a 404 on download.
bool isHiddenName(const std::string& name, bool is_dir);

/// True for a name a listing can carry: valid text (hms-cpap's own rule for a
/// card name), no separator, no `<`, `>`, `"` or `:`, no control character, no
/// leading or trailing space, and not `.` or `..`.
bool isServableName(const std::string& name);

/// The value of `dir=` as a backslash-separated path under the root. Accepts
/// `A:`, `A:\`, `A:<path>` and `A:\<path>`; nullopt for any other drive, for a
/// forward slash, or for a path that is not servable (a 404).
std::optional<std::string> dirParameter(const std::string& value);

/// Where a card path lands under the root.
enum class Found {
    Yes,      ///< the entry exists
    Missing,  ///< a name on the way (or the last one) is not there
    Refused,  ///< not a path the root will answer: a 404
};

struct Lookup {
    Found kind = Found::Refused;
    std::filesystem::path path;   ///< the entry on disk, when kind is Yes
    bool is_dir = false;          ///< whether that entry is a folder
};

/// Resolves a backslash-separated card path (no drive, "" is the root) under
/// `root`. Each name is matched case-insensitively per segment, an exact match
/// first. A forward slash, `..`, `.`, an empty segment, a drive or a `:`, a
/// hidden or unservable name, a link that points outside the root: Refused.
Lookup lookup(const std::filesystem::path& root, const std::string& card_path);

/// The rows of the folder `folder` (the Lookup result for a folder under
/// `root`), sorted by name, hidden and unservable names left out, and a link
/// that points outside the root left out. `card_path` is that folder's path
/// under the root, for the hrefs. When `with_dots`, a `.` and a `..` row lead
/// (a folder other than the root lists them; the root does not).
std::vector<Row> listFolder(const std::filesystem::path& root, const std::filesystem::path& folder,
                            const std::string& card_path, bool with_dots);

/// The listing page for these rows, in the card's layout: one row per line
/// inside a `<pre>`. An empty list is the empty page, which the client reads
/// as an empty folder.
std::string renderPage(const std::vector<Row>& rows);

/// One row, exactly as the card writes it (SDD-104 D1; the public fixtures in
/// tests/clients/test_EzShareClient.cpp):
///   `YYYY- M- D   HH:MM:SS` (local time), then the size right-aligned in a
///   14-column field (`<n>KB`, rounded up) or a 20-column field (`&lt;DIR&gt;`,
///   escaped, never a literal `<DIR>`), then three spaces and
///   `<a href="..."> NAME</a>`.
std::string renderRow(const Row& row);

/// Bytes in KB as the card lists them: rounded up.
uint64_t sizeKb(uint64_t bytes);

/// The part of a file a reply sends (SDD-104 D1).
struct Span {
    int status = 200;        ///< 200, 206 or 416
    uint64_t first = 0;      ///< the first byte sent
    uint64_t length = 0;     ///< the bytes sent
    uint64_t total = 0;      ///< the file's size
    bool ranged = false;     ///< a 206 (or a 416 for a range)
};

/// What a download of a `size`-byte file answers for a Range header. No Range,
/// a header that is not `bytes=a-` or `bytes=a-b`, and a suffix range are a
/// 200 with the whole file (RFC 9110 lets a server ignore a range it does not
/// serve). `bytes=a-b` with b past the end is cut to the end. A first byte at or
/// past the end is a 416.
Span planSpan(uint64_t size, const std::string& range_header);

/// The card root this install serves (SDD-104 D7): the card-shaped tree of the
/// one source it reads, the table in the SDD. `source` is the answer of
/// cdstream::sourceKind ("ble", "bridge" or "ezshare"). Empty when that source
/// has no card folder yet.
struct SourceTrees {
    std::string source;
    std::string transport;     ///< ezshare | flashair | local
    std::string archive_dir;   ///< CPAP_ARCHIVE_DIR (or the default under data_dir)
    std::string local_dir;     ///< CPAP_LOCAL_DIR
    std::string data_dir;
    bool as11_ble = false;     ///< airsense11_ble.enabled: its tree over DS2's
};
std::string servedRoot(const SourceTrees& trees);

}  // namespace hms_cpap::cardtree
