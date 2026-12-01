#pragma once

#include "parsers/CpapdashBridge.h"
#include <string>
#include <vector>
#include <optional>
#include <chrono>

namespace hms_cpap {

struct PrismaSessionFile {
    std::string date_folder;
    int sequence_number = 0;
    std::string event_path;
    std::string signal_path;
    std::chrono::system_clock::time_point session_start;
};

class PrismaIngestion {
public:
    // Extract a zip archive into dest_dir (preserving internal paths). Reused
    // by the CPAP zip upload endpoint.
    static bool extractZip(const std::string& zip_path, const std::string& dest_dir);

    // A zip entry's name as a path relative to the extraction folder, with '/'
    // separators, or nullopt when it must not be extracted. Windows
    // PowerShell 5.1's Compress-Archive writes '\' separators (issue #55), so
    // '\' is read as a separator too; an entry naming an absolute path, a
    // drive, or a ".." step would land outside the folder and is refused. A
    // trailing '/' (after that conversion) marks a directory entry.
    static std::optional<std::string> safeZipEntryName(const std::string& raw);

    explicit PrismaIngestion(const std::string& data_dir);

    bool initialize();

    std::vector<PrismaSessionFile> discoverSessions(
        std::optional<std::chrono::system_clock::time_point> last_session_start);

    /// The run's signal and event files in a folder of their own, with
    /// device.xml when the card has one and (SDD-086 P11) config.pscfg from
    /// the card root, so the parser has it when it learns to read it.
    std::string stageSession(const PrismaSessionFile& session);

    std::string deviceXmlPath() const;

    /// SDD-086 P11: a SMART max's serial from its own tree. In the combined
    /// layout the folder holding the date folders is the machine's serial
    /// when it is 10 digits (leading zeros kept, it is the machine's DSN).
    /// "" otherwise. initialize() first.
    std::string treeSerial() const;

    /// The parsed session takes treeSerial() when device.xml gave it none
    /// (a SMART max writes no device.xml). device.xml, when present, wins.
    void nameMachine(CPAPSession& session) const;

    /// The folder the combined layout's serial folder sits in (the card root
    /// for a SMART max's card), else the folder given.
    std::string cardRoot() const;

private:
    std::string data_dir_;
    std::string therapy_dir_;
    std::string config_dir_;
    bool is_zip_mode_ = false;
    bool initialized_ = false;

    // Newer Prisma firmware (e.g. SMART max fw 3.17) drops the split events/ +
    // signals/ trees and instead nests everything under
    //   <serial>/<YYYYMMDD>/<NNNN>/{event_*.xml, signal_*.wmedf, trendCurves.tc}
    // combined_root_ points at the dir that directly holds the date folders.
    bool combined_layout_ = false;
    std::string combined_root_;

    bool detectAndExtractZips();
    bool findTherapyRoot(const std::string& base);
    bool findCombinedRoot(const std::string& base);
    std::vector<PrismaSessionFile> discoverCombined(
        const std::string& last_date,
        std::optional<std::chrono::system_clock::time_point> last_session_start);
};

} // namespace hms_cpap
