#include "services/As11SdCard.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <utility>

namespace hms_cpap {
namespace {

constexpr size_t kMaxPages = 8;
constexpr size_t kMaxBytes = 256 * 1024;
constexpr size_t kMaxRecords = 20000;
constexpr int64_t kMaxWindow = 14LL * 24 * 60 * 60 * 1000;
constexpr int64_t kClockSkew = 5LL * 60 * 1000;

struct View { const uint8_t* data; size_t size; };
struct Field { unsigned number; unsigned wire; uint64_t scalar; View bytes; };

uint64_t varint(View raw, size_t& at) {
    uint64_t value = 0;
    for (unsigned shift = 0; shift <= 63; shift += 7) {
        if (at == raw.size) throw std::runtime_error("truncated varint");
        const uint8_t byte = raw.data[at++];
        if (shift == 63 && byte > 1) throw std::runtime_error("varint overflow");
        value |= uint64_t(byte & 127) << shift;
        if (byte < 128) return value;
    }
    throw std::runtime_error("varint overflow");
}

std::vector<Field> fields(View raw) {
    std::vector<Field> out;
    for (size_t at = 0; at < raw.size;) {
        const auto key = varint(raw, at);
        if ((key >> 3) == 0 || (key >> 3) > 0x1fffffff) throw std::runtime_error("invalid field");
        Field f{static_cast<unsigned>(key >> 3), static_cast<unsigned>(key & 7), 0, {nullptr, 0}};
        if (f.wire == 0) f.scalar = varint(raw, at);
        else {
            uint64_t length;
            if (f.wire == 2) length = varint(raw, at);
            else if (f.wire == 1) length = 8;
            else if (f.wire == 5) length = 4;
            else throw std::runtime_error("unsupported wire type");
            if (length > raw.size - at) throw std::runtime_error("truncated field");
            f.bytes = {raw.data + at, static_cast<size_t>(length)};
            at += static_cast<size_t>(length);
        }
        out.push_back(f);
    }
    return out;
}

struct Event { int64_t at; std::string name; SdCardEventState state; bool barrier; };

// Wire-code mappings documented in airbreak-plus rpc_events.md and
// python/lib/as11_spool.py. Names are deliberately not guessed from _SSS.
Event eventOf(bool frequent, uint64_t type, int64_t at) {
    using S = SdCardEventState;
    if (frequent) {
        if (type == 62) return {at, "SDCardInserted", S::Inserted, false};
        if (type == 16 || type == 17 || type == 134)
            return {at, "power or event-history boundary", S::Unknown, true};
    } else {
        switch (type) {
        case 63: return {at, "SDCardRemoved", S::Removed, false};
        case 64: return {at, "SDCardFormatted", S::Unknown, false};
        case 65: return {at, "SDCardFull", S::Unknown, false};
        case 66: return {at, "SDCardReadError", S::Unknown, false};
        case 67: return {at, "SDCardWriteError", S::Unknown, false};
        case 74: return {at, "SDReadOnlyCardInserted", S::Unknown, false};
        case 34: case 61: case 107: case 109: case 110: case 133:
            return {at, "reset or event-history boundary", S::Unknown, true};
        default: break;
        }
    }
    return {at, {}, S::Unknown, false};
}

void records(View raw, bool frequent, unsigned depth, size_t& count,
             int64_t from, int64_t through, std::vector<Event>& events) {
    const auto fs = fields(raw);
    std::array<uint64_t, 3> values{};
    unsigned mask = 0;
    for (const auto& f : fs) {
        if (f.number >= 1 && f.number <= 3 && f.wire == 0) {
            const unsigned bit = 1u << (f.number - 1);
            if (mask & bit) throw std::runtime_error("duplicate event member");
            mask |= bit;
            values[f.number - 1] = f.scalar;
        }
    }
    if (mask == 7) {
        if (++count > kMaxRecords) throw std::runtime_error("record limit");
        if (values[1] > uint64_t(std::numeric_limits<int64_t>::max()) ||
            values[2] > uint64_t(std::numeric_limits<int64_t>::max()))
            throw std::runtime_error("event time overflow");
        const auto at = static_cast<int64_t>(values[1]);
        auto event = eventOf(frequent, values[0], at);
        if (!event.name.empty()) {
            if (at < from || at > through + kClockSkew) throw std::runtime_error("event outside window");
            events.push_back(std::move(event));
        }
        return;
    }
    if (mask || depth >= 3) throw std::runtime_error("invalid event envelope");
    for (const auto& f : fs) {
        if (f.wire != 2) throw std::runtime_error("invalid event envelope");
        records(f.bytes, frequent, depth + 1, count, from, through, events);
    }
}

bool decode(const SdCardActivityHistory& history, bool frequent, int64_t from,
            int64_t through, std::vector<Event>& events) {
    if (!history.complete || !history.integrity_verified || history.pages.size() > kMaxPages) return false;
    size_t bytes = 0, count = 0;
    for (const auto& page : history.pages) {
        if (page.size() > kMaxBytes - bytes) return false;
        bytes += page.size();
        for (const auto& f : fields({page.data(), page.size()})) {
            if (f.number != 10 || f.wire != 2) return false;
            records(f.bytes, frequent, 0, count, from, through, events);
        }
    }
    return true;
}

}  // namespace

SdCardEventEvidence inspectSdCardActivity(const SdCardActivityHistory& frequent,
                                        const SdCardActivityHistory& sporadic,
                                        int64_t from, int64_t through) {
    if (from < 0 || through < from || through - from > kMaxWindow ||
        through > std::numeric_limits<int64_t>::max() - kClockSkew)
        return {SdCardEventState::Unknown, 0, {}, "invalid observation window"};
    std::vector<Event> events;
    try {
        if (!decode(frequent, true, from, through, events) ||
            !decode(sporadic, false, from, through, events))
            return {SdCardEventState::Unknown, 0, {}, "incomplete, unverified or invalid history"};
    } catch (const std::runtime_error&) {
        return {SdCardEventState::Unknown, 0, {}, "malformed or out-of-window history"};
    }
    if (events.empty()) return {SdCardEventState::Unknown, 0, {}, "no SD evidence"};
    const auto latest = std::max_element(events.begin(), events.end(),
                                        [](const auto& a, const auto& b) { return a.at < b.at; });
    for (const auto& e : events)
        if (e.at == latest->at && (e.name != latest->name || e.barrier != latest->barrier))
            return {SdCardEventState::Unknown, latest->at, {}, "conflicting latest evidence"};
    if (latest->barrier) return {SdCardEventState::Unknown, latest->at, {}, "newer power or history boundary"};
    return {latest->state, latest->at, latest->name,
            latest->state == SdCardEventState::Unknown ? "latest SD event is not insertion or removal" : "latest logged SD event"};
}

}  // namespace hms_cpap
