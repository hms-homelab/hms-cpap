#pragma once
//
// What a Sleep Bridge said through the night, kept, and handed over as one
// file. Nothing to switch on: a bridge that streams here is recorded.
//
// Kept, per bridge, under its batches folder:
//
//   <root>/<sender>/batches/diag/
//       states-<YYYYMMDD>.jsonl   one line per thing heard, the day in UTC:
//                                 {"at": epoch s, "t": "hello" | "state" |
//                                  "closed" | "rebuilt", "body": {...}}
//       export/                   the last file handed over (one, replaced)
//
// A bridge states its own counters with its hello and every 30 s after it:
// what its capture lost and why (buffer laps, laps inside a card write, the
// blocks decoded per write command, CRC results, the bus width), its uplink
// and its uptime. Until now only the latest was held, in memory. Kept as a
// series, the counters around one long write can be read after the night.
//
// The file handed over (GET /api/sleepbridge/{sender}/diagnostics) is a zip:
//
//   README.txt             what is in it, in plain words
//   bridge.json            the bridge as GET /api/sleepbridge lists it, the
//                          hms-cpap version, when the file was made
//   states/*.jsonl         the series above, the days kept
//   batches.jsonl          one line per stored batch of the days asked for:
//                          its sequences, when it was stored, writes or
//                          reads, and the sectors it carries as runs of
//                          [first lba, count]. Addresses only, no contents.
//   held.json, gaps.jsonl, cursor.json, geometry.json, forgotten.json,
//   cards/*.json           the receiver's own notes, as they are
//   hms-cpap.log           the end of hms-cpap's log, when it keeps one
//   sectors/*.cys          only when asked for (sectors=1): the batches
//                          themselves, which are the therapy data
//
// Without sectors=1 the file carries no therapy data: counters, sector
// addresses, the card's id and file names.
//
#include <json/json.h>

#include <cstddef>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <string>

namespace hms_cpap::sleepbridge {

inline constexpr int    kDiagKeepDays = 7;
inline constexpr int    kDiagMaxDays  = 31;
inline constexpr size_t kDiagLogTail  = 2 * 1024 * 1024;   // of hms-cpap's own log

/// "YYYYMMDD" of `at`, in UTC.
std::string diagDay(std::time_t at);

/// The series. One for every bridge: a line is appended under the bridge's
/// batches folder, and a day's file older than `keep_days` goes when a new
/// day's file starts.
class StateLog {
public:
    explicit StateLog(int keep_days = kDiagKeepDays) : keep_days_(keep_days) {}

    /// Appends {"at", "t": what, "body"} to today's file. False when the
    /// line could not be written; a night is never held up by it.
    bool note(const std::string& batches_dir, const std::string& what, const Json::Value& body,
              std::time_t at);

private:
    std::mutex                         mu_;
    int                                keep_days_;
    std::map<std::string, std::string> day_;   // batches_dir -> the day last written
};

/// One stored batch (a CYS1, CYR1 or CYS2 body) as its outline: {"kind":
/// "writes" | "reads", "first", "n", "epoch", "runs": [[lba, count], ...]}.
/// Null, with `why`, for bytes that are not a batch with records.
Json::Value batchOutline(const std::string& body, std::string* why);

struct DiagRequest {
    std::string sender;
    std::string batches_dir;
    Json::Value bridge{Json::objectValue};   // its entry in GET /api/sleepbridge
    std::string app_version;
    std::string app_log;                     // hms-cpap's log file, or ""
    /// Applied to the log's text before it goes into the file, when set: a
    /// file that leaves this computer for CpapDash support has the install's
    /// configured secrets masked out of its log. Unset: the log as it is.
    std::function<std::string(const std::string&)> log_filter;
    int         days{kDiagKeepDays};         // batches stored this long ago or less
    bool        sectors{false};              // the batches themselves too
    std::time_t now{0};
};

struct DiagFile {
    bool        ok{false};
    std::string error;
    std::string path;   // the zip, under <batches_dir>/diag/export/
    std::string name;   // what to call the download
    int         state_days{0};
    int         batches{0};
};

/// Writes the zip. The export folder holds one file: an earlier one goes.
DiagFile writeDiagnostics(const DiagRequest& rq);

}  // namespace hms_cpap::sleepbridge
