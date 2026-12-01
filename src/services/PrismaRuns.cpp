#include "services/PrismaRuns.h"

#include "services/RemovedNights.h"
#include "services/SyncFolderState.h"   // strDayForSessionStart
#include "utils/MachineZone.h"
#include "utils/SessionEnd.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>

namespace hms_cpap::prisma_runs {

namespace fs = std::filesystem;

namespace {

struct FileSig {
    bool exists{false};
    long long size{0};
    long long mtime_ns{0};
};

FileSig sigOf(const std::string& path) {
    FileSig s;
    if (path.empty()) return s;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return s;
    const auto size = fs::file_size(path, ec);
    if (ec) return s;
    const auto t = fs::last_write_time(path, ec);
    if (ec) return s;
    s.exists   = true;
    s.size     = static_cast<long long>(size);
    // The file clock's own ticks, never converted: its epoch and unit are
    // the platform's (libstdc++ counts nanoseconds from 2174, so they are
    // negative; MSVC counts 100 ns from 1601, which overflows in nanoseconds).
    // Only compared with each other on the same machine.
    s.mtime_ns = static_cast<long long>(t.time_since_epoch().count());
    return s;
}

std::string readAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool moved(const IDatabase::PrismaCursor* c, const FileSig& now) {
    return !c || c->file_size != now.size || c->file_mtime_ns != now.mtime_ns;
}

}  // namespace

#ifdef CPAPDASH_WITH_LOWENSTEIN

// ingest PrismaLive.cc prismaSignalStep, on this cursor.
Step signalStep(const IDatabase::PrismaCursor* before, const cpapdash::parser::PrismaSignalTail& t) {
    Step s;
    s.restarted = t.restarted;
    const long long complete = t.first_record / 60 + t.complete_minutes;
    s.grew     = t.records - (t.restarted || !before ? 0 : before->position);
    s.position = t.records;
    s.done     = complete;
    if (!before) {
        s.parse = true;
        s.why   = "first_sight";
    } else if (t.restarted) {
        s.parse = true;
        s.why   = "restarted";
    } else if (complete > before->done) {
        s.parse = true;
        s.why   = "minute";
    } else {
        s.why = "waiting";
    }
    return s;
}

// ingest PrismaLive.cc prismaEventStep, on this cursor.
Step eventStep(const IDatabase::PrismaCursor* before, const cpapdash::parser::PrismaEventTail& t) {
    Step s;
    s.restarted = t.restarted;
    for (const auto& e : t.events)
        (e.event_type == cpapdash::parser::EventType::OTHER ? s.unnamed_events : s.named_events)++;
    const long long from = t.restarted || !before ? 0 : before->position;
    s.grew     = static_cast<long long>(t.consumed) - from;
    s.position = static_cast<long long>(t.consumed);
    s.done     = (t.restarted || !before ? 0 : before->done) + static_cast<long long>(t.events.size());
    if (!before) {
        s.parse = true;
        s.why   = "first_sight";
    } else if (t.restarted) {
        s.parse = true;
        s.why   = "restarted";
    } else if (s.named_events > 0) {
        s.parse = true;
        s.why   = "event";
    } else {
        s.why = "waiting";
    }
    return s;
}

#endif  // CPAPDASH_WITH_LOWENSTEIN

std::string runKey(const PrismaSessionFile& run) {
    return run.date_folder + "/" + fs::path(run.signal_path).parent_path().filename().string() + "/" +
           std::to_string(run.sequence_number);
}

Look look(IDatabase& db, PrismaIngestion& ing, const std::string& device_id,
          const std::string& device_name, const std::set<std::string>& removed) {
    Look out;
#ifndef CPAPDASH_WITH_LOWENSTEIN
    (void)db; (void)ing; (void)device_id; (void)device_name; (void)removed;
    out.ok = false;
    return out;
#else
    namespace p = cpapdash::parser;
    if (!ing.initialize()) {
        out.ok = false;
        return out;
    }
    auto parser = createParser(DeviceManufacturer::LOWENSTEIN);
    if (!parser) {
        out.ok = false;
        return out;
    }

    std::map<std::pair<std::string, std::string>, IDatabase::PrismaCursor> cursors;
    for (auto& c : db.prismaCursors(device_id)) cursors[{c.run, c.file}] = std::move(c);
    auto cursorOf = [&](const std::string& run, const char* file) -> const IDatabase::PrismaCursor* {
        const auto it = cursors.find({run, file});
        return it == cursors.end() ? nullptr : &it->second;
    };

    const auto runs = ing.discoverSessions(std::nullopt);
    std::string newest;
    for (const auto& r : runs) newest = std::max(newest, r.date_folder);
    const FileSig stop = sigOf((fs::path(ing.cardRoot()) / kStopWrite).string());

    for (const auto& run : runs) {
        if (isRemovedNight(removed, run.session_start)) continue;   // SDD-029
        ++out.runs;
        const std::string key = runKey(run);
        const auto* sc = cursorOf(key, "signal");
        const auto* ec = cursorOf(key, "event");
        const FileSig ss = sigOf(run.signal_path);
        const FileSig es = sigOf(run.event_path);
        if (!ss.exists) continue;
        const bool first   = sc == nullptr;
        const bool changed = moved(sc, ss) || (es.exists && moved(ec, es));
        const bool was_closed = sc && sc->closed;
        // A closed run that has not moved: nothing new and nothing to close.
        if (!changed && was_closed) continue;

        Step sig, evt;
        if (sc) { sig.position = sc->position; sig.done = sc->done; }
        if (ec) { evt.position = ec->position; evt.done = ec->done; }
        auto start = run.session_start;
        if (changed) {
            ++out.read;
            const std::string bytes = readAll(run.signal_path);
            const auto t = p::PrismaParser::parseSignalTail(reinterpret_cast<const uint8_t*>(bytes.data()),
                                                            bytes.size(), sc ? sc->position : 0);
            // A header still being written: the next look reads it.
            if (!t) continue;
            sig = signalStep(sc, *t);
            start = t->start;
            if (es.exists) {
                const auto e = p::PrismaParser::parseEventTail(
                    readAll(run.event_path), static_cast<std::size_t>(ec ? std::max(0LL, ec->position) : 0), start);
                evt = eventStep(ec, e);
            }
        }

        const std::string night = strDayForSessionStart(run.session_start);
        auto saveCursors = [&](bool closed) {
            IDatabase::PrismaCursor c;
            c.run = key;
            c.night = night;
            c.session_start = wall::text(run.session_start);
            c.closed = closed;
            c.file = "signal";
            c.position = sig.position;
            c.done = sig.done;
            c.file_size = ss.size;
            c.file_mtime_ns = ss.mtime_ns;
            db.upsertPrismaCursor(device_id, c);
            if (es.exists) {
                c.file = "event";
                c.position = evt.position;
                c.done = evt.done;
                c.file_size = es.size;
                c.file_mtime_ns = es.mtime_ns;
                db.upsertPrismaCursor(device_id, c);
            }
        };

        // Adopted: stored before this release, outside the night being written.
        if (first && run.date_folder != newest && db.sessionExists(device_id, run.session_start)) {
            saveCursors(true);
            ++out.adopted;
            continue;
        }

        const bool grew = changed && (first || sig.grew > 0 || evt.grew > 0 || sig.restarted || evt.restarted);
        // No floor at 0: a file clock's ticks can be negative (see sigOf).
        const long long last_growth = es.exists ? std::max(ss.mtime_ns, es.mtime_ns) : ss.mtime_ns;
        // The stop write at or after the run's last growth; a card that
        // writes none closes every run as it is parsed (the rule it had).
        const bool stopped = !stop.exists || stop.mtime_ns >= last_growth;
        const bool closed_now = (was_closed && !grew) ? true : stopped;
        const bool closing    = closed_now && (!was_closed || grew);
        const bool reopening  = !closed_now && (was_closed || first);
        const bool parse      = sig.parse || evt.parse || closing;

        if (parse) {
            const std::string staged = ing.stageSession(run);
            auto parsed = parser->parseSession(staged, device_id, device_name);
            std::error_code rec;
            fs::remove_all(staged, rec);
            if (!parsed || !parsed->session_start) {
                std::cerr << "prisma: run " << key << " did not parse; read again when it grows" << std::endl;
                continue;   // the cursors stay: the next look tries again
            }
            ing.nameMachine(*parsed);
            if (!db.saveSession(*parsed)) {
                std::cerr << "prisma: run " << key << " not stored" << std::endl;
                continue;
            }
            ++out.parsed;
            if (closing) {
                closeWithDataEnd(db, device_id, run.session_start, *parsed);   // SDD-037 D2
                out.landed.push_back(run.session_start);
                ++out.closed;
            }
            out.saved.push_back(*parsed);
            out.saved_closed.push_back(closing);
            const std::string why = closing ? "closed on the stop write" : sig.parse ? sig.why : evt.why;
            std::cout << "prisma: run " << key << " parsed (" << why << ", " << sig.done
                      << " complete minute(s), " << evt.done << " event(s))" << std::endl;
        } else {
            ++out.waiting;
        }
        if (reopening && db.reopenSession(device_id, run.session_start)) {
            ++out.reopened;
            std::cout << "prisma: run " << key << " grew after its stop: open again" << std::endl;
        }
        if (!closed_now) out.any_open = true;
        saveCursors(closed_now);
    }
    return out;
#endif
}

}  // namespace hms_cpap::prisma_runs
