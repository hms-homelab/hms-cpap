#include "remote/Frames.h"

namespace hms_cpap::remote {

std::string encodeFrame(uint32_t stream, Kind kind, const std::string& bytes) {
    std::string out;
    out.reserve(kFrameHeader + bytes.size());
    out.push_back(static_cast<char>(stream >> 24));
    out.push_back(static_cast<char>(stream >> 16));
    out.push_back(static_cast<char>(stream >> 8));
    out.push_back(static_cast<char>(stream));
    out.push_back(static_cast<char>(kind));
    out += bytes;
    return out;
}

std::optional<Frame> decodeFrame(const std::string& plain) {
    if (plain.size() < kFrameHeader) return std::nullopt;
    const auto u = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(plain[i])); };
    const uint8_t k = static_cast<uint8_t>(plain[4]);
    if (k < static_cast<uint8_t>(Kind::Req) || k > static_cast<uint8_t>(Kind::Cancel)) return std::nullopt;
    Frame f;
    f.stream = u(0) << 24 | u(1) << 16 | u(2) << 8 | u(3);
    f.kind   = static_cast<Kind>(k);
    f.bytes  = plain.substr(kFrameHeader);
    return f;
}

}  // namespace hms_cpap::remote
