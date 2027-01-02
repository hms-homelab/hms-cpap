#pragma once
//
// The rebuild: sector records in, card files out.
//
// hms-cpap does not rebuild files from sectors itself. That is the prebuilt
// Sleep Bridge component (BUILD_WITH_SLEEPBRIDGE, its own licence in
// LICENSE-sleepbridge), reached through its one public header,
// <sleepbridge/rebuild.h>. This interface is the seam between the two, shaped
// like that header: the receiver and the worker are written and tested
// against it, and src/sleepbridge/library/ adapts the component to it, compiled
// only when the component is in the build.
//
// Without the component, makeRebuilder() answers nullptr, and the receiver
// refuses every bridge with "not in this build" rather than store batches
// nothing here can read.
//
#include "sleepbridge/Wire.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace hms_cpap::sleepbridge {

/// The card's layout as the rebuild trusts it, and how it came to: what
/// decides where every captured sector belongs. Sectors of 512 bytes. It is
/// what batches/geometry.json keeps across a restart; valid() is false while
/// no layout is trusted.
struct RebuildGeometry {
    uint32_t    sectors_per_cluster{0};
    uint32_t    data_begin_lba{0};   // the first sector of cluster 2
    uint32_t    root_cluster{2};
    uint32_t    fat_begin_lba{0};    // 0: the FAT region is not known
    uint32_t    fat_sectors{0};      // one FAT's length
    uint32_t    fats{0};
    uint32_t    cluster_count{0};    // 0: not known
    std::string cid;                 // the card it describes, once a mount named it
    /// "read" (the card's boot sector), "stated" (a card statement's layout)
    /// or "solved" (from the writes alone).
    std::string origin;
    /// What last confirmed it for `session`: "read", "cid", "test" or "library".
    std::string confirmed_by;
    uint32_t    session{0};          // the bridge session it was confirmed in
    uint64_t    since{0};            // the sequence it was confirmed at

    bool valid() const { return sectors_per_cluster > 0; }
    bool operator==(const RebuildGeometry& o) const {
        return std::tie(sectors_per_cluster, data_begin_lba, root_cluster, fat_begin_lba,
                        fat_sectors, fats, cluster_count, cid, origin, confirmed_by, session,
                        since) ==
               std::tie(o.sectors_per_cluster, o.data_begin_lba, o.root_cluster, o.fat_begin_lba,
                        o.fat_sectors, o.fats, o.cluster_count, o.cid, o.origin, o.confirmed_by,
                        o.session, o.since);
    }
    bool operator!=(const RebuildGeometry& o) const { return !(*this == o); }
};

/// A file to write into the card root.
struct RebuildFile {
    std::string path;       // card-relative, '/' separated
    std::string bytes;      // the whole file as it stands now
    /// Non-empty: this is a piece cut from the closed file at that path, whose
    /// damaged records were cut out. The pieces replace that file.
    std::string cut_from;
};

/// A file seen in part: never written, shown so a person sees what is missing.
struct RebuildHeld {
    std::string path;
    uint64_t    size{0};
    uint64_t    missing_sectors{0};
};

/// A session file written with records that hold no data (a sector not seen,
/// or failing the machine's own checksum). A signal file stays one file
/// under its own name, each such record written as the no-data marker;
/// `gaps` names them as {first record, count} and `pieces` is `path` alone.
/// An annotation file, once closed, is written without them (`gaps` empty).
/// Listed at every look while it holds; once the file is whole again it is
/// not, and a piece that is not `path` goes.
struct RebuildCut {
    std::string              path;
    uint64_t                 cut_records{0};
    std::vector<std::string> pieces;
    std::vector<std::pair<uint64_t, uint64_t>> gaps;
    double                   record_seconds{0};   // how long one record lasts
};

/// A card this bridge has seen (platform SDD-074): known by its layout and
/// the volume serial its boot sector carries. Its image is kept while the
/// bridge is on another card and resumes when it comes back.
struct RebuildCard {
    uint32_t    sectors_per_cluster{0};
    uint32_t    data_begin_lba{0};
    std::string volume_serial;   // 8 hex digits
    bool        in_use{false};
    uint64_t    last_seq{0};     // the newest record that went into its image
};

