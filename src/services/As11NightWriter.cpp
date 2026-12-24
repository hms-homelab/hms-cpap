#include "services/As11NightWriter.h"
#include "health/Health.h"
#include "services/As11CardEdf.h"
#include "services/CardFileFeed.h"
#include "utils/MachineClocks.h"

#include <cpapdash/parser/EDFFile.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using cpapdash::parser::WallClock;

namespace hms_cpap {

namespace {

std::string eventKey(const std::string& time, const std::string& event) {
    // AS11 timestamps are UTC. Keep the original key for legacy values that
    // cannot be interpreted by the AS11 clock parser.
    const auto millis = !time.empty() && time.back() == 'Z' ? as11::isoToMs(time) : 0;
    return (millis ? std::to_string(millis) : time) + "|" + event;
}

// ── civil time, no libc zone involved ──

int64_t floorDiv(int64_t a, int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

int64_t daysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

WallClock civilFromSeconds(int64_t secs) {
    const int64_t days = floorDiv(secs, 86400);
    const int64_t sod = secs - days * 86400;
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    WallClock wc;
    wc.day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    wc.month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    wc.year = static_cast<int>(yoe + era * 400 + (wc.month <= 2));
    wc.hour = static_cast<int>(sod / 3600);
    wc.minute = static_cast<int>((sod % 3600) / 60);
    wc.second = static_cast<int>(sod % 60);
    return wc;
}

bool writeFileAtomic(const fs::path& path, const std::vector<uint8_t>& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            health::model().storageWrite(false);   // SDD-084: the data folder not writable
            return false;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        health::model().storageWrite(false);
        return false;
    }
    health::model().storageWrite(true);
    return true;
}

// A card file of the night, written whole and moved into place, then noted for
// the CpapDash uploader (platform SDD-059 D3) once it is on disk. Nothing to
// write (an EDF of no sample) writes no file: a card has no empty EDF, and an
// empty one is not noted. A segment under a second has a BRP of one part
// record, its samples then the no-data marker (issue #212).
bool writeCardFile(const fs::path& root, const fs::path& path, const std::vector<uint8_t>& bytes,
                   const std::string& serial) {
    if (bytes.empty()) return false;
    if (!writeFileAtomic(path, bytes)) return false;
    std::error_code ec;
    const auto rel = fs::relative(path, root, ec).generic_string();
    if (!ec) card_feed::fileWritten(root.string(), rel, serial, card_feed::kSourceBleAs11);   // SDD-079 D1
    return true;
}

// Appends one length-prefixed record and makes it durable before returning:
// a source may free its copy of the block once this returns.
bool appendRecord(const fs::path& path, const std::vector<uint8_t>& rec) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    FILE* f = std::fopen(path.string().c_str(), "ab");
    if (!f) return false;
    const uint32_t n = static_cast<uint32_t>(rec.size());
    const uint8_t len[4] = {static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8),
                            static_cast<uint8_t>(n >> 16), static_cast<uint8_t>(n >> 24)};
    bool ok = std::fwrite(len, 1, 4, f) == 4 && std::fwrite(rec.data(), 1, rec.size(), f) == rec.size() &&
              std::fflush(f) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && ::fsync(fileno(f)) == 0;
#endif
    return std::fclose(f) == 0 && ok;
}

int intOf(const nlohmann::json& j) {
    if (j.is_number_integer()) return j.get<int>();
    if (j.is_string()) {
        const auto& s = j.get_ref<const std::string&>();
        if (!s.empty() && std::all_of(s.begin(), s.end(), ::isdigit)) return std::stoi(s);
    }
    return 0;
}

// The machine's model and variant ids, from the Identification beside the
// night (0 when there is none): they go in the EVE/CSL recording field.
void modelOf(const fs::path& root, int* mid, int* vid) {
    *mid = 0; *vid = 0;
    std::ifstream in(root / "Identification.json");
    if (!in) return;
    std::stringstream ss; ss << in.rdbuf();
    const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded()) return;
    const auto sw = j.value("/FlowGenerator/IdentificationProfiles/Software"_json_pointer, nlohmann::json());
    if (!sw.is_object()) return;
    if (sw.contains("PlatformIdentifier")) *mid = intOf(sw["PlatformIdentifier"]);
    if (sw.contains("VariantIdentifier")) *vid = intOf(sw["VariantIdentifier"]);
}

// The machine's event name as the card's EVE writes it; "" for a CSR mark.
std::string eveText(const std::string& e) {
    if (e == "ObstructiveApneaEnd") return "Obstructive Apnea";
    if (e == "CentralApneaEnd") return "Central Apnea";
    if (e == "ApneaEnd") return "Apnea";
    if (e == "HypopneaEnd") return "Hypopnea";
    if (e == "ReraEnd") return "Arousal";
    return e;
}
bool isCsr(const std::string& e) { return e.rfind("Csr", 0) == 0 || e.rfind("CSR", 0) == 0; }

// SDD-070: what a night got from its stored pages, kept beside them
// (stored/<night>/filled.json) so its EVE is right after a restart too:
//   {"head": first stored BRP's first sample, ms (0: none),
//    "gaps": [[start ms, end ms], ...] the mask-on minutes the stream missed}
// A stored or live event in a gap has its home there; the EVE goes under the
// night's first BRP, streamed or stored.
struct Filled {
    int64_t head_ms = 0;
    std::vector<StoredSpan> gaps;
};

