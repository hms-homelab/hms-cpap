#pragma once
//
// hms-cpap SDD-100 R8: what one Noise message carries inside the channel.
//
// A 4-byte stream number (big endian), a 1-byte kind, then the bytes. One
// WebSocket binary message is one Noise message (R7), so nothing else frames
// them. The phone numbers its streams, odd and rising, never reused in a
// channel; a channel holds at most kMaxStreams at once.
//
#include <cstdint>
#include <optional>
#include <string>

namespace hms_cpap::remote {

enum class Kind : uint8_t {
    Req    = 1,   ///< phone: JSON head {method, path, headers}
    Body   = 2,   ///< either: up to kMaxBody bytes of a body
    End    = 3,   ///< either: this side's body is done
    Res    = 4,   ///< hms-cpap: JSON head {status, headers}
    Cancel = 5,   ///< either: drop this stream
};

constexpr size_t kFrameHeader = 5;
/// SDD-080 D4: body frames of at most 65,000 bytes (fits a Noise message
/// with the header and the tag).
constexpr size_t kMaxBody = 65000;
constexpr size_t kMaxStreams = 8;

struct Frame {
    uint32_t    stream = 0;
    Kind        kind = Kind::Body;
    std::string bytes;
};

std::string encodeFrame(uint32_t stream, Kind kind, const std::string& bytes = {});
/// nullopt for a frame shorter than its header or of an unknown kind.
std::optional<Frame> decodeFrame(const std::string& plain);

}  // namespace hms_cpap::remote
