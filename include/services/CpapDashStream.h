#pragma once
//
// platform SDD-059: hms-cpap streams the card files it holds to CpapDash.
//
// ONE uploader (D3). It knows one thing: a file under a card root, and the
// machine serial it belongs to. The collectors tell it, through card_feed
// (services/CardFileFeed.h), once a piece of a card is on disk; it never makes
// them wait, and CpapDash being unreachable, the switch being off, or a 401
// changes nothing about what they collect.
//
// What it sends (D4): a file's new bytes as binary chunks (12-byte header,
// kind 3) under a req_id it picks, then a text `file_ready` naming the file in
// the mule's terms plus `chunks`, `size`, `md5` and `machine_serial`. Ingest
// answers each with `file_ack {req_id, ok, whole}` (D6), and only that moves
// the index (D5).
//
// What "new bytes" means (D4): a Bluetooth BRP or PLD is rewritten every 10 s
// with more records, and an EDF's header changes with its record count while
// the records before the end do not. So a growing signal file goes from the
// acked offset when the bytes after its header, up to that offset, are the
// ones acked; otherwise the whole file from 0, which ingest takes as a
// replacement. EVE, CSL, STR and everything else go whole whenever they
// change.
//
// The index (D5) is the cpapdash_sent table: nothing is held in memory that a
// restart could lose. On every connection the uploader walks every card root
// it holds and sends whatever is past acked_to, or the whole file when
// acked_md5 no longer matches (D8, D9). The switch going off, or on, clears it.
//
#include "database/IDatabase.h"
#include "services/CpapDashLink.h"
#include "services/SupportLogs.h"

#include <json/json.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace hms_cpap {

