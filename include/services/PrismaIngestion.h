#pragma once

#include "parsers/CpapdashBridge.h"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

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
    /// Removes this instance's extraction folder.
    ~PrismaIngestion();
    PrismaIngestion(const PrismaIngestion&) = delete;
    PrismaIngestion& operator=(const PrismaIngestion&) = delete;

    /// Where this instance extracts a Prisma Line's therapy.pdat and
    /// config.pcfg: a folder of its own, never one shared with another reader.
    const std::string& cacheDir() const { return cache_dir_; }

    /// A Prisma Line card that holds config.pcfg but no therapy.pdat yet (a
    /// Sleep Bridge writes therapy.pdat once every sector of it is read).
    bool waitingForTherapy() const;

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
    std::string cache_dir_;
    /// A container's mtime and size when it was last extracted: a change in
    /// either extracts it again.
    struct Extracted {
        bool done = false;
        std::filesystem::file_time_type mtime{};
        std::uintmax_t size = 0;
        /// The container that last would not open (#180): not tried again,
        /// nor logged again, until its mtime or size moves.
        bool refused = false;
        std::filesystem::file_time_type refused_mtime{};
        std::uintmax_t refused_size = 0;
    };
    Extracted therapy_extracted_;
    Extracted config_extracted_;
    /// Extract [zip] into [dest] unless it is unchanged since the last time.
    /// True when [dest] holds its current contents, or, when the container
    /// would not open, the contents of the last one that did (#180): a torn
    /// container never empties the working copy.
    bool extractIfChanged(const std::filesystem::path& zip, const std::string& dest, Extracted& seen,
                          const char* name);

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
