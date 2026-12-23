#include "web/QueryService.h"
#include "services/DerivedNights.h"
#include <stdexcept>
#include "utils/MachineZone.h"
#include "utils/MachineClocks.h"
#include "utils/AppConfig.h"
#include "web/ArchiveChart.h"
#include "services/reports/figures/ClinicianFigures.h"
#include "utils/NightQuiet.h"
#include "utils/As11OpenNights.h"
#include "utils/OximetryDevice.h"
#include "utils/TherapyPressure.h"
#include "cpapdash/parser/SleepIndex.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include "services/InsightsEngine.h"
#include "services/OximetryMotion.h"
#include <sstream>
#include <algorithm>
#include <ctime>
#include <iostream>

namespace hms_cpap {

namespace {

// Route parameters reach us as either "2026-04-17" or "20260417". The date
// dialect helpers all want the punctuated form, so settle on it here rather
// than letting each caller guess. Anything that is not eight digits after
// stripping punctuation is handed back untouched, so a malformed date fails
// in the database as a bad date rather than silently matching a real night.
Json::Value eventDurationKnown(Json::Value rows) {
    for (auto& row : rows) {
        const auto value=row.get("duration_seconds",Json::nullValue);
        double duration=0;
        try { duration=value.isString()?std::stod(value.asString()):value.asDouble(); } catch (...) { continue; }
        if (!value.isNull() && duration<0) {
            row["duration_seconds"]=Json::nullValue;
            row["duration_known"]=false;
        }
    }
    return rows;
}

std::string normalizeSleepDay(const std::string& date) {
    std::string digits;
    for (unsigned char c : date)
        if (std::isdigit(c)) digits.push_back(static_cast<char>(c));
    if (digits.size() != 8) return date;
    return digits.substr(0, 4) + "-" + digits.substr(4, 2) + "-" + digits.substr(6, 2);
}

// A numeric column, keeping the difference between "absent" and zero. The index
// needs that difference: a night with no leak channel drops the leak component
// and renormalises, where a leak of 0 earns full credit for it. The database
// layers hand numbers back as strings on some engines and as numbers on others,
// so both are accepted.
std::optional<double> jopt(const Json::Value& obj, const char* key) {
    auto v = obj.get(key, Json::nullValue);
    if (v.isNull()) return std::nullopt;
    if (v.isDouble() || v.isInt()) return v.asDouble();
    if (v.isString()) {
        const std::string s = v.asString();
        if (s.empty()) return std::nullopt;
        try { return std::stod(s); } catch (...) {}
    }
    return std::nullopt;
}

// SDD-019: the index for one row of cpap_daily_summary.
//
// Computed on read and never stored. The weights are tunable, and a stored
// index would be wrong the moment one of them moved, leaving two answers in the
// same database with one of them silently stale.
//
// Usage comes from duration_minutes, NOT from patient_hours. The two agree on
// almost every row, because the session-derived writer fills both from the same
// SUM(duration_seconds), but not on all of them: of the 230 rows on the hub,
// two hold a patient_hours near 1050 against nights of 80 and 89 minutes, which
// is a counter rather than a day. duration_minutes is consistent across all of
// them and is already what getStatistics trusts for the compliance percentage.
//
// SDD-024: a night whose index is not an AHI gets NO composite at all.
//
// A Sefam S.Box scores apneas but never hypopneas, so its number is an apnea
// index on a different scale, while kAhiFloor/kAhiCeiling are calibrated for
// the apnea-hypopnea one. Neither way of using it survives contact:
//
//   - Passed through as if it were an AHI, it is compared against the wrong
//     scale. AHI >= AI always, so every Sefam night scores at least as well as
//     the truth and usually better.
//   - Passed as absent, nightlyIndex renormalises onto usage and leak, which
//     is right for a channel a machine does not HAVE but wrong here: the event
//     burden is measured, it just is not this scale. On the demo card that
//     turns a 17/h night into "good" and makes the score stop responding to
//     events entirely.
//
// Captioning the result "partial" is not a third option. It leaves the number
// on screen next to every other user's number and asks the reader to discount
// it, which is the same claim in smaller type.
//
// So the composite is withheld. It is 40% event burden by definition and that
// 40% cannot be supplied, and nullopt is already the established way to say a
// night is unscorable -- annotateIndex() writes null rather than 0 for exactly
// this distinction. Usage, leak and the apnea index are all still shown on
// their own; it is only the single blended score that is not claimed.
//
// A row with no index_kind at all (the myAir comparison, any older caller) is
// treated as 'ahi', which is what every such row was before this change, so
// ResMed is untouched.
std::optional<int> rowIndex(const Json::Value& row) {
    const bool gradable = !row.isMember("index_kind")
                          || row["index_kind"].isNull()
                          || row["index_kind"].asString() != "ungraded";
    if (!gradable) return std::nullopt;

    const auto minutes = jopt(row, "duration_minutes");
    return cpapdash::parser::nightlyIndex(
        minutes ? std::optional<double>(*minutes / 60.0) : std::nullopt,
        jopt(row, "ahi"),
        jopt(row, "leak_95"));
}

// Attach the index to a row in place. A night that cannot be scored gets null
// rather than 0, which is a real distinction: 0 is the worst night there is,
// null is a night we know nothing about.
void annotateIndex(Json::Value& row) {
    const auto index = rowIndex(row);
    if (index) {
        row["sleep_index"] = *index;
        row["sleep_index_band"] = cpapdash::parser::bandKey(cpapdash::parser::bandFor(*index));
    } else {
        row["sleep_index"] = Json::nullValue;
        row["sleep_index_band"] = Json::nullValue;
    }
}

} // namespace

QueryService::QueryService(std::shared_ptr<IDatabase> db, const std::string& device_id)
    : db_(db), device_id_(device_id), dt_(db->dbType()) {}

// SDD-039 D1 (CpapDash support 129): every read below goes through here, so a
// statement that did not run raises instead of returning the same empty array
// an install with no nights returns. The controllers turn it into a 500 whose
// body names what the engine objected to.
Json::Value QueryService::query(const std::string& sql,
                                const std::vector<std::string>& params) {
    auto outcome = db_->executeQueryChecked(sql, params);
    if (!outcome.ok) throw QueryFailed(outcome.error);
    return outcome.rows;
}

Json::Value QueryService::getDashboard() {
    // --- Latest night (from daily summary — whole night, not single session) ---
    std::string q_latest =
        "SELECT record_date as sleep_day,"
        " " + sql::round("duration_minutes / 60.0", 2, dt_) + " as usage_hours,"
        " " + sql::round("ahi", 2, dt_) + " as ahi,"
        // SDD-024: the kind travels with the number. Without it the dashboard
        // cannot tell an apnea-hypopnea index from an apnea-only one and
        // renders both under the same label.
        " COALESCE(index_kind, 'ahi') as index_kind,"
        // SDD-026: the headline leak is the 95th percentile, the same figure
        // cpapdash.com's dashboard reads, not the median this used to carry
        // under a name that said neither. The key stays leak_avg for the page.
        " " + sql::round("COALESCE(leak_95, 0)", 1, dt_) + " as leak_avg,"
        // SDD-019 inputs. duration_minutes and leak_95 are carried raw rather
        // than reusing usage_hours/leak_avg above: leak_avg is the median and
        // COALESCEs a missing channel to 0, which would earn the night full
        // leak credit for a measurement it never made.
        " duration_minutes,"
        " leak_95,"
        " COALESCE(mode, 0) as therapy_mode,"
        // SDD-026: the machine's own figures ride along so the page can show
        // the official number beside ours, and say which one filled the row.
        " ahi_str,"
        " duration_minutes_str,"
        " index_source,"
        // SDD-085: a prisma night's leak, its own figure (unit not confirmed).
        " leak_raw_95"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " ORDER BY record_date DESC LIMIT 1";

    // --- The index over the trailing week (SDD-019) ---
    std::string q_index_week =
        // index_kind is an INPUT here, not decoration: rowIndex() withholds the
        // composite for an ungraded night, and without this column every night
        // would look gradable and the headline would average scores that were
        // never earned.
        "SELECT duration_minutes, ahi, leak_95,"
        " COALESCE(index_kind, 'ahi') as index_kind"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " ORDER BY record_date DESC LIMIT 7";

    // --- AHI trend (30 days) ---
    std::string q_ahi =
        "SELECT record_date as date, ahi as value,"
        " COALESCE(index_kind, 'ahi') as index_kind"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::currentDateMinus(30, dt_) +
        " ORDER BY record_date";

    // --- Usage trend (30 days) ---
    std::string q_usage =
        "SELECT record_date as date, " + sql::round("duration_minutes / 60.0", 2, dt_) + " as value"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::currentDateMinus(30, dt_) +
        " ORDER BY record_date";

    // --- Compliance (30 days) ---
    std::string q_compliance =
        "SELECT " + sql::round(
            "SUM(CASE WHEN duration_minutes >= 240 THEN 1 ELSE 0 END) * 100.0 / NULLIF(COUNT(*), 0)",
            1, dt_) + " as compliance_pct"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::currentDateMinus(30, dt_);

    std::vector<std::string> p1 = {device_id_};

    auto latest    = query(q_latest, p1);
    auto ahi_trend = query(q_ahi, p1);
    auto usage_trend = query(q_usage, p1);
    auto compliance  = query(q_compliance, p1);
    auto index_week  = query(q_index_week, p1);

    // --- Build result ---
    Json::Value result;
    Json::Value ln;
    if (latest.size() > 0) {
        ln["date"]        = latest[0].get("sleep_day", Json::nullValue);
        ln["ahi"]         = latest[0].get("ahi", "0");
        ln["index_kind"]  = latest[0].get("index_kind", "ahi");
        ln["usage_hours"] = latest[0].get("usage_hours", "0");
        ln["leak_avg"]    = latest[0].get("leak_avg", "0");
        ln["therapy_mode"] = latest[0].get("therapy_mode", "0");
        // SDD-026. Null when no STR has been read for the night.
        ln["ahi_str"]              = latest[0].get("ahi_str", Json::nullValue);
        ln["duration_minutes_str"] = latest[0].get("duration_minutes_str", Json::nullValue);
        ln["index_source"]         = latest[0].get("index_source", Json::nullValue);
        ln["leak_raw_95"]          = latest[0].get("leak_raw_95", Json::nullValue);   // SDD-085

        // SDD-019. Read off the raw columns in latest[0], written onto ln.
        if (const auto index = rowIndex(latest[0])) {
            ln["sleep_index"] = *index;
            ln["sleep_index_band"] =
                cpapdash::parser::bandKey(cpapdash::parser::bandFor(*index));
        } else {
            ln["sleep_index"] = Json::nullValue;
            ln["sleep_index_band"] = Json::nullValue;
        }
    }

    // The headline number: the index averaged over the trailing week. Nights
    // that cannot be scored still consume one of the seven, so a week with two
    // blank nights averages the other five rather than reaching further back.
    {
        std::vector<std::optional<int>> week;
        week.reserve(index_week.size());
        for (const auto& row : index_week) week.push_back(rowIndex(row));

        if (const auto avg = cpapdash::parser::trailingAverage(week, 7)) {
            result["sleep_index_7night"] = std::round(*avg * 10.0) / 10.0;
            result["sleep_index_7night_band"] = cpapdash::parser::bandKey(
                cpapdash::parser::bandFor(static_cast<int>(std::lround(*avg))));
        } else {
            result["sleep_index_7night"] = Json::nullValue;
            result["sleep_index_7night_band"] = Json::nullValue;
        }
    }
    if (compliance.size() > 0 && !compliance[0]["compliance_pct"].isNull()) {
        ln["compliance_pct"] = compliance[0]["compliance_pct"];
    } else {
        ln["compliance_pct"] = "0";
    }
    result["latest_night"] = ln;

    result["ahi_trend"]   = ahi_trend;
    result["usage_trend"] = usage_trend;
    return result;
}

long long QueryService::clockShiftOf(const std::string& stored_start) const {
    const auto label = wall::parseText(stored_start);
    return label ? machine_clocks::displayShift(device_id_, *label) : 0;
}

namespace {
// SDD-085: a daily row a prisma's Bluetooth wrote.
std::string isPrisma(const std::string& d) {
    return d + ".index_source = 'prisma_ble'";
}
// SDD-085, SDD-106 D1: a daily row that is a night of its own when no session
// reached its day: every prisma row, and a machine's (STR) row with use.
std::string summaryOnlyDay(const std::string& d) {
    return "(" + isPrisma(d) + " OR " + d + ".duration_minutes > 0)";
}
}  // namespace

Json::Value QueryService::getSessions(int limit, int offset) {
    // Group by sleep day (date shifted -12h) so multiple mask-on/off
    // events in the same night appear as one row. Returns the most recent
    // nights first, paginated by limit/offset (no date window) so the UI
    // can "load more" back through the full history.
    // SDD-026 as amended 2026-09-13: the night's hours are the sum of our
    // session spans and the index divides by them, never the STR's Duration
    // (it counts a mask-on only once it ends, so a live night froze at its
    // first mask-off). The same rule the daily summary follows, so the
    // sessions list and the dashboard read the same number for the same night
    // (the report: "latest night and first row are the same, so sessions are
    // wrong").
    const std::string night_minutes = "SUM(s.duration_seconds) / 60.0";

    // oximetry_samples.valid: 1 on SQLite, a boolean on the others.
    const std::string valid = std::string("x.valid = ") + (dt_ == DbType::SQLITE ? "1" : "true");

    // The ring's night, one row per sleep day (ox_day, spo2, hr): its
    // sessions' averages weighted by their length, a live stand-in left out
    // beside the ring's own file. A session with no stored average (the
    // bridge's live stand-in, until the ring's own file lands) is read from
    // its samples. [p] is the placeholder that takes the ring's device id.
    // Shared by the CPAP arm and the prisma arm (SDD-085: a summary-only night
    // keeps the ring's figures for that night, merged, never replaced).
    const auto ringByDay = [&](int p) {
        return std::string(
            "(SELECT " + sql::sleepDay("t.start_time", dt_) + " as ox_day,"
            " SUM(CASE WHEN t.sp > 0 THEN t.sp * t.dur END)"
            " / NULLIF(SUM(CASE WHEN t.sp > 0 THEN t.dur END), 0) as spo2,"
            " SUM(CASE WHEN t.hr > 0 THEN t.hr * t.dur END)"
            " / NULLIF(SUM(CASE WHEN t.hr > 0 THEN t.dur END), 0) as hr"
            " FROM (SELECT o.start_time as start_time, o.duration_seconds as dur,"
            " COALESCE(NULLIF(o.avg_spo2, 0), smp.sp) as sp,"
            " COALESCE(NULLIF(o.avg_hr, 0), smp.hr) as hr"
            " FROM oximetry_sessions o"
            // The samples are read once, for the live stand-ins that have no
            // stored average, and not by a subquery per session: a correlated
            // subquery over this table (a million rows) makes PostgreSQL cost
            // the whole statement at millions, and it spends two seconds
            // compiling it (JIT) for a query that runs in milliseconds.
            " LEFT JOIN (SELECT x.oximetry_session_id as sid,"
            " AVG(CASE WHEN x.spo2 > 0 AND x.spo2 < 255 THEN x.spo2 END) as sp,"
            " AVG(CASE WHEN x.heart_rate > 20 AND x.heart_rate < 250 THEN x.heart_rate END) as hr"
            " FROM oximetry_samples x"
            " WHERE " + valid + " AND x.oximetry_session_id IN ("
            "SELECT l.id FROM oximetry_sessions l WHERE " + sql::isLiveOxiFilename("l.filename") +
            " AND (l.avg_spo2 IS NULL OR l.avg_spo2 = 0))"
            " GROUP BY x.oximetry_session_id) smp ON smp.sid = o.id"
            // The ring's rows only, as every other oximetry reader takes them.
            " WHERE o.device_id = " + sql::param(p, dt_) +
            " AND " + sql::oxiNotSuperseded("o", dt_) + ") t"
            " GROUP BY " + sql::sleepDay("t.start_time", dt_) + ")");
    };

    std::string cpap_arm =
        "SELECT " + sql::sleepDay("MIN(s.session_start)", dt_) + " as sleep_day,"
        " MIN(s.session_start) as session_start,"
        " MAX(s.session_end) as session_end,"
        " " + sql::round(night_minutes + " * 60.0", 0, dt_) + " as duration_seconds,"
        " " + sql::round(night_minutes + " / 60.0", 2, dt_) + " as duration_hours,"
        // SDD-047 D2: the night's index is the one formula the daily summary
        // and getNightlyMetrics use (sql::nightAhi): the night's typed events,
        // the unclassified apneas (ResMed's bare 'Apnea') included, over its
        // summed session hours. It used to be the duration-weighted mean of
        // each session's own index, because the unclassified count was not
        // stored and the typed columns alone read a Sefam night, whose apneas
        // are all unclassified, as 0.0. It is stored now. A metrics row that
        // is missing entirely contributes no events while its duration still
        // counts; a night with no hours reads 0.
        " COALESCE(" + sql::round(sql::nightAhi("m", "s"), 2, dt_) + ", 0) as ahi,"
        // SDD-024. Same MAX-over-text as the night aggregate: 'ungraded' sorts
        // after 'ahi', so a row grouping ANY ungraded session reads as
        // ungraded. Per row, because a user who changed machines has both.
        " MAX(COALESCE(m.index_kind, 'ahi')) as index_kind,"
        " SUM(COALESCE(m.total_events, 0)) as total_events,"
        " SUM(COALESCE(m.obstructive_apneas, 0)) as obstructive_apneas,"
        " SUM(COALESCE(m.central_apneas, 0)) as central_apneas,"
        " SUM(COALESCE(m.hypopneas, 0)) as hypopneas,"
        " SUM(COALESCE(m.reras, 0)) as reras,"
        // SDD-033: weighted by duration, like the index above. A plain mean
        // let a three-minute session count as much as a seven-hour one.
        // The machine's own figure when it has one (a machine with an oximeter
        // port); otherwise the ring's for that night (ox.*, below). The ring's
        // is read here, in the one query, so the page need not ask for each
        // night's oximetry to fill these two columns.
        " " + sql::round(
            "COALESCE(SUM(CASE WHEN m.avg_spo2 > 0 THEN m.avg_spo2 * s.duration_seconds END)"
            " / NULLIF(SUM(CASE WHEN m.avg_spo2 > 0 THEN s.duration_seconds END), 0),"
            " AVG(NULLIF(m.avg_spo2, 0)), MAX(ox.spo2))", 1, dt_) + " as avg_spo2,"
        " " + sql::round(
            "COALESCE(SUM(CASE WHEN m.avg_heart_rate > 0 THEN m.avg_heart_rate * s.duration_seconds END)"
            " / NULLIF(SUM(CASE WHEN m.avg_heart_rate > 0 THEN s.duration_seconds END), 0),"
            " AVG(NULLIF(m.avg_heart_rate, 0)), MAX(ox.hr))", 0, dt_) + " as avg_heart_rate,"
        " SUM(CASE WHEN s.session_end IS NULL THEN 1 ELSE 0 END) as has_live,"
        " 0 as oximetry_only,"
        // SDD-085: which summary-only source a row is; NULL for a night with sessions.
        " NULL as night_source"
        " FROM cpap_sessions s"
        " LEFT JOIN cpap_session_metrics m ON m.session_id = s.id"
        // The ring's night (ringByDay), one row per day, so the join repeats
        // it for each of the night's sessions and the MAX above reads it back
        // unchanged.
        " LEFT JOIN " + ringByDay(1) + " ox"
        " ON ox.ox_day = " + sql::sleepDay("s.session_start", dt_) +
        " WHERE s.device_id = " + sql::param(2, dt_) +
        " GROUP BY " + sql::sleepDay("s.session_start", dt_);

    // A night that exists only as an O2 recording (CSV upload, or a BLE pull
    // for a night the machine never synced) gets its own row. Without this
    // arm the recording has no UI surface at all: the list is what links to
    // the detail page (ticket 67, "won't take July dates").
    std::string oxi_arm =
        "SELECT " + sql::sleepDay("MIN(o.start_time)", dt_) + " as sleep_day,"
        " MIN(o.start_time) as session_start,"
        " MAX(o.end_time) as session_end,"
        " SUM(o.duration_seconds) as duration_seconds,"
        " " + sql::round("SUM(o.duration_seconds) / 3600.0", 2, dt_) + " as duration_hours,"
        " NULL as ahi,"
        // SDD-024. NULL, not 'ahi': an oximetry-only night has no CPAP index of
        // either kind, so naming one would be a claim we cannot make. Position
        // matters more than the value — UNION ALL matches arms by column ORDER,
        // so this has to sit exactly where the CPAP arm puts index_kind or the
        // whole statement fails to prepare and the sessions list goes empty.
        " NULL as index_kind,"
        " NULL as total_events,"
        " NULL as obstructive_apneas,"
        " NULL as central_apneas,"
        " NULL as hypopneas,"
        " NULL as reras,"
        " " + sql::round("AVG(NULLIF(o.avg_spo2, 0))", 1, dt_) + " as avg_spo2,"
        " " + sql::round("AVG(NULLIF(o.avg_hr, 0))", 0, dt_) + " as avg_heart_rate,"
        " 0 as has_live,"
        " 1 as oximetry_only,"
        " NULL as night_source"
        " FROM oximetry_sessions o"
        // A live stand-in beside the ring's own file would add its hours to
        // the night's duration a second time.
        " WHERE " + sql::oxiNotSuperseded("o", dt_) +
        " AND " + sql::sleepDay("o.start_time", dt_) + " NOT IN ("
        "SELECT DISTINCT " + sql::sleepDay("s2.session_start", dt_) +
        " FROM cpap_sessions s2 WHERE s2.device_id = " + sql::param(3, dt_) + ")"
        // SDD-085, SDD-106: a summary-only night is that night's row.
        " AND " + sql::sleepDay("o.start_time", dt_) + " NOT IN ("
        "SELECT p.record_date FROM cpap_daily_summary p WHERE p.device_id = " + sql::param(4, dt_) +
        " AND " + summaryOnlyDay("p") + ")"
        " GROUP BY " + sql::sleepDay("o.start_time", dt_);

    // SDD-085 D4: a night read over a prisma's Bluetooth has no sessions,
    // only its daily row, so it gets an arm of its own: usage, no index of any
    // kind (NULL, never 0) and no events, marked by night_source. A night the
    // card's sessions reached is the CPAP arm's, never this one's.
    // SDD-106 D1: so does a day the machine's STR holds with no session files
    // (a new card's STR carries up to a year of the machine's daily records,
    // and the session files stay on the card that was in it then), with the
    // machine's own index (Q1) and night_source 'str'. A day with no use is
    // not a night.
    std::string summary_arm =
        "SELECT d.record_date as sleep_day,"
        " NULL as session_start,"
        " NULL as session_end,"
        " " + sql::round("d.duration_minutes * 60.0", 0, dt_) + " as duration_seconds,"
        " " + sql::round("d.duration_minutes / 60.0", 2, dt_) + " as duration_hours,"
        " CASE WHEN " + isPrisma("d") + " THEN NULL ELSE " + sql::round("d.ahi", 2, dt_) + " END as ahi,"
        " CASE WHEN " + isPrisma("d") + " THEN 'ungraded' ELSE COALESCE(d.index_kind, 'ahi') END as index_kind,"
        " NULL as total_events,"
        " NULL as obstructive_apneas,"
        " NULL as central_apneas,"
        " NULL as hypopneas,"
        " NULL as reras,"
        // The ring's figures for the same night, merged in: the oximetry arm
        // leaves this night to this row, so they must not be lost here.
        " " + sql::round("ox.spo2", 1, dt_) + " as avg_spo2,"
        " " + sql::round("ox.hr", 0, dt_) + " as avg_heart_rate,"
        " 0 as has_live,"
        " 0 as oximetry_only,"
        " CASE WHEN " + isPrisma("d") + " THEN 'prisma_ble' ELSE 'str' END as night_source"
        " FROM cpap_daily_summary d"
        " LEFT JOIN " + ringByDay(5) + " ox ON ox.ox_day = d.record_date"
        " WHERE d.device_id = " + sql::param(6, dt_) +
        " AND " + summaryOnlyDay("d") +
        " AND d.record_date NOT IN ("
        "SELECT DISTINCT " + sql::sleepDay("s3.session_start", dt_) +
        " FROM cpap_sessions s3 WHERE s3.device_id = " + sql::param(7, dt_) + ")";

    // UNION ALL rather than a join: the arms are disjoint by construction, and
    // pagination has to apply to the combined set or the frontend's
    // offset-by-rows-loaded "load more" walks past nights.
    const auto archive = archive_chart::load(AppConfig::dataDir(), device_id_);
    const bool archive_enabled = archive["nights"].isObject() && !archive["nights"].empty();
    std::string q = cpap_arm + " UNION ALL " + oxi_arm + " UNION ALL " + summary_arm +
        " ORDER BY sleep_day DESC"
        " LIMIT " + std::to_string(archive_enabled ? limit + offset + static_cast<int>(archive["nights"].size()) : limit) +
        " OFFSET " + std::to_string(archive_enabled ? 0 : offset);

    // In the order the placeholders appear: MySQL and SQLite bind "?" by position.
    Json::Value rows = query(q, {kOximetryDeviceId, device_id_, device_id_, device_id_,
                                 kOximetryDeviceId, device_id_, device_id_});
    // SDD-074 decision 2: what the page adds to show a night on this
    // computer's clock (0 on the machine's).
    for (auto& row : rows)
        row["clock_shift_s"] = static_cast<Json::Int64>(clockShiftOf(row.get("session_start", "").asString()));

    // SDD-008: attach the night's transfer state so the frontend does not
    // re-derive it a third time (it already reimplements the live test in
    // TypeScript). Enriched here in C++ rather than joined in SQL on purpose:
    // the join key needs a string transform, and this query is built for three
    // dialects, so one loop beats three subtly different expressions.
    //
    // sleep_day here and the ledger's str_day are both date(session_start,
    // '-12 hours'), so they identify the same night; only the punctuation
    // differs.
    std::map<std::string, NightState> by_day;
    const auto hours = nightHourStates(*db_, device_id_);
    std::set<std::string> as11_open;
    for (const auto& n : as11OpenNights(*db_, device_id_)) as11_open.insert(n.date_folder);
    for (const auto& f : db_->listSyncFolders()) {
        if (!f.str_day.empty())
            by_day[f.str_day] = nightState(f, nightHourPassed(hours, f.date_folder));
    }
    for (auto& row : rows) {
        std::string key = row.isMember("sleep_day") && !row["sleep_day"].isNull()
                              ? row["sleep_day"].asString() : std::string();
        key.erase(std::remove_if(key.begin(), key.end(),
                                 [](unsigned char c) { return !std::isdigit(c); }),
                  key.end());
        if (key.size() > 8) key.resize(8);

        auto it = by_day.find(key);
        // No ledger row means no transfer was tracked for this night (a local
        // directory or a night predating the ledger). Fall back to the existing
        // has_live signal rather than inventing a state.
        if (it == by_day.end()) {
            const bool live = row.isMember("has_live") &&
                              !row["has_live"].isNull() &&
                              row["has_live"].asString() != "0";
            // Issues #212, #214: an AirSense 11 Bluetooth night the machine's
            // Summary has not ended (in progress, or its stored pages not read
            // to the end) is partial, and can be recovered from the machine.
            const bool ble_open = !live && as11_open.count(key) > 0;
            row["night_state"] = live ? "live" : ble_open ? "partial" : "complete";
            row["partial"] = ble_open;
            if (ble_open) row["as11_recover"] = true;
            continue;
        }
        row["night_state"] = nightStateString(it->second);
        row["partial"] = (it->second == NightState::Partial);
    }

    if (archive_enabled) {
        // SDD-106: an STR-only row gives way to the archive's row for that day,
        // which carries the night's chart.
        const auto strOnly = [](const Json::Value& row) { return row.get("night_source", "").asString() == "str"; };
        std::set<std::string> present;
        for (const auto& row : rows)
            if (!strOnly(row)) present.insert(row["sleep_day"].asString());
        std::set<std::string> from_archive;
        const auto removed = db_->removedNights(device_id_);
        const auto summaries = query("SELECT record_date AS sleep_day, duration_minutes_str, ahi_str FROM cpap_daily_summary WHERE device_id = " + sql::param(1, dt_), {device_id_});
        for (const auto& summary : summaries) {
            const auto date = summary["sleep_day"].asString();
            if (present.count(date) || archive_chart::removed(date, removed)) continue;
            const auto day = archive_chart::day(archive, date);
            const auto row = archive_chart::summaryRow(summary, day);
            if (!row.isNull()) { rows.append(row); from_archive.insert(date); }
        }
        std::vector<Json::Value> sorted;
        for (const auto& row : rows)
            if (!(strOnly(row) && from_archive.count(row["sleep_day"].asString()))) sorted.push_back(row);
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a["sleep_day"].asString() > b["sleep_day"].asString(); });
        rows = Json::Value(Json::arrayValue);
        for (int i = std::max(0, offset); i < static_cast<int>(sorted.size()) && static_cast<int>(rows.size()) < limit; ++i) rows.append(sorted[i]);
    }
    return rows;
}

