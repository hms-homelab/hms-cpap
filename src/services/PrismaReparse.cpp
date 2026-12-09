#include "services/PrismaReparse.h"

#include "database/SqlDialect.h"
#include "services/PrismaRuns.h"
#include "services/SyncFolderState.h"   // strDayForSessionStart
#include "utils/MachineZone.h"

#include <json/json.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>

namespace hms_cpap::prisma_reparse {

namespace fs = std::filesystem;

namespace {

struct Parsed {
    PrismaSessionFile run;
    std::string night;
    std::unique_ptr<CPAPSession> session;
};

// Every run whose night is in [from, to], parsed again from the card.
std::vector<Parsed> parseRange(PrismaIngestion& ing, const std::string& device_id,
                               const std::string& device_name, const std::string& from,
                               const std::string& to) {
    std::vector<Parsed> out;
    if (!ing.initialize()) return out;
    auto parser = createParser(DeviceManufacturer::LOWENSTEIN);
    for (const auto& run : ing.discoverSessions(std::nullopt)) {
        Parsed p;
        p.run = run;
        p.night = strDayForSessionStart(run.session_start);
        if (p.night < from || p.night > to) continue;
        if (parser) {
            const std::string staged = ing.stageSession(run);
            p.session = parser->parseSession(staged, device_id, device_name);
            std::error_code ec;
            fs::remove_all(staged, ec);
            if (p.session) ing.nameMachine(*p.session);
        }
        out.push_back(std::move(p));
    }
    return out;
}

std::string isoDay(const std::string& night) {
    return night.substr(0, 4) + "-" + night.substr(4, 2) + "-" + night.substr(6, 2);
}

std::string stamp() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &tm);
    return buf;
}

}  // namespace

Plan plan(IDatabase& db, PrismaIngestion& ing, const std::string& device_id,
          const std::string& device_name, const std::string& from, const std::string& to) {
    Plan out;
    std::set<std::string> nights;
    for (const auto& p : parseRange(ing, device_id, device_name, from, to)) {
        RunReport r;
        r.run = prisma_runs::runKey(p.run);
        r.night = p.night;
        r.start = wall::text(p.run.session_start);
        r.stored = db.sessionExists(device_id, p.run.session_start);
        if (r.stored) {
            if (const auto m = db.getSessionMetrics(device_id, p.run.session_start)) {
                r.stored_events = m->total_events;
                r.stored_ahi = m->ahi;
            }
        }
        if (p.session) {
            r.events = static_cast<int>(p.session->events.size());
            r.ahi = p.session->metrics ? p.session->metrics->ahi : 0.0;
        }
        nights.insert(p.night);
        out.runs.push_back(std::move(r));
    }
    out.nights.assign(nights.begin(), nights.end());
    return out;
}

Applied apply(IDatabase& db, PrismaIngestion& ing, const std::string& device_id,
              const std::string& device_name, const std::string& from, const std::string& to,
              const std::string& backup_dir) {
    Applied out;
    auto runs = parseRange(ing, device_id, device_name, from, to);
    std::map<std::string, std::vector<Parsed*>> by_night;
    for (auto& p : runs) by_night[p.night].push_back(&p);
    if (by_night.empty()) {
        out.why = "no prisma run on the card has a night in the range";
        return out;
    }

    // The backup first: every stored session of those nights, with its
    // metrics and events, as the database holds them.
    const DbType t = db.dbType();
    Json::Value backup(Json::objectValue);
    backup["device_id"] = device_id;
    backup["from"] = from;
    backup["to"] = to;
    backup["sessions"] = Json::Value(Json::arrayValue);
    for (const auto& [night, _] : by_night) {
        const auto sessions = db.executeQueryChecked(
            "SELECT * FROM cpap_sessions WHERE device_id = " + sql::param(1, t) + " AND " +
                sql::sleepDay("session_start", t) + " = " + sql::castDate(2, t),
            {device_id, isoDay(night)});
        if (!sessions.ok) {
            out.why = "the sessions of " + night + " could not be read for the backup: " + sessions.error;
            return out;
        }
        for (const auto& row : sessions.rows) {
            Json::Value s(Json::objectValue);
            s["session"] = row;
            const std::string id = row.get("id", "").asString();
            for (const char* table : {"cpap_session_metrics", "cpap_events"}) {
                const auto child = db.executeQueryChecked(
                    std::string("SELECT * FROM ") + table + " WHERE session_id = " + sql::param(1, t), {id});
                if (!child.ok) {
                    out.why = std::string("the ") + table + " rows of " + night +
                              " could not be read for the backup: " + child.error;
                    return out;
                }
                s[table] = child.rows;
            }
            backup["sessions"].append(s);
        }
    }
    std::error_code ec;
    fs::create_directories(backup_dir, ec);
    out.backup = (fs::path(backup_dir) / ("reparse-prisma-" + from + "-" + to + "-" + stamp() + ".json")).string();
    {
        std::ofstream f(out.backup, std::ios::trunc);
        Json::StreamWriterBuilder w;
        w["indentation"] = " ";
        f << Json::writeString(w, backup);
        if (!f) {
            out.why = "the backup could not be written to " + out.backup + ": nothing changed";
            return out;
        }
    }

    std::vector<std::chrono::system_clock::time_point> stored;
    for (auto& [night, parsed] : by_night) {
        std::vector<IDatabase::NightSessionWrite> writes;
        for (auto* p : parsed) {
            if (!p->session || !p->session->session_start) continue;
            IDatabase::NightSessionWrite w;
            w.session = *p->session;
            w.start = p->run.session_start;
            writes.push_back(std::move(w));
        }
        if (writes.empty()) continue;
        const auto written = db.replaceNight(device_id, night, writes);
        if (!written.ok) {
            std::cerr << "Reparse: night " << night << " not stored again, kept as it was" << std::endl;
            continue;
        }
        db.deletePrismaCursors(device_id, night);   // the next burst adopts its runs again
        ++out.nights;
        out.saved += written.saved;
        for (const auto& w : writes) stored.push_back(w.start);
    }
    // Only the nights stored again: the others did not change.
    db.aggregateDailySummaryForNights(device_id, stored);
    out.ok = true;
    return out;
}

}  // namespace hms_cpap::prisma_reparse
