#include "services/OximetryFiles.h"

#include "database/SqlDialect.h"
#include "utils/OximetryDevice.h"
#include "utils/TimeCompat.h"

#include <cpapdash/parser/O2RingSParser.h>
#include <cpapdash/parser/OximetryCsv.h>

#include <json/json.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace hms_cpap::oximetry_files {

namespace {

const char* kTag = "[oximetry-files] ";

// One lock for the folder, the switch and every write: stores come from the
// BLE thread, the upload handlers and Garmin, and two writers must never share
// a .tmp name.
std::mutex& mu() {
    static std::mutex m;
    return m;
}
std::string& rootRef() {
    static std::string r;
    return r;
}
bool& enabledRef() {
    static bool on = false;
    return on;
}

/// Written whole or not at all: a .tmp beside it, then a rename, so OSCAR never
/// reads half a file. Called under mu().
bool writeWhole(const fs::path& p, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) return false;
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool readAll(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

/// "YYYY-MM-DD HH:MM:SS" (or with a 'T'), the wall-clock-shaped time every
/// oximetry row is stored in.
bool parseDbTime(const std::string& s, std::chrono::system_clock::time_point& out) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (std::sscanf(s.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &sec) < 6 &&
        std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec) < 6)
        return false;
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = sec;
    out = std::chrono::system_clock::from_time_t(timegm_utc(&tm));
    return true;
}

/// A database cell as text: PostgreSQL and MySQL may hand back a number as a
/// string or as a number.
std::string textOf(const Json::Value& v) {
    if (v.isString()) return v.asString();
    if (v.isNumeric()) return std::to_string(v.asInt64());
    return "";
}

int intOf(const Json::Value& v) {
    if (v.isNumeric()) return v.asInt();
    if (v.isString()) {
        try {
            return std::stoi(v.asString());
        } catch (...) {
        }
    }
    return 0;
}

/// The CSV's stem, the name the copy of the ring's own file shares.
std::string stemOf(const std::string& csv_name) {
    return csv_name.substr(0, csv_name.size() - std::string(".csv").size());
}

/// The recording's samples as SleepHQ reads them back (oximetrySessionFor):
/// every sample, the unreadable ones included, an SpO2 that is not a reading
/// as 0xFF, and a pulse that is not a reading as 0xFF too.
bool loadSamples(IDatabase& db, DbType dt, const std::string& session_id,
                 std::vector<cpapdash::parser::OximetrySample>& out) {
    Json::Value rows;
    try {
        rows = db.executeQuery("SELECT " + sql::tsText("s.timestamp", dt) +
                                   " AS ts, s.spo2, s.heart_rate, s.motion FROM oximetry_samples s"
                                   " WHERE s.oximetry_session_id = " + sql::param(1, dt) +
                                   " ORDER BY s.timestamp",
                               {session_id});
    } catch (const std::exception& e) {
        std::cerr << kTag << "the samples of recording " << session_id << " could not be read: " << e.what()
                  << std::endl;
        return false;
    }
    if (!rows.isArray()) return false;
    for (const auto& r : rows) {
        cpapdash::parser::OximetrySample smp{};
        if (!parseDbTime(textOf(r["ts"]), smp.timestamp)) continue;
        const int sp = intOf(r["spo2"]);
        const int hr = intOf(r["heart_rate"]);
        smp.spo2 = (sp > 0 && sp <= 100) ? static_cast<uint8_t>(sp) : 0xFF;
        smp.heart_rate = (hr > 0 && hr < 255) ? static_cast<uint8_t>(hr) : 0xFF;
        smp.invalid_flag = smp.spo2 == 0xFF ? 1 : 0;
        smp.motion = static_cast<uint8_t>(std::clamp(intOf(r["motion"]), 0, 255));
        out.push_back(smp);
    }
    return true;
}

}  // namespace

std::string rootFor(const std::string& data_dir) {
    return (fs::path(data_dir) / "oximetry").string();
}

void setRoot(const std::string& r) {
    std::lock_guard<std::mutex> lk(mu());
    rootRef() = r;
}

std::string root() {
    std::lock_guard<std::mutex> lk(mu());
    return rootRef();
}

void setEnabled(bool on) {
    std::lock_guard<std::mutex> lk(mu());
    enabledRef() = on;
}

bool enabled() {
    std::lock_guard<std::mutex> lk(mu());
    return enabledRef();
}