Json::Value QueryService::getSessionDetail(const std::string& date) {
    // SDD-026 as amended 2026-09-13: a session card shows its own recorded
    // span and its own index, the parser's events over that span. The cards
    // add up to the night the list and the dashboard show, which is the sum
    // of the same spans. The STR's Duration is not shared out over them any
    // more: it lags a live night by everything since the last mask-off.
    std::string q_sessions =
        "SELECT s.id, s.session_start, s.session_end,"
        " s.duration_seconds,"
        " " + sql::round("s.duration_seconds / 3600.0", 2, dt_) + " as duration_hours,"
        " " + sql::round("m.ahi", 2, dt_) + " as ahi,"
        // SDD-024. Per SESSION here, not per night: this endpoint returns each
        // session of the sleep day and the detail page merges them, so the kind
        // has to arrive on the same rows the numbers do.
        " COALESCE(m.index_kind, 'ahi') as index_kind,"
        " m.total_events, m.obstructive_apneas, m.central_apneas,"
        " m.hypopneas, m.reras, m.clear_airway_apneas,"
        // Issue #54: with the typed counts above, the numerator of the night's
        // AHI (sql::nightAhi), which the page computes when it merges sessions.
        " m.unclassified_apneas,"
        " m.avg_event_duration, m.max_event_duration, m.time_in_apnea_percent,"
        " m.avg_spo2, m.min_spo2, m.spo2_drops, m.odi,"
        " m.avg_heart_rate, m.min_heart_rate, m.max_heart_rate,"
        " COALESCE(d.mode, 0) as therapy_mode,"
        // SDD-077 D1: where the session's files came from, so a night says
        // whether it is the card's or built from a Bluetooth stream. 'card'
        // when any file is the card's; NULL when no file is recorded.
        " (SELECT CASE WHEN SUM(CASE WHEN COALESCE(f.source, 'card') = 'card' THEN 1 ELSE 0 END) > 0"
        "              THEN 'card' ELSE MIN(f.source) END"
        "    FROM cpap_session_files f WHERE f.session_id = s.id) as source"
        " FROM cpap_sessions s"
        " LEFT JOIN cpap_session_metrics m ON m.session_id = s.id"
        " LEFT JOIN cpap_daily_summary d ON d.device_id = s.device_id"
        " AND d.record_date = " + sql::sleepDay("s.session_start", dt_) +
        " WHERE s.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " = " + sql::castDate(2, dt_) +
        " ORDER BY s.session_start";

    auto sessions = query(q_sessions, {device_id_, date});

    // SDD-085 D4: a night that is only a prisma's Bluetooth summary answers
    // with that summary as its one row: usage and the machine's figures, no
    // index (NULL), no events, and night_source saying what it is.
    // SDD-106 D2: so does a day only the machine's STR holds, with the
    // machine's own index (Q1) and its leak in L/min.
    if (sessions.empty()) {
        const auto p = query(
            "SELECT record_date as sleep_day,"
            " " + sql::round("duration_minutes * 60.0", 0, dt_) + " as duration_seconds,"
            " " + sql::round("duration_minutes / 60.0", 2, dt_) + " as duration_hours,"
            // The leak is the machine's own figure (leak_raw_*), unit not confirmed.
            " mask_press_50, mask_press_95, mask_press_max, leak_raw_50, leak_raw_95, leak_raw_max, resp_rate_50,"
            " mask_events,"
            " CASE WHEN " + isPrisma("cpap_daily_summary") + " THEN 'prisma_ble' ELSE 'str' END as night_source,"
            " " + sql::round("ahi", 2, dt_) + " as ahi_machine, COALESCE(index_kind, 'ahi') as index_kind_machine,"
            " oai, cai, hi, uai, rin, leak_50, leak_95, leak_max"
            " FROM cpap_daily_summary WHERE device_id = " + sql::param(1, dt_) +
            " AND record_date = " + sql::castDate(2, dt_) + " AND " + summaryOnlyDay("cpap_daily_summary"),
            {device_id_, date});
        if (!p.empty()) {
            Json::Value row = p[0];
            const bool str = row.get("night_source", "").asString() == "str";
            row["session_start"] = Json::nullValue;
            row["session_end"] = Json::nullValue;
            row["ahi"] = str ? row["ahi_machine"] : Json::Value(Json::nullValue);
            row["index_kind"] = str ? row["index_kind_machine"] : Json::Value("ungraded");
            row.removeMember("ahi_machine");
            row.removeMember("index_kind_machine");
            if (!str)
                for (const char* k : {"oai", "cai", "hi", "uai", "rin", "leak_50", "leak_95", "leak_max"})
                    row.removeMember(k);
            row["total_events"] = Json::nullValue;
            row["summary_only"] = true;
            row["events"] = Json::Value(Json::arrayValue);
            row["night_state"] = "complete";
            row["clock_shift_s"] = 0;
            Json::Value out(Json::arrayValue);
            out.append(row);
            return out;
        }
    }

    // For each session, fetch its events
    Json::Value result(Json::arrayValue);
    for (const auto& sj : sessions) {
        Json::Value row = sj;
        row["clock_shift_s"] = static_cast<Json::Int64>(clockShiftOf(sj.get("session_start", "").asString()));
        std::string session_id = sj.get("id", "").asString();
        if (!session_id.empty()) {
            std::string q_events =
                "SELECT event_type, event_timestamp, duration_seconds, details"
                " FROM cpap_events WHERE session_id = " + sql::param(1, dt_) +
                " ORDER BY event_timestamp";
            row["events"] = eventDurationKnown(query(q_events, {session_id}));
        } else {
            row["events"] = Json::Value(Json::arrayValue);
        }
        result.append(row);
    }

    // SDD-008: carry the same night_state the sessions list shows, so the
    // detail page's LIVE banner cannot disagree with the list. The ledger's
    // str_day and the requested date name the same night; only punctuation
    // differs.
    std::string key = date;
    key.erase(std::remove_if(key.begin(), key.end(),
                             [](unsigned char c) { return !std::isdigit(c); }),
              key.end());
    if (key.size() > 8) key.resize(8);

    const char* state = nullptr;
    for (const auto& f : db_->listSyncFolders()) {
        if (!f.str_day.empty() && f.str_day == key) {
            state = nightStateString(
                nightState(f, nightHourPassed(nightHourStates(*db_, device_id_), f.date_folder)));
            break;
        }
    }
    if (!state) {
        // No ledger row (local source, or a night predating the ledger): fall
        // back to the open-session test, matching getSessions.
        bool open = false;
        for (const auto& row : result) {
            if (!row.isMember("session_end") || row["session_end"].isNull() ||
                row["session_end"].asString().empty()) {
                open = true;
                break;
            }
        }
        // Issues #212, #214: a Bluetooth night not ended by the machine's Summary.
        bool ble_open = false;
        if (!open)
            for (const auto& n : as11OpenNights(*db_, device_id_)) ble_open = ble_open || n.date_folder == key;
        state = open ? "live" : ble_open ? "partial" : "complete";
    }
    for (auto& row : result) row["night_state"] = state;

    const auto archive = archive_chart::load(AppConfig::dataDir(), device_id_);
    const auto day = archive_chart::day(archive, date);
    if (!day.isNull() && !archive_chart::removed(date, db_->removedNights(device_id_))) {
        if (result.empty()) {
            const auto summaries = query("SELECT record_date AS sleep_day, duration_minutes_str, ahi_str FROM cpap_daily_summary WHERE device_id = " + sql::param(1, dt_) + " AND record_date = " + sql::castDate(2, dt_), {device_id_, date});
            if (!summaries.empty()) {
                const auto row = archive_chart::summaryRow(summaries[0], day);
                if (!row.isNull()) result.append(row);
            }
        }
        for (auto& row : result) row["archive_chart_available"] = true;
    }
    return result;
}