namespace cdstream {

/// The binary frame kind for a file's bytes (cpapdash-socket Protocol.h, Sector).
inline constexpr uint16_t kKindFileBytes = 3;

/// md5 of bytes [from, to) of [bytes], lowercase hex.
std::string md5Hex(const std::string& bytes, std::size_t from, std::size_t to);

/// Is [name] an EDF by its name (.edf, any case)?
bool isEdfName(const std::string& name);

/// A signal file the machine grows by appending records: _BRP, _PLD, _SAD and
/// _SA2 .edf. These go as ranges; everything else goes whole when it changes.
bool isGrowingName(const std::string& name);

/// The header length an EDF's own header states (bytes 184-191), or 0 when
/// [bytes] is not an EDF.
std::size_t edfHeaderBytes(const std::string& bytes);

/// The md5 the index keeps for the first [upto] bytes of [bytes]: the bytes
/// after the EDF header for an EDF, all of [0, upto) for any other file.
std::string ackedMd5(const std::string& name, const std::string& bytes, std::size_t upto);

/// What to send of a file whose current contents are [bytes], given what was
/// acked of it ([row], nullopt when nothing was).
struct Plan {
    bool        send   = false;   ///< anything to send at all
    uint64_t    offset = 0;       ///< from this byte to the end
    bool        whole  = false;   ///< offset 0 because the file is new or changed before its end
    std::string why;              ///< for the log
    bool        held   = false;   ///< what is on disk is exactly what was acked
};
Plan planSend(const std::string& name, const std::string& bytes,
              const std::optional<IDatabase::CpapDashSent>& row);

/// md5 of bytes [from, to) of the file at [path], read in pieces of at most
/// 64 KiB (never the whole file in memory). nullopt when the file cannot be
/// read up to [to].
std::optional<std::string> md5FileHex(const std::string& path, uint64_t from, uint64_t to);

/// The most bytes of a file the uploader has held in memory at once, since
/// the process started (or the last reset): a piece, never a whole file.
/// For the tests that prove it.
std::size_t largestFileRead();
void resetLargestFileRead();

/// The most a file read holds at once.
inline constexpr std::size_t kReadPieceBytes = 64 * 1024;

/// edfHeaderBytes of the file at [path], from its first 256 bytes only.
std::size_t edfHeaderBytesOfFile(const std::string& path);

/// planSend for the file at [path], whose size was [size] when it was looked
/// at: the same answer as planSend over its bytes, read in pieces.
Plan planSendFile(const std::string& name, const std::string& path, uint64_t size,
                  const std::optional<IDatabase::CpapDashSent>& row);

/// Which machine's card a root holds: the files it may send are that card's
/// files and nothing else (7.1.2: an archive root holding a 190 MB
/// Archive.zip and another machine's files sent both).
enum class CardKind {
    ResMed,    ///< STR.edf, Identification.*, journal.jnl, SETTINGS/, DATALOG/<YYYYMMDD>/
    Philips,   ///< P-SERIES/<machine>/..., nothing at the root
    Bmc,       ///< a Luna's <stem>.NNN, .evt, .idx, .log, .usr at the root, one stem
    /// ingest SDD-067 D6: a DreamStation 2 read over Bluetooth (Ds2Store's
    /// <data_dir>/ds2/<serial>): PROP.TXT, P0/<8 hex>.B01|.B02, D/<x>.B03,
    /// E/<x>.B04, the records as they came. Sent under DS2/<serial>/, never
    /// P-SERIES/ (a card the machine wrote).
    Ds2Ble,
};
struct CardLayout {
    CardKind    kind = CardKind::ResMed;
    std::string bmc_stem;   ///< Bmc: the card's file stem (its serial)
};

/// The card a root holds, by what is on it. [format] (the configured
/// "resmed" | "bmc" | "philips", or "") is asked first and wins when the root
/// holds that card; otherwise a ResMed card (DATALOG/, STR.edf,
/// Identification.*), then a DreamStation's P-SERIES/, then a Luna's files;
/// a root holding none of them (yet) is read as [format]'s card, ResMed when
/// [format] names none of the three.
CardLayout cardLayoutOf(const std::string& root, const std::string& format = "");

/// Is [rel] (card-relative, forward slashes) a file of the [layout] card? Never
/// hms-cpap's own folders beside the card (a bridge's batches/, an AirSense
/// 11's stream/ and AS11/), a hidden file, or a write still in progress
/// (.tmp, .part).
bool isCardPath(const std::string& rel, const CardLayout& layout);

/// Could [rel] be a file of any card at all (the union of the layouts)? The
/// collectors' notes are checked against this without touching the disk;
/// each file is checked against its root's own layout before it is read.
bool isCardPath(const std::string& rel);

/// The upload fields the mule would send for a card path (ingest's
/// coyoteHeadersFor forms): STR.edf -> "STR"; another root file -> "STR" with
/// rel_dir "\"; DATALOG/<date>/<name> -> <date>; anything deeper -> its
/// parent folder with the full rel_dir.
struct CardHeaders {
    std::string date_folder;
    std::string rel_dir;
    std::string filename;
};
std::optional<CardHeaders> cardHeadersFor(const std::string& rel);

/// The upload fields for a file of a root holding [layout]'s card: as above,
/// except a DreamStation 2 Bluetooth root's [rel] goes under
/// DS2/<machine>/ (ingest SDD-067 D6): P0/0000077E.B01 -> date_folder "P0",
/// rel_dir "DS2\<machine>\P0".
std::optional<CardHeaders> cardHeadersFor(const std::string& rel, const CardLayout& layout,
                                          const std::string& machine);

/// The configured format a DreamStation 2 Bluetooth root is listed with.
inline constexpr const char* kFormatDs2Ble = "ds2ble";

/// The 12-byte little-endian header of a binary frame: req_id u32, seq u32,
/// flags u16 (bit 0 = last), kind u16.
std::string binaryHeader(uint32_t req_id, uint32_t seq, bool last, uint16_t kind);

/// SDD-074 (decision 9): the machine's clock setting, in the hello's
/// state, so the cloud need not learn it: "+10:00" or a zone name. Optional:
/// left out when the machine is on this computer's clock (ingest ignores
/// fields it does not know). One constant, for the platform's stream SDD.
inline constexpr const char* kMachineClockField = "machine_clock";

/// {"t":"hello","mode":"hms","fw":<version>,"state":{"source":<source>[,"machine_clock":<setting>][,"health":{...}]}}
/// SDD-084: `health` (null: left out) is the health model's cloud projection.
/// `support_logs` is the owner's setting "Let CpapDash support read this
/// install's logs": state.support_logs, so support sees whether a log
/// request will be answered before asking.
std::string helloFrame(const std::string& version, const std::string& source,
                       const std::string& machine_clock = "",
                       const Json::Value& health = Json::Value(),
                       bool support_logs = false);

/// SDD-084: {"t":"state","state":{"source":<source>[,"machine_clock":<setting>],"health":{...}}}.
/// The whole state, as the hello's (the socket keeps the last state it was
/// given, whole), and only these three keys at its top level: ingest reads a
/// Mule & Miner's keys from a state (mode, as11, ezshare, uptime_s...).
std::string stateFrame(const std::string& source, const std::string& machine_clock,
                       const Json::Value& health, bool support_logs = false);

/// The one source behind this install, for the hello (ingest closes a night
/// by it): "ble" when a Bluetooth reader is switched on (AirSense 11 or
/// DreamStation 2, directly or through the bridge client); otherwise
/// "bridge" when the Sleep Bridge receiver is on and a bridge has a card
/// folder under <data_dir>/sleepbridge; otherwise "ezshare" (ez Share,
/// FlashAir, a local card folder). The config names no Sleep Bridge choice
/// (the receiver is on by default and a bridge install writes no source), so
/// a bridge is known by its folder: a local card folder that IS a bridge's
/// card folder (under <data_dir>/sleepbridge) is "bridge" from the first
/// hello, before the bridge has rebuilt anything into it. Saying "ezshare"
/// there closed that install's first nights by the card rule, which a bridge
/// never satisfies, so they closed partial (2026-11-18).
std::string sourceKind(bool bluetooth_on, bool bridge_receiver_on, const std::string& data_dir,
                       const std::string& local_dir = "");

/// The text frame that closes a file's chunks (D4). SDD-079 D2: `source`
/// (platform SDD-061 D1) is where the file's bytes came from; the uploader
/// always passes it, "" leaves the key out (the frame as before 7.0.0).
/// Keys in the contract fixtures' order (tests/fixtures/cpapdash-stream/).
std::string fileReadyFrame(uint32_t req_id, const CardHeaders& h, uint64_t offset,
                           uint64_t total_size, uint32_t chunks, uint64_t size,
                           const std::string& md5, const std::string& machine_serial,
                           const std::string& source = "");

/// platform SDD-061 D2: the source note for a file acked before 7.0.0: zero
/// chunks, size 0, the md5 of nothing, offset and total_size both [acked_to]
/// (never 0: an empty body at offset 0 discards the file at ingest).
std::string sourceNoteFrame(uint32_t req_id, const CardHeaders& h, uint64_t acked_to,
                            const std::string& machine_serial, const std::string& source);

/// platform SDD-061 D3: an oximetry file_ready: `kind` "oximetry", no
/// top-level filename (an ingest that does not know it refuses it), and the
/// `oxi` object. Unset optional keys (source, device_name) are left out.
struct OxiHeaders {
    std::string name;
    std::string format;
    std::string source;
    std::string device_name;
};
std::string oximetryReadyFrame(uint32_t req_id, const OxiHeaders& oxi, uint64_t offset,
                               uint64_t total_size, uint32_t chunks, uint64_t size,
                               const std::string& md5);

/// A live spool (live-*.jsonl) grows: it goes from the acked offset (SDD-079 D5).
bool isGrowingOximetryName(const std::string& name);

/// An ez Share burst's end, as ingest reads it (its mule card-round rule):
/// {"t":"round","done":true}. No count, no listing.
std::string roundFrame();

/// Now, as ISO-8601 UTC ("2026-11-16T03:04:05Z").
std::string isoNowUtc();

}  // namespace cdstream