fs::path filledPath(const std::string& root, const std::string& night) {
    return fs::path(storedNightDir(root, night)) / "filled.json";
}

Filled readFilled(const std::string& root, const std::string& night) {
    Filled out;
    std::ifstream in(filledPath(root, night));
    if (!in) return out;
    std::stringstream ss; ss << in.rdbuf();
    const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!j.is_object()) return out;
    if (j.contains("head") && j["head"].is_number_integer()) out.head_ms = j["head"].get<int64_t>();
    if (j.contains("gaps") && j["gaps"].is_array())
        for (const auto& r : j["gaps"])
            if (r.is_array() && r.size() == 2 && r[0].is_number_integer() && r[1].is_number_integer())
                out.gaps.push_back({r[0].get<int64_t>(), r[1].get<int64_t>()});
    return out;
}

bool keepFilled(const std::string& root, const std::string& night, const Filled& f) {
    nlohmann::json j;
    j["head"] = f.head_ms;
    j["gaps"] = nlohmann::json::array();
    for (const auto& g : f.gaps) j["gaps"].push_back({g.start_ms, g.end_ms});
    const std::string text = j.dump();
    return writeFileAtomic(filledPath(root, night), std::vector<uint8_t>(text.begin(), text.end()));
}

// Where a block's fast samples go on a segment's grid: zeros to insert before
// them, or samples of theirs already covered. The grid is left past the block.
// A block within the slack of its place is laid there, not moved. Nothing to
// lay: nothing moves.
//
// Samples are skipped only for a block that repeats time already covered: one
// that starts more than the slack before both its place on the grid and the end
// the blocks before it were stamped with. The machine's stamps can run a few ms
// short of their samples, block after block; the grid then gets ahead of the
// stamps, and every sample is still laid.
struct Laid { size_t zeros = 0, skip = 0; };
Laid laySamples(SampleGrid& grid, const as11::StreamBlock& b) {
    Laid out;
    const auto* fl = b.channel(as11::kFlow);
    const auto* pr = b.channel(as11::kMaskPressure);
    if (!fl && !pr) return out;
    const int iv = b.interval_ms > 0 ? b.interval_ms : as11::kIntervalMs;
    const int64_t delta = b.start_ms - grid.cursor_ms;
    const int64_t overlap = std::min(grid.cursor_ms, grid.stamped_end_ms) - b.start_ms;
    const int64_t slack = As11NightWriter::gapSlackMs(iv);
    if (delta > slack) {
        out.zeros = static_cast<size_t>((delta + iv / 2) / iv);
        grid.cursor_ms += static_cast<int64_t>(out.zeros) * iv;
    } else if (overlap > slack) {
        out.skip = static_cast<size_t>((overlap + iv / 2) / iv);
    }
    const size_t n = std::max(fl ? fl->values.size() : 0, pr ? pr->values.size() : 0);
    if (n > out.skip) grid.cursor_ms += static_cast<int64_t>(n - out.skip) * iv;
    grid.stamped_end_ms = std::max(grid.stamped_end_ms, b.start_ms + static_cast<int64_t>(n) * iv);
    return out;
}

} // namespace

// ── clocks ──

WallClockFn fixedOffsetClock(int offset_min_east) {
    return [offset_min_east](int64_t utc_ms) {
        return civilFromSeconds(floorDiv(utc_ms, 1000) + static_cast<int64_t>(offset_min_east) * 60);
    };
}

WallClockFn hostLocalClock() {
    return [](int64_t utc_ms) {
        const std::time_t t = static_cast<std::time_t>(floorDiv(utc_ms, 1000));
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        WallClock wc;
        wc.year = tm.tm_year + 1900; wc.month = tm.tm_mon + 1; wc.day = tm.tm_mday;
        wc.hour = tm.tm_hour; wc.minute = tm.tm_min; wc.second = tm.tm_sec;
        return wc;
    };
}

WallClockFn zoneClock(const MachineZone& zone) {
    return [zone](int64_t utc_ms) {
        const int64_t s = floorDiv(utc_ms, 1000);
        return civilFromSeconds(zone.toWall(s));
    };
}

std::optional<int> machineOffsetFromDayStart(int64_t day_start_utc_ms) {
    const int64_t mod = floorDiv(day_start_utc_ms, 60000) % 1440;
    int off = 720 - static_cast<int>(mod < 0 ? mod + 1440 : mod);
    if (off > 840) off -= 1440;
    if (off <= -720) off += 1440;
    if (off % 15 != 0) return std::nullopt;
    return off;
}

std::string sleepDayFolder(const WallClock& wc) {
    int64_t days = daysFromCivil(wc.year, wc.month, wc.day);
    if (wc.hour < 12) days -= 1;
    const WallClock d = civilFromSeconds(days * 86400);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d", d.year, d.month, d.day);
    return buf;
}

// ── the writer ──

As11NightWriter::As11NightWriter(std::string data_dir, WallClockFn default_clock, bool preserve_gaps)
    : preserve_gaps_(preserve_gaps), data_dir_(std::move(data_dir)), default_clock_(std::move(default_clock)) {}

void As11NightWriter::setPreserveGaps(bool on) {
    std::lock_guard<std::mutex> lk(mtx_);
    preserve_gaps_ = on;
}