Json::Value QueryService::getDailySummary(const std::string& start, const std::string& end) {
    std::string q =
        "SELECT record_date, duration_minutes, ahi, hi, ai, oai, cai, uai, rin,"
        // SDD-024. This endpoint feeds the charts, the summaries and the PDF
        // report, so the kind has to travel with the number here too — and
        // annotateIndex() below reads it off the row to decide whether the AHI
        // term is scorable at all.
        " COALESCE(index_kind, 'ahi') as index_kind,"
        " leak_50, leak_95, leak_max,"
        " mask_press_50, mask_press_95, mask_press_max,"
        // Issue #56: the pressure the machine delivered. NULL on a night
        // without PLD minutes, where the consumers fall back to mask pressure.
        " therapy_press_50, therapy_press_95, therapy_press_max,"
        " spo2_50, spo2_95,"
        " resp_rate_50, tid_vol_50, min_vent_50,"
        " mode, epr_level, pressure_setting,"
        // SDD-026: the machine's own copy rides along for the STR panel.
        " ahi_str, hi_str, ai_str, oai_str, cai_str, uai_str, rin_str,"
        " duration_minutes_str, index_source"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::castDate(2, dt_) +
        " AND record_date <= " + sql::castDate(3, dt_) +
        " ORDER BY record_date";

    auto rows = query(q, {device_id_, start, end});
    for (auto& row : rows) annotateIndex(row);  // SDD-019
    return rows;
}