class CpapDashStreamer {
public:
    /// From config.json's "cpapdash" block: the switch, and the SDD-057 token
    /// it shares with the equipment sync.
    struct Settings {
        bool        stream = false;
        std::string token;
        /// "Let CpapDash support read this install's logs". Off: a log
        /// request is refused and no line leaves (SupportLogs.h).
        bool        support_logs = false;
    };

    /// A card root and the machine whose card it is ("" = read it from the
    /// root's Identification file). SDD-079 D1: `source` is where its files
    /// came from (card_feed::kSource*), set where the root is known.
    struct Root {
        std::string path;
        std::string machine;
        std::string source{"card"};
        /// The configured format of the card this root holds ("resmed" |
        /// "bmc" | "philips"), "" = known by what is on it (cardLayoutOf).
        std::string format;
    };

    struct Timing {
        std::chrono::milliseconds connect_timeout{15000};
        std::chrono::milliseconds hello_timeout{15000};
        std::chrono::milliseconds ack_timeout{120000};
        std::chrono::milliseconds backoff_min{2000};
        std::chrono::milliseconds backoff_max{300000};
        /// Nothing at all from the server for this long: the socket is dead.
        /// The socket pings every 30 s and gives up after 90 s of silence.
        std::chrono::milliseconds silence{120000};
        std::size_t               chunk_bytes = 32 * 1024;
    };