int64_t As11NightWriter::segmentGapMs(const as11::StreamBlock& b) const {
    // Strict: exactly the slack late still joins, as writeSegment, which
    // calls it a gap only past that.
    return preserve_gaps_ ? gapSlackMs(b.interval_ms) + 1 : kSegmentGapMs;
}

bool As11NightWriter::preserveGaps() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return preserve_gaps_;
}

int64_t As11NightWriter::joinEndMs(const Segment& s, const as11::StreamBlock& b) const {
    // Strict: late is measured from the block before and from the grid
    // writeSegment lays on, whichever the block is farther past, so a gap
    // writeSegment would fill with zeros starts a new segment instead (bar one
    // in a second a segment already started in, joined below). A block with no
    // fast samples is not laid on the grid.
    const bool laid = b.channel(as11::kFlow) || b.channel(as11::kMaskPressure);
    return preserve_gaps_ && laid ? std::min(s.end_ms, s.grid.cursor_ms) : s.end_ms;
}

void As11NightWriter::setClock(const std::string& serial, WallClockFn clock) {
    std::lock_guard<std::mutex> lk(mtx_);
    clocks_[serial] = std::move(clock);
}

WallClockFn As11NightWriter::clockFor(const std::string& serial) const {
    // SDD-074 D6/D7: the owner's clock setting for the machine names its night
    // from the first byte, over the Summary's offset and a Mule's POSIX TZ.
    // With none, the chain as before: the clock set for the serial, else the
    // default. SDD-101 D2: clockOf, the one the card's stored offset is read
    // on too (the setting, else what the machine reports), so a Bluetooth
    // night and the card's copy of it land at the same instant.
    const MachineZone zone = machine_clocks::clockOf(machine_clocks::primaryDevice());
    if (!zone.isHost()) return zoneClock(zone);
    auto it = clocks_.find(serial);
    return it != clocks_.end() ? it->second : default_clock_;
}

std::string As11NightWriter::rootFor(const std::string& serial) const {
    return (fs::path(data_dir_) / "as11" / (serial.empty() ? "unknown" : serial)).string();
}

std::vector<as11::StreamBlock> As11NightWriter::readSegment(const std::string& file) const {
    std::vector<as11::StreamBlock> out;
    std::ifstream in(file, std::ios::binary);
    if (!in) return out;
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::set<int64_t> seen;
    for (size_t at = 0; at + 4 <= buf.size();) {
        const uint32_t n = buf[at] | (buf[at + 1] << 8) | (buf[at + 2] << 16) |
                           (static_cast<uint32_t>(buf[at + 3]) << 24);
        at += 4;
        if (at + n > buf.size()) break;   // a torn last record: dropped
        if (auto b = as11::decodeCds1(buf.data() + at, n); b && seen.insert(b->start_ms).second)
            out.push_back(std::move(*b));
        at += n;
    }
    std::sort(out.begin(), out.end(),
              [](const auto& a, const auto& b) { return a.start_ms < b.start_ms; });
    return out;
}

void As11NightWriter::load(const std::string& serial, Machine& m) {
    m.loaded = true;
    const fs::path root = rootFor(serial);
    std::error_code ec;
    if (fs::exists(root / "stream", ec)) {
        for (const auto& night : fs::directory_iterator(root / "stream", ec)) {
            if (!night.is_directory()) continue;
            for (const auto& f : fs::directory_iterator(night.path(), ec)) {
                if (f.path().extension() != ".cds1s") continue;
                Segment s;
                s.night = night.path().filename().string();
                s.file = f.path().string();
                for (const auto& b : readSegment(s.file)) {
                    if (s.starts.empty()) { s.start_ms = b.start_ms; s.grid = {b.start_ms, b.start_ms}; }
                    laySamples(s.grid, b);
                    s.starts.insert(b.start_ms);
                    s.end_ms = std::max(s.end_ms, b.endMs());
                }
                if (!s.starts.empty()) { s.written_end = s.end_ms; m.segments.push_back(std::move(s)); }
            }
        }
    }
    std::sort(m.segments.begin(), m.segments.end(),
              [](const Segment& a, const Segment& b) { return a.start_ms < b.start_ms; });
    std::ifstream ev(root / "stream" / "events.jsonl");
    for (std::string line; std::getline(ev, line);) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object()) m.event_keys.insert(eventKey(j.value("reportTime", ""), j.value("event", "")));
    }
}

As11NightWriter::Machine& As11NightWriter::machine(const std::string& serial) {
    auto& m = machines_[serial];
    if (!m.loaded) load(serial, m);
    return m;
}