namespace {

// One night as the comparison shows it.
Json::Value nightJson(const derived_nights::Night& n,
                      const std::map<int64_t, std::string>& starts) {
    Json::Value j(Json::objectValue);
    j["label"] = n.label;
    j["start"] = n.start;
    j["end"] = n.end;
    j["hours"] = std::round(n.hours() * 100.0) / 100.0;
    j["events"] = static_cast<Json::Int64>(n.ah_events);
    if (const auto a = n.ahi()) j["ahi"] = *a; else j["ahi"] = Json::nullValue;
    Json::Value ss(Json::arrayValue);
    for (const auto id : n.session_ids) {
        Json::Value one(Json::objectValue);
        one["id"] = static_cast<Json::Int64>(id);
        const auto it = starts.find(id);
        one["start"] = it == starts.end() ? std::string() : it->second;
        ss.append(one);
    }
    j["sessions"] = ss;
    return j;
}

std::string shiftDate(const std::string& ymd, int days) {
    const auto s = derived_nights::wallSeconds(ymd);
    return s ? derived_nights::wallString(*s + days * 86400).substr(0, 10) : ymd;
}

}  // namespace

Json::Value QueryService::getNightComparison(const std::string& start, const std::string& end,
                                             double gap_hours) {
    namespace dn = derived_nights;
    if (!dn::wallSeconds(start) || !dn::wallSeconds(end))
        throw std::invalid_argument("start and end are dates, YYYY-MM-DD");
    if (!(gap_hours >= 0.25 && gap_hours <= 24.0))
        throw std::invalid_argument("gap_hours is between 0.25 and 24");
    // The sessions the daily summary counts (those with metrics), a day either
    // side of the range, so a night that starts the evening before [start] or
    // runs past [end] is whole when it's grouped.
    const std::string q =
        "SELECT s.id, s.session_start, s.session_end, s.duration_seconds,"
        " (COALESCE(m.obstructive_apneas, 0) + COALESCE(m.central_apneas, 0)"
        " + COALESCE(m.clear_airway_apneas, 0) + COALESCE(m.unclassified_apneas, 0)"
        " + COALESCE(m.hypopneas, 0)) AS ah_events"
        " FROM cpap_sessions s JOIN cpap_session_metrics m ON m.session_id = s.id"
        " WHERE s.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " >= " + sql::castDate(2, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " <= " + sql::castDate(3, dt_) +
        " ORDER BY s.session_start";
    const auto rows = query(q, {device_id_, shiftDate(start, -1), shiftDate(end, 1)});

    std::vector<dn::Session> sessions;
    std::map<int64_t, std::string> starts;
    const auto num = [](const Json::Value& v) -> int64_t {
        if (v.isNull()) return 0;
        if (v.isNumeric()) return v.asInt64();
        try { return static_cast<int64_t>(std::stod(v.asString())); } catch (...) { return 0; }
    };
    for (const auto& r : rows) {
        dn::Session s;
        s.id = num(r["id"]);
        s.start = r["session_start"].isNull() ? "" : r["session_start"].asString();
        s.end = r["session_end"].isNull() ? "" : r["session_end"].asString();
        s.duration_s = num(r["duration_seconds"]);
        s.ah_events = num(r["ah_events"]);
        if (const auto w = dn::wallSeconds(s.start)) starts[s.id] = dn::wallString(*w);
        sessions.push_back(std::move(s));
    }

    const auto noon = dn::byNoon(sessions);
    const auto derived = dn::byGap(sessions, static_cast<int64_t>(gap_hours * 3600.0));
    const auto inRange = [&](const std::string& label) { return label >= start && label <= end; };

    std::map<std::string, std::vector<int64_t>> noon_ids;
    for (const auto& n : noon) noon_ids[n.label] = n.session_ids;

    Json::Value out(Json::objectValue);
    out["start"] = start;
    out["end"] = end;
    out["gap_hours"] = gap_hours;
    Json::Value jn(Json::arrayValue), jd(Json::arrayValue);
    int noon_count = 0, derived_count = 0, regrouped = 0, crossing = 0, shared = 0;
    for (const auto& n : noon) {
        if (!inRange(n.label)) continue;
        jn.append(nightJson(n, starts));
        ++noon_count;
    }
    for (const auto& n : derived) {
        if (!inRange(n.label)) continue;
        Json::Value j = nightJson(n, starts);
        const auto it = noon_ids.find(n.label);
        const bool same = it != noon_ids.end() && it->second == n.session_ids;
        j["same_as_noon"] = same;
        j["crosses_noon"] = n.crosses_noon;
        j["shared_label"] = n.shared_label;
        jd.append(j);
        ++derived_count;
        regrouped += !same;
        crossing += n.crosses_noon;
        shared += n.shared_label;
    }
    out["noon"] = jn;
    out["derived"] = jd;
    Json::Value sum(Json::objectValue);
    sum["noon_nights"] = noon_count;
    sum["derived_nights"] = derived_count;
    sum["regrouped"] = regrouped;          // derived nights that aren't one of today's as they stand
    sum["crosses_noon"] = crossing;        // ... of which today's rule cuts through
    sum["shared_label"] = shared;          // ... that share a date with another derived night
    out["summary"] = sum;
    return out;
}

