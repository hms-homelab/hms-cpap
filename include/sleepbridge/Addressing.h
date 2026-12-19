#pragma once
//
// How a card is addressed (cpapdash-coyote SDD-019, the same rules as the
// cloud worker). A standard-capacity card (SDSC, 2 GB and under, as in a
// DreamStation 1) takes the address of CMD17 and CMD24 in BYTES; an SDHC/SDXC
// card in 512-byte blocks. The records carry the address as the bridge sent
// it, so the rebuild decides, per mount, which it was, and divides a byte
// address before anything else reads it.
//
// Pure: no files, no stream, so the unit suite sees every rule.
//
//   statement  ccs false, or a CSD whose CSD_STRUCTURE (the top two bits of its
//              first byte) is 0, is byte; ccs true, or CSD_STRUCTURE 1, is
//              block. A statement that says both ways says nothing.
//   address    with the boot sector at address 0 read, the volume's total
//              sectors N are known; a record address past N that is a
//              multiple of 512 is a byte address. A block card never
//              addresses past its own end.
//
// Nothing else makes a mount byte. A mount that is not yet known is read as
// blocks, as it always was.
//
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>

namespace hms_cpap::sleepbridge::addressing {

enum class Mode { Unknown, Block, Byte };

inline const char* name(Mode m) {
    switch (m) {
        case Mode::Block: return "block";
        case Mode::Byte:  return "byte";
        default:          return "unknown";
    }
}

// The statement's word on addressing: `ccs` as stated (or read from the OCR by
// the statement parser), `csd` the CSD as 32 hex digits or "" when not stated.
inline Mode ofStatement(std::optional<bool> ccs, const std::string& csd) {
    Mode by_ccs = Mode::Unknown;
    if (ccs) by_ccs = *ccs ? Mode::Block : Mode::Byte;
    Mode by_csd = Mode::Unknown;
    if (!csd.empty()) {
        // The first byte's top two bits are its high nibble's top two bits.
        const char c  = csd[0];
        const int  hi = (c >= '0' && c <= '9') ? c - '0'
                      : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                      : -1;
        if (hi >= 0) {
            const int structure = hi >> 2;
            if (structure == 0) by_csd = Mode::Byte;
            else if (structure == 1) by_csd = Mode::Block;
        }
    }
    if (by_ccs == Mode::Unknown) return by_csd;
    if (by_csd == Mode::Unknown || by_csd == by_ccs) return by_ccs;
    return Mode::Unknown;   // the statement contradicts itself: it says nothing
}

// The volume's end in blocks, from the sector at address 0: a FAT32 boot
// sector's total sectors, or an MBR whose first entry is a FAT32 partition
// (its start plus its length). 0 when the sector is neither, or states none.
inline uint64_t volumeEndOf(const uint8_t* s) {
    auto rd16 = [s](size_t at) -> uint32_t {
        return static_cast<uint32_t>(s[at]) | (static_cast<uint32_t>(s[at + 1]) << 8);
    };
    auto rd32 = [rd16](size_t at) -> uint32_t { return rd16(at) | (rd16(at + 2) << 16); };
    if (s[510] != 0x55 || s[511] != 0xAA) return 0;
    if (std::memcmp(s + 82, "FAT32   ", 8) == 0) {
        if (rd16(11) != 512) return 0;
        return rd32(32);   // BPB_TotSec32
    }
    const uint8_t type = s[446 + 4];
    if (type == 0x0B || type == 0x0C) {
        const uint32_t length = rd32(446 + 12);
        if (length == 0) return 0;
        return static_cast<uint64_t>(rd32(446 + 8)) + length;
    }
    return 0;
}

// A record address past the volume's end that is a multiple of 512 says the
// card is byte-addressed. `volume_end` 0 means not known yet.
inline bool pastEnd(uint64_t volume_end, uint32_t addr) {
    return volume_end != 0 && static_cast<uint64_t>(addr) > volume_end && addr % 512 == 0;
}

// The block a record's address names. A byte-addressed card's address is
// divided by 512; one that is not a multiple of 512 is refused (false), never
// rounded. Any other mode takes the address as it is.
inline bool toBlock(Mode mode, uint32_t addr, uint32_t& lba) {
    if (mode != Mode::Byte) {
        lba = addr;
        return true;
    }
    if (addr % 512 != 0) return false;
    lba = addr / 512;
    return true;
}

}  // namespace hms_cpap::sleepbridge::addressing
