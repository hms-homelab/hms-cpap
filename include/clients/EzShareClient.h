#pragma once

#include <string>
#include <vector>
#include <map>
#include <set>
#include <ctime>
#include <chrono>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <curl/curl.h>
#include "clients/IDataSource.h"
#include "utils/FailureLogThrottle.h"

namespace hms_cpap {

/**
 * File entry from ez Share directory listing
 *
 * Timestamps come from the SD card (file modification time).
 * Sizes can be compared between bursts to detect in-progress writes.
 */
struct EzShareFileEntry {
    std::string name;       // Display name (e.g., "20260204_001809_CSL.edf")
    int size_kb = 0;        // Size in KB from listing
    /// SDD-056 D2 (b): the exact size, when the source lists one (a FlashAir
    /// does); 0 when it does not (an ez Share lists KB only).
    uint64_t size_bytes = 0;
    bool is_dir = false;    // true for <DIR> entries
    int year = 0, month = 0, day = 0;
    int hour = 0, minute = 0, second = 0;

    /// True when the stamp above is this computer's write time, not the
    /// machine's: a Sleep Bridge's rebuilt card, whose files hms-cpap wrote.
    /// Such a stamp says nothing about when the machine stopped writing.
    bool stamp_is_ours = false;
    /// For such a file, how long its records run, in seconds, read from the
    /// EDF itself (its record layout and its size); -1 when it could not be.
    long long content_seconds = -1;

    /** Get file modification time as time_point (from directory listing) */
    std::chrono::system_clock::time_point getModTime() const;
};

/**
 * SDD-054 / one way to survive an ez Share, D2: the card answered, but not with
 * a listing (an HTTP status other than 200, three times). It concerns that one
 * folder: the burst goes on with the others. A connection that cannot be made
 * at all is still a plain runtime_error, which means the card is not there.
 */
class ListingRefused : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * EzShareClient - HTTP client for ez Share WiFi SD card
 *
 * ez Share API (verified against real hardware):
 *   Directory listing:  GET /dir?dir=A:DATALOG%5CYYYYMMDD
 *   File download:      GET /download?file=DATALOG%5CYYYYMMDD%5Cfilename.edf
 *
 * Note: Card's own href links have a firmware bug (drops first char of path).
 * We construct download URLs ourselves using the correct DATALOG prefix.
 * Backslash (%5C) is required; forward slashes return 404.
 */
class EzShareClient : public IDataSource {
public:
    EzShareClient();
    ~EzShareClient();

    EzShareClient(const EzShareClient&) = delete;
    EzShareClient& operator=(const EzShareClient&) = delete;

    std::string sourceName() const override { return "ez Share"; }

    /**
     * List available date folders in DATALOG (e.g., ["20260203", "20260204"])
     */
    std::vector<std::string> listDateFolders() override;

    /**
     * List files in a date folder
     * @param date_folder e.g., "20260203"
     * @return File entries with name and size
     */
    std::vector<EzShareFileEntry> listFiles(const std::string& date_folder) override;

    /**
     * List an arbitrary card directory (files AND directories), for the SDD-002
     * residue sweep. card_path is backslash-separated and card-relative;
     * "" lists the card root (/dir?dir=A:).
     */
    std::vector<EzShareFileEntry> listDir(const std::string& card_path) override;

    /**
     * Download a file by its card-relative path (backslash-separated), e.g.
     * "SETTINGS\\AGL.tgt" or "Identification.tgt". Used by the residue sweep.
     */
    bool downloadByPath(const std::string& card_rel_path,
                        const std::string& local_path) override;

    /**
     * Download a single file from a date folder
     * @param date_folder e.g., "20260203"
     * @param filename Display name from listFiles (e.g., "20260204_001809_CSL.edf")
     * @param local_path Local path to save
     */
    bool downloadFile(const std::string& date_folder,
                      const std::string& filename,
                      const std::string& local_path) override;

    /**
     * Download file using HTTP Range (incremental/resume)
     * @param date_folder e.g., "20260203"
     * @param filename Display name
     * @param local_path Local path to append data
     * @param start_byte Byte offset to start from (0 = full download)
     * @param bytes_downloaded Output: total bytes downloaded in this call
     * @return true if successful
     */
    bool downloadFileRange(const std::string& date_folder,
                          const std::string& filename,
                          const std::string& local_path,
                          size_t start_byte,
                          size_t& bytes_downloaded) override;

