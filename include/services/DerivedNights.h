#pragma once
//
// #176: a night derived from the sessions' own timestamps, beside today's
// noon-to-noon night, for comparison only (nothing here writes).
//
// Today a night is a date label: the session's start minus 12 hours
// (sql::sleepDay), so a sleep that runs through noon (a night-shift sleep from
// 06:00 to 14:00) is cut in two. The derived night is a cluster of sessions:
// sorted by start, a session joins the night before it when it starts within
// [gap] of that night's end, so a mask-off break stays inside the night and a
// sleep well apart from the last one starts another.
//
// A derived night is dated by its first session, with the same noon rule as
// today, so a night that today's rule doesn't cut keeps today's date. Two
// derived nights can share a date (a nap before a night shift, then the sleep
// after it): [shared_label] says so. How the night is dated, the gap and the
// setting that turns this on are for the design write-up on #176; this unit is
// the one place the grouping happens, so they change here.
//
// Pure: wall-clock strings in (the machine's clock, as cpap_sessions stores
// it), groups out. The figures follow the daily summary's formula
// (sql::nightIndexColumns): a night's AHI is all its apneas and hypopneas over
// the sum of its sessions' spans.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::derived_nights {

/// One stored session, as the comparison reads it.
struct Session {
    int64_t id = 0;
    std::string start;          // "YYYY-MM-DD HH:MM:SS", the machine's wall clock
    std::string end;            // may be empty: then start + duration
    int64_t duration_s = 0;     // cpap_sessions.duration_seconds
    int64_t ah_events = 0;      // apneas (all kinds) + hypopneas
};

struct Night {
    std::string label;          // "YYYY-MM-DD": its first session's start minus 12 h
    std::string start, end;     // first session's start, last session's end
    std::vector<int64_t> session_ids;
    int64_t seconds = 0;        // summed session spans (the night's hours)
    int64_t ah_events = 0;
    /// Its sessions carry more than one noon label: today's rule cuts it, and
    /// the machine's own daily summary (STR.edf) covers a different span.
    bool crosses_noon = false;
    /// Another derived night has the same label.
    bool shared_label = false;

    double hours() const { return seconds / 3600.0; }
    /// The daily summary's AHI, rounded to two places; nullopt with no hours.
    std::optional<double> ahi() const;
};

/// "YYYY-MM-DD HH:MM:SS" (a 'T' instead of the space, fractional seconds and a
/// trailing zone are tolerated, as the three engines print timestamps) to
/// seconds on the same wall clock. nullopt when it does not parse.
std::optional<int64_t> wallSeconds(const std::string& ts);

/// Seconds back to "YYYY-MM-DD HH:MM:SS".
std::string wallString(int64_t s);

/// Today's label: the date of [ts] minus 12 hours. Empty when it does not parse.
std::string noonLabel(const std::string& ts);

/// Today's nights: the sessions grouped by noonLabel of their start, in date order.
std::vector<Night> byNoon(std::vector<Session> sessions);

/// The derived nights: sessions clustered by [gap_s] between one night's end and
/// the next session's start, in time order. A session that doesn't parse is left out.
std::vector<Night> byGap(std::vector<Session> sessions, int64_t gap_s);

}  // namespace hms_cpap::derived_nights
