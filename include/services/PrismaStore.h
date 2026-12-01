#pragma once

#include "clients/PrismaProtocol.h"

#include <json/json.h>

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap {

/**
 * SDD-085: what a prisma read over Bluetooth leaves on disk.
 *
 *   <data_dir>/prisma/prisma.json                    the paired machine, this
 *                                                    reader's own key, and per
 *                                                    serial the last read (0600)
 *   <data_dir>/prisma/<serial>/raw/<stamp>-<name>.txt   each after-night answer,
 *                                                    as it came (D1: kept raw)
 *   <data_dir>/prisma/<serial>/live/<stamp>.csv      one therapy run's 1 Hz values
 *   <data_dir>/prisma/<serial>/nights/<day>.json     the summary-only night (D4)
 *
 * The key is the reader's identity at the machine: the machine accepts only
 * the key registered when it was paired, so losing it means pairing again.
 */
class PrismaStore {
public:
    explicit PrismaStore(std::string data_dir);

    struct Paired {
        std::string address;   // MAC (Linux, Windows) or the CoreBluetooth identifier
        std::string name;      // as it advertised when paired
        std::string id;        // the backend's handle when it was paired
        long long paired_at = 0;
        std::string serial;    // from device_ident_get; "" until read
        std::string key_pem;   // this reader's private key (P-256, PKCS#8)
    };

    struct Machine {
        std::string serial, device_type, firmware;
        std::string extended_type;       // device_ident_get EDT
        std::string model_name;          // "prisma SMART max"; "" for a type pair we have not seen
        std::string product_code;        // the article number, "WM090TD"; "" likewise
        std::string firmware_before;     // the one it reported until it changed (SDD-085 3.5)
        long long firmware_changed_at = 0;
        long long last_read_at = 0;      // a read that finished
        long long last_attempt_at = 0;   // any read
        int last_files = 0;              // answers that read kept
        std::string last_error;          // "" when the last read finished
    };

    struct State {
        std::optional<Paired> paired;
        std::map<std::string, Machine> machines;   // by serial
    };

    State load() const;
    bool save(const State& s) const;

    /// What a device_ident_get answer says of its machine, into `s`: its
    /// serial, types, and the model and article number they name. A field the
    /// answer leaves empty keeps what the machine had. Nothing without a serial.
    static void noteIdentity(State& s, const prisma::Identity& id);

    /// Records the firmware a machine reports; a change keeps the old one.
    bool noteFirmware(const std::string& serial, const std::string& firmware, long long now) const;

    static std::string safeSerial(const std::string& serial);
    std::string root() const;              // <data_dir>/prisma
    std::string jsonPath() const;          // <data_dir>/prisma/prisma.json
    std::string machineDir(const std::string& serial) const;

    /// "20261130-204522" for an epoch second, local time.
    static std::string stamp(long long epoch);
    /// The sleep day ("YYYY-MM-DD", local) a moment belongs to: the day it
    /// is in, 12 hours earlier (the night rule everywhere in hms-cpap).
    static std::string sleepDay(long long epoch);

    /// One after-night answer, as it came. The path relative to the data
    /// directory, "" when it could not be written.
    std::string writeRaw(const std::string& serial, const std::string& name, const prisma::Bytes& payload,
                         long long at) const;

    // ── live runs ────────────────────────────────────────────────────────

    struct Sample {
        long long t = 0;
        prisma::OnlineValues v;
    };
    /// One therapy run: from therapy on (or the first value heard) to off.
    struct Run {
        long long start = 0;
        long long end = 0;                // 0 while it runs
        std::string ended_by;             // "therapy_off", "link_lost", "" while it runs
        std::vector<Sample> samples;
    };
    /// Starts a run's file. False when it could not be written.
    bool runStarted(const std::string& serial, long long start) const;
    bool runSample(const std::string& serial, long long start, const Sample& s) const;
    bool runEnded(const std::string& serial, long long start, long long end, const std::string& by) const;
    /// Every run whose start falls on `sleep_day`, oldest first.
    std::vector<Run> runs(const std::string& serial, const std::string& sleep_day) const;

    // ── nights (D4) ──────────────────────────────────────────────────────

    bool writeNight(const std::string& serial, const Json::Value& night) const;

    /// Amendment A: one day of the machine's own statistics (prisma_stats::toJson),
    /// at <serial>/stats/<day>.json. The bundle it came from stays in raw/.
    bool writeStatistics(const std::string& serial, const std::string& sleep_day, const Json::Value& day) const;
    /// That day's statistics, null when none were read.
    Json::Value statistics(const std::string& serial, const std::string& sleep_day) const;
    /// The newest `limit` nights of every machine, newest first.
    std::vector<Json::Value> nights(int limit) const;
    std::vector<std::string> serials() const;

private:
    bool writeAtomic(const std::string& path, const std::string& bytes, bool private_file) const;
    std::string runPath(const std::string& serial, long long start) const;
    bool appendLine(const std::string& path, const std::string& line) const;
    std::string data_dir_;
};

}  // namespace hms_cpap
