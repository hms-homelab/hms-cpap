#pragma once

#include "clients/As11Stream.h"
#include "services/As11StoredNight.h"
#include "utils/MachineZone.h"

#include <cpapdash/parser/EDFWriter.h>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap {

/// How far a segment's fast samples have got: the time the next one laid stands
/// for, and the latest end the blocks' own stamps have reached.
struct SampleGrid {
    int64_t cursor_ms = 0;
    int64_t stamped_end_ms = 0;
};

/// SDD-107 D5: one valid reading of an O2 ring's recording. `label_ms` is its
/// instant on the machine's wall clock as a label (ms since the epoch with the
/// six wall-clock fields counted as UTC), as the ring parsers give it; `span_ms`
/// is how long the reading stands for.
struct RingReading {
    int64_t label_ms = 0;
    int     spo2 = 0;
    int     heart_rate = 0;
    int64_t span_ms = 1000;
};

/**
 * Whatever feeds an AirSense 11's night (SDD-057 step 4). Two producers drive
 * it: hms-cpap's own Bluetooth session (the machine's StreamData assembled
 * into blocks) and a bridge that sends the same CDS1 blocks over the network.
 * The writer behind it cannot tell them apart.
 */
class IAs11NightSink {
public:
    virtual ~IAs11NightSink() = default;
    /// One block of the stream; b.serial names the machine.
    virtual void onBlock(const as11::StreamBlock& b) = 0;
    /// One of the machine's own scored events.
    virtual void onEvent(const std::string& serial, const as11::RespEvent& e) = 0;
    /// The stream ended (therapy off, or the source let go): the night's
    /// files are completed, the events included.
    virtual void onStreamEnd(const std::string& serial) = 0;
};

/// The machine's wall clock for a UTC instant: what its card would name a
/// file by.
using WallClockFn = std::function<cpapdash::parser::WallClock(int64_t utc_ms)>;
WallClockFn fixedOffsetClock(int offset_min_east);
WallClockFn hostLocalClock();
/// SDD-074: the wall clock of an owner's clock setting.
WallClockFn zoneClock(const MachineZone& zone);
/// The machine's offset east of UTC, from a Summary day's start (the
/// machine's noon as an instant); nullopt unless it falls on a quarter hour.
std::optional<int> machineOffsetFromDayStart(int64_t day_start_utc_ms);
/// "YYYYMMDD" of the sleep day: before noon belongs to the day before.
std::string sleepDayFolder(const cpapdash::parser::WallClock& wc);

/**
 * Lays the stream out as a card would, under <data_dir>/as11/<serial>/:
 *
 *   DATALOG/<sleep day>/<stamp>_BRP.edf   flow, mask pressure at 25 Hz
 *                      /<stamp>_PLD.edf   the 2 s channels, when any came
 *                      /<stamp>_SAD.edf   SpO2 and pulse, when a ring rode
 *                      /<first stamp>_EVE.edf, _CSL.edf   the machine's events
 *
 * A segment is cut at a 60 s pause; each is named by its first block on the
 * machine's wall clock. Blocks are kept on disk as they arrive
 * (stream/<sleep day>/<segment start>.cds1s, fsync'd), so a restart loses
 * nothing and a resent block is kept once. The night is written live: the
 * open segment's files are rewritten every 10 s of stream (every block from
 * a Mule & Miner), each a valid EDF at every moment, and the night's EVE and
 * CSL, one pair under the night's first BRP, are rewritten with them and the
 * moment an event arrives. An event belongs to the BRP that covers it, or
 * that ended at most 2 minutes before it. The stream's end only completes
 * what is open.
 */
class As11NightWriter : public IAs11NightSink {
public:
    /// preserve_gaps splits where the stream missed a sample or more; false
    /// retains the default 60 s joining.
    As11NightWriter(std::string data_dir, WallClockFn default_clock, bool preserve_gaps = false);

    /// The Settings switch (airsense11_ble.strict_stream_gaps), applied live:
    /// from the next block on. Files already written are not changed.
    void setPreserveGaps(bool on);
    bool preserveGaps() const;

    /// The wall clock for one machine (its own offset once a Summary showed
    /// it); the default otherwise.
    void setClock(const std::string& serial, WallClockFn clock);

    void onBlock(const as11::StreamBlock& b) override;
    void onEvent(const std::string& serial, const as11::RespEvent& e) override;
    void onStreamEnd(const std::string& serial) override;

    /// Called after onStreamEnd completed a night's files, whichever source
    /// fed them (this host's Bluetooth or a bridge), with the machine's
    /// serial: the night is on disk and can be imported (SDD-057 D9).
    void setNightEndedHook(std::function<void(const std::string& serial)> hook);

    std::string rootFor(const std::string& serial) const;

    /// SDD-070 D3/D4: the minutes of one sleep day the machine was on the mask
    /// (mask_on, from its Summary) and no streamed segment covers, written into
    /// the night's folder from the pages kept under stored/<night>: for each
    /// contiguous run of samples, a <stamp>_BRP.edf (flow, mask pressure,
    /// 6.25 Hz) and a <stamp>_PLD.edf (inspiratory pressure, leak, 0.5 Hz),
    /// named by the run's first sample on the machine's wall clock. A file of
    /// that name already there (streamed, a card's, or written before) is
    /// never replaced. Returns how many files were written. The night's files
    /// changed, so the night-ended hook follows (the night is imported again).
    int writeStoredGaps(const std::string& serial, const std::string& night,
                        const std::vector<StoredSpan>& mask_on);

