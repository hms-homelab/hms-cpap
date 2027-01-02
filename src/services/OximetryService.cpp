#include "services/OximetryService.h"
#include "health/Health.h"
#include "links/LinkWatch.h"
#include "services/OximetryOutbox.h"
#include "services/RemovedNights.h"
#include "utils/OximetryDevice.h"
#include "utils/SessionLabels.h"
#include "database/SqlDialect.h"
#include <cpapdash/parser/O2RingSParser.h>
#include <cpapdash/parser/VLDParser.h>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <iterator>
#include <sstream>

namespace hms_cpap {

using VLDParser = cpapdash::parser::VLDParser;
using cpapdash::parser::parseOximetryFile;

OximetryService::OximetryService(std::shared_ptr<IO2RingClient> client,
                                 std::shared_ptr<IDatabase> db,
                                 std::string cpap_device_id)
    : client_(std::move(client)),
      db_(std::move(db)),
      cpap_device_id_(std::move(cpap_device_id)) {}

bool OximetryService::retainRawFile(const std::string& archive_dir, const std::string& filename,
                                    const std::vector<uint8_t>& bytes) {
    namespace fs = std::filesystem;
    // Only the final component: a name from the device must not leave DATALOG.
    const std::string name = fs::path(filename).filename().string();
    if (archive_dir.empty() || name.empty() || name == "." || name == ".." || bytes.empty())
        return false;
    std::error_code ec;
    const fs::path dir = fs::path(archive_dir) / "DATALOG";
    fs::create_directories(dir, ec);
    if (ec) return false;
    const fs::path dest = dir / name;
    if (fs::is_regular_file(dest, ec) && fs::file_size(dest, ec) == bytes.size()) {
        std::ifstream cur(dest, std::ios::binary);
        std::vector<uint8_t> have((std::istreambuf_iterator<char>(cur)),
                                  std::istreambuf_iterator<char>());
        if (have == bytes) return true;   // identical, nothing to write
    }
    const fs::path tmp = dir / (name + ".part");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        if (!out) { out.close(); fs::remove(tmp, ec); return false; }
    }
    fs::rename(tmp, dest, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    return true;
}

const char* OximetryService::collectStatus(const CollectResult& r) {
    if (r.saved > 0) return "collected";
    if (r.download_failed > 0) return "download_failed";
    if (r.unreachable) return "ring_unreachable";
    return "no_new_files";
}

OximetryService::CollectResult OximetryService::collect() {
    std::lock_guard<std::mutex> collecting(collect_mtx_);
    CollectResult result;

    // Step 1: List available files
    auto files = client_->listFiles();
    if (files.empty()) {
        std::cout << "O2Ring: No files available" << std::endl;
        // Nothing listed: no file yet, or no ring. Its own answer says which.
        const bool connected = client_->isConnected();
        if (connected && client_->clockCorrectionOwed()) client_->checkClock();
        noteFacts(connected);
        result.unreachable = !connected;
        return result;
    }

    std::cout << "O2Ring: " << files.size() << " file(s) on device"
              << " (battery: " << client_->getBattery() << "%)" << std::endl;

    // SDD-029: the nights an operator removed, once per poll.
    const auto removed = cpap_device_id_.empty()
        ? std::set<std::string>{}
        : removedNightSet(*db_, cpap_device_id_);

    // Step 2: Filter out already-processed files
    for (const auto& filename : files) {
        // Skip if already processed in this session
        if (processed_files_.count(filename)) {
            continue;
        }

        // Known to be on a removed night: no download while it stays removed.
        if (auto it = removed_files_.find(filename); it != removed_files_.end()) {
            if (removed.count(it->second)) continue;
            removed_files_.erase(it);  // restored since; fetch it again
        }

        // Skip if already in DB
        // Use a fixed device_id for the O2 Ring
        std::string device_id = kOximetryDeviceId;
        if (db_->oximetrySessionExists(device_id, filename)) {
            processed_files_.insert(filename);
            continue;
        }

        // Step 3: Download and parse
        std::cout << "O2Ring: Processing new file: " << filename << std::endl;

        auto data = client_->downloadFile(filename);
        if (data.empty()) {
            std::cerr << "O2Ring: Failed to download " << filename << std::endl;
            ++result.download_failed;
            continue;
        }

        // An O2Ring-S file is whole once its trailer is there. One listed before
        // that is half a night, and storing it would stop the finished file
        // being read (a stored name is skipped), so it is left for the next ask.
        if (cpapdash::parser::O2RingSParser::looksLike(data.data(), data.size()) &&
            !cpapdash::parser::O2RingSParser::isComplete(data.data(), data.size())) {
            std::cout << "O2Ring: " << filename
                      << " is still being written, not stored yet" << std::endl;
            continue;
        }

        // Either ring's format, chosen by the bytes: the original O2Ring's .vld
        // or the O2Ring-S's own, whose start time is its file name.
        auto session = parseOximetryFile(data.data(), data.size(), filename);
        if (!session) {
            std::cerr << "O2Ring: Failed to parse " << filename << std::endl;
            continue;
        }
        putRingOnMachineClock(*session);   // SDD-074: the Ring clock

        if (isRemovedOximetryNight(removed, session->start_time)) {
            const auto night = oximetryNightOf(session->start_time);
            removed_files_[filename] = night;
            std::cout << "O2Ring: " << filename << " is on removed night " << night
                      << ", not stored" << std::endl;
            continue;
        }

        std::cout << "O2Ring: Parsed " << filename
                  << " - " << session->samples.size() << " samples"
                  << ", " << session->duration_seconds << "s"
                  << ", avg SpO2 " << std::fixed << std::setprecision(1)
                  << session->metrics.avg_spo2 << "%"
                  << ", avg HR " << session->metrics.avg_hr << " bpm"
                  << std::endl;

        // Step 4: Save to database
        if (db_->saveOximetrySession(device_id, session.value())) {
            processed_files_.insert(filename);
            ++result.saved;
            std::cout << "O2Ring: Saved " << filename << " to database" << std::endl;
            // SDD-079 D4: the ring's own file goes to CpapDash, byte for byte.
            oximetry_outbox::stored(session.value(), IDatabase::OximetryOrigin{},
                                    std::string(data.begin(), data.end()));
            {
                std::lock_guard<std::mutex> lk(facts_mtx_);
                facts_.last_read_at = static_cast<long long>(std::time(nullptr));
                facts_.last_file    = filename;
                saved_nights_.insert(oximetryNightOf(session->start_time));
            }
            // SDD-107 D5: the night a Mule & Miner streamed takes this recording.
            if (stored_hook_) stored_hook_(oximetryNightOf(session->start_time));
            if (archive_dir_) {
                const std::string dir = archive_dir_();
                if (!dir.empty()) {
                    if (retainRawFile(dir, filename, data))
                        std::cout << "O2Ring: Kept raw " << filename << " in " << dir
                                  << "/DATALOG" << std::endl;
                    else
                        std::cerr << "O2Ring: Could not keep raw " << filename << " in "
                                  << dir << "/DATALOG (non-fatal)" << std::endl;
                }
            }
        } else {
            std::cerr << "O2Ring: Failed to save " << filename << " to database" << std::endl;
        }
    }

    // A recording just came in, so the ring is done measuring and its clock may
    // be set. Last, so no file is waiting on it. A list that said the clock is
    // wrong has it set with nothing new to store too, but not with a file still
    // to fetch.
    if (result.saved > 0 || (result.download_failed == 0 && client_->clockCorrectionOwed()))
        client_->checkClock();

    noteFacts(true);
    return result;
}

std::vector<std::string> OximetryService::takeSavedNights() {
    std::lock_guard<std::mutex> lk(facts_mtx_);
    std::vector<std::string> out(saved_nights_.begin(), saved_nights_.end());
    saved_nights_.clear();
    return out;
}

IO2RingClient::LiveReading OximetryService::pollLive() {
    last_live_ = client_->getLive();
    std::cout << "O2Ring: active=" << (last_live_.active ? "ON" : "OFF")
              << " SpO2=" << last_live_.spo2
              << " HR=" << last_live_.hr
              << " Motion=" << last_live_.motion << std::endl;
    // The ring answering is a poll heard, with a finger on it or not.
    noteFacts(last_live_.answered());
    return last_live_;
}

void OximetryService::noteFacts(bool connected) {
    const int battery = client_->getBattery();   // the client's own cached value
    const long long clock_off = client_->clockOffUncorrected();
    auto clock = client_->clockFacts();
    {
        std::lock_guard<std::mutex> lk(facts_mtx_);
        facts_.checked_at = static_cast<long long>(std::time(nullptr));
        facts_.connected  = connected;
        if (connected) facts_.last_contact = facts_.checked_at;
        if (battery >= 0) facts_.battery = battery;
        facts_.live = last_live_;
        facts_.clock_off_s = clock_off;
        facts_.clock = std::move(clock);
    }
    // SDD-084: the ring answering or not is its connect and its disconnect.
    if (connected) health::model().deviceHeard("o2ring", "o2ring");
    else health::model().deviceAway("o2ring", "o2ring");
    if (connected) links::watch().current("o2ring", "o2ring");
    else links::watch().fault("o2ring", "o2ring", links::Fault::NoAnswer);
}

OximetryService::Facts OximetryService::facts() const {
    seedLastRead();
    std::lock_guard<std::mutex> lk(facts_mtx_);
    return facts_;
}

void OximetryService::seedLastRead() const {
    {
        std::lock_guard<std::mutex> lk(facts_mtx_);
        if (last_read_seeded_ || facts_.last_read_at != 0) { last_read_seeded_ = true; return; }
        last_read_seeded_ = true;
    }
    if (!db_) return;

    // How long ago the newest ring file was stored, by the database's own
    // clock: created_at is written in the server's time on each engine, so
    // asking the same server for the difference needs no time zone.
    std::string age;
    switch (db_->dbType()) {
        case DbType::SQLITE:
            age = "CAST(strftime('%s','now') AS INTEGER) - CAST(strftime('%s', created_at) AS INTEGER)";
            break;
        case DbType::POSTGRESQL:
            age = "CAST(EXTRACT(EPOCH FROM (CURRENT_TIMESTAMP - created_at)) AS BIGINT)";
            break;
        case DbType::MYSQL:
            age = "TIMESTAMPDIFF(SECOND, created_at, NOW())";
            break;
    }
    // The live poll's own row (live_YYYYMMDD) is not a file read.
    const std::string q =
        "SELECT filename, " + age + " AS age FROM oximetry_sessions"
        " WHERE device_id = " + sql::param(1, db_->dbType()) +
        " AND filename NOT LIKE 'live%' ORDER BY created_at DESC LIMIT 1";
    const auto rows = db_->executeQuery(q, {kOximetryDeviceId});
    if (!rows.isArray() || rows.empty()) return;
    const auto& row = rows[0u];
    const auto& a = row["age"];
    long long secs = -1;
    if (a.isString()) secs = std::atoll(a.asCString());
    else if (a.isNumeric()) secs = a.asInt64();
    if (secs < 0) return;   // no row, or a clock that says the future
    std::lock_guard<std::mutex> lk(facts_mtx_);
    if (facts_.last_read_at != 0) return;   // a real read got in first
    facts_.last_read_at = static_cast<long long>(std::time(nullptr)) - secs;
    if (row["filename"].isString()) facts_.last_file = row["filename"].asString();
}

} // namespace hms_cpap