Json::Value QueryService::getMyAirComparison(const std::string& start, const std::string& end) {
    // Every night EITHER side knows about, not just ours.
    //
    // This was a LEFT JOIN from our side, which quietly produced nothing at all
    // for a user whose only data is myAir: 56 nights stored, and an empty table.
    // The reverse case matters just as much and was already handled, so the
    // honest shape is the union of both.
    //
    // Built as a UNION subquery rather than a FULL OUTER JOIN because MySQL has
    // no FULL OUTER JOIN and SQLite only gained one in 3.39, while UNION works
    // everywhere. Same reason the rest of this file hand-writes dialect-safe SQL.
    //
    // No device_id on the myAir side: cpap_myair_records is account-level,
    // because myAir has one patient and one machine per account.
    const std::string q =
        "SELECT x.record_date,"
        " d.duration_minutes, d.ahi, d.leak_95, d.mask_events,"
        // SDD-024. Ours only: the myAir column beside it is always a true AHI,
        // because myAir exists only for ResMed machines.
        " COALESCE(d.index_kind, 'ahi') as index_kind,"
        " m.total_usage_min, m.sleep_score, m.usage_score, m.ahi_score,"
        " m.mask_score, m.leak_score, m.ahi AS myair_ahi, m.mask_pair_count,"
        " m.leak_percentile, m.has_data"
        " FROM ("
        "   SELECT record_date FROM cpap_daily_summary"
        "    WHERE device_id = " + sql::param(1, dt_) +
        "      AND record_date >= " + sql::castDate(2, dt_) +
        "      AND record_date <= " + sql::castDate(3, dt_) +
        "   UNION"
        "   SELECT record_date FROM cpap_myair_records"
        "    WHERE record_date >= " + sql::castDate(4, dt_) +
        "      AND record_date <= " + sql::castDate(5, dt_) +
        " ) x"
        " LEFT JOIN cpap_daily_summary d"
        "   ON d.record_date = x.record_date AND d.device_id = " + sql::param(6, dt_) +
        " LEFT JOIN cpap_myair_records m ON m.record_date = x.record_date"
        " ORDER BY x.record_date DESC";

    auto rows = query(q, {device_id_, start, end, start, end, device_id_});

    Json::Value out(Json::arrayValue);
    for (auto& row : rows) {
        annotateIndex(row);  // our own index, so both sides are on the row

        // Whether WE have this night at all. A myAir-only user has none of them,
        // and the row still belongs in the table: it is their data.
        const bool ours_present = jopt(row, "duration_minutes").has_value();
        row["ours_present"] = ours_present;

        // has_data is the difference between "ResMed scored this night badly"
        // and "ResMed has never heard of this night". Reporting the second as
        // zeroes would invent a run of terrible nights that did not happen.
        const auto has = jopt(row, "has_data");
        const bool myair_present = has.has_value() && *has > 0.5;
        row["myair_present"] = myair_present;

        // A date NEITHER side knows anything about is not a night. ResMed returns
        // a zero row for every date in the months it serves, so on a machine
        // whose modem reports rarely that is most of them; without this the table
        // is dozens of rows saying nothing happened, and the handful of real
        // nights are lost in it.
        if (!ours_present && !myair_present) continue;

        if (!myair_present) {
            // Nothing to subtract from. Null, never zero: zero would read as
            // "the two agree exactly", which is the opposite of the truth.
            row["usage_delta_min"] = Json::nullValue;
            row["ahi_delta"] = Json::nullValue;
            row["leak_delta"] = Json::nullValue;
        } else {
            // Ours minus theirs, so a positive number always means we report
            // more. Each delta needs BOTH sides, which a myAir-only night lacks.
            const auto our_min = jopt(row, "duration_minutes");
            const auto their_min = jopt(row, "total_usage_min");
            if (our_min && their_min) row["usage_delta_min"] = *our_min - *their_min;
            else row["usage_delta_min"] = Json::nullValue;

            const auto our_ahi = jopt(row, "ahi");
            const auto their_ahi = jopt(row, "myair_ahi");
            if (our_ahi && their_ahi) row["ahi_delta"] = *our_ahi - *their_ahi;
            else row["ahi_delta"] = Json::nullValue;

            const auto our_leak = jopt(row, "leak_95");
            const auto their_leak = jopt(row, "leak_percentile");
            if (our_leak && their_leak) row["leak_delta"] = *our_leak - *their_leak;
            else row["leak_delta"] = Json::nullValue;
        }
        out.append(row);
    }
    return out;
}

Json::Value QueryService::getTrend(const std::string& metric, int days) {
    std::string columns;
    if (metric == "ahi")           columns = "record_date, ahi, hi, ai, oai, cai";
    else if (metric == "pressure") columns = "record_date, mask_press_50, mask_press_95, mask_press_max,"
                                             " therapy_press_50, therapy_press_95, therapy_press_max";
    else if (metric == "leak")     columns = "record_date, leak_50, leak_95, leak_max";
    else if (metric == "spo2")     columns = "record_date, spo2_50, spo2_95";
    else if (metric == "hr")       columns = "record_date, resp_rate_50";
    else if (metric == "duration") columns = "record_date, duration_minutes";
    else if (metric == "events")  columns = "record_date, oai, cai, hi, rin";
    else if (metric == "respiratory") columns = "record_date, resp_rate_50, tid_vol_50, min_vent_50";
    else if (metric == "csr")    columns = "record_date, csr";
    else if (metric == "epr")    columns = "record_date, epr_level";
    else {
        Json::Value err;
        err["error"] = "Unknown metric. Use: ahi, pressure, leak, spo2, hr, duration";
        return err;
    }

    std::string q = "SELECT " + columns + " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::currentDateMinus(days, dt_) +
        " ORDER BY record_date";

    return query(q, {device_id_});
}

