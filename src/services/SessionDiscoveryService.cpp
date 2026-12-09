#include "utils/TimeCompat.h"          // timegm_utc
#include "services/SessionDiscoveryService.h"
#include "clients/LocalDataSource.h"
#include "utils/ConfigManager.h"
#include "utils/FileUtils.h"
#include "utils/MachineClocks.h"
#include <algorithm>
#include <regex>
#include <map>
#include <iostream>
#include <filesystem>

namespace hms_cpap {

SessionDiscoveryService::SessionDiscoveryService(IDataSource& data_source)
    : data_source_(data_source) {}

static std::string extractSessionPrefix(const std::string& filename) {
    // Extract YYYYMMDD_HHMMSS from "20260204_001809_CSL.edf"
    static const std::regex prefix_regex(R"(^(\d{8}_\d{6})_)");
    std::smatch match;
    if (std::regex_search(filename, match, prefix_regex)) {
        return match[1].str();
    }
    return "";
}

// The card's wall clock as a label (SDD-074 D4), exactly as the parser reads
// an EDF's start in that frame, so a session's start and its events' times
// compare in one frame.
static std::chrono::system_clock::time_point parseSessionTime(const std::string& prefix) {
    // Parse "20260204_001809" → 2026-02-04 00:18:09
    if (prefix.size() != 15) {
        return {};  // Invalid format
    }

    std::tm tm = {};
    tm.tm_year = std::stoi(prefix.substr(0, 4)) - 1900;
    tm.tm_mon  = std::stoi(prefix.substr(4, 2)) - 1;
    tm.tm_mday = std::stoi(prefix.substr(6, 2));
    tm.tm_hour = std::stoi(prefix.substr(9, 2));
    tm.tm_min  = std::stoi(prefix.substr(11, 2));
    tm.tm_sec  = std::stoi(prefix.substr(13, 2));

    return wall::point(wall::labelOf(tm));
}

// Estimate when a checkpoint file STOPPED being written. Session gaps must be
// measured end-to-start (ResMed closes a session ~1h after the last file is
// CLOSED): the filename prefix only gives the block's START, so measuring
// start-to-start makes any recording block longer than the threshold look like
// a gap and phantom-splits the night (tickets 39/41: a 4h07m evening block
// followed by a 9-minute mask-off break split one night into two "sessions",
// halving durations and doubling apparent AHI).
// Two estimators: (1) BRP size — ResMed flow data runs ~6 KB/min (observed
// 5.9-6.0 across AirSense nights), so start + size/6 min approximates the end;
// (2) the file's modified time (ezShare listing FAT time / fs mtime), trusted
// only when it falls within (start, start+24h] — a copied or freshly-touched
// file whose mtime has nothing to do with therapy fails the gate and falls
// back to the size estimate.
// The card's listing stamp as a time_t in a FIXED UTC frame.
//
// timegm, never mktime. mktime resolves a LOCAL wall-clock time, and twice a
// year an hour repeats -- so two stamps genuinely an hour apart would compare
// equal. This value decides whether a file is re-downloaded, by equality, so a
// DST fold would silently skip a real append. The card's stamp is a label
// rather than a local time, and reading it in a fixed frame is what makes the
// comparison mean the same thing every day of the year.
//
// 0 when the listing gave us nothing usable, which always means fetch.
static std::time_t cardStampUtc(const EzShareFileEntry& f) {
    if (f.year < 1980 || f.month < 1 || f.month > 12 || f.day < 1 || f.day > 31)
        return 0;
    std::tm tm{};
    tm.tm_year = f.year - 1900;
    tm.tm_mon  = f.month - 1;
    tm.tm_mday = f.day;
    tm.tm_hour = f.hour;
    tm.tm_min  = f.minute;
    tm.tm_sec  = f.second;
    return timegm_utc(&tm);
}

static std::chrono::system_clock::time_point estimateCheckpointEnd(
    std::chrono::system_clock::time_point start, bool is_brp, int size_kb,
    std::chrono::system_clock::time_point mtime) {
    auto end = start;
    if (is_brp && size_kb > 0)
        end = start + std::chrono::minutes(size_kb / 6);
    if (mtime > start && mtime <= start + std::chrono::hours(24))
        end = std::max(end, mtime);
    return end;
}

std::vector<std::chrono::system_clock::time_point>
SessionDiscoveryService::laterCheckpointStarts(const SessionFileSet& session) {
    std::vector<std::chrono::system_clock::time_point> out;
    auto add = [&](const std::vector<std::string>& names) {
        for (const auto& name : names) {
            const std::string prefix = extractSessionPrefix(name);
            if (prefix.empty()) continue;
            const auto at = parseSessionTime(prefix);
            if (at == std::chrono::system_clock::time_point{}) continue;
            // A file named a second or two after the session's first one (a
            // ResMed PLD beside its BRP) is the same start, not a later
            // checkpoint: a stored session is found within
            // kSameStartSeconds of a time, so asking for that file's start
            // finds this session's own row.
            const auto apart = at > session.session_start ? at - session.session_start
                                                          : session.session_start - at;
            if (apart <= std::chrono::seconds(kSameStartSeconds)) continue;
            if (std::find(out.begin(), out.end(), at) == out.end()) out.push_back(at);
        }
    };
    add(session.brp_files);
    add(session.pld_files);
    add(session.sad_files);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<SessionFileSet>
SessionDiscoveryService::groupSessionsInFolder(const std::string& date_folder) {
    return groupFiles(data_source_.listFiles(date_folder), date_folder);
}

std::vector<SessionFileSet>
SessionDiscoveryService::groupFiles(const std::vector<EzShareFileEntry>& files,
                                    const std::string& date_folder) {
    if (files.empty()) {
        return {};
    }

    // SESSION SPLITTING FIX: Split checkpoint files by time gaps
    // ResMed considers a session over 1 hour after the last file is closed.
    // Configurable via SESSION_GAP_MINUTES (default: 60)

    const std::chrono::minutes SESSION_GAP_THRESHOLD(
        ConfigManager::getInt("SESSION_GAP_MINUTES", 60));

    // Step 1: Collect and sort ALL checkpoint files by timestamp
    struct CheckpointFile {
        std::string name;
        std::string prefix;
        std::chrono::system_clock::time_point timestamp;
        std::chrono::system_clock::time_point end;   // estimated write-close time
        std::time_t card_stamp{0};   // the card's own stamp, UTC frame
        int size_kb;
        uint64_t size_bytes;   // SDD-056 D2 (b): 0 unless the source lists it
        bool is_brp;
        bool is_pld;
        bool is_sad;
    };

    std::vector<CheckpointFile> checkpoints;
    // The day's EVE/CSL pairs, in prefix (creation) order. Every stretch
    // lists all of them (SDD-047): which stretch an event belongs to is
    // decided by the event's time, never by the file's name.
    std::map<std::string, EzShareFileEntry> csl_files;
    std::map<std::string, EzShareFileEntry> eve_files;
    // SDD-033: the 11 series' TCV rides with the checkpoint of the same
    // prefix. Kept out of the grouping, which is the BRP/PLD/SAD story.
    std::map<std::string, EzShareFileEntry> tcv_files;

    for (const auto& file : files) {
        if (file.is_dir) continue;
        std::string name_lower = file.name;
        std::transform(name_lower.begin(), name_lower.end(),
                      name_lower.begin(), ::tolower);

        std::string prefix = extractSessionPrefix(file.name);
        if (prefix.empty()) continue;

        // Collect CSL/EVE files separately
        if (name_lower.find("_csl.edf") != std::string::npos) {
            csl_files[prefix] = file;
            continue;
        } else if (name_lower.find("_eve.edf") != std::string::npos) {
            eve_files[prefix] = file;
            continue;
        } else if (name_lower.find("_tcv.edf") != std::string::npos) {
            tcv_files[prefix] = file;
            continue;
        }

        // Collect checkpoint files
        bool is_brp = name_lower.find("_brp.edf") != std::string::npos;
        bool is_pld = name_lower.find("_pld.edf") != std::string::npos;
        bool is_sad = isOximetryFile(file.name);

        if (is_brp || is_pld || is_sad) {
            CheckpointFile cp;
            cp.name = file.name;
            cp.prefix = prefix;
            cp.timestamp = parseSessionTime(prefix);
            cp.card_stamp = cardStampUtc(file);
            // A Sleep Bridge's rebuilt file carries this computer's write
            // time: a rewrite hours later (a restart, a card read) read as
            // the machine still writing, and an evening test and the night
            // after it were grouped as one session. Its end is what its own
            // records say.
            const auto stopped =
                !file.stamp_is_ours ? file.getModTime()
                : file.content_seconds >= 0
                    ? cp.timestamp + std::chrono::seconds(file.content_seconds)
                    : std::chrono::system_clock::time_point{};
            cp.end = estimateCheckpointEnd(cp.timestamp, is_brp, file.size_kb, stopped);
            cp.size_kb = file.size_kb;
            cp.size_bytes = file.size_bytes;
            cp.is_brp = is_brp;
            cp.is_pld = is_pld;
            cp.is_sad = is_sad;
            checkpoints.push_back(cp);
        }
    }

    if (checkpoints.empty()) {
        return {};  // No checkpoint files found
    }

    // Sort checkpoints by timestamp
    std::sort(checkpoints.begin(), checkpoints.end(),
              [](const CheckpointFile& a, const CheckpointFile& b) {
                  return a.timestamp < b.timestamp;
              });

    // Step 2: Split checkpoints into session groups based on session time gaps.
    // END-to-start: the mask-off gap is next block's start minus when the
    // current group STOPPED writing (see estimateCheckpointEnd), never
    // start-to-start, which counted a long block's own duration as "gap".
    std::vector<std::vector<CheckpointFile>> session_groups;
    std::vector<CheckpointFile> current_group;

    current_group.push_back(checkpoints[0]);
    auto group_end = checkpoints[0].end;

    for (size_t i = 1; i < checkpoints.size(); ++i) {
        auto gap = std::chrono::duration_cast<std::chrono::minutes>(
            checkpoints[i].timestamp - group_end
        );

        if (gap >= SESSION_GAP_THRESHOLD) {
            // Gap detected - start new session
            session_groups.push_back(current_group);
            current_group.clear();
            group_end = checkpoints[i].end;
            std::cout << "  ⏱️  Detected " << gap.count() << "-minute gap - splitting into new session" << std::endl;
        } else {
            group_end = std::max(group_end, checkpoints[i].end);
        }

        current_group.push_back(checkpoints[i]);
    }

    // Add the last group
    if (!current_group.empty()) {
        session_groups.push_back(current_group);
    }

    std::cout << "  📊 Split " << checkpoints.size() << " checkpoint files into "
              << session_groups.size() << " session(s)" << std::endl;

    // Step 3: Create SessionFileSet for each group
    std::vector<SessionFileSet> sessions;

    for (size_t group_idx = 0; group_idx < session_groups.size(); ++group_idx) {
        const auto& group = session_groups[group_idx];

        // Use the timestamp of the FIRST checkpoint in this group as session start
        std::string session_prefix = group[0].prefix;
        auto session_start = group[0].timestamp;

        SessionFileSet session;
        session.date_folder = date_folder;
        session.session_prefix = session_prefix;
        session.session_start = session_start;

        std::cout << "  📋 Session " << (group_idx + 1) << "/" << session_groups.size()
                  << ": " << session_prefix << std::endl;

        // Add all checkpoint files from this group
        for (const auto& cp : group) {
            session.total_size_kb += cp.size_kb;
            session.file_sizes_kb[cp.name] = cp.size_kb;  // Store individual size
            if (cp.size_bytes > 0) session.file_sizes_bytes[cp.name] = cp.size_bytes;
            session.card_stamps[cp.name] = cp.card_stamp;

            if (cp.is_brp) {
                session.brp_files.push_back(cp.name);
                std::cout << "    BRP: " << cp.name << " (" << cp.size_kb << " KB)" << std::endl;
            } else if (cp.is_pld) {
                session.pld_files.push_back(cp.name);
                std::cout << "    PLD: " << cp.name << " (" << cp.size_kb << " KB)" << std::endl;
            } else if (cp.is_sad) {
                session.sad_files.push_back(cp.name);
                std::cout << "    SAD: " << cp.name << " (" << cp.size_kb << " KB)" << std::endl;
            }

            // SDD-033: the TCV written with this checkpoint, if the machine
            // writes one (the 11 series does).
            if (auto tcv = tcv_files.find(cp.prefix); tcv != tcv_files.end()) {
                session.tcv_files.push_back(tcv->second.name);
                session.total_size_kb += tcv->second.size_kb;
                session.file_sizes_kb[tcv->second.name] = tcv->second.size_kb;
                if (tcv->second.size_bytes > 0)
                    session.file_sizes_bytes[tcv->second.name] = tcv->second.size_bytes;
                session.card_stamps[tcv->second.name] = cardStampUtc(tcv->second);
                std::cout << "    TCV: " << tcv->second.name
                          << " (" << tcv->second.size_kb << " KB)" << std::endl;
                tcv_files.erase(tcv);
            }
        }

        // Step 4: the day's EVE/CSL, and which of their events are this
        // stretch's (SDD-047).
        //
        // An EVE/CSL pair belongs to the CARD session, not to a mask-on. The
        // machine opens a new pair at the first mask-on after the card is
        // opened or re-inserted, and every later mask-on appends to it however
        // long the break; with the card left in, a mask-on makes no new pair.
        // So an EVE named at a short afternoon stretch can hold every event
        // of the night that followed, and matching files to stretches by the
        // name's time gave that stretch the night's events and the night none.
        //
        // Every stretch therefore lists every pair of the day, and the events
        // are split by their own onset: this stretch keeps what happened from
        // its start until the next stretch's start. An event in a gap stays
        // with the stretch before it, one before the first stretch goes to the
        // first, and no event lands on two stretches. keepOwnEvents() applies
        // the window after parsing.
        if (group_idx > 0) session.events_from = session_start;
        if (group_idx + 1 < session_groups.size())
            session.events_until = session_groups[group_idx + 1][0].timestamp;

        auto addSidecars = [&](const std::map<std::string, EzShareFileEntry>& pool,
                               std::vector<std::string>& into) {
            for (const auto& [prefix, entry] : pool) {
                (void)prefix;
                into.push_back(entry.name);
                session.total_size_kb += entry.size_kb;
                session.file_sizes_kb[entry.name] = entry.size_kb;
                if (entry.size_bytes > 0) session.file_sizes_bytes[entry.name] = entry.size_bytes;
                session.card_stamps[entry.name] = cardStampUtc(entry);
            }
        };
        addSidecars(csl_files, session.csl_files);
        addSidecars(eve_files, session.eve_files);

        sessions.push_back(session);
    }

    for (const auto& session : sessions) {
        std::cout << "  Session " << session.session_prefix
                  << ": BRP=" << session.brp_files.size()
                  << " PLD=" << session.pld_files.size()
                  << " SAD=" << session.sad_files.size()
                  << " CSL=" << session.csl_files.size()
                  << " EVE=" << session.eve_files.size()
                  << " (" << session.total_size_kb << " KB)" << std::endl;
    }

    return sessions;
}

// SDD-038: one listing for the caller's "which nights am I missing" question.
std::vector<std::string> SessionDiscoveryService::listDateFolders() {
    return data_source_.listDateFolders();
}

std::vector<SessionFileSet>
SessionDiscoveryService::discoverNewSessions(
    std::optional<std::chrono::system_clock::time_point> last_session_start,
    std::optional<std::chrono::system_clock::time_point> retain_from,
    const std::set<std::string>& catch_up_folders) {

    // The source names itself: since SDD-040 every transport comes through
    // here, and a hardcoded "on ez Share" had a local folder announcing a card
    // it never touched, which sent a user looking for HTTP calls that were
    // never made (ticket 129).
    std::cout << "CPAP: Discovering sessions from " << data_source_.sourceName()
              << "..." << std::endl;

    // SDD-010: the folder-level cut must not exclude a night the per-session
    // retention rule below is about to ask for, so it uses the EARLIER of the
    // two anchors. last_session_start itself is left alone: it still means
    // "the newest thing we have stored", which is what is_new is asking about.
    const auto folder_anchor =
        (retain_from.has_value() &&
         (!last_session_start.has_value() || *retain_from < *last_session_start))
            ? retain_from
            : last_session_start;

    // List all date folders on card
    auto date_folders = data_source_.listDateFolders();

    if (date_folders.empty()) {
        std::cout << "CPAP: No date folders found on the card" << std::endl;
        return {};
    }

    std::cout << "CPAP: Found " << date_folders.size() << " date folders" << std::endl;

    std::vector<std::string> relevant_folders = foldersFromAnchor(date_folders, folder_anchor);
    if (folder_anchor.has_value())
        std::cout << "CPAP: " << relevant_folders.size()
                  << " folders with potentially new data" << std::endl;
    else
        std::cout << "CPAP: No previous sessions in DB, will scan all folders" << std::endl;

    // SDD-038: the nights the anchor cannot reach. Added AFTER the cut above,
    // because the whole point is that they are older than everything stored.
    for (const auto& folder : catch_up_folders) {
        if (std::find(date_folders.begin(), date_folders.end(), folder) == date_folders.end())
            continue;   // not on the card any more
        if (std::find(relevant_folders.begin(), relevant_folders.end(), folder)
            == relevant_folders.end())
            relevant_folders.push_back(folder);
    }
    if (!catch_up_folders.empty())
        std::cout << "CPAP: catching up on " << catch_up_folders.size()
                  << " folder(s) the database has no night for" << std::endl;

    if (relevant_folders.empty()) {
        std::cout << "CPAP: No relevant folders to scan" << std::endl;
        return {};
    }

    // Discover sessions in each folder
    std::vector<SessionFileSet> all_sessions;

    for (const auto& folder : relevant_folders) {
        std::cout << "CPAP: Scanning folder " << folder << "..." << std::endl;

        auto folder_sessions = groupSessionsInFolder(folder);

        std::cout << "CPAP: Found " << folder_sessions.size()
                  << " sessions in " << folder << std::endl;

        keepWanted(folder, folder_sessions, last_session_start, retain_from,
                   catch_up_folders, all_sessions, std::chrono::system_clock::now());
    }

    std::cout << "CPAP: Discovered " << all_sessions.size()
              << " new sessions to download" << std::endl;

    return all_sessions;
}

std::vector<SessionFileSet> SessionDiscoveryService::discoverInListings(
    const std::map<std::string, std::vector<EzShareFileEntry>>& listings,
    std::optional<std::chrono::system_clock::time_point> last_session_start,
    std::optional<std::chrono::system_clock::time_point> retain_from,
    const std::set<std::string>& catch_up_folders,
    std::optional<std::chrono::system_clock::time_point> now) {

    const auto at = now.value_or(std::chrono::system_clock::now());
    std::vector<SessionFileSet> all_sessions;
    for (const auto& [folder, files] : listings) {
        auto folder_sessions = groupFiles(files, folder);
        if (folder_sessions.empty()) continue;
        std::cout << "CPAP: Found " << folder_sessions.size()
                  << " sessions in " << folder << std::endl;
        keepWanted(folder, folder_sessions, last_session_start, retain_from,
                   catch_up_folders, all_sessions, at);
    }
    std::cout << "CPAP: Discovered " << all_sessions.size()
              << " new sessions to download" << std::endl;
    return all_sessions;
}

std::vector<std::string> SessionDiscoveryService::foldersFromAnchor(
    const std::vector<std::string>& date_folders,
    std::optional<std::chrono::system_clock::time_point> anchor) {

    if (!anchor.has_value()) return date_folders;   // first run: everything

    std::vector<std::string> relevant_folders;
    // The anchor is a label (SDD-074 D4).
    const long long last_label = wall::seconds(anchor.value());
    std::tm last_tm = wall::fieldsOf(last_label);

    char last_date_str[9];
    std::strftime(last_date_str, sizeof(last_date_str), "%Y%m%d", &last_tm);
    const std::string last_date(last_date_str);

    // Include folders >= last date (to catch sessions later on the same day)
    for (const auto& folder : date_folders)
        if (folder >= last_date) relevant_folders.push_back(folder);

    // ALSO the previous day's folder, because ResMed stores early AM sessions there
    const std::tm prev_tm = wall::fieldsOf(last_label - 86400);
    char prev_date_str[9];
    std::strftime(prev_date_str, sizeof(prev_date_str), "%Y%m%d", &prev_tm);
    const std::string prev_date(prev_date_str);

    if (std::find(date_folders.begin(), date_folders.end(), prev_date) != date_folders.end() &&
        std::find(relevant_folders.begin(), relevant_folders.end(), prev_date) == relevant_folders.end())
        relevant_folders.push_back(prev_date);

    return relevant_folders;
}

void SessionDiscoveryService::keepWanted(
    const std::string& folder,
    const std::vector<SessionFileSet>& folder_sessions,
    std::optional<std::chrono::system_clock::time_point> last_session_start,
    std::optional<std::chrono::system_clock::time_point> retain_from,
    const std::set<std::string>& catch_up_folders,
    std::vector<SessionFileSet>& out,
    std::chrono::system_clock::time_point real_now) {

    // Filter sessions: include NEW sessions OR sessions from TODAY (growing files)
    // Use both localtime and UTC to handle Docker containers that default to UTC,
    // and the machine's own date (SDD-074 D7). Wide on purpose.
    std::time_t now_time = std::chrono::system_clock::to_time_t(real_now);
    // Session starts are labels: "now" on the machine's clock, the same frame.
    const auto now = machine_clocks::nowWall(machine_clocks::primaryDevice(), real_now);

    char today_local[9], today_utc[9], today_machine[9];
    std::tm local_tm{}, utc_tm{};
    localtime_r(&now_time, &local_tm);
    std::strftime(today_local, sizeof(today_local), "%Y%m%d", &local_tm);
    gmtime_r(&now_time, &utc_tm);
    std::strftime(today_utc, sizeof(today_utc), "%Y%m%d", &utc_tm);
    const std::tm machine_tm = wall::fieldsOf(wall::seconds(now));
    std::strftime(today_machine, sizeof(today_machine), "%Y%m%d", &machine_tm);

    // Calculate 48 hours ago (to catch late EVE files that can be written hours later)
    auto forty_eight_hours_ago = now - std::chrono::hours(48);

    // SDD-038: a folder we are catching up on is here BECAUSE its nights
    // are older than everything stored, so every wall-clock test below
    // would refuse them. This is the one flag that says "take them".
    const bool is_catch_up = catch_up_folders.count(folder) > 0;

    for (const auto& session : folder_sessions) {
        bool is_today = (folder == today_local || folder == today_utc || folder == today_machine);
        bool is_new = (!last_session_start.has_value() ||
                      session.session_start > last_session_start.value());
        bool is_recent = (session.session_start > forty_eight_hours_ago);
        // SDD-010: always re-check the newest stored nights, whatever the
        // calendar says. is_today and is_recent are both anchored on the
        // wall clock, so on a card that stopped being written to, or an
        // archive copied once from an old SD card, NOTHING matches and a
        // folder is never observed twice. Settling needs two observations
        // of the same signature, so those nights sit at Live forever and
        // never resolve to Complete or Partial. >= not >, so the anchor
        // session itself is retained and not just the one after it.
        bool is_retained = (retain_from.has_value() &&
                            session.session_start >= retain_from.value());

        // Re-download if: new session, today's session, within last 48h
        // (catch late EVE files), among the newest stored nights, or a
        // night this database has never held at all (SDD-038).
        if (is_new || is_today || is_recent || is_retained || is_catch_up) {
            out.push_back(session);

            std::string reason = is_catch_up ? "Night never imported" :
                                is_new ? "New session" :
                                is_today ? "Checking today's session" :
                                is_recent ? "Checking recent session (catch late EVE files)" :
                                "Re-checking newest stored session (settling)";

            std::cout << "  - " << reason << ": " << session.session_prefix
                      << " (" << session.total_size_kb << " KB)"
                      << std::endl;
        } else {
            std::cout << "  - Skipping already-stored session: "
                      << session.session_prefix << std::endl;
        }
    }
}

std::vector<SessionFileSet>
SessionDiscoveryService::groupLocalFolder(
    const std::string& dir_path,
    const std::string& date_folder) {

    if (!std::filesystem::exists(dir_path) || !std::filesystem::is_directory(dir_path)) {
        return {};
    }

    // The folder's listing, read the way a local card source reads it, then
    // the one grouping (groupFiles). This used to be a second copy of the
    // grouping, which is how the two could drift apart.
    //
    // A date folder the service user cannot open (e.g. uploaded root-owned
    // 0750) is skipped with a warning instead of throwing an uncaught
    // filesystem_error that terminates the service (incident 2026-07-17).
    std::error_code dir_ec;
    auto files = LocalDataSource::listFolder(dir_path, dir_ec);
    if (dir_ec && files.empty()) {
        std::cerr << "CPAP: ⚠️  Skipping unreadable folder " << dir_path
                  << " (" << dir_ec.message()
                  << "); fix ownership/permissions so the service user can read it"
                  << std::endl;
        return {};
    }
    if (dir_ec) {
        std::cerr << "CPAP: ⚠️  Scan of " << dir_path << " ended early ("
                  << dir_ec.message() << ")" << std::endl;
    }

    return groupFiles(files, date_folder);
}

} // namespace hms_cpap
