#pragma once
//
// One bridge's rebuild: the banked batches replayed into its IRebuilder, and
// the files each look returns written into the bridge's card root, which
// hms-cpap then reads as a local card folder (LocalDataSource) like any other.
//
// Incremental. Each step feeds only what was banked since the last one, in
// sequence order, every record exactly once: a record at or below the last
// sequence fed is skipped, which is what makes a batch stored twice (a crash
// between its fsync and its ack, then the bridge's resend in a different cut)
// harmless. A card statement goes in at its place: before the record whose
// sequence it was banked ahead of.
//
// What a look returns is written atomically, so the burst loop never reads
// half a file; a piece cut from a damaged file replaces that file. Held files
// (seen in part) are listed in batches/held.json and never written. A path
// that would leave the card root, or land in batches/, is refused.
//
// The card's geometry (the layout that decides where every sector belongs,
// and how it was confirmed) is kept in batches/geometry.json, written
// durably when a look first reports one and whenever it changes. After a
// restart the rebuild is built from it, before any batch is fed, so it
// neither forgets the layout nor holds the session until the bank proves it
// again; then the whole bank is fed again from the start: the batches are
// the record, the files are derived, and the geometry file is a cache of
// what they said last. When a later boot sector says otherwise, the boot
// sector wins and the file is rewritten.
//
// A card learned on a computer (SDD-061, batches/learned.cbl1) goes in first,
// on every fresh rebuilder, before the bank: each of its sectors as a READ
// record at sequence 0, 1, 2, ..., which is bridge session 0, a session no
// bridge streams (it counts from 1). That is the shape of a mount read, so
// the rebuild trusts the learned boot sector's layout and keeps the learned
// FAT and folders in its card, then tests the layout on each real session's
// first writes. Every captured write outranks a learned sector (a higher
// sequence), and a boot sector the stream reads wins over the learn. Not fed:
// a FAT16 card (the rebuild reads FAT32), a learn whose layout differs from
// one this bridge read from its own card, a bank that holds session 0.
//
#include "sleepbridge/Addressing.h"
#include "sleepbridge/BatchStore.h"
#include "sleepbridge/Wire.h"
#include "sleepbridge/LearnedCard.h"
#include "sleepbridge/Rebuilder.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap::sleepbridge {

struct StepReport {
    bool     looked{false};
    /// This worker's first step: the whole bank fed again after a start, and
    /// every file of the card returned, whether or not it changed tonight.
    bool     catch_up{false};
    std::string machine;           // the look's machine: "resmed", "luna", ""
    int      batches_fed{0};
    int      records_fed{0};
    int      records_skipped{0};   // at or below what was already fed
    int      cards_fed{0};
    int      learned_fed{0};       // learned sectors fed ahead of the bank (catch_up only)
    int      written{0};
    std::vector<std::string> written_paths;   // card-relative, as written this step
    int      removed{0};           // files replaced by their cut pieces
    int      refused_paths{0};
    int      unreadable{0};        // a banked file that would not parse
    bool     holding{false};
    std::string holding_reason;
    uint64_t held_records{0};
    uint64_t held_files{0};
    /// Which files are held, each as "<path> (N sector(s) missing of S
    /// bytes)", in the rebuild's order.
    std::vector<std::string> held_list;
    uint64_t complete_files{0};
    uint64_t cut_files{0};         // session files written in pieces, bad records cut
    /// Files whose records with no data grew at this step ("<path>: N
    /// record(s)"), compared with what batches/cut.json held before it. Empty
    /// on a catch-up step: a gap found again after a restart is not new.
    std::vector<std::string> new_gaps;
    RebuildGeometry geometry;     // the look's: valid once a layout is trusted
    /// cpapdash-coyote SDD-019: the current mount's addressing ("unknown",
    /// "block", "byte"), and the records refused for it (a byte-addressed
    /// mount's address that is not a multiple of 512) since this worker began.
    std::string addressing{"unknown"};
    uint64_t    refused_records{0};
    /// A mount turned out byte-addressed after some of its records were fed as
    /// blocks: the decision is kept in batches/addressing.json and this worker
    /// stopped. The service builds a fresh one, which reads the bank again with
    /// that mount divided from its start (a restart's rebuild).
    bool        readdress{false};
};

/// A card-relative path the rebuild may write: '/' separated, no empty, '.'
/// or '..' segment, no drive or backslash, at most 255 bytes, not under
/// batches/.
bool safeCardPath(const std::string& path);

/// batches/geometry.json: the geometry as a small JSON object, one field per
/// member. parseGeometryJson answers nullopt for anything that is not one
/// (a damaged file is ignored and the bank establishes the layout again).
constexpr const char* kGeometryFile = "geometry.json";
/// batches/cut.json: the session files written in pieces, their bad records
/// cut: [{"path", "cut_records", "pieces": [...]}]. Written once one exists.
constexpr const char* kCutFile = "cut.json";
/// batches/addressing.json (cpapdash-coyote SDD-019): the mounts found
/// byte-addressed from their records, {"<mount>": "byte"}, a mount named by the
/// sequence its card statement was banked ahead of ("-1": records before any
/// statement). A statement that says so is read again each time; this keeps
/// only what the records proved, so a fresh rebuild divides from the start.
constexpr const char* kAddressingFile = "addressing.json";
std::string                    geometryJson(const RebuildGeometry& g);
std::optional<RebuildGeometry> parseGeometryJson(const std::string& text);