void As11NightWriter::onBlock(const as11::StreamBlock& b) {
    if (b.start_ms <= 0) return;
    std::lock_guard<std::mutex> lk(mtx_);
    Machine& m = machine(b.serial);

    const int64_t gap_ms = segmentGapMs(b);
    Segment* seg = nullptr;
    for (auto& s : m.segments) {
        if (s.starts.count(b.start_ms)) return;   // a resend, including an older segment
        if (b.start_ms >= s.start_ms - gap_ms && b.start_ms < joinEndMs(s, b) + gap_ms) seg = &s;
    }
    // Split, a segment shorter than a second and the one after it can start
    // in the same second, and a segment's files are named by its start
    // second: the later would replace the earlier's BRP and PLD. A block
    // that would start a segment in a second one already started in joins
    // that one (what is missing between them, under a second, is filled as
    // the default policy fills it).
    if (!seg && preserve_gaps_)
        for (auto& s : m.segments)
            if (!s.starts.empty() && s.start_ms / 1000 == b.start_ms / 1000) seg = &s;
    if (!seg) {
        Segment s;
        s.night = sleepDayFolder(clockFor(b.serial)(b.start_ms));
        s.file = (fs::path(rootFor(b.serial)) / "stream" / s.night /
                  (std::to_string(b.start_ms) + ".cds1s")).string();
        s.start_ms = b.start_ms;
        s.grid = {b.start_ms, b.start_ms};
        s.written_end = b.start_ms;   // the first live write after 10 s of it
        m.segments.push_back(std::move(s));
        std::sort(m.segments.begin(), m.segments.end(),
                  [](const Segment& x, const Segment& y) { return x.start_ms < y.start_ms; });
        for (auto& s2 : m.segments) if (s2.start_ms == b.start_ms && s2.starts.empty()) seg = &s2;
    }
    if (!appendRecord(seg->file, as11::encodeCds1(b))) {
        std::cerr << "AirSense11 night: could not store a block for " << b.serial << std::endl;
        return;
    }
    seg->starts.insert(b.start_ms);
    laySamples(seg->grid, b);
    seg->start_ms = std::min(seg->start_ms, b.start_ms);
    seg->end_ms = std::max(seg->end_ms, b.endMs());
    m.nights_touched.insert(seg->night);

    // A segment this block can no longer join is closed: its files are final.
    for (auto& s : m.segments) {
        if (&s == seg || s.written_end == s.end_ms) continue;
        if (b.start_ms >= joinEndMs(s, b) + gap_ms) { writeSegment(b.serial, s); s.written_end = s.end_ms; }
    }
    // The open segment: live, every 10 s of stream (every block from a Mule &
    // Miner, whose blocks are 10 s). The files are rewritten whole and moved
    // into place, so each is a valid EDF at every moment, as a card's are
    // while the machine records. The night's EVE and CSL come along, so the
    // session is complete on disk from its first block.
    if (seg->end_ms - seg->written_end >= kLiveEveryMs) {
        writeSegment(b.serial, *seg);
        seg->written_end = seg->end_ms;
        writeEvents(b.serial, seg->night);
    }
}

void As11NightWriter::onEvent(const std::string& serial, const as11::RespEvent& e) {
    if (e.event.empty() || e.reportTime.empty()) return;
    std::lock_guard<std::mutex> lk(mtx_);
    Machine& m = machine(serial);
    if (!m.event_keys.insert(eventKey(e.reportTime, e.event)).second) return;
    nlohmann::ordered_json j;
    j["historical"] = e.historical;
    j["event"] = e.event;
    j["reportTime"] = e.reportTime;
    j["durationSeconds"] = e.durationSeconds;
    j["backdateSeconds"] = e.backdateSeconds;
    const fs::path path = fs::path(rootFor(serial)) / "stream" / "events.jsonl";
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    {
        std::ofstream out(path, std::ios::app);
        out << j.dump() << "\n";
    }
    // Live: the event goes into its night's EVE (or CSL) now, not at the
    // stream's end. Its night is the segment that covers it, or ended at most
    // two minutes before; failing that, the night being written.
    int64_t t = as11::isoToMs(e.reportTime);
    if (isCsr(e.event)) t -= std::max(0, e.backdateSeconds) * 1000LL;
    std::string night;
    for (const auto& s : m.segments)
        if (!s.starts.empty() && s.start_ms <= t && t <= s.end_ms + kEventTailMs) night = s.night;
    if (night.empty() && !m.nights_touched.empty()) night = *m.nights_touched.rbegin();
    if (!night.empty()) writeEvents(serial, night);
}

void As11NightWriter::setNightEndedHook(std::function<void(const std::string&)> hook) {
    std::lock_guard<std::mutex> lk(mtx_);
    night_ended_ = std::move(hook);
}

void As11NightWriter::onStreamEnd(const std::string& serial) {
    std::function<void(const std::string&)> hook;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        Machine& m = machine(serial);
        for (auto& s : m.segments) {
            if (s.written_end == s.end_ms || !m.nights_touched.count(s.night)) continue;
            writeSegment(serial, s);
            s.written_end = s.end_ms;
        }
        for (const auto& night : m.nights_touched) writeEvents(serial, night);
        m.nights_touched.clear();
        hook = night_ended_;
    }
    // Outside the lock: the hook's owner may come back to this writer.
    if (hook) hook(serial);
}

std::string As11NightWriter::nightFor(const std::string& serial, int64_t utc_ms) const {
    std::lock_guard<std::mutex> lk(mtx_);
    return sleepDayFolder(clockFor(serial)(utc_ms));
}

int64_t As11NightWriter::labelMsOf(const std::string& serial, int64_t utc_ms) const {
    const cpapdash::parser::WallClock wc = clockFor(serial)(utc_ms);
    std::tm tm{};
    tm.tm_year = wc.year - 1900;
    tm.tm_mon = wc.month - 1;
    tm.tm_mday = wc.day;
    tm.tm_hour = wc.hour;
    tm.tm_min = wc.minute;
    tm.tm_sec = wc.second;
    const int64_t frac = ((utc_ms % 1000) + 1000) % 1000;
    return static_cast<int64_t>(wall::labelOf(tm)) * 1000 + frac;
}