struct RebuildLook {
    /// Which machine's card this is, as the rebuild recognised it: "resmed",
    /// "luna" (BMC / React Health Luna), or "" while it cannot tell. Nothing
    /// here assumes one: the files are written at the paths the rebuild
    /// gives, in that machine's own card layout.
    std::string machine;
    bool        layout_known{false};
    /// Records wait, not applied, until the card's layout is confirmed (the
    /// machine mounts the card, or the writes prove it).
    bool        holding{false};
    std::string holding_reason;
    uint64_t    held_records{0};
    /// Files whose bytes changed since the previous look (all on the first).
    std::vector<RebuildFile> files;
    /// Every file currently held.
    std::vector<RebuildHeld> held;
    /// Every session file written in pieces at this look, its bad records cut.
    std::vector<RebuildCut>  cut;
    uint64_t    complete_files{0};
    uint64_t    unseen_files{0};
    /// The layout trusted now (valid() false while none is). It changes when
    /// a boot sector, a mount or the writes confirm another one.
    RebuildGeometry geometry;
    /// Every card the bridge has seen, the one in use included (SDD-074 D6).
    std::vector<RebuildCard> cards;
    /// SDD-096 D9: what became of the base file at this look: "" (none given,
    /// or the file is whole from the stream), "ok", or why it was refused.
    std::string base_merge;
};

/// A card read on a computer (SDD-061): its sectors as the computer read
/// them, the layout and folders first, then the sectors its files sit in.
struct RebuildCardRead {
    /// Where its boot sector is; the layout is that sector's when it parses,
    /// else the numbers below.
    uint32_t partition_lba{0};
    uint32_t sectors_per_cluster{0};
    uint32_t data_begin_lba{0};
    uint32_t root_cluster{2};
    /// (lba, 512 bytes), laid in this order: a later one at the same LBA wins.
    std::vector<std::pair<uint32_t, std::string>> sectors;
};

/// One bridge's card, rebuilt. Records fed in sequence order; a record fed
/// twice changes nothing. Called from one thread.
class IRebuilder {
public:
    virtual ~IRebuilder() = default;
    /// A sector the machine wrote, or READ (a CYR1 batch, around a mount).
    virtual void record(uint64_t seq, uint32_t lba, const uint8_t* sector512, bool read) = 0;
    /// The card statement, at its place in the stream.
    virtual void card(const CardStatement& statement) = 0;
    /// A card read, at its place in the stream: `seq` is the first record
    /// after the read was taken, handed here just before that record. A new
    /// image of the read's layout starts there with the read as its bottom
    /// layer, so every later record outranks it; records held from before it
    /// stay unapplied. False, nothing applied, when the bridge session already
    /// read another layout from the card's own boot sector (another card's
    /// read, set aside).
    virtual bool cardRead(uint64_t seq, const RebuildCardRead& read) = 0;
    virtual RebuildLook look() = 0;
    /// Forgets a parked card (RebuildLook::cards, not the one in use): its
    /// image goes and it starts over the next time it is seen (SDD-074 D6).
    virtual bool forgetCard(uint32_t /*sectors_per_cluster*/, uint32_t /*data_begin_lba*/,
                            const std::string& /*volume_serial*/) {
        return false;
    }
    /// SDD-096 D9: a whole copy of a file the stream alone never makes whole
    /// (STR.edf: the machine rewrites only its header and the day's record).
    /// Each look then lays the sectors the bridge captured over it and
    /// returns the file when every record's own checksum validates
    /// (RebuildLook::base_merge says what became of it). False when the
    /// rebuild does not take that path.
    virtual bool baseFile(const std::string& /*path*/, const std::string& /*bytes*/) {
        return false;
    }
};

/// What a rebuilder starts from after a restart: the geometry its last look
/// reported (batches/geometry.json), or, from a build before that file, the
/// opaque state it saved (batches/rebuild.state), read once and replaced.
struct RebuildStart {
    RebuildGeometry geometry;
    std::string     legacy_state;
    /// Reads banked records back: every record fed with a sequence in
    /// [from, to], in order, each once, as record() got it (the one going in
    /// now included). A rebuilder that has it keeps no record in memory to
    /// feed again. Valid as long as the worker that built the rebuilder.
    using Record = std::function<void(uint64_t seq, uint32_t lba, const uint8_t* sector512, bool read)>;
    std::function<void(uint64_t from, uint64_t to, const Record& record)> replay;
};

/// Builds one bridge's rebuilder from what it starts from. Answers nullptr
/// when this build has no rebuild.
using RebuilderFactory = std::function<std::unique_ptr<IRebuilder>(const RebuildStart& start)>;

/// The hms-cpap card format a rebuilt card root of `machine` is read as
/// ("resmed", "bmc"), or "" for a machine it does not know.
std::string formatForMachine(const std::string& machine);

/// The component's rebuilder, or nullptr when this build has none. `log`
/// receives the component's one-line notes; may be empty.
std::unique_ptr<IRebuilder> makeRebuilder(const RebuildStart& start,
                                          std::function<void(const std::string&)> log);
/// True when this build carries the component.
bool rebuilderInBuild();
/// The component's own version string, or "" without it.
std::string rebuilderVersion();

}  // namespace hms_cpap::sleepbridge