class RebuildWorker {
public:
    /// Builds its rebuilder from `factory` with the geometry kept last time
    /// (batches/geometry.json; or an older build's batches/rebuild.state,
    /// read once and replaced by the file after the next look).
    RebuildWorker(BatchStore& store, std::string sender, const RebuilderFactory& factory);

    /// Feed what is new and, when anything was (or `force`), look and write.
    StepReport step(bool force = false);

    const std::string& sender() const { return sender_; }
    std::optional<int64_t> fedThrough() const { return fed_through_; }
    bool ready() const { return rebuilder_ != nullptr; }
    /// What batches/geometry.json holds (valid() false while nothing does).
    const RebuildGeometry& geometry() const { return geometry_; }
    /// How this rebuilder used the learned card the bridge holds.
    const LearnedUse& learned() const { return learned_; }

private:
    /// False when the feed stopped for a readdress (r.readdress set).
    bool feedBatchFile(const std::string& path, const std::string& name, StepReport& r);
    /// RebuildStart::replay: the records fed from `from` to `to`, read again
    /// from batches/ and addressed as they were the first time.
    void replay(uint64_t from, uint64_t to, const RebuildStart::Record& record) const;
    /// cpapdash-coyote SDD-019: a card statement banked ahead of `at` begins a
    /// mount; its addressing is what the statement says, else what this bank
    /// proved before (batches/addressing.json), else unknown.
    void startMount(int64_t at, const CardStatement* card);
    void loadAddressing();
    void saveAddressing();
    addressing::Mode         mode_{addressing::Mode::Unknown};
    int64_t                  mount_at_{-1};      // the current mount's key
    uint64_t                 volume_end_{0};     // from this mount's sector at address 0
    uint64_t                 mount_records_{0};  // records of this mount fed
    uint64_t                 refused_{0};
    std::map<int64_t, addressing::Mode> proved_; // batches/addressing.json
    /// Reads the learned card the bridge holds and keeps it for its place in
    /// the stream (SDD-061): nothing is fed here.
    void loadLearned();
    /// Hands the first kept card read to the rebuild at `seq`, the first
    /// record past its place.
    void applyLearned(int64_t seq, StepReport& r);

    BatchStore&                 store_;
    std::string                 sender_;
    std::unique_ptr<IRebuilder> rebuilder_;
    std::set<std::string>       fed_files_;
    /// What each banked file put into the stream, in feed order: the sequences
    /// fed from it. One small row per file; the records stay on disk.
    struct Fed {
        int64_t            first{0}, last{0};
        const std::string* name{nullptr};   // in fed_files_
    };
    std::vector<Fed>            fed_;
    /// The addressing of each mount, by the first sequence fed in it.
    std::map<int64_t, addressing::Mode> modes_;
    bool                        first_step_{true};
    std::optional<int64_t>      fed_through_;
    RebuildGeometry             geometry_;
    std::string                 held_json_;
    std::string                 cards_json_;
    /// batches/cut.json as last written, and the pieces it names that are not
    /// the file they were cut from: the files this worker wrote under a name
    /// the card never had, and removes once the rebuild no longer names them.
    /// Read back from cut.json at the first step, so a restart remembers.
    std::string                 cut_json_;
    std::set<std::string>       cut_pieces_;
    bool                        cut_loaded_{false};
    /// Each cut file's count of records with no data, as of the last step.
    std::map<std::string, uint64_t> cut_counts_;
    LearnedUse                  learned_;   // the newest read's use, as the status shows it
    /// Every kept card read still waiting for its place (platform SDD-074
    /// D4: one per card), in the order of those places: the highest sequence
    /// banked when each arrived. Each leaves once handed over.
    struct PendingRead {
        RebuildCardRead read;
        int64_t         after{0};
        int             file_sectors{0};
        bool            newest{false};
        std::string     key;
    };
    std::vector<PendingRead> pending_reads_;
    bool readDue(int64_t seq) const {
        return !pending_reads_.empty() && seq > pending_reads_.front().after;
    }
    /// One kept read, decoded and with its files laid after its sectors;
    /// nullopt (and, for the newest, the status set) when it cannot be fed.
    std::optional<PendingRead> loadRead(const KeptRead& kept);

    /// Cards forgotten on Settings (SDD-074 D6, batches/forgotten.json),
    /// each handed to the rebuild once the stream passes its place.
    struct PendingForget {
        int64_t     after{0};
        std::string key;
    };
    std::vector<PendingForget> pending_forgets_;
    void loadForgotten();
    void applyForgetsThrough(int64_t seq);

    /// SDD-096 D10: this machine's whole STR, handed to the rebuild once it
    /// is found (looked for before each look until then: the card names its
    /// machine only once its identification is rebuilt).
    void giveStrBase();
    bool        str_base_given_{false};
    std::string str_base_why_;     // the last reason none was taken, said once
    std::string base_merge_said_;  // RebuildLook::base_merge, said when it changes
};

}  // namespace hms_cpap::sleepbridge