Json::Value QueryService::getStatistics(const std::string& start, const std::string& end) {
    std::string q =
        "SELECT COUNT(*) as total_nights,"
        " " + sql::round("AVG(ahi)", 2, dt_) + " as avg_ahi,"
        " " + sql::round("MIN(ahi)", 2, dt_) + " as min_ahi,"
        " " + sql::round("MAX(ahi)", 2, dt_) + " as max_ahi,"
        // SDD-024. One kind for the whole reporting period, by the same
        // MAX-over-text rule the night and session aggregates use: 'ungraded'
        // sorts after 'ahi', so a range containing ANY ungraded night reports
        // as ungraded. A range that mixes machines cannot honestly average the
        // two into one "Average AHI", and the weaker claim is the true one.
        " MAX(COALESCE(index_kind, 'ahi')) as index_kind,"
        " " + sql::round("AVG(duration_minutes)", 1, dt_) + " as avg_duration_min,"
        " " + sql::round("AVG(leak_95)", 1, dt_) + " as avg_leak_95,"
        // Issue #56: the machine's pressure, night by night; mask pressure
        // only on a night that has no therapy pressure.
        " " + sql::round("AVG(COALESCE(therapy_press_95, mask_press_95))", 1, dt_) + " as avg_pressure_95,"
        " " + sql::round("AVG(spo2_50)", 1, dt_) + " as avg_spo2,"
        " " + sql::round(
            "SUM(CASE WHEN duration_minutes >= 240 THEN 1 ELSE 0 END) * 100.0 / NULLIF(COUNT(*), 0)",
            1, dt_) + " as compliance_pct,"
        " SUM(duration_minutes) as total_therapy_minutes"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::castDate(2, dt_) +
        " AND record_date <= " + sql::castDate(3, dt_);

    Json::Value rows = query(q, {device_id_, start, end});

    // Issue #218: the spread of the nightly AHI, worked out here and not in
    // SQL. The engines disagree (PostgreSQL's STDDEV is the sample's, MySQL's
    // the population's, SQLite has none, which the report printed as 0.0).
    // The sample standard deviation, as the assistant's get_statistics gives
    // it, so the two never show different numbers for the same nights. Null
    // with fewer than two nights that have an AHI: there is no spread to state.
    std::vector<double> ahi;
    for (const auto& r : query(
             "SELECT ahi FROM cpap_daily_summary WHERE device_id = " + sql::param(1, dt_) +
                 " AND record_date >= " + sql::castDate(2, dt_) +
                 " AND record_date <= " + sql::castDate(3, dt_) + " AND ahi IS NOT NULL",
             {device_id_, start, end})) {
        const Json::Value& v = r["ahi"];
        if (v.isNumeric()) ahi.push_back(v.asDouble());
        else if (v.isString() && !v.asString().empty()) {
            try { ahi.push_back(std::stod(v.asString())); } catch (...) {}
        }
    }
    if (rows.isArray() && rows.size() > 0) {
        const auto sd = sampleStddev(ahi);
        rows[0]["stddev_ahi"] = sd ? Json::Value(std::round(*sd * 100.0) / 100.0) : Json::Value(Json::nullValue);
    }
    return rows;
}

std::optional<double> sampleStddev(const std::vector<double>& values) {
    if (values.size() < 2) return std::nullopt;
    // Welford: one pass, steady for values of any size.
    double mean = 0, m2 = 0;
    std::size_t n = 0;
    for (const double v : values) {
        ++n;
        const double d = v - mean;
        mean += d / static_cast<double>(n);
        m2 += d * (v - mean);
    }
    return std::sqrt(m2 / static_cast<double>(n - 1));
}

Json::Value QueryService::getSummaries(const std::string& period, int limit) {
    std::string q =
        "SELECT id, period, range_start, range_end, nights_count,"
        " avg_ahi, avg_usage_hours, compliance_pct, summary_text, source, created_at"   // SDD-013
        " FROM cpap_summaries"
        " WHERE device_id = " + sql::param(1, dt_);

    std::vector<std::string> params = {device_id_};
    if (!period.empty()) {
        q += " AND period = " + sql::param(2, dt_);
        params.push_back(period);
    }
    q += " ORDER BY created_at DESC LIMIT " + std::to_string(limit);

    return query(q, params);
}

static double jdouble(const Json::Value& obj, const char* key) {
    auto v = obj.get(key, Json::nullValue);
    if (v.isNull()) return 0;
    if (v.isDouble() || v.isInt()) return v.asDouble();
    if (v.isString()) { try { return std::stod(v.asString()); } catch (...) {} }
    return 0;
}

Json::Value QueryService::getInsights(int days) {
    std::string q =
        "SELECT record_date, duration_minutes, ahi, hi, ai, oai, cai, uai, rin,"
        " COALESCE(csr, 0) as csr,"
        " mask_press_50, mask_press_95, mask_press_max,"
        " therapy_press_50, therapy_press_95, therapy_press_max,"
        " leak_50, leak_95, leak_max,"
        " spo2_50, spo2_95,"
        " resp_rate_50, tid_vol_50, min_vent_50,"
        " COALESCE(mode, 0) as mode, epr_level, pressure_setting"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::currentDateMinus(days, dt_) +
        " ORDER BY record_date";

    auto rows = query(q, {device_id_});

    std::vector<STRDailyRecord> records;
    for (const auto& r : rows) {
        STRDailyRecord rec;
        rec.device_id = device_id_;
        std::string date_str = r.get("record_date", "").asString();
        if (date_str.size() >= 10) {
            std::tm tm{};
            tm.tm_year = std::stoi(date_str.substr(0, 4)) - 1900;
            tm.tm_mon  = std::stoi(date_str.substr(5, 2)) - 1;
            tm.tm_mday = std::stoi(date_str.substr(8, 2));
            tm.tm_hour = 12;
            rec.record_date = wall::point(wall::labelOf(tm));   // a label (SDD-074 D4)
        }
        rec.duration_minutes = jdouble(r, "duration_minutes");
        rec.ahi = jdouble(r, "ahi");
        rec.hi = jdouble(r, "hi");
        rec.ai = jdouble(r, "ai");
        rec.oai = jdouble(r, "oai");
        rec.cai = jdouble(r, "cai");
        rec.uai = jdouble(r, "uai");
        rec.rin = jdouble(r, "rin");
        rec.csr = jdouble(r, "csr");
        // Issue #56: the insights speak of the machine's pressure ("Machine
        // median pressure moved from..."), so they get the therapy pressure
        // wherever the night has one, the mask's only where it does not.
        rec.mask_press_50 = machinePressure(r, "50");
        rec.mask_press_95 = machinePressure(r, "95");
        rec.mask_press_max = machinePressure(r, "max");
        rec.leak_50 = jdouble(r, "leak_50");
        rec.leak_95 = jdouble(r, "leak_95");
        rec.leak_max = jdouble(r, "leak_max");
        rec.spo2_50 = jdouble(r, "spo2_50");
        rec.spo2_95 = jdouble(r, "spo2_95");
        rec.resp_rate_50 = jdouble(r, "resp_rate_50");
        rec.tid_vol_50 = jdouble(r, "tid_vol_50");
        rec.min_vent_50 = jdouble(r, "min_vent_50");
        rec.mode = static_cast<int>(jdouble(r, "mode"));
        rec.epr_level = jdouble(r, "epr_level");
        rec.pressure_setting = jdouble(r, "pressure_setting");
        records.push_back(rec);
    }

    auto insights = InsightsEngine::analyze(records);
    return InsightsEngine::toJson(insights);
}

