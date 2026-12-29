#pragma once

#include "clients/IO2RingClient.h"
#include "database/IDatabase.h"
#include "parsers/CpapdashBridge.h"
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace hms_cpap {

/**
 * OximetryService - Orchestrator for O2 Ring oximetry data collection.
 *
 * Polls the O2 Ring mule for new .vld files, parses them with VLDParser,
 * stores results in the database, and tracks which files have been processed.
 */
class OximetryService {
public:
    /// [cpap_device_id] is whose removed nights (SDD-029) the ring's files
    /// are checked against; empty checks none.
    OximetryService(std::shared_ptr<IO2RingClient> client,
                    std::shared_ptr<IDatabase> db,
                    std::string cpap_device_id = "");

    /// What one collection did. A download that came back empty is a failure;
    /// a file left for later (still being written, or on a removed night) is not.
    struct CollectResult {
        int saved = 0;
        int download_failed = 0;
        bool unreachable = false;   // nothing listed, and the ring did not answer
    };

    /**
     * Poll for new files, parse, and store. One collection at a time: the
     * collect endpoint and the collection cycle can both ask, and the second
     * waits for the first rather than reading the same file beside it.
     */
    CollectResult collect();

    /// collect(), true if any new data was stored.
    bool collectAndPublish() { return collect().saved > 0; }

    /// The collect endpoint's status for [r]: "collected" when anything was
    /// stored, else "download_failed", "ring_unreachable" or "no_new_files".
    static const char* collectStatus(const CollectResult& r);

    /// Where the ring's raw file is kept: <archive>/DATALOG/<filename>, beside
    /// the CPAP nights but flat, since every folder in DATALOG is read as a
    /// night. Asked on each save so a Settings change applies at once; empty
    /// keeps nothing.
    void setArchiveDirProvider(std::function<std::string()> p) { archive_dir_ = std::move(p); }

    /// SDD-107 D5: runs after a ring file is stored, with the night it is
    /// filed under (the ring's own night rule). Inside collect(), on its
    /// thread, after the database has the file; the night's recording is read
    /// back from the database, so the hook needs nothing else.
    using StoredHook = std::function<void(const std::string& night)>;
    void setStoredHook(StoredHook hook) { stored_hook_ = std::move(hook); }

    /// Writes [bytes] to <archive_dir>/DATALOG/<basename of filename>. Returns
    /// false (and writes nothing) for an empty archive_dir or name. An existing
    /// copy with identical bytes is left alone; a different one is replaced.
    /// Public so it can be tested.
    static bool retainRawFile(const std::string& archive_dir, const std::string& filename,
                              const std::vector<uint8_t>& bytes);

    /**
     * Poll live SpO2/HR from ring (connect on demand via mule).
     * @return live reading, check .valid before using
     */
    IO2RingClient::LiveReading pollLive();

    /** Get last live reading (from most recent pollLive call). */
    const IO2RingClient::LiveReading& getLastLive() const { return last_live_; }

    /// The nights (YYYYMMDD, the ring's own night rule) of the ring files stored
    /// since this was last asked, each once. For publishing a night's figures
    /// when its file lands, not when something else happens to run later.
    std::vector<std::string> takeSavedNights();

    /// What the last talk with the ring found, for the Devices page.
    /// Recorded when this service polls or reads the ring; reading it never
    /// talks to the ring. checked_at 0: not asked since this start.
    struct Facts {
        long long   checked_at = 0;
        bool        connected = false;
        int         battery = -1;          // -1: not known
        long long   last_contact = 0;      // the last time the ring answered, this run
        long long   last_read_at = 0;      // the last file stored
        std::string last_file;
        IO2RingClient::LiveReading live;
        long long   clock_off_s = 0;       // IO2RingClient::clockOffUncorrected
        IO2RingClient::ClockFacts clock;
    };
    Facts facts() const;

private:
    void noteFacts(bool connected);
    /// A restart forgets which file was read last. Takes it from the newest
    /// ring file in the database, once, so the Devices page can say when the
    /// ring was last heard before this start's first read.
    void seedLastRead() const;
    std::mutex collect_mtx_;               // collect(), one at a time
    mutable std::mutex facts_mtx_;
    std::set<std::string> saved_nights_;   // under facts_mtx_
    mutable Facts facts_;
    mutable bool last_read_seeded_ = false;
    std::shared_ptr<IO2RingClient> client_;
    std::shared_ptr<IDatabase> db_;
    std::string cpap_device_id_;
    std::function<std::string()> archive_dir_;
    StoredHook stored_hook_;
    std::set<std::string> processed_files_;
    /// SDD-029: ring files parsed once and found on a removed night, by
    /// filename -> night. Not downloaded again while that night stays removed;
    /// fetched again once a Reparse restores it.
    std::map<std::string, std::string> removed_files_;
    IO2RingClient::LiveReading last_live_;
};

} // namespace hms_cpap