std::string csvName(const cpapdash::parser::OximetrySession& row) {
    return cpapdash::parser::o2RingCsvFilename(row);
}

std::string stored(const cpapdash::parser::OximetrySession& row,
                   const IDatabase::OximetryOrigin& origin, const std::string& raw) {
    // A live session is a day's samples, not a whole recording (OSCAR imports
    // whole recordings), and a watch's readings stay in this install (SDD-098).
    if (isLiveOximetryFilename(row.filename)) return "";
    if (origin.source == kOximetrySourceAppleWatch) return "";
    if (row.samples.empty()) return "";

    const std::string csv = csvName(row);
    std::lock_guard<std::mutex> lk(mu());
    if (!enabledRef() || rootRef().empty()) return "";
    const fs::path dir(rootRef());
    if (!writeWhole(dir / csv, cpapdash::parser::writeO2RingCsv(row))) {
        std::cerr << kTag << "could not write " << csv << " to " << dir.string() << std::endl;
        return "";
    }
    if (!raw.empty()) {
        // The ring's own file, under the CSV's stem so the pair sits together.
        // The name is built here from the start time, never from the sender's
        // filename, so nothing can name a place outside the folder.
        const bool o2s = cpapdash::parser::O2RingSParser::looksLike(
            reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
        const std::string own = stemOf(csv) + (o2s ? ".o2s" : ".vld");
        if (!writeWhole(dir / own, raw))
            std::cerr << kTag << "could not write " << own << " to " << dir.string() << std::endl;
    }
    return csv;
}

int writePast(IDatabase& db, const std::string& archive_dir) {
    {
        std::lock_guard<std::mutex> lk(mu());
        if (!enabledRef() || rootRef().empty()) return 0;
    }
    const DbType dt = db.dbType();
    Json::Value rows;
    try {
        // The recordings the Oximetry page shows: a live session superseded by
        // a ring file that night, and a watch's readings beside another row,
        // are left out by the same filter the readers use.
        rows = db.executeQuery(
            "SELECT os.id, os.filename, os.source, os.device_name, " + sql::tsText("os.start_time", dt) +
                " AS start_time FROM oximetry_sessions os WHERE os.device_id = " + sql::param(1, dt) +
                " AND " + sql::oxiNotSuperseded("os", dt) + " ORDER BY os.start_time",
            {kOximetryDeviceId});
    } catch (const std::exception& e) {
        std::cerr << kTag << "the recordings could not be listed: " << e.what() << std::endl;
        return 0;
    }
    if (!rows.isArray()) return 0;

    int written = 0;
    for (const auto& r : rows) {
        const std::string filename = textOf(r["filename"]);
        const std::string source = textOf(r["source"]);
        if (filename.empty() || isLiveOximetryFilename(filename)) continue;
        if (source == kOximetrySourceAppleWatch) continue;

        IDatabase::OximetryOrigin origin;
        // A row from before 7.0.0 never said where it came from: a ring's.
        origin.source = source.empty() ? kOximetrySourceRing : source;
        origin.device_name = textOf(r["device_name"]);

        cpapdash::parser::OximetrySession session;
        session.filename = filename;
        if (!loadSamples(db, dt, textOf(r["id"]), session.samples) || session.samples.empty()) continue;
        std::chrono::system_clock::time_point start{};
        const bool have_start = parseDbTime(textOf(r["start_time"]), start);
        session.start_time = have_start ? start : session.samples.front().timestamp;
        session.end_time = session.samples.back().timestamp;

        // The ring's own file, kept in the archive, when it is this recording.
        std::string raw;
        if (!archive_dir.empty() && have_start) {
            std::error_code ec;
            const fs::path p = fs::path(archive_dir) / "DATALOG" / fs::path(filename).filename();
            std::string bytes;
            if (fs::is_regular_file(p, ec) && readAll(p, bytes) && !bytes.empty()) {
                const auto parsed = cpapdash::parser::parseOximetryFile(
                    reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), filename);
                if (parsed && std::chrono::system_clock::to_time_t(parsed->start_time) ==
                                  std::chrono::system_clock::to_time_t(start))
                    raw = bytes;
            }
        }

        if (!stored(session, origin, raw).empty()) ++written;
    }
    if (written) std::cout << kTag << written << " recording(s) written to the oximetry folder" << std::endl;
    return written;
}

}  // namespace hms_cpap::oximetry_files
