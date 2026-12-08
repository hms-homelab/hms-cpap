#pragma once
//
// The support log read by CpapDash support, with the owner's leave.
//
// hms-cpap keeps a support log and shows its tail on its own Logs page. With
// the setting "Let CpapDash support read this install's logs" on, the same
// tail is answered over the CpapDash socket, and followed while support
// watches. With the setting off, a request is refused and nothing leaves.
//
// From CpapDash:
//   {"t":"logs","req_id":N,"lines":500,"follow":true}
//   {"t":"logs_stop","req_id":N}
// To CpapDash:
//   {"t":"logs","req_id":N,"file_id":"..","start":B,"end":B,"lines":["..",".."]}
//   {"t":"logs_end","req_id":N,"reason":"stopped|refused|off|no_log|expired|replaced"}
//
// One stream at a time: a new request replaces the one running. A followed
// stream ends by itself after kFollowFor unless a new request renews it, so a
// viewer left open does not keep an install sending. Every line is masked
// first (maskSecrets): a configured secret never leaves in a log line.
//
// No socket and no clock of its own: the caller hands in the time and sends
// the frames it gets back, so the whole of it is tested without a network.
//
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <json/json.h>

namespace hms_cpap::support_logs {

inline constexpr std::size_t kDefaultLines = 500;
inline constexpr std::size_t kMaxLines     = 2000;   ///< the first answer's cap
inline constexpr std::size_t kFrameLines   = 200;    ///< lines in one frame
inline constexpr std::size_t kLineMax      = 4000;   ///< a longer line is cut
inline constexpr std::chrono::minutes      kFollowFor{15};
inline constexpr std::chrono::milliseconds kFollowEvery{1000};

/// What stands in for a masked value.
inline constexpr const char* kMasked = "***";

/// `line` with every secret taken out:
///   - each of `secrets` (the values this install is configured with: tokens,
///     passwords), wherever it appears; one shorter than 6 characters is not
///     searched for, it would mask ordinary words;
///   - what follows "Bearer ", and the value of a token=, password=, passwd=,
///     pwd=, secret=, api_key= or authorization= pair, in a URL or a line;
///   - the password of a scheme://user:password@host address.
std::string maskSecrets(const std::string& line, const std::vector<std::string>& secrets);

/// maskSecrets over every line of `text`, line ends kept. A whole log at once:
/// the per-line rules (an Authorization value runs to its line's end) must
/// never run past the line they started on.
std::string maskText(const std::string& text, const std::vector<std::string>& secrets);

// ── a Sleep Bridge's diagnostics file, under the same setting ──────────────
//
// The owner who let support read the log is asking for help, and the log
// alone does not say WHICH file a rebuild holds: that is in the bridge's
// diagnostics file (held.json, geometry.json, its state history, the end of
// the log). The same setting lets support ask for that file. Never the
// variant with the batches themselves: the therapy data cannot be asked for
// from the cloud at all.
//
// From CpapDash:
//   {"t":"diagnostics","req_id":N,"sender":"TAP-S3-..."}     sender optional
// To CpapDash, in order:
//   {"t":"diagnostics_part","req_id":N,"seq":K,"last":bool,"name":"..zip","size":B,"data":"<base64>"}
// or, when there is no file to send:
//   {"t":"diagnostics_end","req_id":N,"ok":false,"reason":"refused|no_bridge|failed|too_large"}

inline constexpr std::size_t kDiagPartBytes = 48 * 1024;          ///< before encoding
inline constexpr std::size_t kDiagMaxBytes  = 32 * 1024 * 1024;   ///< a larger file is refused

/// What the install has to send for a diagnostics request.
struct DiagAnswer {
    bool        ok = false;
    std::string reason;   ///< when not ok: no_bridge | failed
    std::string name;     ///< the file's name
    std::string bytes;    ///< the zip
};

/// Standard base64 with padding.
std::string base64(const std::string& bytes);

/// The frames for one diagnostics request: the file in parts, or one
/// diagnostics_end saying why there is none. `allowed` is the owner's setting.
std::vector<std::string> diagnosticsFrames(Json::UInt64 req_id, bool allowed, const DiagAnswer& answer);

class Stream {
public:
    using Clock = std::chrono::steady_clock;

    /// A {"t":"logs",...} request. `allowed` is the owner's setting, `path`
    /// the active log file ("" when hms-cpap keeps none). Returns the frames
    /// to send, in order.
    std::vector<std::string> onRequest(const Json::Value& request, bool allowed,
                                       const std::string& path,
                                       const std::vector<std::string>& secrets,
                                       Clock::time_point now);

    /// A {"t":"logs_stop",...}. Ends the stream it names, or the one running
    /// when it names none.
    std::vector<std::string> onStop(const Json::Value& request);

    /// Called often while connected. Sends what was written since the last
    /// answer of a followed stream, at most once per kFollowEvery; ends the
    /// stream when the setting went off or its time ran out.
    std::vector<std::string> tick(bool allowed, const std::string& path,
                                  const std::vector<std::string>& secrets,
                                  Clock::time_point now);

    /// The connection ended: the stream ends with it, nothing is sent.
    void reset();

    bool following() const { return following_; }

private:
    std::vector<std::string> end(const char* reason);

    bool              following_ = false;
    Json::UInt64      req_id_ = 0;
    std::string       file_id_;
    std::uint64_t     cursor_ = 0;
    Clock::time_point until_{};
    Clock::time_point next_{};
};

} // namespace hms_cpap::support_logs
