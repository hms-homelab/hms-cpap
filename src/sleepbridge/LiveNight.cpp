#include "sleepbridge/LiveNight.h"

#include "parsers/CpapdashBridge.h"
#include "services/BmcIngestion.h"
#include "utils/MachineClocks.h"
#include "utils/StrMaskOff.h"

#include <cpapdash/parser/WallClock.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <vector>

namespace hms_cpap::sleepbridge {

namespace {

bool endsWith(const std::string& s, const char* suffix) {
    const std::string suf(suffix);
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

bool underDatalog(const std::string& path) { return path.rfind("DATALOG/", 0) == 0; }

/// A file the machine writes while therapy runs.
bool isTherapyWrite(const std::string& path) {
    return underDatalog(path) &&
           (endsWith(path, "_BRP.edf") || endsWith(path, "_PLD.edf") || endsWith(path, "_SA2.edf") ||
            endsWith(path, "_SAD.edf") || endsWith(path, "_TCV.edf"));
}

bool isEventFile(const std::string& path) {
    return underDatalog(path) && (endsWith(path, "_EVE.edf") || endsWith(path, "_CSL.edf"));
}

/// The extension of a file at the card root, lower case; "" for one below it.
std::string rootExtension(const std::string& path) {
    if (path.find('/') != std::string::npos) return {};
    std::string ext = std::filesystem::path(path).extension().string();
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

/// SDD-058 D1: a Luna's <serial>.000 (.001 ...), which grows while it treats.
bool isLunaData(const std::string& path) {
    const std::string ext = rootExtension(path);
    return ext.size() == 4 && std::isdigit(static_cast<unsigned char>(ext[1])) &&
           std::isdigit(static_cast<unsigned char>(ext[2])) &&
           std::isdigit(static_cast<unsigned char>(ext[3]));
}

bool isLunaEvents(const std::string& path) { return rootExtension(path) == ".evt"; }

bool allDigits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

/// SDD-086 P10: a SMART max run file, "<10 digits>/<YYYYMMDD>/<run>/<name>":
/// its name when it is one, "" otherwise.
std::string prismaRunName(const std::string& path) {
    std::vector<std::string> segs;
    size_t start = 0;
    while (true) {
        const size_t slash = path.find('/', start);
        segs.push_back(path.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    if (segs.size() != 4 || segs[0].size() != 10 || !allDigits(segs[0]) || segs[1].size() != 8 ||
        !allDigits(segs[1]) || !allDigits(segs[2]))
        return {};
    return segs[3];
}

/// "signal_NNN.wmedf" / "event_NNN.xml": NNN, "" for any other name.
std::string prismaNumber(const std::string& name, const char* prefix, const char* ext) {
    const std::string pre(prefix), suf(ext);
    if (name.size() <= pre.size() + suf.size() || name.rfind(pre, 0) != 0 || !endsWith(name, ext)) return {};
    const std::string n = name.substr(pre.size(), name.size() - pre.size() - suf.size());
    return allDigits(n) ? n : std::string();
}

/// The run's signal file, growing: the prisma treating.
bool isPrismaSignal(const std::string& path) {
    return !prismaNumber(prismaRunName(path), "signal_", ".wmedf").empty();
}

/// The run's event file: its new RespEvents are the live events.
bool isPrismaEvents(const std::string& path) {
    return !prismaNumber(prismaRunName(path), "event_", ".xml").empty();
}

/// The event file's signal, beside it ("" when the path is not an event file).
std::string prismaSignalOf(const std::string& events_path) {
    const std::string n = prismaNumber(prismaRunName(events_path), "event_", ".xml");
    if (n.empty()) return {};
    return events_path.substr(0, events_path.rfind('/') + 1) + "signal_" + n + ".wmedf";
}

/// SDD-086 P9: the machine's stop write, at the card root.
bool isPrismaStop(const std::string& path) { return path == "statistic.psstat"; }

#ifdef CPAPDASH_WITH_LOWENSTEIN
/// The live label of a prisma event, as liveEventType reads it.
const char* prismaDescription(EventType t) {
    switch (t) {
        case EventType::OBSTRUCTIVE:     return "Obstructive apnea";
        case EventType::CENTRAL:
        case EventType::CLEAR_AIRWAY:    return "Central apnea";
        case EventType::HYPOPNEA:        return "Hypopnea";
        case EventType::APNEA:           return "Apnea";
        case EventType::RERA:            return "RERA";
        case EventType::CSR:             return "Cheyne-Stokes respiration";
        case EventType::FLOW_LIMITATION: return "Flow limitation";
        case EventType::VIBRATORY_SNORE: return "Vibratory snore";
        case EventType::LARGE_LEAK:      return "Large leak";
        default:                         return "";
    }
}
#endif

#ifdef CPAPDASH_WITH_BMC
/// A Luna session's start as a ResMed names a session file: YYYYMMDD_HHMMSS,
/// the packets' own wall clock.
std::string lunaStem(cpapdash::parser::BmcCivilSeconds start) {
    const std::time_t t = static_cast<std::time_t>(start);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return buf;
}

/// The live machine label of a Luna event, as liveEventType reads it.
const char* lunaDescription(EventType t) {
    switch (t) {
        case EventType::OBSTRUCTIVE:  return "Obstructive apnea";
        case EventType::CLEAR_AIRWAY: return "Clear airway apnea";
        case EventType::CENTRAL:      return "Central apnea";
        case EventType::HYPOPNEA:     return "Hypopnea";
        default:                      return "Apnea";
    }
}
#endif

/// The YYYYMMDD_HHMMSS a session file is named for, "" when it has none.
std::string stemOf(const std::string& path) {
    const std::string name = std::filesystem::path(path).filename().string();
    if (name.size() < 15 || name[8] != '_') return {};
    for (int i = 0; i < 15; ++i)
        if (i != 8 && !std::isdigit(static_cast<unsigned char>(name[i]))) return {};
    return name.substr(0, 15);
}

/// A machine wall time (a label) as a moment, on the machine's clock: its
/// owner's setting, else the host's zone (at home the machine's).
std::chrono::system_clock::time_point instantOf(std::chrono::system_clock::time_point label) {
    return wall::point(machine_clocks::instantOf(machine_clocks::primaryDevice(), wall::seconds(label)));
}

/// The stem as a label (SDD-074 D4), the machine's wall clock.
std::optional<long long> stemLabel(const std::string& stem) {
    if (stem.size() != 15) return std::nullopt;
    std::tm tm{};
    tm.tm_year  = std::stoi(stem.substr(0, 4)) - 1900;
    tm.tm_mon   = std::stoi(stem.substr(4, 2)) - 1;
    tm.tm_mday  = std::stoi(stem.substr(6, 2));
    tm.tm_hour  = std::stoi(stem.substr(9, 2));
    tm.tm_min   = std::stoi(stem.substr(11, 2));
    tm.tm_sec   = std::stoi(stem.substr(13, 2));
    return wall::labelOf(tm);
}

/// The stem as a moment (a label, then the machine's clock).
std::optional<std::chrono::system_clock::time_point> stemTime(const std::string& stem) {
    const auto label = stemLabel(stem);
    if (!label) return std::nullopt;
    return instantOf(wall::point(*label));
}

}  // namespace

std::string liveEventType(const std::string& description) {
    std::string d;
    for (const char c : description) d.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (d.empty() || d.find("recording") != std::string::npos) return {};
    if (d.find("obstructive") != std::string::npos) return "OA";
    if (d.find("central") != std::string::npos || d.find("clear airway") != std::string::npos) return "CA";
    if (d.find("hypopnea") != std::string::npos) return "H";
    if (d.find("rera") != std::string::npos || d.find("arousal") != std::string::npos) return "RERA";
    if (d.find("cheyne") != std::string::npos || d.find("csr") != std::string::npos ||
        d.find("periodic") != std::string::npos)
        return "CSR";
    if (d.find("flow lim") != std::string::npos) return "FL";
    if (d.find("apnea") != std::string::npos) return "UA";
    return "OTHER";
}

LiveNight::LiveNight(std::string card_root, LiveSink sink, std::chrono::seconds mask_quiet,
                     std::chrono::seconds stall_limit, bool computed_events)
    : root_(std::move(card_root)),
      sink_(std::move(sink)),
      mask_quiet_(mask_quiet),
      stall_limit_(std::max(stall_limit, mask_quiet)),
      computed_events_(computed_events) {}

void LiveNight::setMask(bool on, std::optional<Clock::time_point> occurred_known) {
    if (mask_on_ == on) return;
    mask_on_ = on;
    if (sink_.mask) sink_.mask(on);
    if (!sink_.mask_change) return;
    if (isPrismaSignal(therapy_file_)) {
        // SDD-086 P10: the run's session, named for its date folder and run;
        // its start for on, the end of its last record for off.
        const std::string run = therapy_file_.substr(11, therapy_file_.rfind('/') - 11);
        Clock::time_point occurred = last_therapy_write_;
        if (const auto it = prisma_start_.find(therapy_file_); it != prisma_start_.end()) {
            occurred = it->second;
            if (!on)
                occurred += std::chrono::milliseconds(static_cast<int64_t>(
                    prisma_records_[therapy_file_] * prisma_record_s_[therapy_file_] * 1000));
        }
        sink_.mask_change(on, run, occurred);
        return;
    }
#ifdef CPAPDASH_WITH_BMC
    if (isLunaData(therapy_file_)) {
        // SDD-058 D1: the newest session on the card, from its own packets:
        // its first second for on, the second after its last for off.
        std::string session;
        Clock::time_point occurred = last_therapy_write_;
        if (const auto card = BmcIngestion::readCard(root_); card && !card->sessions.empty()) {
            const auto& span = card->sessions.back();
            session  = lunaStem(span.start);
            occurred = cpapdash::parser::bmcToTimePoint(on ? span.start : span.end + 1);
        }
        sink_.mask_change(on, session, occurred);
        return;
    }
#endif
    const std::string stem  = stemOf(therapy_file_);
    const auto        start = stemTime(stem);
    // Unknown: the last write seen stands in.
    Clock::time_point occurred = last_therapy_write_;
    if (occurred_known) {
        occurred = *occurred_known;
    } else if (on && start) {
        occurred = *start;
    } else if (!on && start) {
        // The end of the session's last record, from its header.
        EDFFile edf;
        if (edf.open((std::filesystem::path(root_) / therapy_file_).string()) &&
            edf.record_duration > 0 && edf.actual_records > 0)
            occurred = *start + std::chrono::milliseconds(static_cast<int64_t>(
                                    edf.actual_records * edf.record_duration * 1000));
    }
    sink_.mask_change(on, stem, occurred);
}

void LiveNight::onWritten(const std::vector<std::string>& paths, Clock::time_point now,
                          bool catch_up) {
    bool luna_data = false, luna_events = false;
    for (const auto& p : paths) {
        if (isLunaData(p)) luna_data = true;
        if (isLunaEvents(p)) {
            luna_events = true;
            luna_events_file_ = p;
        }
    }
    if (catch_up) {
        for (const auto& p : paths)
            if (isEventFile(p)) readEvents(p, /*report=*/false);
        if (luna_data || luna_events)
            readLunaEvents(true, computed_events_, /*report=*/false);
        // SDD-086 P10: a prisma's files are read so they are known, not said.
        for (const auto& p : paths)
            if (isPrismaSignal(p)) readPrismaSignal(p);
        for (const auto& p : paths)
            if (isPrismaEvents(p)) readPrismaEvents(p, /*report=*/false);
        return;
    }
    bool therapy = false, str = false;
    bool str_last = false;   // SDD-093: the STR came after the step's last therapy write
    // SDD-086 P9, P10: the prisma's stop write, and whether it came after
    // the step's last write of a run's signal.
    bool prisma_stop = false, prisma_stop_last = false;
    for (const auto& p : paths) {
        if (isPrismaSignal(p)) {
            if (!readPrismaSignal(p)) continue;   // its header is still being written
            therapy = true;
            prisma_stop_last = false;
            // The newest run's signal: date, run and number sort in time.
            if (therapy_file_.empty() || !isPrismaSignal(therapy_file_) || p > therapy_file_) therapy_file_ = p;
        } else if (isPrismaStop(p)) {
            prisma_stop = true;
            prisma_stop_last = true;
        } else if (isLunaData(p)) {
            // SDD-058 D1: the Luna's one data file growing is the machine
            // treating; the session is found in its packets.
            therapy = true;
            therapy_file_ = p;
        } else if (isTherapyWrite(p)) {
            therapy = true;
            str_last = false;
            // The newest session's file, its BRP when it has one.
            const std::string s = stemOf(p), cur = stemOf(therapy_file_);
            if (therapy_file_.empty() || s > cur || (s == cur && endsWith(p, "_BRP.edf")))
                therapy_file_ = p;
        } else if (p == "STR.edf") {
            str = true;
            str_last = true;
        }
    }
    if (therapy) {
        last_therapy_write_ = now;
        setMask(true);
    }
    int before = total_;
    for (const auto& p : paths)
        if (isEventFile(p)) readEvents(p, /*report=*/true);
    if (luna_events || (luna_data && computed_events_))
        readLunaEvents(luna_events, luna_data && computed_events_, /*report=*/true);
    for (const auto& p : paths)
        if (isPrismaEvents(p)) readPrismaEvents(p, /*report=*/true);
    if (total_ != before && sink_.counts) sink_.counts(counts_, total_);
    if (str) {
        last_str_write_ = now;
        // SDD-093 D1: an AirSense 10's STR is read; any other keeps the rule
        // before it, the STR written after therapy closing the session.
        const bool decided = readStr(str_last || !therapy);
        if (!decided && !therapy && mask_on_) setMask(false);
    }
    // SDD-086 P9: a prisma's stop write after its last signal write.
    if (prisma_stop && (prisma_stop_last || !therapy) && mask_on_ && isPrismaSignal(therapy_file_))
        setMask(false);
}

void LiveNight::onDelivered(Clock::time_point now) { last_delivery_ = now; }

bool LiveNight::readStr(bool after_brp) {
    const auto read = str_mask::readStrLastPair((std::filesystem::path(root_) / "STR.edf").string());
    if (!str_mask::ruleApplies(read)) {
        str_rule_ = false;
        return false;
    }
    str_rule_ = true;
    // The newest session's BRP, beside its newest therapy write.
    const std::string stem = stemOf(therapy_file_);
    const auto start = stemLabel(stem);
    if (!start || !isTherapyWrite(therapy_file_)) return true;
    const std::string brp =
        therapy_file_.substr(0, therapy_file_.rfind('/') + 1) + stem + "_BRP.edf";
    EDFFile edf;
    if (!edf.open((std::filesystem::path(root_) / brp).string()) || edf.record_duration <= 0)
        return true;
    const long long end = *start + static_cast<long long>(edf.actual_records * edf.record_duration);

    // The grid starts at the session's MaskOn (its BRP's start when the STR
    // does not list it yet) and moves with every checkpoint seen.
    if (str_grid_stem_ != stem) {
        str_grid_stem_ = stem;
        str_grid_from_ = *start;
        str_match_off_.reset();
    }
    if (!read.last) return true;
    if (!str_mask::matchesBrpEnd(*read.last, *start, end)) {
        str_match_off_.reset();
        return true;
    }
    if (!mask_on_) return true;
    if (const auto off = str_mask::strSaysOff(*read.last, *start, end, after_brp, str_grid_from_)) {
        setMask(false, instantOf(wall::point(*off)));
        return true;
    }
    // A checkpoint, or the mask off in a checkpoint's minute: the fallback
    // in tick tells which.
    str_grid_from_ = read.last->off_s;
    str_match_off_ = read.last->off_s;
    return true;
}

void LiveNight::tick(Clock::time_point now) {
    if (!mask_on_) return;
    // SDD-093 D1 fallback: no BRP write for 90 s, an STR written after it.
    if (str_rule_ && last_str_write_ > last_therapy_write_ &&
        now - last_therapy_write_ >= std::chrono::seconds(str_mask::kFallbackS)) {
        std::optional<Clock::time_point> occurred;
        if (str_match_off_) occurred = instantOf(wall::point(*str_match_off_));
        setMask(false, occurred);
        return;
    }
    const auto quiet = now - last_therapy_write_;
    if (quiet < mask_quiet_) return;
    // The stream is alive and had no therapy to bring: a batch landed after
    // the last therapy write, long enough ago that its rebuild has run.
    const bool delivering = last_delivery_ > last_therapy_write_ &&
                            now - last_delivery_ >= kDeliverySettled;
    // Nothing at all since the last therapy write: a stall looks the same as
    // an end, so wait for the longer limit.
    if (delivering || quiet >= stall_limit_) setMask(false);
}

void LiveNight::readEvents(const std::string& path, bool report) {
    EDFFile edf;
    if (!edf.open((std::filesystem::path(root_) / path).string())) return;
    const auto annotations = edf.readAnnotations();
    auto&      seen        = seen_[path];
    // A file with fewer annotations than reported is a new file under an old
    // name (a card swapped, a folder rebuilt): start over on it.
    if (annotations.size() < seen) seen = 0;
    if (!report) {
        seen = annotations.size();
        return;
    }
    const auto start = [&] {
        cpapdash::parser::WallClockLabels labels;   // SDD-074 D4
        return instantOf(edf.getStartTime());
    }();
    for (size_t i = seen; i < annotations.size(); i++) {
        const auto& a    = annotations[i];
        const auto  type = liveEventType(a.description);
        if (type.empty()) continue;
        LiveEvent e;
        e.type        = type;
        e.description = a.description;
        e.at          = start + std::chrono::milliseconds(static_cast<int64_t>(a.onset_sec * 1000));
        e.duration_s  = a.duration_sec > 0 ? a.duration_sec : 0;
        e.file        = path;
        this->report(std::move(e));
    }
    seen = annotations.size();
}

bool LiveNight::readPrismaSignal(const std::string& path) {
#ifdef CPAPDASH_WITH_LOWENSTEIN
    std::ifstream in((std::filesystem::path(root_) / path).string(), std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto& records = prisma_records_[path];
    std::optional<cpapdash::parser::PrismaSignalTail> t;
    {
        cpapdash::parser::WallClockLabels labels;   // SDD-074 D4: the header's start as a label
        t = cpapdash::parser::PrismaParser::parseSignalTail(reinterpret_cast<const uint8_t*>(bytes.data()),
                                                            bytes.size(), records);
    }
    if (!t) return false;
    records = t->records;
    prisma_start_[path]    = instantOf(t->start);
    prisma_record_s_[path] = t->record_seconds;
    return true;
#else
    (void)path;
    return false;
#endif
}

void LiveNight::readPrismaEvents(const std::string& path, bool report_new) {
#ifdef CPAPDASH_WITH_LOWENSTEIN
    namespace p = cpapdash::parser;
    // Its times count from the signal's start: no signal header, it waits.
    const std::string signal = prismaSignalOf(path);
    if (!prisma_start_.count(signal) && !readPrismaSignal(signal)) return;
    std::ifstream in((std::filesystem::path(root_) / path).string(), std::ios::binary);
    const std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto& consumed = prisma_consumed_[path];
    const auto t = p::PrismaParser::parseEventTail(xml, consumed, prisma_start_[signal]);
    consumed = t.consumed;
    if (!report_new) return;
    for (const auto& ev : t.events) {
        // SDD-086 P13 (D5): a meaning-open id is stored with the night by the
        // burst, never said live.
        if (ev.event_type == EventType::OTHER) continue;
        LiveEvent e;
        e.description = prismaDescription(ev.event_type);
        e.type        = liveEventType(e.description);
        if (e.type.empty()) continue;
        e.at          = ev.timestamp;
        e.duration_s  = ev.duration_seconds;
        e.file        = path;
        report(std::move(e));
    }
#else
    (void)path;
    (void)report_new;
#endif
}

void LiveNight::report(LiveEvent e) {
    ++counts_[e.type];
    ++total_;
    if (sink_.event) sink_.event(e);
}

void LiveNight::readLunaEvents(bool machine, bool computed, bool report_new) {
#ifdef CPAPDASH_WITH_BMC
    namespace p = cpapdash::parser;
    const auto card = BmcIngestion::readCard(root_);
    if (!card) return;
    // Every session when only marking what is there; the newest when
    // reporting, the one the machine is writing or has just stopped.
    const size_t from = report_new && !card->sessions.empty() ? card->sessions.size() - 1 : 0;
    for (size_t i = from; i < card->sessions.size(); ++i) {
        const auto& span = card->sessions[i];
        const long long key = span.start;
        const auto emit = [&](const std::vector<CPAPEvent>& found, size_t& seen, bool is_computed,
                              const std::string& file) {
            // Fewer than reported: a card swapped under the same name.
            if (found.size() < seen) seen = 0;
            if (report_new) {
                for (size_t k = seen; k < found.size(); ++k) {
                    LiveEvent e;
                    e.description = lunaDescription(found[k].event_type);
                    if (is_computed) e.description += " (computed from flow)";
                    e.type       = liveEventType(e.description);
                    e.at         = found[k].timestamp;
                    e.duration_s = found[k].duration_seconds;
                    e.file       = file;
                    e.computed   = is_computed;
                    if (!e.type.empty()) report(std::move(e));
                }
            }
            seen = found.size();
        };
        if (machine) {
            const auto s = p::BmcParser::sessionFromCard(*card, span, {}, {});
            if (s) emit(s->events, luna_machine_seen_[key], false, luna_events_file_);
        }
        if (computed)
            emit(p::BmcParser::flowApneas(*card, span), luna_computed_seen_[key], true,
                 therapy_file_);
    }
#else
    (void)machine;
    (void)computed;
    (void)report_new;
#endif
}

}  // namespace hms_cpap::sleepbridge
