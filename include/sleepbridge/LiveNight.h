#pragma once
//
// The night as it is being streamed: what the bridge's rebuilt card says
// right now, before any burst cycle reads it.
//
// The rebuild writes a card file whenever it grows. A session's BRP, PLD or
// oximetry file growing is the machine writing therapy: the mask is on. The
// EVE and CSL grow by one annotation per machine event; each look that
// rewrites one is read and the annotations past the ones already seen are
// the new events. The STR is written by a ResMed at mask-off (SDD-053), and
// also at mask-on and every ~10 minutes of therapy, always with a MaskOff at
// the BRP's end. So no STR takes the mask off: while the BRP grows the mask is
// on. The off is said once the BRP has not grown for 90 s and the STR after
// its last write is in, at that STR's MaskOff (SDD-093). A mask that writes
// nothing for `mask_quiet` is taken off too, but only once the bridge has
// shown it is still delivering (issue #57).
//
// Silence from the bridge is not silence from the machine. A bridge on a weak
// link can hold minutes of the night and deliver them late (seen on a real
// night: four and a half minutes with nothing delivered, then the backlog,
// the therapy file continuing without a gap). So the quiet rule needs a batch delivered after
// the last therapy write that brought no therapy with it: the stream is
// alive and the machine has stopped. With no batch at all since the last
// therapy write, a stall cannot be told from an end, and the mask is held
// until `stall_limit`. Either way the moment said is the machine's own, the
// end of the session's last record.
//
// A mask said off on quiet whose same session file grows again was a stall
// after all: it is said on again, for the same session (a real mask-off and
// on starts a new session file).
//
// A BMC / React Health Luna (SDD-058 D1) appends every session, one packet a
// second, to the same <serial>.000 at the card root, and writes its .evt at
// the stop. The .000 growing is the mask on, and the same quiet rule takes it
// off; the session is the packets' own (its start named YYYYMMDD_HHMMSS like
// a ResMed stem, its end the last packet's second). A .evt written is read
// as the parser reads it and its new apneas are the live events. The apneas
// computed from the flow (SDD-058 D3) are live events too, but only with
// `computed_events` on, which it is not until SDD-058 D6's proof passes
// (kComputedEventsOpen).
//
// A Löwenstein prisma SMART max (SDD-086 P10, P13) writes its run as
// <10 digits>/<YYYYMMDD>/<run>/signal_NNN.wmedf and event_NNN.xml. The signal
// growing is the mask on, the session named for its date folder and run; the
// event file is read from where the last read stopped (the parser's
// parseEventTail) and each new event with a name is a live event, timed from
// the signal header's start. The RespEventIDs whose meaning is open (330,
// 1230, 1240, 1241) are stored by the burst and never said here. The
// machine's stop write, statistic.psstat, after therapy is the mask off:
// in a step that also grew the signal, only when it
// comes after the signal in the step's writes. The quiet rule stays the
// stall guard it is for every source.
//
// Nothing here stores or counts for the night's record: the burst cycle
// parses the files and owns the numbers. This is the live view, pushed as
// it happens, to the house's MQTT and the log.
//
#include "links/LinkWatch.h"
#include "services/ComputedEvents.h"   // kComputedEventsOpen (SDD-058 D6)

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::sleepbridge {

struct LiveEvent {
    std::string type;          // OA, CA, H, UA, RERA, CSR, FL, OTHER
    std::string description;   // the machine's own label
    std::chrono::system_clock::time_point at;
    double      duration_s{0};
    std::string file;          // card-relative EVE, CSL, .evt or .000 it came from
    bool        computed{false};   // SDD-058 D3: found in the flow, not scored by the machine
};

/// Where the live view goes. Each may be empty.
struct LiveSink {
    std::function<void(const LiveEvent&)>                                 event;
    std::function<void(const std::map<std::string, int>& by_type, int total)> counts;
    std::function<void(bool on)>                                          mask;
    /// The same change with its moment: the session (the therapy file's
    /// stem, e.g. 20261030_223000) and when it happened, the session's start
    /// for on and the end of its last record for off, the file's name read
    /// in the host's zone.
    std::function<void(bool on, const std::string& session,
                       std::chrono::system_clock::time_point occurred)>   mask_change;
};

/// The short type an annotation's label stands for ("" for a marker that is
/// no event, such as "Recording starts").
std::string liveEventType(const std::string& description);

class LiveNight {
public:
    using Clock = std::chrono::system_clock;

    LiveNight(std::string card_root, LiveSink sink,
              std::chrono::seconds mask_quiet  = std::chrono::seconds(300),
              std::chrono::seconds stall_limit = std::chrono::seconds(15 * 60),
              bool computed_events = kComputedEventsOpen);

    /// How long a batch must have been with us before it counts as the
    /// stream being alive: the rebuild that follows a batch runs within the
    /// service's most_s (60 s), so a batch older than this that wrote no
    /// therapy file brought none.
    static constexpr std::chrono::seconds kDeliverySettled{60};

    /// Files the rebuild wrote this step (card-relative paths). A catch-up
    /// step (the first after a start, the whole card written again) says
    /// nothing about now: its EVE and CSL are read so their annotations are
    /// known and not reported later as new, and the mask is left alone.
    void onWritten(const std::vector<std::string>& paths, Clock::time_point now = Clock::now(),
                   bool catch_up = false);

    /// Whether that much quiet since the last therapy write is the machine
    /// having stopped, or the bridge's link (links::LinkWatch::judge for this
    /// bridge). Unset: the time alone decides.
    using Judge = std::function<links::Quiet(Clock::time_point last_growth, Clock::time_point now,
                                             std::chrono::seconds need)>;
    void setLinkJudge(Judge j) { judge_ = std::move(j); }

    /// The bridge delivered a batch with records (stored, whatever it holds).
    void onDelivered(Clock::time_point now = Clock::now());

    /// Time passing with nothing written.
    void tick(Clock::time_point now = Clock::now());

    bool maskOn() const { return mask_on_; }
    int  total() const { return total_; }
    const std::map<std::string, int>& counts() const { return counts_; }

private:
    /// occurred: the moment to say, when known better than the therapy
    /// file's header (SDD-093 D4: the machine's own MaskOff).
    void setMask(bool on, std::optional<Clock::time_point> occurred = std::nullopt);
    /// SDD-093: an STR.edf this step wrote, read against the newest BRP: the
    /// MaskOff to say if that BRP has stopped growing. It takes no mask off.
    void readStr();
    void readEvents(const std::string& path, bool report);
    /// SDD-058 D1: the Luna card's new apneas, the machine's (when its .evt
    /// was written) and the computed ones (when on and the .000 grew).
    void readLunaEvents(bool machine, bool computed, bool report);
    /// SDD-086 P10: a prisma run's signal, read past the records already
    /// read (its start and record length, for the mask's moments and the
    /// events' times). False while its header is not readable.
    bool readPrismaSignal(const std::string& path);
    /// SDD-086 P10, P13: a prisma event file's new events, past the bytes
    /// already consumed; waits while its signal has no header.
    void readPrismaEvents(const std::string& path, bool report);
    void report(LiveEvent e);

    std::string                 root_;
    LiveSink                    sink_;
    std::chrono::seconds        mask_quiet_;
    std::chrono::seconds        stall_limit_;
    bool                        computed_events_{false};
    std::string                 luna_events_file_;   // the .evt, card-relative
    // Apneas already reported, per Luna session (its start, civil seconds).
    std::map<long long, size_t> luna_machine_seen_;
    std::map<long long, size_t> luna_computed_seen_;
    bool                        mask_on_{false};
    Clock::time_point           last_therapy_write_{};
    Clock::time_point           last_delivery_{};
    Clock::time_point           last_step_{};   // the last rebuild step that wrote files
    Judge                       judge_;
    std::string                 therapy_file_;   // the newest therapy write, card-relative
    // SDD-093: the last STR write, and its MaskOff when that is the end of the
    // BRP as it stands now (none again as soon as the BRP grows).
    Clock::time_point           last_str_write_{};
    std::optional<long long>    str_match_off_;
    std::map<std::string, size_t> seen_;      // annotations already reported, per file
    // SDD-086 P10: per prisma signal, the records read, its start (the
    // machine's clock read on the real one) and its record length; per event
    // file, the bytes consumed.
    std::map<std::string, long long>          prisma_records_;
    std::map<std::string, Clock::time_point>  prisma_start_;
    std::map<std::string, double>             prisma_record_s_;
    std::map<std::string, size_t>             prisma_consumed_;
    std::map<std::string, int>    counts_;
    int                           total_{0};
};

}  // namespace hms_cpap::sleepbridge