void As11NightWriter::setRingReader(RingNightReader reader) {
    std::lock_guard<std::mutex> lk(mtx_);
    ring_reader_ = std::move(reader);
    ring_night_.clear();
    ring_readings_.clear();
}

void As11NightWriter::setRingMachines(std::set<std::string> serials) {
    std::lock_guard<std::mutex> lk(mtx_);
    ring_machines_ = std::move(serials);
}

bool As11NightWriter::loadRingNight(const std::string& night, bool reload) {
    if (!reload && night == ring_night_) return true;
    ring_night_.clear();
    ring_readings_.clear();
    if (!ring_reader_) {
        ring_night_ = night;   // no database: this night has no recording, and that is cached too
        return true;
    }
    try {
        ring_readings_ = ring_reader_(night);
        ring_night_ = night;
        return true;
    } catch (const std::exception& e) {
        std::cerr << "As11: the O2 ring's recording of " << night << " could not be read: "
                  << e.what() << std::endl;
        return false;
    }
}

int As11NightWriter::rewriteRingNight(const std::string& serial, const std::string& night) {
    int written = 0;
    std::function<void(const std::string&)> hook;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        Machine& m = machine(serial);
        bool streamed = false;
        for (const auto& s : m.segments) streamed = streamed || (s.night == night && !s.starts.empty());
        if (!streamed) return 0;   // no stream of this night: nothing to replace
        // A failed read leaves the SA2 files as they are, rather than writing
        // them again without the recording.
        if (!loadRingNight(night, /*reload=*/true)) return 0;
        ring_machines_.insert(serial);
        for (auto& s : m.segments) {
            if (s.night != night || s.starts.empty()) continue;
            writeSegment(serial, s);
            s.written_end = s.end_ms;
            written++;
        }
        hook = night_ended_;
    }
    // Outside the lock, as after writeStoredGaps: the night is imported again.
    if (hook) hook(serial);
    return written;
}

int As11NightWriter::writeStoredGaps(const std::string& serial, const std::string& night,
                                     const std::vector<StoredSpan>& mask_on) {
    int written = 0;
    std::function<void(const std::string&)> hook;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        written = fillStoredGaps(serial, night, mask_on);
        hook = night_ended_;
    }
    // Outside the lock, as after onStreamEnd: the night is imported again.
    if (hook) hook(serial);
    return written;
}

int As11NightWriter::fillStoredGaps(const std::string& serial, const std::string& night,
                                    const std::vector<StoredSpan>& mask_on) {
    using namespace cpapdash::parser;
    std::vector<StoredSpan> streamed;
    for (const auto& s : machine(serial).segments)
        if (s.night == night && !s.starts.empty()) streamed.push_back({s.start_ms, s.end_ms});
    // Issue #212: by default a hole under a minute is joined into its segment
    // and is a pause, not lost data. With strict stream gaps it is not joined:
    // it is data the stream missed, so a hole the length of one slow sample
    // (2 s) or more is filled from the stored pages too.
    const auto gaps = gapsToFill(mask_on, streamed, preserve_gaps_ ? kStrictStoredGapMs : kSegmentGapMs);
    // A night the stream covered still gets the stored events it missed.
    if (gaps.empty()) { writeEvents(serial, night); return 0; }

    const std::string root = rootFor(serial);
    auto chunksOf = [&](const char* spool) { return storedChunks(keptStoredPages(root, night, spool)); };
    const auto brp_runs = storedRuns(chunksOf("RespiratoryFlow6p25Hz"), chunksOf("MaskPressure6p25Hz"), gaps);
    const auto pld_runs = storedRuns(chunksOf("InspiratoryPressure0p5Hz"), chunksOf("Leak0p5Hz"), gaps);

    int mid = 0, vid = 0;
    modelOf(root, &mid, &vid);
    const fs::path dir = fs::path(root) / "DATALOG" / night;
    int written = 0;
    // Where the data of a file already in the folder ends (UTC ms), for a
    // run starting at run_ms in the file's first second. The name holds that
    // second at least, whatever it carries. A file's start is cut to the
    // second, so its data is measured from the run's start: exact for a run
    // written before (it started there), and for a stream fragment that
    // began earlier in the second it leaves out under a second more.
    auto heldUntil = [](const fs::path& path, int64_t run_ms) {
        int64_t end = run_ms - run_ms % 1000 + 1000;
        EDFFile edf;
        if (edf.open(path.string()) && !edf.signals.empty() && edf.signals[0].samples_per_record > 0) {
            const double sample_ms = edf.record_duration * 1000.0 / edf.signals[0].samples_per_record;
            end = std::max(end, run_ms + static_cast<int64_t>(std::ceil(edf.dataSamples(0) * sample_ms)));
        }
        return end;
    };
    // A name already in the folder is a streamed or card file, or this run
    // written before: never replaced (D3). Issue #212: that file may hold
    // only part of the run. A stream fragment under a second leaves the gap
    // after it starting in its own second, so the run took the fragment's
    // name and was dropped whole. The run's samples from where that file's
    // data ends go under the first second free from there; the samples
    // inside the taken second (about a second at most) are the only ones
    // left out, as a file's start is a whole second. A run the files there
    // hold to its end writes nothing, so a second recovery adds nothing twice.
    // True when the run is on disk; *first_ms is where its data begins.
    auto place = [&](StoredRun r, const char* kind, const auto& edfOf, int64_t* first_ms) {
        const int64_t start = r.start_ms;
        while (!r.a.empty()) {
            const WallClock wc = clockFor(serial)(r.start_ms);
            const fs::path path = dir / resmedFileName(wc, kind);
            std::error_code ec;
            if (!fs::exists(path, ec)) {
                const std::vector<uint8_t> edf = edfOf(wc, r);
                if (edf.empty() || !writeCardFile(root, path, edf, serial)) return false;
                written++;
                if (first_ms) *first_ms = r.start_ms;
                return true;
            }
            // The clocks are whole minutes off UTC, so the name's second is
            // the run's start cut to the second.
            const int64_t held = heldUntil(path, r.start_ms);
            size_t k = 0;
            while (k < r.a.size() && r.start_ms + static_cast<int64_t>(k) * r.interval_ms < held) k++;
            const auto cut = static_cast<long>(k);
            r.a.erase(r.a.begin(), r.a.begin() + cut);
            r.b.erase(r.b.begin(), r.b.begin() + std::min<long>(cut, static_cast<long>(r.b.size())));
            r.start_ms += static_cast<int64_t>(k) * r.interval_ms;
        }
        if (first_ms) *first_ms = start;   // held whole by what is there
        return true;
    };
    Filled filled;
    filled.gaps = gaps;
    auto brpOf = [&](const WallClock& wc, const StoredRun& r) { return writeStoredBRP(wc, serial, r.a, r.b, mid, vid); };
    auto pldOf = [&](const WallClock& wc, const StoredRun& r) {
        StreamedPLD p;
        p.start = wc;
        p.serial = serial;
        p.press_cmh2o = r.a;   // inspiratory pressure
        p.leak_lps = r.b;
        return writeCardPLD(p, mid, vid);
    };
    for (const auto& r : brp_runs) {
        int64_t first = 0;
        if (place(r, "BRP", brpOf, &first) && filled.head_ms == 0)
            filled.head_ms = first;   // runs are in time order
    }
    for (const auto& r : pld_runs) place(r, "PLD", pldOf, nullptr);
    // What was filled, then the night's EVE and CSL with the stored events (D4).
    if (!keepFilled(root, night, filled))
        std::cerr << "AirSense11 night: could not keep the stored runs of " << night << std::endl;
    writeEvents(serial, night);
    return written;
}