    struct Status {
        bool        stream = false;
        /// off | no_token | connecting | connected | unreachable | refused (a
        /// 401) | revoked (the gateway's close on a revoked token) | closed |
        /// unavailable
        std::string state = "off";
        int         http_status = 0;
        std::string reason;          ///< the server's or the network's words
        std::string since;           ///< when this state began
        std::string last_ack_at;
        long long   files_acked = 0; ///< since this process started
        long long   bytes_acked = 0;
        std::size_t queued = 0;      ///< roots and files waiting to be looked at
        std::string install_id;
        /// SDD-079 D8: oximetry files acked since this process started, and
        /// "sending", or "held" while CpapDash did not take oximetry on this
        /// connection (D6).
        long long   oximetry_acked = 0;
        std::string oximetry_state = "sending";
        Json::Value toJson() const;
    };

    using LinkFactory   = std::function<std::unique_ptr<CpapDashLink>()>;
    using RootsProvider = std::function<std::vector<Root>()>;

    CpapDashStreamer(std::shared_ptr<IDatabase> db, LinkFactory factory, std::string install_id,
                     std::string version);
    ~CpapDashStreamer();

    CpapDashStreamer(const CpapDashStreamer&) = delete;
    CpapDashStreamer& operator=(const CpapDashStreamer&) = delete;

    void setTiming(const Timing& t);
    /// Every card root hms-cpap holds, asked on each connection (D8). Once set,
    /// it is also the whole list: a root a collector names that it does not
    /// list (an archive the configured source does not write, 7.1.2) is
    /// never read.
    void setRootsProvider(RootsProvider p);
    /// The install's source ("ezshare" | "bridge" | "ble"), asked on every
    /// hello so a change of source shows on the next connect.
    void setSourceProvider(std::function<std::string()> p);
    /// SDD-079 D7: asked at the start of every walk (each connection), before
    /// the roots are looked at, to put recordings stored before 7.0.0 in the
    /// oximetry outbox.
    void setOximetryBackfill(std::function<void()> f);

    /// The settings now. The first call only sets them; after that, the switch
    /// going off or on clears the index (D5), and any change reconnects.
    void apply(const Settings& s);

    /// SDD-105: hold the connection closed for a moment (Disconnect's cloud
    /// call) without touching the switch, so the index survives. While paused
    /// the worker drops its link and does not dial; files written meanwhile
    /// stay queued and go once it resumes.
    void setPaused(bool paused);

    void start();
    void stop();