Json::Value QueryService::getSessionSignals(const std::string& date) {
    // Join breathing_summary + calculated_metrics for per-minute signal data.
    //
    // Issue #56: b.avg/min/max_pressure is the pressure MEASURED at the mask
    // (the high-resolution waveform), which with EPR drops by up to the EPR
    // level on every breath out. c.therapy_pressure is the pressure the machine
    // delivered (the card's PLD Press, per minute), the same source the night's
    // therapy_press_50/95/max are computed from. The session page plots the
    // therapy pressure and the mask's as its own line.
    std::string q =
        "SELECT b.timestamp,"
        " b.avg_flow_rate, b.max_flow_rate, b.min_flow_rate,"
        " b.avg_pressure, b.max_pressure, b.min_pressure,"
        " c.respiratory_rate, c.tidal_volume, c.minute_ventilation,"
        " c.ie_ratio, c.flow_limitation, c.leak_rate,"
        " c.mask_pressure, c.epr_pressure, c.snore_index, c.target_ventilation,"
        " c.therapy_pressure"
        " FROM cpap_sessions s"
        " JOIN cpap_breathing_summary b ON b.session_id = s.id"
        " LEFT JOIN cpap_calculated_metrics c ON c.session_id = s.id AND c.timestamp = b.timestamp"
        " WHERE s.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " = " + sql::castDate(2, dt_) +
        " ORDER BY b.timestamp";

    auto rows = query(q, {device_id_, date});

    // Convert row-oriented to column-oriented for Chart.js
    Json::Value result;
    Json::Value timestamps(Json::arrayValue);
    Json::Value flow_avg(Json::arrayValue), flow_max(Json::arrayValue), flow_min(Json::arrayValue);
    Json::Value press_avg(Json::arrayValue), press_max(Json::arrayValue), press_min(Json::arrayValue);
    Json::Value rr(Json::arrayValue), tv(Json::arrayValue), mv(Json::arrayValue);
    Json::Value ie(Json::arrayValue), fl(Json::arrayValue), leak(Json::arrayValue);
    Json::Value mask_press(Json::arrayValue), epr_press(Json::arrayValue), snore(Json::arrayValue), tgt_vent(Json::arrayValue);
    Json::Value therapy_press(Json::arrayValue);

    for (const auto& r : rows) {
        timestamps.append(r.get("timestamp", Json::nullValue));
        flow_avg.append(r.get("avg_flow_rate", Json::nullValue));
        flow_max.append(r.get("max_flow_rate", Json::nullValue));
        flow_min.append(r.get("min_flow_rate", Json::nullValue));
        press_avg.append(r.get("avg_pressure", Json::nullValue));
        press_max.append(r.get("max_pressure", Json::nullValue));
        press_min.append(r.get("min_pressure", Json::nullValue));
        rr.append(r.get("respiratory_rate", Json::nullValue));
        tv.append(r.get("tidal_volume", Json::nullValue));
        mv.append(r.get("minute_ventilation", Json::nullValue));
        ie.append(r.get("ie_ratio", Json::nullValue));
        fl.append(r.get("flow_limitation", Json::nullValue));
        leak.append(r.get("leak_rate", Json::nullValue));
        mask_press.append(r.get("mask_pressure", Json::nullValue));
        epr_press.append(r.get("epr_pressure", Json::nullValue));
        snore.append(r.get("snore_index", Json::nullValue));
        tgt_vent.append(r.get("target_ventilation", Json::nullValue));
        therapy_press.append(r.get("therapy_pressure", Json::nullValue));
    }

    result["timestamps"] = timestamps;
    result["flow_avg"] = flow_avg;
    result["flow_max"] = flow_max;
    result["flow_min"] = flow_min;
    result["pressure_avg"] = press_avg;
    result["pressure_max"] = press_max;
    result["pressure_min"] = press_min;
    result["respiratory_rate"] = rr;
    result["tidal_volume"] = tv;
    result["minute_ventilation"] = mv;
    result["ie_ratio"] = ie;
    result["flow_limitation"] = fl;
    result["leak_rate"] = leak;
    result["mask_pressure"] = mask_press;
    result["epr_pressure"] = epr_press;
    result["snore_index"] = snore;
    result["target_ventilation"] = tgt_vent;
    result["therapy_pressure"] = therapy_press;
    const auto archive = archive_chart::load(AppConfig::dataDir(), device_id_);
    const auto day = archive_chart::day(archive, date);
    if (!day.isNull() && !archive_chart::removed(date, db_->removedNights(device_id_))) return archive_chart::mergeSignals(result, day);
    return result;
}

Json::Value QueryService::getSessionVitals(const std::string& date, int interval) {
    if (interval < 1) interval = 30;

    std::string bucket_expr;
    switch (dt_) {
        case DbType::POSTGRESQL:
            bucket_expr =
                "date_trunc('minute', v.timestamp) + "
                "(FLOOR(EXTRACT(SECOND FROM v.timestamp) / " + std::to_string(interval) +
                ") * " + std::to_string(interval) + ") * INTERVAL '1 second'";
            break;
        case DbType::MYSQL:
            bucket_expr =
                "DATE_FORMAT(v.timestamp, '%Y-%m-%d %H:%i:00') + INTERVAL "
                "(FLOOR(SECOND(v.timestamp) / " + std::to_string(interval) +
                ") * " + std::to_string(interval) + ") SECOND";
            break;
        case DbType::SQLITE:
            bucket_expr =
                "strftime('%Y-%m-%d %H:%M:', v.timestamp) || "
                "printf('%02d', (CAST(strftime('%S', v.timestamp) AS INTEGER) / " +
                std::to_string(interval) + ") * " + std::to_string(interval) + ")";
            break;
    }

    std::string q =
        "SELECT " + bucket_expr + " AS bucket,"
        " " + sql::round("AVG(v.spo2)", 1, dt_) + " as spo2,"
        " MIN(v.spo2) as spo2_min,"
        " " + sql::round("AVG(v.heart_rate)", 0, dt_) + " as heart_rate,"
        " MIN(v.heart_rate) as hr_min, MAX(v.heart_rate) as hr_max"
        " FROM cpap_sessions s"
        " JOIN cpap_vitals v ON v.session_id = s.id"
        " WHERE s.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " = " + sql::castDate(2, dt_) +
        " AND v.spo2 > 0"
        " GROUP BY bucket ORDER BY bucket";

    auto rows = query(q, {device_id_, date});

    // Column-oriented
    Json::Value result;
    Json::Value timestamps(Json::arrayValue);
    Json::Value spo2(Json::arrayValue), spo2_min(Json::arrayValue);
    Json::Value hr(Json::arrayValue), hr_min(Json::arrayValue), hr_max(Json::arrayValue);

    for (const auto& r : rows) {
        timestamps.append(r.get("bucket", Json::nullValue));
        spo2.append(r.get("spo2", Json::nullValue));
        spo2_min.append(r.get("spo2_min", Json::nullValue));
        hr.append(r.get("heart_rate", Json::nullValue));
        hr_min.append(r.get("hr_min", Json::nullValue));
        hr_max.append(r.get("hr_max", Json::nullValue));
    }

    result["timestamps"] = timestamps;
    result["spo2"] = spo2;
    result["spo2_min"] = spo2_min;
    result["heart_rate"] = hr;
    result["hr_min"] = hr_min;
    result["hr_max"] = hr_max;
    return result;
}

Json::Value QueryService::getSessionEvents(const std::string& date) {
    std::string q =
        "SELECT e.event_type, e.event_timestamp, e.duration_seconds, e.details"
        " FROM cpap_sessions s"
        " JOIN cpap_events e ON e.session_id = s.id"
        " WHERE s.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " = " + sql::castDate(2, dt_) +
        " ORDER BY e.event_timestamp";

    return eventDurationKnown(query(q, {device_id_, date}));
}

Json::Value QueryService::getEvents(const std::string& start, const std::string& end,
                                    const std::vector<std::string>& types,
                                    int min_duration, int limit, int offset) {
    // SDD-009: the cross-night event search behind /api/events. Clauses are
    // appended in the same order their parameters are pushed, which is what
    // keeps the '?' dialects aligned with the parameter vector.
    std::vector<std::string> params;
    int idx = 1;

    std::string q =
        "SELECT e.event_type, e.event_timestamp, e.duration_seconds, e.details,"
        " " + sql::sleepDay("s.session_start", dt_) + " as sleep_day"
        " FROM cpap_events e"
        " JOIN cpap_sessions s ON s.id = e.session_id"
        " WHERE s.device_id = " + sql::param(idx++, dt_);
    params.push_back(device_id_);

    if (!start.empty()) {
        q += " AND " + sql::sleepDay("s.session_start", dt_) +
             " >= " + sql::castDate(idx++, dt_);
        params.push_back(start);
    }
    if (!end.empty()) {
        q += " AND " + sql::sleepDay("s.session_start", dt_) +
             " <= " + sql::castDate(idx++, dt_);
        params.push_back(end);
    }
    if (!types.empty()) {
        q += " AND e.event_type IN (";
        for (size_t i = 0; i < types.size(); ++i) {
            if (i) q += ", ";
            q += sql::param(idx++, dt_);
            params.push_back(types[i]);
        }
        q += ")";
    }
    if (min_duration > 0) {
        q += " AND e.duration_seconds >= " + std::to_string(min_duration);
    }

    q += " ORDER BY e.event_timestamp DESC"
         " LIMIT " + std::to_string(limit) +
         " OFFSET " + std::to_string(offset);

    return eventDurationKnown(query(q, params));
}

Json::Value QueryService::getSessionBreaths(const std::string& date) {
    std::string q =
        "SELECT b.onset, b.tidal_volume, b.inspiratory_time, b.expiratory_time, b.flow_limitation"
        " FROM cpap_sessions s"
        " JOIN cpap_breaths b ON b.session_id = s.id"
        " WHERE s.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("s.session_start", dt_) + " = " + sql::castDate(2, dt_) +
        " ORDER BY b.onset";

    // SDD-001: column-oriented, like the signals and vitals beside it. A night
    // is some 8,000 breaths, and five arrays carry them in a fraction of the
    // bytes 8,000 objects would.
    static const char* const kColumns[] = {
        "onset", "tidal_volume", "inspiratory_time", "expiratory_time", "flow_limitation"};
    Json::Value result(Json::objectValue);
    for (const char* c : kColumns) result[c] = Json::Value(Json::arrayValue);
    for (const auto& r : query(q, {device_id_, date}))
        for (const char* c : kColumns) result[c].append(r.get(c, Json::nullValue));
    return result;
}