void As11NightWriter::writeSegment(const std::string& serial, const Segment& seg) {
    using namespace cpapdash::parser;
    const auto blocks = readSegment(seg.file);
    if (blocks.empty()) return;
    const int64_t t0 = blocks.front().start_ms;
    int64_t t_end = t0;
    for (const auto& b : blocks) t_end = std::max(t_end, b.endMs());
    const WallClock wc = clockFor(serial)(t0);
    const fs::path dir = fs::path(rootFor(serial)) / "DATALOG" / seg.night;
    const std::string srn = blocks.front().serial;

    // BRP: 25 Hz, a gap inside the segment filled with zeros so later
    // samples stay at their time. Each block is laid at its own time to the
    // nearest sample: a gap of 39 ms is one sample, not none, and what a
    // block's offset rounds to never carries into the next block.
    // The machine stamps its seconds about 1000 ms apart, a few ms either
    // way, so against this grid a block can sit anywhere within half a
    // sample and, at exactly half, round the other way every second: a real
    // sample dropped, then a 0 one invented. A block within three quarters
    // of a sample of its place is laid there, not moved.
    StreamedBRP brp;
    brp.start = wc;
    brp.serial = srn;
    SampleGrid grid{t0, t0};
    for (const auto& b : blocks) {
        const auto* fl = b.channel(as11::kFlow);
        const auto* pr = b.channel(as11::kMaskPressure);
        if (!fl && !pr) continue;
        const Laid laid = laySamples(grid, b);
        brp.flow_lpm.insert(brp.flow_lpm.end(), laid.zeros, 0.0);
        brp.press_cmh2o.insert(brp.press_cmh2o.end(), laid.zeros, 0.0);
        const size_t n = std::max(fl ? fl->values.size() : 0, pr ? pr->values.size() : 0);
        // A repeat of what is already laid is skipped.
        for (size_t i = laid.skip; i < n; i++) {
            const double f = fl && i < fl->values.size() ? as11::physical(as11::kFlow, fl->values[i]) : NAN;
            const double p = pr && i < pr->values.size() ? as11::physical(as11::kMaskPressure, pr->values[i]) : NAN;
            brp.flow_lpm.push_back(std::isnan(f) ? 0.0 : f * 60.0);   // L/s to L/min
            brp.press_cmh2o.push_back(std::isnan(p) ? 0.0 : p);
        }
    }
    if (brp.flow_lpm.empty()) return;
    int mid = 0, vid = 0;
    modelOf(rootFor(serial), &mid, &vid);   // the card's files name the model in the recording field
    writeCardFile(rootFor(serial), dir / resmedFileName(wc, "BRP"), writeCardBRP(brp, mid, vid), serial);

    // The slow channels on their own grid: PLD every 2 s, SAD every 1 s. A
    // value covers its 2 s; where none came, NaN (written as the gap).
    const size_t slots2 = static_cast<size_t>((t_end - t0 + 1999) / 2000);
    std::map<uint8_t, std::vector<double>> pld;
    std::vector<double> spo2(slots2 * 2, NAN), pulse(slots2 * 2, NAN);
    bool have_pld = false, have_sad = false;
    for (const auto& b : blocks) {
        for (const auto& c : b.channels) {
            if (c.cadence != 1) continue;
            for (size_t i = 0; i < c.values.size(); i++) {
                const int64_t t = b.start_ms + static_cast<int64_t>(i) * as11::kSlowCadenceMs;
                const double v = as11::physical(static_cast<as11::Channel>(c.id), c.values[i]);
                if (std::isnan(v) || t < t0) continue;
                if ((c.id >= 3 && c.id <= 11) || c.id == as11::kTargetVent2s) {
                    auto& col = pld[c.id];
                    if (col.empty()) col.assign(slots2, NAN);
                    const size_t k = static_cast<size_t>((t - t0) / 2000);
                    if (k < col.size()) { col[k] = v; have_pld = true; }
                } else if (c.id == as11::kSpO2 || c.id == as11::kHeartRate) {
                    auto& col = c.id == as11::kSpO2 ? spo2 : pulse;
                    const size_t k = static_cast<size_t>((t - t0) / 1000);
                    for (size_t s = k; s < k + 2 && s < col.size(); s++) col[s] = v;
                    have_sad = true;
                }
            }
        }
    }
    if (have_pld) {
        StreamedPLD p;
        p.start = wc;
        p.serial = srn;
        auto col = [&](uint8_t id) { auto it = pld.find(id); return it == pld.end() ? std::vector<double>{} : it->second; };
        p.mask_press_cmh2o = col(as11::kMaskPressure2s);
        p.press_cmh2o = col(as11::kInspPressure2s);
        p.epr_press_cmh2o = col(as11::kExpPressure2s);
        p.leak_lps = col(as11::kLeak);
        p.resp_rate = col(as11::kRespRate);
        p.tidal_volume_l = col(as11::kTidalVolume);
        p.minute_vent_lpm = col(as11::kMinuteVent);
        p.snore = col(as11::kSnore);
        p.flow_limitation = col(as11::kFlowLimitation);
        // An ASV's target ventilation, as its card's TgtVent.2s; only when
        // the machine sent it.
        writeCardFile(rootFor(serial), dir / resmedFileName(wc, "PLD"),
                      writeCardPLD(p, mid, vid, col(as11::kTargetVent2s)), serial);
    }
    // SDD-107 D5: the ring's own recording takes the seconds it covers over
    // this segment's span; the seconds it does not cover keep the stream's.
    // A failed read here writes the stream's values; the next write reads again.
    if (ring_machines_.count(serial) && loadRingNight(seg.night, /*reload=*/false) &&
        !ring_readings_.empty()) {
        const int64_t off = labelMsOf(serial, t0) - t0;   // a label minus the UTC instant
        int64_t covered = 0;
        for (const auto& r : ring_readings_) {
            const int64_t at = r.label_ms - off;
            if (at < t0 || at >= t_end) continue;
            const int64_t end = std::min(t_end, at + std::max<int64_t>(r.span_ms, 1000));
            const int64_t first = (at - t0) / 1000;
            const int64_t last = (end - 1 - t0) / 1000;
            for (int64_t i = first; i <= last && i < static_cast<int64_t>(spo2.size()); i++) {
                spo2[static_cast<size_t>(i)] = r.spo2;
                pulse[static_cast<size_t>(i)] = r.heart_rate;
                covered++;
            }
        }
        if (covered > 0) have_sad = true;
    }
    if (have_sad) {
        StreamedSAD s;
        s.start = wc;
        s.serial = srn;
        s.spo2_pct = spo2;
        s.pulse_bpm = pulse;
        // The 11 series' name for it; a file of the older name from before is
        // the same recording and would be read twice. It goes once its
        // replacement is written, never before.
        if (writeCardFile(rootFor(serial), dir / resmedFileName(wc, "SA2"), writeCardSAD(s, mid, vid), serial)) {
            std::error_code rm;
            fs::remove(dir / resmedFileName(wc, "SAD"), rm);
        }
    }
}