    /// The collectors' notes (card_feed). Never block, never fail.
    void fileWritten(const std::string& root, const std::string& rel, const std::string& machine,
                     const std::string& source);
    void rootWritten(const std::string& root, const std::string& machine, const std::string& source);
    /// An ez Share burst over [root] ended, having reached the card. Queued
    /// behind what that burst wrote, so its frame goes only once those files
    /// are sent and acked, in order. Dropped unless the install's source is
    /// "ezshare": a bridge or Bluetooth install sends no round.
    void burstEnded(const std::string& root);

    Status status() const;

    /// SDD-073 D6: called, off the lock, each time the state changes.
    void setStateListener(std::function<void(const Status&)> l);

    /// SDD-084: the health object of the hello's state and of a state frame,
    /// asked as each one goes, never kept. Unset: neither carries health and
    /// no state frame goes.
    void setHealthProvider(std::function<Json::Value()> p);
    /// Where a log request reads from: the active support log's path ("" when
    /// none is kept) and the values to mask in every line sent (the tokens and
    /// passwords this install is configured with). Asked as each answer goes.
    void setSupportLogSource(std::function<std::string()> path,
                             std::function<std::vector<std::string>()> secrets);
    /// What a diagnostics request is answered from, under the same setting:
    /// the diagnostics file of a Sleep Bridge ("" asks for the only one), its
    /// log masked of `secrets`, never the batches themselves. Unset: every
    /// request is answered "no_bridge".
    using DiagSource = std::function<support_logs::DiagAnswer(
        const std::string& sender, const std::vector<std::string>& secrets)>;
    void setDiagnosticsSource(DiagSource source);
    /// SDD-084: the health changed. One state frame goes from the worker,
    /// carrying the health as it is when it goes: while one waits, another
    /// change adds nothing. While not connected nothing waits; the next
    /// hello carries the health. Never blocks (the model's listener).
    void healthChanged();

    /// The install id, made once and kept in <data_dir>/cpapdash_install_id.
    static std::string loadOrCreateInstallId(const std::string& data_dir);

    /// The card roots under [data_dir] (as11/<serial>/, sleepbridge/<sender>/)
    /// plus [card_roots] that exist (the configured source's: the ez Share
    /// archive or the local folder, never both, see cardRootsFor), each with
    /// its source (SDD-079 D1: as11/ is ble-as11, the rest card), then the
    /// oximetry outbox (cpapdash/oximetry/, source oximetry) last.
    /// [card_format] is the configured format, for [card_roots]; as11/ is
    /// ResMed; a bridge's folder is known by what is on it.
    static std::vector<Root> discoverRoots(const std::string& data_dir,
                                           const std::vector<std::string>& card_roots,
                                           const std::string& card_format = "");

    /// The configured source's card root (7.1.2): the archive when the
    /// transport writes the card there (ez Share, FlashAir), the local folder
    /// when the card is read in place. An archive a local source does not
    /// write is not a card root, whatever is in it.
    static std::vector<std::string> cardRootsFor(const std::string& transport,
                                                 const std::string& archive_dir,
                                                 const std::string& local_dir);

private:
    struct Work {
        std::string root;
        std::string rel;       // "" = look at the whole root
        std::string machine;
        bool        round = false;   // a burst's end: say so once what is ahead of it is acked
        std::string source;    // SDD-079 D1; "" = the root's, as registered
    };
    struct RootInfo {
        std::string machine;
        std::string source;
        std::string format;
    };
    struct Stamp {
        uint64_t  size  = 0;
        long long mtime = 0;
        bool operator==(const Stamp& o) const { return size == o.size && mtime == o.mtime; }
    };
    enum class End { Stop, SettingsChanged, Bye, Closed, Silence, AckTimeout, HelloFailed };
    struct SessionEnd {
        End         end = End::Closed;
        int         retry_in_s = 0;
        std::string reason;
        bool        connected = false;
    };
    enum class SendResult { Done, Lost };

