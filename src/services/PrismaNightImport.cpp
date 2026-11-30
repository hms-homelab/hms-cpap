#include "services/PrismaNightImport.h"

#include "database/SqlDialect.h"
#include "services/NightFacts.h"

#include <cstdio>
#include <ctime>
#include <iostream>
#include <optional>
#include <sstream>
#include <vector>

namespace hms_cpap::prisma_import {

namespace {

constexpr const char* kTag = "prisma Bluetooth: ";

std::string number(double v) {
    char b[64];
    std::snprintf(b, sizeof b, "%.6g", v);
    return b;
}

std::optional<double> figure(const Json::Value& night, const char* group, const char* key, double scale = 1.0) {
    const Json::Value& g = night[group];
    if (!g.isObject() || !g[key].isNumeric()) return std::nullopt;
    return g[key].asDouble() * scale;
}

std::string wallText(long long epoch) {
    std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S", &tm);
    return b;
}

/// The columns this night fills, each with its value or NULL. The SQL gets a
/// placeholder per present value (cast where PostgreSQL needs the type) and
/// a literal NULL for each absent one: params are text on every engine.
struct Column {
    std::string name;
    std::optional<std::string> value;
    const char* pg_type;   // "float8", "int", "jsonb", "text"
};

std::string placeholder(int i, DbType t, const char* pg_type) {
    if (t == DbType::POSTGRESQL) return "$" + std::to_string(i) + "::" + pg_type;
    return "?";
}

}  // namespace

const char* outcomeName(Outcome o) {
    switch (o) {
        case Outcome::Imported: return "imported";
        case Outcome::Updated: return "updated";
        case Outcome::HasSessions: return "has_sessions";
        case Outcome::OtherSource: return "other_source";
        case Outcome::Removed: return "removed";
        case Outcome::Invalid: return "invalid";
        case Outcome::Failed: return "failed";
    }
    return "failed";
}

Outcome writeNight(IDatabase& db, const std::string& device_id, const Json::Value& night,
                   const std::set<std::string>& removed) {
    const std::string day = night.isObject() ? night["sleep_day"].asString() : "";
    const long long usage = night.isObject() ? night["usage_seconds"].asInt64() : 0;
    if (!night_facts::isIsoDay(day) || usage <= 0) return Outcome::Invalid;
    const std::string key = day.substr(0, 4) + day.substr(5, 2) + day.substr(8, 2);
    if (removed.count(key)) return Outcome::Removed;
    if (night_facts::hasSessions(db, device_id, day)) return Outcome::HasSessions;

    const auto t = db.dbType();
    const auto found = db.executeQueryChecked(
        "SELECT index_source FROM cpap_daily_summary WHERE device_id = " + sql::param(1, t) +
            " AND record_date = " + sql::castDate(2, t),
        {device_id, day});
    if (!found.ok) {
        std::cerr << kTag << "could not read the day's row: " << found.error << std::endl;
        return Outcome::Failed;
    }
    const bool exists = !found.rows.empty();
    if (exists && found.rows[0]["index_source"].asString() != kSource) return Outcome::OtherSource;

    // The runs as mask on/off pairs, the way the daily row records them.
    Json::Value pairs(Json::arrayValue);
    int runs = 0;
    for (const auto& r : night["runs"]) {
        Json::Value p(Json::objectValue);
        p["on"] = wallText(r["start"].asInt64());
        p["off"] = wallText(r["end"].asInt64());
        pairs.append(p);
        ++runs;
    }
    Json::StreamWriterBuilder w;
    w["indentation"] = "";

    std::vector<Column> cols = {
        {"mask_pairs", Json::writeString(w, pairs), "jsonb"},
        {"mask_events", std::to_string(runs * 2), "int"},
        {"duration_minutes", number(static_cast<double>(usage) / 60.0), "float8"},
        {"patient_hours", number(static_cast<double>(usage) / 3600.0), "float8"},
    };
    auto add = [&](const char* name, const std::optional<double>& v) {
        cols.push_back({name, v ? std::optional<std::string>(number(*v)) : std::nullopt, "float8"});
    };
    add("mask_press_50", figure(night, "pressure_hpa", "median", kHpaToCmH2O));
    add("mask_press_95", figure(night, "pressure_hpa", "p95", kHpaToCmH2O));
    add("mask_press_max", figure(night, "pressure_hpa", "max", kHpaToCmH2O));
    // The machine's leak figure has no confirmed unit: its own columns, and
    // the L/min ones stay NULL so no chart, report or rating reads it as L/min.
    add("leak_raw_50", figure(night, "leak", "median"));
    add("leak_raw_95", figure(night, "leak", "p95"));
    add("leak_raw_max", figure(night, "leak", "max"));
    add("leak_50", std::nullopt);
    add("leak_95", std::nullopt);
    add("leak_max", std::nullopt);
    add("resp_rate_50", figure(night, "breath_rate", "median"));

    // Never an index it does not have: NULL, not 0, on every engine.
    const std::string empty_indices = "ahi, hi, ai, oai, cai, uai, rin";

    std::vector<std::string> params = {device_id, day};
    int next = 3;
    std::string sql;
    if (!exists) {
        std::string names = "device_id, record_date, index_kind, index_source, " + empty_indices + ", updated_at";
        std::string values = sql::param(1, t) + ", " + sql::castDate(2, t) + ", 'ungraded', '" + kSource +
                             "', NULL, NULL, NULL, NULL, NULL, NULL, NULL, CURRENT_TIMESTAMP";
        for (const auto& c : cols) {
            names += ", " + c.name;
            if (c.value) {
                values += ", " + placeholder(next++, t, c.pg_type);
                params.push_back(*c.value);
            } else {
                values += ", NULL";
            }
        }
        sql = "INSERT INTO cpap_daily_summary (" + names + ") VALUES (" + values + ")";
    } else {
        // The SET list's placeholders come first, then the WHERE's: MySQL and
        // SQLite bind "?" by position.
        params.clear();
        std::string set = "index_kind = 'ungraded', updated_at = CURRENT_TIMESTAMP";
        for (const char* ix : {"ahi", "hi", "ai", "oai", "cai", "uai", "rin"}) set += std::string(", ") + ix + " = NULL";
        next = 1;
        for (const auto& c : cols) {
            if (c.value) {
                set += ", " + c.name + " = " + placeholder(next++, t, c.pg_type);
                params.push_back(*c.value);
            } else {
                set += ", " + c.name + " = NULL";
            }
        }
        sql = "UPDATE cpap_daily_summary SET " + set + " WHERE device_id = " + sql::param(next, t) +
              " AND record_date = " + sql::castDate(next + 1, t) + " AND index_source = '" + kSource + "'";
        params.push_back(device_id);
        params.push_back(day);
    }
    const auto out = db.executeQueryChecked(sql, params);
    if (!out.ok) {
        std::cerr << kTag << "could not save the night of " << day << ": " << out.error << std::endl;
        return Outcome::Failed;
    }
    return exists ? Outcome::Updated : Outcome::Imported;
}

Result importAll(IDatabase& db, const std::string& device_id, const PrismaStore& store,
                 const std::set<std::string>& removed) {
    Result r;
    for (const auto& n : store.nights(-1)) {
        switch (writeNight(db, device_id, n, removed)) {
            case Outcome::Imported: ++r.imported; break;
            case Outcome::Updated: ++r.updated; break;
            case Outcome::Failed: ++r.failed; break;
            default: ++r.skipped; break;
        }
    }
    return r;
}

}  // namespace hms_cpap::prisma_import