void As11NightWriter::writeEvents(const std::string& serial, const std::string& night) {
    using namespace cpapdash::parser;
    Machine& m = machines_[serial];
    const fs::path root = rootFor(serial);
    // An event's home: a streamed segment, or a mask-on gap the stored pages
    // filled (SDD-070). The night's EVE and CSL go under its first BRP:
    // the stream's or the stored one, whichever is earlier.
    std::vector<StoredSpan> homes;
    for (const auto& s : m.segments)
        if (s.night == night && !s.starts.empty()) homes.push_back({s.start_ms, s.end_ms});
    const int64_t stream_head = homes.empty() ? 0 : homes.front().start_ms;
    const Filled filled = readFilled(root.string(), night);
    homes.insert(homes.end(), filled.gaps.begin(), filled.gaps.end());
    if (homes.empty()) return;
    std::sort(homes.begin(), homes.end(),
              [](const StoredSpan& a, const StoredSpan& b) { return a.start_ms < b.start_ms; });
    int64_t head_ms = stream_head;
    if (filled.head_ms != 0 && (head_ms == 0 || filled.head_ms < head_ms)) head_ms = filled.head_ms;
    if (head_ms == 0) head_ms = homes.front().start_ms;   // stored events, no waveform at all
    // An event before the head has no file to sit in: left out.
    auto homed = [&](int64_t t) {
        if (t < head_ms) return false;
        const StoredSpan* home = nullptr;
        for (const auto& h : homes) if (h.start_ms <= t) home = &h;
        return home && t <= home->end_ms + kEventTailMs;
    };

    ResMedAnnotationFile eve, csl;
    eve.start = csl.start = clockFor(serial)(head_ms);
    eve.serial = csl.serial = serial;
    modelOf(root, &eve.model_id, &eve.vid);
    csl.model_id = eve.model_id;
    csl.vid = eve.vid;

    std::vector<std::pair<int64_t, std::string>> live;   // (time, EVE text) of each scored live event
    std::ifstream in(root / "stream" / "events.jsonl");
    for (std::string line; std::getline(in, line);) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (!j.is_object()) continue;
        const std::string name = j.value("event", "");
        int64_t t = as11::isoToMs(j.value("reportTime", ""));
        if (name.empty() || t == 0) continue;
        const bool csr = isCsr(name);
        // Scored events are stamped at their end, as the card's are; a CSR
        // mark is moved back to when the stretch began.
        if (csr) t -= std::max(0, j.value("backdateSeconds", 0)) * 1000LL;
        if (!homed(t)) continue;
        const double onset = static_cast<double>((t - head_ms + 500) / 1000);
        if (csr) {
            csl.annotations.push_back({onset, 0.0, name.find("Start") != std::string::npos ? "CSR Start" : "CSR End"});
        } else {
            eve.annotations.push_back({onset, static_cast<double>(std::max(0, j.value("durationSeconds", 0))),
                                       eveText(name) + (j.value("historical", false) && j.value("durationSeconds", -1) < 0 ? " [BT duration unknown]" : "")});
            live.emplace_back(t, eveText(name));   // its kind, for the stored-event match below
        }
    }

    // The machine's stored events (D4), on the card's time as the live ones
    // are. One the stream already gave (same kind, within 2 s) is kept once.
    for (const auto& e : storedEvents(keptStoredPages(root.string(), night, kStoredEventsSpool))) {
        const std::string name = storedEventName(e.type);
        if (name.empty() || !homed(e.onset_ms)) continue;
        const std::string text = eveText(name);
        const bool streamed = std::any_of(live.begin(), live.end(), [&](const auto& l) {
            return l.second == text && std::llabs(l.first - e.onset_ms) <= kStoredEventMatchMs;
        });
        if (streamed) continue;
        eve.annotations.push_back({static_cast<double>((e.onset_ms - head_ms + 500) / 1000),
                                   static_cast<double>(std::max<int64_t>(0, e.duration_ms)) / 1000.0, text});
    }
    auto byOnset = [](const EDFWriteAnnotation& a, const EDFWriteAnnotation& b) { return a.onset_s < b.onset_s; };
    std::sort(eve.annotations.begin(), eve.annotations.end(), byOnset);
    std::sort(csl.annotations.begin(), csl.annotations.end(), byOnset);
    const fs::path dir = root / "DATALOG" / night;
    auto stamped = [](std::vector<uint8_t> edf) { stampHeaderChecksums(edf); return edf; };
    writeCardFile(root, dir / resmedFileName(eve.start, "EVE"), stamped(writeResMedAnnotations(eve)), serial);
    writeCardFile(root, dir / resmedFileName(csl.start, "CSL"), stamped(writeResMedAnnotations(csl)), serial);
    // A stored run before the stream moved the night's head: the pair written
    // under the stream's first segment would be a second EVE, its events read
    // twice. It was ours (named by a streamed block), so it goes.
    if (stream_head != 0 && stream_head != head_ms) {
        const WallClock old = clockFor(serial)(stream_head);
        if (resmedFileName(old, "EVE") != resmedFileName(eve.start, "EVE")) {
            std::error_code ec;
            fs::remove(dir / resmedFileName(old, "EVE"), ec);
            fs::remove(dir / resmedFileName(old, "CSL"), ec);
        }
    }
}