    void run();
    SessionEnd session(CpapDashLink& link, uint64_t gen);
    /// A frame that is not the one being waited for. Returns an end when the
    /// session is over.
    std::optional<SessionEnd> handle(CpapDashLink& link, const CpapDashLink::Frame& f);
    SendResult sendFile(CpapDashLink& link, const Work& w, uint64_t gen, SessionEnd& end);
    SendResult sendOximetry(CpapDashLink& link, const Work& w, uint64_t gen, SessionEnd& end);
    /// SDD-079 D3: before any new bytes of a constructed root go, one source
    /// note for each of its files acked before 7.0.0. Refused when a note was
    /// not taken: the root's bytes then wait for the next event.
    enum class NotesResult { Done, Refused, Lost };
    NotesResult sendSourceNotes(CpapDashLink& link, const std::string& root, const std::string& source,
                                const std::string& machine, uint64_t gen, SessionEnd& end);
    /// Waits for the file_ack of [req_id]: its `ok`, or nullopt when the
    /// connection ended first ([end] says how).
    std::optional<bool> awaitAck(CpapDashLink& link, uint32_t req_id, uint64_t gen, SessionEnd& end);
    uint32_t nextReq();
    void scanRoot(const Work& w);
    std::string machineFor(const std::string& root, const std::string& given);
    std::string sourceFor(const std::string& root, const std::string& given);
    cdstream::CardLayout layoutFor(const std::string& root);
    /// Is [root] one the roots provider lists (asked again once when it is
    /// not, so a root made since the last walk is not refused)? Every root is
    /// when no provider is set.
    bool rootListed(const std::string& root);

    void enqueue(Work w, bool front);
    std::optional<Work> popWork();
    void markAllRootsDirty();
    void doPendingClear();
    bool stopping() const { return stop_.load(); }
    bool changed(uint64_t gen) const;
    void waitForChange(uint64_t gen, std::optional<std::chrono::milliseconds> at_most);
    void setState(const std::string& state, int http_status = 0, const std::string& reason = "");

    std::shared_ptr<IDatabase> db_;
    LinkFactory                factory_;
    std::string                install_id_;
    std::string                version_;
    Timing                     timing_;
    RootsProvider              roots_provider_;
    std::function<std::string()> source_provider_;
    std::function<void()>        oximetry_backfill_;
    std::function<Json::Value()> health_provider_;   // SDD-084
    std::atomic<bool>            health_pending_{false};   // a state frame waits
    // The support log, read by CpapDash support with the owner's leave. The
    // stream is the worker's alone; the switch is read from any thread.
    std::function<std::string()>              log_path_;
    std::function<std::vector<std::string>()> log_secrets_;
    std::atomic<bool>                         support_logs_on_{false};
    support_logs::Stream                      log_stream_;
    DiagSource                                diag_source_;   // guarded by mu_
    /// Send what the log stream has to say now; false when the link is lost.
    bool sendLogFrames(CpapDashLink& link, const std::vector<std::string>& frames);

    mutable std::mutex      mu_;
    std::condition_variable cv_;
    Settings                settings_;
    bool                    applied_ = false;
    uint64_t                gen_ = 0;
    uint64_t                refused_gen_ = UINT64_MAX;   // a 401 stops it until the settings change
    bool                    clear_pending_ = false;
    bool                    paused_ = false;   // SDD-105: no dialling, index kept
    std::deque<Work>        queue_;
    std::set<std::string>   queued_keys_;
    std::map<std::string, RootInfo> roots_;             // root -> machine and source, from the collectors
    Status                  status_;
    std::function<void(const Status&)> state_listener_;

    // Worker thread only.
    std::map<std::string, Stamp>       settled_;   // root\npath -> what was on disk when it matched the index
    std::map<std::string, std::string> machines_;  // root -> serial read from its card
    std::set<std::string>              told_no_serial_;
    std::set<std::string>              listed_roots_;   // the provider's roots, as last asked
    std::set<std::string>              told_unlisted_;
    uint32_t                           next_req_ = 1;
    std::set<std::string>              noted_roots_;    // SDD-079 D3: every note of the root taken
    bool                               oxi_held_ = false;   // D6: this connection took no oximetry

    std::atomic<bool> stop_{false};
    std::thread       worker_;
};

}  // namespace hms_cpap