    /// The sleep day folder ("YYYYMMDD") a UTC instant falls in on this
    /// machine's wall clock, as a streamed segment's is named.
    std::string nightFor(const std::string& serial, int64_t utc_ms) const;

    /// SDD-107 D5: the O2 ring's valid readings of one sleep night ("YYYYMMDD"),
    /// as the database holds them. Set once by whoever owns the database; with
    /// none set, no night takes a ring recording. A reader that throws keeps
    /// the SA2 files as they are.
    using RingNightReader = std::function<std::vector<RingReading>(const std::string& night)>;
    void setRingReader(RingNightReader reader);
    /// The machines whose nights take the O2 ring's recording: the ones a Mule
    /// & Miner streams. Every other machine keeps its stream's values. Set by
    /// the burst cycle, so a restart is covered once it has run.
    void setRingMachines(std::set<std::string> serials);

    /// SDD-107 D5: a night a Mule & Miner streamed takes its O2 ring's own
    /// recording, read again through the reader. Every second of the night's
    /// streamed segments that a valid reading covers takes that reading's SpO2
    /// and pulse, and the SA2 is written again; the seconds no reading covers
    /// keep what the stream had. Live writes of the night keep the same
    /// readings, from the cache this fills, so a restart loses nothing: the
    /// next write of the night reads the recording back. Returns the segments
    /// written (0 when the machine streamed no part of that night, or the
    /// reader failed, and then nothing on disk changes). The night-ended hook
    /// follows.
    int rewriteRingNight(const std::string& serial, const std::string& night);

    static constexpr int64_t kSegmentGapMs = 60 * 1000;
    /// Issue #212: with strict stream gaps, the shortest hole filled from the
    /// stored pages: one slow (PLD) sample.
    static constexpr int64_t kStrictStoredGapMs = 2 * 1000;
    /// How far from its place a block may be and still be the same stream:
    /// three quarters of its sample interval. The machine stamps its seconds
    /// about 1000 ms apart, a few ms either way, so a few ms late is not a
    /// missed sample. writeSegment lays samples with this dead band, and the
    /// strict policy splits only past it: past the block before, or past the
    /// place writeSegment would lay it, where small delays have added up.
    static constexpr int64_t gapSlackMs(int interval_ms) {
        return (interval_ms > 0 ? interval_ms : as11::kIntervalMs) * 3 / 4;
    }
    static constexpr int64_t kEventTailMs = 2 * 60 * 1000;
    static constexpr int64_t kLiveEveryMs = 10 * 1000;
    /// A stored event within this of a live one of the same kind is the same
    /// event (SDD-070: the spool and the card agree to about 0.5 s).
    static constexpr int64_t kStoredEventMatchMs = 2 * 1000;

private:
    bool preserve_gaps_ = false;   // mtx_ held
    /// A block joins a segment while it starts less than this past its end.
    int64_t segmentGapMs(const as11::StreamBlock& b) const;   // mtx_ held
    struct Segment {
        std::string night;
        std::string file;           // the .cds1s
        int64_t start_ms = 0, end_ms = 0;
        SampleGrid grid;            // where writeSegment's samples have got to
        std::set<int64_t> starts;   // blocks held, by start
        int64_t written_end = 0;    // end the EDFs were last written for
    };
    /// The time a block's lateness in this segment is measured from.
    int64_t joinEndMs(const Segment& s, const as11::StreamBlock& b) const;   // mtx_ held
    struct Machine {
        std::vector<Segment> segments;
        bool loaded = false;
        std::set<std::string> nights_touched;
        std::set<std::string> event_keys;
    };

    Machine& machine(const std::string& serial);       // mtx_ held
    void load(const std::string& serial, Machine& m);  // mtx_ held
    WallClockFn clockFor(const std::string& serial) const;
    void writeSegment(const std::string& serial, const Segment& s);
    /// A UTC instant on the machine's wall clock as a label, in ms (mtx_ held).
    int64_t labelMsOf(const std::string& serial, int64_t utc_ms) const;
    /// Makes ring_readings_ the night's readings: from the cache when it holds
    /// that night, else (or when reload is set) from the reader. False when the
    /// reader failed; nothing is cached then, so the next call asks again (mtx_ held).
    bool loadRingNight(const std::string& night, bool reload);
    void writeEvents(const std::string& serial, const std::string& night);
    int fillStoredGaps(const std::string& serial, const std::string& night,
                       const std::vector<StoredSpan>& mask_on);   // mtx_ held
    std::vector<as11::StreamBlock> readSegment(const std::string& file) const;

    std::string data_dir_;
    WallClockFn default_clock_;
    std::map<std::string, WallClockFn> clocks_;
    std::map<std::string, Machine> machines_;
    /// SDD-107 D5: the reader, and the one night whose readings are cached
    /// (ring_night_ is "" when none is). Guarded by mtx_.
    RingNightReader ring_reader_;
    std::string ring_night_;
    std::vector<RingReading> ring_readings_;
    std::set<std::string> ring_machines_;
    mutable std::mutex mtx_;
    std::function<void(const std::string&)> night_ended_;
};

/// The machine's IdentificationProfiles result written as a card holds it,
/// {"FlowGenerator": <result>}, to <root>/Identification.json, only when none
/// is there. False when the result names no serial, or the file there names
/// another machine (left alone).
bool writeIdentification(const std::string& root, const std::string& result_json);

} // namespace hms_cpap