bool writeIdentification(const std::string& root, const std::string& result_json) {
    const auto r = nlohmann::json::parse(result_json, nullptr, false);
    if (r.is_discarded()) return false;
    const auto ptr = "/IdentificationProfiles/Product/SerialNumber"_json_pointer;
    if (!r.contains(ptr) || !r.at(ptr).is_string() || r.at(ptr).get<std::string>().empty()) return false;
    const std::string serial = r.at(ptr).get<std::string>();
    const fs::path path = fs::path(root) / "Identification.json";
    std::error_code ec;
    if (fs::exists(path, ec)) {
        // A card's copy, or ours, is already there: never replaced.
        std::ifstream in(path);
        std::stringstream ss; ss << in.rdbuf();
        const auto have = nlohmann::json::parse(ss.str(), nullptr, false);
        const auto hp = "/FlowGenerator/IdentificationProfiles/Product/SerialNumber"_json_pointer;
        const bool same = !have.is_discarded() && have.contains(hp) && have.at(hp) == serial;
        if (!same) std::cerr << "AirSense11: Identification.json there names another machine: left alone" << std::endl;
        if (same) ensureCrcFor(path.string());   // a card's own .crc is kept
        return same;
    }
    const std::string text = "{\"FlowGenerator\":" + result_json + "}";
    if (!writeFileAtomic(path, std::vector<uint8_t>(text.begin(), text.end()))) return false;
    writeCrcFor(path.string());   // Identification.crc, as the card keeps it
    return true;
}

} // namespace hms_cpap