    /**
     * Download a file from the SD card root (not inside a date folder)
     * Used for STR.EDF which lives at DATALOG root level.
     *
     * @param filename e.g., "STR.EDF"
     * @param local_path Local path to save
     */
    bool downloadRootFile(const std::string& filename, const std::string& local_path) override;

    void beginRefresh() override;
    bool needsFullRefresh(const std::string& card_path, const std::string& local_path) override;
    void setBurstScope(const BurstScope& scope) override;
    bool givesFileStamps() const override { return !no_listing_; }
    bool takeMachineOffset(long long& offset_s) override;

    bool supportsRange() const override { return supports_range_; }
    void setSupportsRange(bool v) { supports_range_ = v; }

    std::string getBaseURL() const { return base_url_; }
    void setBaseURL(const std::string& url) { base_url_ = url; }

    /** Parse ez Share HTML directory listing */
    std::vector<EzShareFileEntry> parseDirectoryListing(const std::string& html);

private:
    friend class EzShareFirmwareTest;
    bool no_listing_ = false;
    unsigned listing_attempts_ = 0;
    static constexpr unsigned LISTING_RETRY_ATTEMPTS = 4;
    bool listingFallback(const std::string& url, std::string& html);
    bool retryListing();
    bool resmedFormat() const;
    std::map<std::string, std::string> record_counts_;
    std::set<std::pair<std::string, std::time_t>> unresolved_aliases_;
    std::string cached_str_;
    std::set<std::string> failed_downloads_;

    // Set only while downloadChunks() drives downloadFileRange() for one span.
    bool chunking_ = false;
    size_t chunk_end_ = 0;
    uint64_t chunk_total_ = 0;
    // STR is shared by discovery and summary parsing within one refresh.
    bool sessions_loaded_ = false;
    std::map<std::string, std::vector<std::time_t>> starts_;
    std::map<std::string, EzShareFileEntry> discovered_;
    // Keyed by STR start and its ordinal among equal starts in a folder:
    // STR keeps minutes only, so two sessions can share a start.
    std::map<std::pair<std::time_t, int>, std::map<std::string, std::string>> session_names_;
    // FAT keeps an 8.3 alias for every long name ("202611~5.EDF" for
    // "20261103_221626_BRP.edf"), numbered in creation order, and this
    // firmware serves files by that alias too. Per folder and alias stem:
    // the next number to try, and the start times read from the headers.
    std::map<std::string, std::map<std::string, int>> alias_next_;
    std::map<std::string, std::set<std::time_t>> alias_starts_;
    std::map<std::string, std::map<std::time_t, std::set<std::string>>> alias_names_;
    // Missing types are invalidated by newly observed aliases, with an
    // occasional listing-attempt retry for late files without a new alias.
    std::map<std::string, unsigned> alias_generation_;
    std::map<std::string, unsigned> alias_scan_attempts_;
    std::map<std::string, std::map<std::time_t, unsigned>> alias_checked_generation_;
    std::map<std::string, std::map<std::time_t, std::set<std::string>>> alias_missing_;
    std::set<std::time_t> scanAliases(const std::string& folder, int misses_allowed,
                                      std::set<std::time_t>* fresh = nullptr,
                                      bool widen_unhit = false);
    std::string readRange(const std::string& path, size_t first, size_t last);
    static std::string folderForStart(std::time_t start);
    void refreshSessions();
    void loadSessions(const std::string& str_path);

