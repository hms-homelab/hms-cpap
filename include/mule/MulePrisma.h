#pragma once
//
// SDD-085 through a Mule & Miner: a Löwenstein prisma read by the miner over
// its own Bluetooth, the frames handed to this host through the unit's local
// socket exactly as the machine sent them, and recorded exactly as the
// direct read records them (PrismaRecorder, into the same PrismaStore under
// <data_dir>/prisma), so the same night import, night list and OSCAR files
// follow:
//
//   - live: binary kind 10, one machine frame each (onlinevalues_set,
//     therapy_set, device_ident_set), while the miner holds the link: the
//     live figures, the therapy run and its summary-only night;
//   - after the night: prisma_read's .prsr (binary kind 9), the answers to
//     the direct read's reads, each stored raw, the bundle's statistics
//     becoming each day's night.
//
// When to read: the miner pulls the night itself at the machine's stop and
// says so in its state (state.prisma.held); that is the event a read is
// asked on. And "Read now" on the Devices page. Never while therapy runs
// (the miner refuses it too).
//
// Pairing (prisma_bond) and the mode (config {"ble_machine": "prisma"}) are
// plain unit commands on POST /api/mule/command. The machine keeps one
// pairing: a unit paired with it replaces this host's own direct pairing.
//
#include "clients/PrismaProtocol.h"
#include "mule/MuleService.h"
#include "services/PrismaLiveStats.h"
#include "services/PrismaRecorder.h"
#include "services/PrismaStore.h"

#include <json/json.h>

#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace hms_cpap::mule {

class MulePrisma {
public:
    struct Options {
        std::string data_dir;     // PrismaStore's: <data_dir>/prisma/
        std::string units_root;   // MuleService's root: <root>/<unit>/prisma.json
    };

    MulePrisma(Options opt, MuleService& service);

    /// MuleService's answer hook: a prisma_read's .prsr is stored.
    void onAnswer(const MuleService::Answered& a);
    /// MuleService's kind 10 hook: one live frame from the machine.
    void onLiveFrame(const std::string& unit, const std::string& frame);
    /// MuleService's state hook: the link's ups and downs, and the night the
    /// miner holds since the stop (read on its appearance).
    void onState(const std::string& unit, const Json::Value& state);

    /// The Devices page's "Read now". 200 {ok, result: "reading", req_id};
    /// 404 for a unit never seen; 409 {ok: false, result} with result offline,
    /// mode_off, not_paired, therapy or busy.
    CommandAnswer readNow(const std::string& unit, bool automatic = false);

    /// Per unit, for the Devices page: {machine, model, firmware,
    /// last_read: {at, attempt_at, files, answered, asked, error} | null,
    /// nights, live: the live figures (PrismaLiveStats::toJson)}.
    Json::Value view(const std::string& unit) const;

    /// A night (re)written for `serial`: into the night list and the OSCAR
    /// files (BurstCollectorService::prismaNightWritten).
    void setNightListener(std::function<void(const std::string& serial, const std::string& sleep_day)> f);

    /// For tests: wall clock seconds.
    void setClock(std::function<long long()> now) { now_ = std::move(now); }

    /// One .prsr stored for `unit`. Public for the tests.
    struct Applied {
        bool        file_ok{false};   // it was a .prsr ending in END
        std::string serial;           // the machine
        int         asked{0};         // reads the file says were asked
        int         answered{0};      // ...and answered
        int         stored{0};        // answers stored
        std::string error;            // "" or what went wrong, English
    };
    Applied apply(const std::string& unit, const std::string& bytes);

private:
    struct Unit {
        std::unique_ptr<PrismaRecorder>  rec;
        std::shared_ptr<PrismaLiveStats> live;
        prisma::FrameReader              reader;   // kind 10 frames come whole; a split one still joins
        prisma::Joiner                   joiner;
        std::string                      serial;   // from device_ident_set, else the unit's state
        bool                             linked{false};
        bool                             held{false};
    };
    Unit& unit(const std::string& u);   // mu_ held
    void  noteSerial(Unit& u, const std::string& serial);   // mu_ held
    void  hearOne(const std::string& unit, Unit& u, const prisma::Message& m);   // mu_ held
    Json::Value loadLocal(const std::string& unit) const;
    void        saveLocal(const std::string& unit, const Json::Value& v) const;

    Options                       opt_;
    MuleService&                  svc_;
    PrismaStore                   store_;
    mutable std::mutex            mu_;
    std::map<std::string, Unit>   units_;
    std::function<void(const std::string&, const std::string&)> night_listener_;
    std::function<long long()>    now_;
    long long nowS() const { return now_ ? now_() : static_cast<long long>(std::time(nullptr)); }
};

}  // namespace hms_cpap::mule