Json::Value QueryService::getSessionOximetry(const std::string& date, int interval) {
    if (interval < 1) interval = 4;

    // A recording belongs to exactly one night, and it is the same night the
    // CPAP side would file it under: date(start - 12h). Everything else here
    // already uses that rule (sql::sleepDay), so the oximetry chart lines up
    // with the therapy chart for free.
    //
    // This used to match "this day OR the next day" against cpap_session_date
    // AND against four filename LIKE patterns, on the theory that the ring
    // labels a night with the morning's date. Nothing then narrowed it back
    // down, so EVERY session was returned for two consecutive nights: one CSV
    // import showed the identical trace on both, which is what an owner
    // reported. The night is derivable from start_time, so derive it instead
    // of guessing from a filename.
    std::string sleep_day = normalizeSleepDay(date);

    std::string q =
        "SELECT s.timestamp" + std::string(dt_ == DbType::POSTGRESQL ? "::text" : "") + " AS ts,"
        " s.spo2, s.heart_rate, s.motion, s.source"
        " FROM oximetry_sessions os"
        " JOIN oximetry_samples s ON s.oximetry_session_id = os.id"
        " WHERE os.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("os.start_time", dt_) + " = " + sql::castDate(2, dt_) +
        " AND s." + std::string(dt_ == DbType::SQLITE ? "valid = 1" : "valid = true") +
        // The bridge's live stand-in, once the ring's own file for the night
        // is in, would draw the night twice.
        " AND " + sql::oxiNotSuperseded("os", dt_) +
        " ORDER BY s.timestamp";

    auto rows = query(q, {kOximetryDeviceId, sleep_day});

    Json::Value result;
    Json::Value timestamps(Json::arrayValue);
    Json::Value spo2(Json::arrayValue);
    Json::Value heart_rate(Json::arrayValue);
    Json::Value motion(Json::arrayValue);
    bool motion_available = false;

    for (const auto& r : rows) {
        if (!motion_available) {
            // Rows can carry numbers as text, and motion can be NULL.
            const Json::Value& m = r["motion"];
            const int level = m.isNumeric() ? m.asInt()
                            : m.isString()  ? std::atoi(m.asCString()) : 0;
            const Json::Value& src = r["source"];
            motion_available = recordsMovement(src.isString() ? src.asString() : "", level);
        }
        timestamps.append(r.get("ts", Json::nullValue));
        // SDD-098: a watch sample kept for its pulse has no SpO2 (0), which
        // is a gap in the line, never a 0 % reading.
        {
            const Json::Value& s = r["spo2"];
            const int pct = s.isNumeric() ? s.asInt() : s.isString() ? std::atoi(s.asCString()) : 0;
            spo2.append(pct > 0 && pct < 255 ? r["spo2"] : Json::Value(Json::nullValue));
        }
        // Validity is per field (decided 2026-11-19, SDD-078): a sample kept
        // for its SpO2 may have no pulse (0, or the ring's 0xFF), which is a
        // gap in the line, never a 0 bpm reading.
        {
            const Json::Value& h = r["heart_rate"];
            const int bpm = h.isNumeric() ? h.asInt() : h.isString() ? std::atoi(h.asCString()) : 0;
            heart_rate.append(bpm > 0 && bpm < 255 ? r["heart_rate"] : Json::Value(Json::nullValue));
        }
        motion.append(r.get("motion", Json::nullValue));
    }

    result["timestamps"] = timestamps;
    result["spo2"] = spo2;
    result["heart_rate"] = heart_rate;
    result["motion"] = motion;
    // True once the ring's own recording has movement in it. The live readings
    // do not count (see recordsMovement), so the UI can hide a movement chart
    // that would show only those.
    result["motion_available"] = motion_available;

    // SDD-078 D3: where the night's recordings came from, so the page can say
    // "Oximetry - Garmin Fenix 7X" instead of assuming a ring. One entry per
    // distinct source and device, in the order they started. A row stored
    // before the column existed and not yet backfilled reads as the ring's.
    const std::string oq =
        "SELECT COALESCE(os.source, 'o2ring') AS source, COALESCE(os.device_name, '') AS device_name,"
        " MIN(os.start_time) AS first_start"
        " FROM oximetry_sessions os"
        " WHERE os.device_id = " + sql::param(1, dt_) +
        " AND " + sql::sleepDay("os.start_time", dt_) + " = " + sql::castDate(2, dt_) +
        " AND " + sql::oxiNotSuperseded("os", dt_) +
        " GROUP BY COALESCE(os.source, 'o2ring'), COALESCE(os.device_name, '')"
        " ORDER BY first_start";
    Json::Value sources(Json::arrayValue);
    for (const auto& r : query(oq, {kOximetryDeviceId, sleep_day})) {
        Json::Value o(Json::objectValue);
        o["source"]      = r.get("source", "o2ring").asString();
        o["device_name"] = r.get("device_name", "").asString();
        sources.append(o);
    }
    result["sources"]     = sources;
    result["source"]      = sources.empty() ? Json::Value(Json::nullValue) : sources[0u]["source"];
    result["device_name"] = sources.empty() ? Json::Value(Json::nullValue) : sources[0u]["device_name"];
    return result;
}

// ---- SDD-082: the clinician and compliance reports' nights -------------------

namespace {

/// A pressure a machine can deliver, else nullopt: a 0 is a minute the machine
/// was off, and anything above 30 cmH2O is a decoding glitch, not a reading.
std::optional<double> plausiblePressure(const Json::Value& row, const char* key) {
    const auto v = jopt(row, key);
    if (v && *v > 0 && *v <= 30) return v;
    return std::nullopt;
}

double round2(double v) { return std::round(v * 100.0) / 100.0; }

/// The per-minute figures of one night from its minute rows (database rows
/// or archived points, the same four keys).
void minuteFigures(const Json::Value& minutes, Json::Value& night) {
    std::vector<double> fl;
    std::optional<double> press_min, epap_min, epap_max;
    double epap_sum = 0;
    int epap_n = 0, leak_n = 0, leak_over = 0;
    for (const auto& m : minutes) {
        if (const auto f = jopt(m, "flow_limitation")) fl.push_back(*f);
        if (const auto p = plausiblePressure(m, "therapy_pressure"))
            press_min = press_min ? std::min(*press_min, *p) : *p;
        if (const auto e = plausiblePressure(m, "epr_pressure")) {
            epap_min = epap_min ? std::min(*epap_min, *e) : *e;
            epap_max = epap_max ? std::max(*epap_max, *e) : *e;
            epap_sum += *e;
            ++epap_n;
        }
        if (const auto l = jopt(m, "leak_rate")) {
            ++leak_n;
            if (*l > 24) ++leak_over;
        }
    }
    const auto put = [&](const char* k, const std::optional<double>& v) {
        night[k] = v ? Json::Value(*v) : Json::Value(Json::nullValue);
    };
    const auto p95 = clinician::percentileCont(fl, 0.95);
    put("flow_lim_95", p95 ? std::optional<double>(round2(*p95)) : std::nullopt);
    put("press_min", press_min);
    put("epap_min", epap_min);
    put("epap_avg", epap_n ? std::optional<double>(round2(epap_sum / epap_n)) : std::nullopt);
    put("epap_max", epap_max);
    // A night with per-minute leak and no minute over the line is 0, not
    // null: the machine reported, and it was under.
    put("leak_over_24_minutes", leak_n ? std::optional<double>(leak_over) : std::nullopt);
}

}  // namespace

Json::Value QueryService::getClinicalNights(const std::string& start, const std::string& end) {
    Json::Value rows = query(
        "SELECT record_date, duration_minutes, ahi, hi, ai, oai, cai, uai, rin, csr,"
        " COALESCE(index_kind, 'ahi') AS index_kind,"
        " leak_50, leak_95, leak_max,"
        " mask_press_50, mask_press_95, mask_press_max,"
        " therapy_press_50, therapy_press_95, therapy_press_max,"
        " mode, epr_level, pressure_setting, COALESCE(family, 0) AS family,"
        " apap_min_pressure, apap_max_pressure,"
        " bl_min_epap, bl_max_ipap, bl_ps, bl_ipap, bl_epap"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) +
        " AND record_date >= " + sql::castDate(2, dt_) +
        " AND record_date <= " + sql::castDate(3, dt_) +
        " ORDER BY record_date",
        {device_id_, start, end});
    if (!rows.isArray() || rows.empty()) return Json::Value(Json::arrayValue);

    // The machine's own Large Leak flags, summed per night (null when it
    // wrote none, which a ResMed never does).
    const std::string night = sql::sleepDay("s.session_start", dt_);
    std::map<std::string, double> large_leak;
    for (const auto& r : query(
             "SELECT " + night + " AS night, SUM(e.duration_seconds) AS secs"
             " FROM cpap_sessions s JOIN cpap_events e ON e.session_id = s.id"
             " WHERE s.device_id = " + sql::param(1, dt_) +
             " AND e.event_type = 'Large Leak'"
             " AND " + night + " >= " + sql::castDate(2, dt_) +
             " AND " + night + " <= " + sql::castDate(3, dt_) +
             " GROUP BY " + night,
             {device_id_, start, end})) {
        const auto secs = jopt(r, "secs");
        if (secs) large_leak[r.get("night", "").asString().substr(0, 10)] = *secs;
    }

    const auto archive = archive_chart::load(AppConfig::dataDir(), device_id_);
    const auto removed = db_->removedNights(device_id_);
    for (auto& row : rows) {
        const std::string date = row.get("record_date", "").asString().substr(0, 10);
        row["record_date"] = date;
        Json::Value minutes = query(
            "SELECT c.flow_limitation, c.therapy_pressure, c.epr_pressure, c.leak_rate"
            " FROM cpap_sessions s JOIN cpap_calculated_metrics c ON c.session_id = s.id"
            " WHERE s.device_id = " + sql::param(1, dt_) +
            " AND " + night + " = " + sql::castDate(2, dt_),
            {device_id_, date});
        // A night whose minutes left the database lives on in the opt-in
        // archive the session page also reads.
        if (!minutes.isArray() || minutes.empty()) {
            const auto day = archive_chart::day(archive, date);
            if (!day.isNull() && !archive_chart::removed(date, removed)) minutes = day["points"];
        }
        minuteFigures(minutes, row);
        const auto it = large_leak.find(date);
        row["large_leak_minutes"] = it == large_leak.end()
            ? Json::Value(Json::nullValue)
            : Json::Value(std::round(it->second / 60.0 * 10.0) / 10.0);
    }
    return rows;
}

Json::Value QueryService::getNightsOnRecord() {
    const auto rows = query(
        "SELECT MIN(record_date) AS first_night, MAX(record_date) AS last_night"
        " FROM cpap_daily_summary"
        " WHERE device_id = " + sql::param(1, dt_) + " AND duration_minutes > 0",
        {device_id_});
    Json::Value out(Json::objectValue);
    out["first_night"] = "";
    out["last_night"] = "";
    if (rows.isArray() && !rows.empty()) {
        const auto& r = rows[0];
        if (!r["first_night"].isNull()) out["first_night"] = r["first_night"].asString().substr(0, 10);
        if (!r["last_night"].isNull()) out["last_night"] = r["last_night"].asString().substr(0, 10);
    }
    return out;
}

} // namespace hms_cpap