    // SDD-069: a live night on this card. Until the collector says what a
    // burst is for, every burst is a full scan, as before SDD-069.
    BurstScope scope_{0, true, false, false};
    /// When this burst's scope arrived: P5 reads the host's clock as the
    /// burst's time plus what has passed since, since a burst can be long.
    std::chrono::steady_clock::time_point scope_set_at_ = std::chrono::steady_clock::now();
    /// What the probes have said of one file (by card path).
    struct LiveFile {
        uint64_t size = 0;
        std::string count;          ///< EDF bytes 236-243, the record count
        long long duration_s = 0;   ///< EDF bytes 244-251, the record duration
        long long last_growth = 0;  ///< the burst that first saw it, or saw it move
        long long last_probe = 0;   ///< the last burst a probe of it answered
        int unchanged = 0;          ///< bursts since then that saw nothing move (P3)
        bool short_copy = false;    ///< its last transfer stopped before its end (P4)
    };
    std::map<std::string, LiveFile> live_;
    bool offset_seen_ = false;
    long long offset_s_ = 0;
    long long str_refused_at_ = -1;   ///< the burst whose STR refusal was logged
    // #249: a night the STR does not name yet. While a burst finds nothing new
    // in tonight's folder, the STR is read again (every 11 minutes, and not while
    // the night grows) and that burst searches the folder as a full scan does.
    // Only on the no-listing path (ez Share 4.4.0, no_listing_); a listing card never.
    bool tonight_quiet_ = false;      ///< the last burst's tonight listing found nothing new
    long long str_read_at_ = -1;      ///< the scope time of the last STR read
    // Per tonight STR start: the minute searches done (at most two). The BRPs
    // those searches found, by start, with their own files.
    std::map<std::pair<std::string, std::time_t>, int> gap_attempts_;
    std::map<std::string, std::map<std::time_t, std::map<std::string, std::string>>> gap_sessions_;
    // #249 (21 Dec): one STR mask pair can hold several BRPs (the machine restarts
    // a session inside it, often after one or two header-only starts), anywhere in
    // the pair, not only in the minutes after its start. Per folder: the pairs the
    // STR named (on, off), and per BRP how far after it the search has gone (an
    // STR read mid-therapy closes a pair early; a later one moves its mask-off on).
    std::map<std::string, std::vector<std::pair<std::time_t, std::time_t>>> pairs_;
    std::map<std::string, std::map<std::string, std::time_t>> chained_;
    std::set<std::string> logged_;   ///< one-time log lines already written
    void chainPairs(
        const std::string& folder, std::set<std::string>& claimed,
        const std::function<void(std::map<std::string, std::string>&, const std::string&, std::time_t, int)>& findIn,
        const std::function<void(std::map<std::string, std::string>&, std::time_t)>& companions);
    void observeProbe(const std::string& path, uint64_t size, const std::string& tail);
    bool settled(const LiveFile& f) const;
    /// P6: the files of [folder] probed on a burst that is not a full scan:
    /// the open sessions' every burst, the others at SDD-054 D4's checkpoints.
    std::set<std::string> probedThisBurst(const std::string& folder);
    std::vector<EzShareFileEntry> enumerateFiles(const std::string& folder);
    uint64_t probe(const std::string& path, bool* confirmed_missing = nullptr);
    bool downloadChunks(const std::string& path, const std::string& local,
                        size_t start, size_t& downloaded);
    CURL* curl_;
    // Collapses repeated identical HTTP failures (offline device) into one
    // line plus periodic summaries, instead of one error per poll cycle.
    FailureLogThrottle http_fail_log_;
    std::string base_url_;
    bool supports_range_ = true;
    /// 200 replies to a range past byte 0 since the last 206. One can be a
    /// reply that lost its status on the way; only a run means no ranges.
    int range_ignored_in_a_row_ = 0;
    static constexpr int RANGE_IGNORED_LIMIT = 3;

    static constexpr long DOWNLOAD_TIMEOUT  = 300L;  // large BRP files over a slow WiFi link
    /// A ranged transfer slower than LOW_SPEED_LIMIT bytes/s for
    /// LOW_SPEED_TIME seconds has stalled: fail it and resume next burst.
    static constexpr long LOW_SPEED_LIMIT = 1024L;
    static constexpr long LOW_SPEED_TIME  = 30L;
    static constexpr long CONNECTION_TIMEOUT = 10L;

    static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp);
    static size_t WriteFileCallback(void* contents, size_t size, size_t nmemb, void* userp);

    /** Fetch HTML from a URL */
    std::string httpGet(const std::string& url);

public:
    /** Encode a backslash-separated card path for ez Share URLs: \ -> %5C and
     *  everything outside the URL's unreserved set percent-encoded (SDD-054 D5). */
    static std::string encodeCardPath(const std::string& path);
};

} // namespace hms_cpap
