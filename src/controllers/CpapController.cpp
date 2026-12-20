#ifdef BUILD_WITH_WEB

#include "controllers/CpapController.h"
#include "controllers/DevicesRoutes.h"
#include "ha/HaWatch.h"
#include "health/Health.h"
#include "health/HealthFeed.h"
#include "utils/AppConfig.h"
#include "utils/MachineClocks.h"
#include "utils/MachineIdentity.h"
#include "services/SleepHqExportService.h"
#include "services/LiveHub.h"
#include "remote/Channel.h"
#include "services/PrismaCardTree.h"
#include "services/CpapCard.h"
#include "services/DeviceDiscoveryService.h"
#include "services/SetupService.h"
#include "sleepbridge/BridgeSource.h"
#include "utils/CardLayout.h"
#include "utils/ConfigManager.h"
#include "utils/Desaturation.h"
#include "utils/QrCode.h"
#include "utils/FileLogger.h"
#include "utils/LogTail.h"
#include "utils/ReExec.h"
#ifdef WITH_BLE
#include "clients/AirSense11BleClient.h"
#endif
#include "web/As11PairingApi.h"
#include "web/Ds2BleApi.h"
#include "web/PrismaBleApi.h"
#include "services/Ds2ReadTime.h"
#include <drogon/MultiPart.h>
#include <atomic>
#include <deque>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <thread>
#include <chrono>
#ifndef _WIN32
  #include <unistd.h>
#else
  #include <process.h>
#endif
#include "clients/ble/BleTransport.h"
#include "services/OximetryFiles.h"

namespace hms_cpap {

std::shared_ptr<QueryService> CpapController::qs_;
hms_cpap::AppConfig* CpapController::config_ = nullptr;
std::string CpapController::config_path_;
BurstCollectorService* CpapController::burst_service_ = nullptr;
std::function<void()> CpapController::ml_train_trigger_;
std::function<Json::Value()> CpapController::ml_status_getter_;
std::function<void(const std::string&, const std::string&, const std::string&)> CpapController::backfill_trigger_;
std::function<Json::Value()> CpapController::backfill_status_getter_;
std::function<Json::Value(const std::string&, const std::string&,
                          const std::string&, const std::string&)> CpapController::oxi_csv_import_;
std::function<Json::Value()> CpapController::oximetry_files_write_past_;
std::function<Json::Value(const std::string&)> CpapController::cpap_zip_import_;
std::function<Json::Value(const std::string&)> CpapController::night_remove_;
std::function<void(const std::string&)> CpapController::night_restore_;
std::function<std::vector<std::string>()> CpapController::removed_nights_;
std::function<void(int)> CpapController::shutdown_with_code_;
std::function<Json::Value()> CpapController::sleepbridge_status_;
std::function<std::pair<int, Json::Value>(const std::string&, const std::string&)>
    CpapController::sleepbridge_forget_card_;
std::function<uint64_t(const std::string&)> CpapController::cpap_zip_queue_;
std::function<Json::Value(const std::string&, const std::string&, const std::string&)> CpapController::card_layout_;

void CpapController::setQueryService(std::shared_ptr<QueryService> qs) { qs_ = qs; }

static bool uiServable(const AppConfig* cfg);

void CpapController::setConfig(hms_cpap::AppConfig* cfg, const std::string& path) {
    config_ = cfg;
    config_path_ = path;
    health::model().uiReady(uiServable(cfg));   // SDD-084: at start
}

void CpapController::setBurstService(BurstCollectorService* svc) { burst_service_ = svc; }

// Defined here rather than beside report_svc_: that one lives inside the
// POSIX-only report block, and putting this there compiled everywhere except
// MSVC, where it failed with "sync_ undeclared". The cloud mirror is not
// platform-specific.
std::shared_ptr<CpapDashSyncService> CpapController::sync_;
std::shared_ptr<CpapDashStreamer> CpapController::stream_;
std::function<void(bool, const std::string&)> CpapController::remote_apply_;
std::shared_ptr<CpapDashDisconnect> CpapController::disconnect_;
std::shared_ptr<GarminService> CpapController::garmin_;
std::shared_ptr<hms_cpap::MyAirService> CpapController::myair_;

void CpapController::setStreamService(std::shared_ptr<CpapDashStreamer> stream) {
    stream_ = std::move(stream);
}

void CpapController::setSyncService(std::shared_ptr<CpapDashSyncService> sync) {
    sync_ = std::move(sync);
}

// ── hms-cpap SDD-105: the CpapDash block, as the Disconnect service sees it ──

namespace {

CpapDashDisconnect::Settings cpapdashSettingsOf(const AppConfig& c) {
    CpapDashDisconnect::Settings s;
    s.enabled      = c.cpapdash.enabled;
    s.api_url      = c.cpapdash.api_url;
    s.token        = c.cpapdash.token;
    s.auto_sync    = c.cpapdash.auto_sync;
    s.stream       = c.cpapdash.stream;
    s.support_logs = c.cpapdash.support_logs;
    s.remote       = c.cpapdash.remote;
    return s;
}

void storeCpapDash(AppConfig& c, const CpapDashDisconnect::Settings& s) {
    c.cpapdash.enabled      = s.enabled;
    c.cpapdash.api_url      = s.api_url;
    c.cpapdash.token        = s.token;
    c.cpapdash.auto_sync    = s.auto_sync;
    c.cpapdash.stream       = s.stream;
    c.cpapdash.support_logs = s.support_logs;
    c.cpapdash.remote       = s.remote;
}

}  // namespace

void CpapController::applyCpapDash(const CpapDashDisconnect::Settings& s) {
    if (sync_) sync_->setSettings(CpapDashSyncService::Settings::from(s.enabled, s.api_url, s.token, s.auto_sync));
    // platform SDD-059: the switch and the token reach the running uploader;
    // the switch changing clears its index (D5).
    if (stream_) stream_->apply({s.stream, s.token, s.support_logs});
    // hms-cpap SDD-100 R1: the remote switch and the token reach the relay socket.
    if (remote_apply_) remote_apply_(s.remote, s.token);
}

void CpapController::setDisconnectInstall(std::string install_id, std::string version) {
    CpapDashDisconnect::Hooks h;
    h.load = [] { return config_ ? cpapdashSettingsOf(*config_) : CpapDashDisconnect::Settings{}; };
    h.store = [](const CpapDashDisconnect::Settings& s) {
        if (config_) storeCpapDash(*config_, s);
    };
    h.persist = [] { return config_ != nullptr && config_->save(config_path_); };
    h.apply = [](const CpapDashDisconnect::Settings& s) { applyCpapDash(s); };
    h.pause_stream = [](bool paused) {
        if (stream_) stream_->setPaused(paused);
    };
    // SDD-092: the other open Settings tabs reload, so none keeps a stale switch.
    h.announce = [] { liveChanged("settings"); };
    disconnect_ = std::make_shared<CpapDashDisconnect>(CpapDashEndpoint{}, std::move(install_id),
                                                       std::move(version), std::move(h));
}

std::shared_ptr<UpdateService> CpapController::update_;

void CpapController::setUpdateService(std::shared_ptr<UpdateService> svc) {
    update_ = std::move(svc);
}

static drogon::HttpResponsePtr jsonError(const std::string& msg, drogon::HttpStatusCode code) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    resp->setStatusCode(code);
    resp->setBody("{\"error\":\"" + msg + "\"}");
    return resp;
}

// Bypass Drogon's newHttpJsonResponse (crashes in cross-compiled ARM binary)
static drogon::HttpResponsePtr jsonResp(const Json::Value& val) {
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    resp->setBody(Json::writeString(wb, val));
    return resp;
}

// SDD-016: /health answers "can this be used", not just "is a process alive".
//
// It used to report three constants, which meant anything asking it could only
// learn that something was listening. That is not the question a supervisor or
// a monitor is really asking, and the gap showed: a service whose Angular
// bundle is missing answers /health perfectly and 404s every page, so a client
// gating "Open Dashboard" on health alone sends people to an error and teaches
// them the app is broken.
//
// So the fields below are the ones a caller has to branch on.
//
// SDD-084: `status` and the parts come from the health model (health/Health.h),
// and nothing here asks a database, a disk or a network: both routes answer
// from one copy of the model, so a probe never waits for the slowest query.
// /health stays 200 whenever it answers (the add-on's checks restart, and the
// updaters roll back, on anything else); /health/details is 503 when not ok.

// Is the dashboard servable? The API exists whether or not the static bundle
// was ever installed. Worked out at start and when Settings save (SDD-084
// 4.1), not on every probe.
static bool uiServable(const AppConfig* cfg) {
    if (!cfg) return false;
    const std::string static_dir = SetupService::resolveStaticDir(cfg->static_dir);
    std::error_code ec;
    return !static_dir.empty() &&
           std::filesystem::exists(std::filesystem::path(static_dir) / "index.html", ec);
}

static drogon::HttpResponsePtr healthResp(const health::Answer& a) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(a.code));
    resp->setBody(a.body);
    return resp;
}

void CpapController::health(const drogon::HttpRequestPtr&,
                             std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // Has anyone finished setup? A caller that finds this false knows the
    // service is running but has nothing to collect, which is a different
    // state from broken and deserves different words.
    health::Liveness l;
    l.has_config = config_ != nullptr;
    if (config_) {
        l.setup_complete = config_->setup_complete;
        l.source         = config_->source;
        l.database       = config_->database.type;
    }
    cb(healthResp(health::healthAnswer(health::model(), l)));
}

void CpapController::healthDetails(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    cb(healthResp(health::detailsAnswer(health::model())));
}

void CpapController::dashboard(const drogon::HttpRequestPtr&,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // SDD-078 D2: the dashboard being opened is an event that asks Garmin for
    // a night still missing. The dashboard fetches this once per opening.
    if (garmin_) garmin_->onNightListOpened();
    try {
        cb(jsonResp(qs_->getDashboard()));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessions(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    int limit = 20, offset = 0;
    if (auto p = req->getOptionalParameter<int>("limit")) limit = *p;
    if (auto p = req->getOptionalParameter<int>("offset")) offset = *p;
    if (limit < 1) limit = 20;
    if (offset < 0) offset = 0;
    // SDD-078 D2: the night list being opened (?opened=1, sent by the page's
    // first load and not by its refresh, which would make it a timer).
    if (garmin_ && req->getParameter("opened") == "1") garmin_->onNightListOpened();
    try {
        cb(jsonResp(qs_->getSessions(limit, offset)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionDetail(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                    const std::string& date) {
    try {
        cb(jsonResp(qs_->getSessionDetail(date)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::dailySummary(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    std::string start = req->getParameter("start");
    std::string end = req->getParameter("end");
    if (start.empty() || end.empty()) {
        cb(jsonError("start and end params required", drogon::k400BadRequest));
        return;
    }
    try {
        cb(jsonResp(qs_->getDailySummary(start, end)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::trend(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                            const std::string& metric) {
    int days = 30;
    if (auto p = req->getOptionalParameter<int>("days")) days = *p;
    try {
        cb(jsonResp(qs_->getTrend(metric, days)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::summaries(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    std::string period = req->getParameter("period");
    int limit = 10;
    if (auto p = req->getOptionalParameter<int>("limit")) limit = *p;
    try {
        cb(jsonResp(qs_->getSummaries(period, limit)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionSignals(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                    const std::string& date) {
    try {
        auto signals = qs_->getSessionSignals(date);
        // Which card format this install reads, so the page can name what the
        // pressure columns are: a ResMed's is measured at the mask; a BMC /
        // React Health Luna's is the machine's own pressure reading, and the
        // card does not say where it is sensed, so it is not called the mask's.
        if (config_) signals["machine_format"] = config_->format;
        cb(jsonResp(signals));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionVitals(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                   const std::string& date) {
    int interval = 30;
    if (auto p = req->getOptionalParameter<int>("interval")) interval = *p;
    try {
        cb(jsonResp(qs_->getSessionVitals(date, interval)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionEvents(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                   const std::string& date) {
    try {
        cb(jsonResp(qs_->getSessionEvents(date)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionBreaths(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                    const std::string& date) {
    try {
        cb(jsonResp(qs_->getSessionBreaths(date)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::events(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // SDD-009: cross-night event search. All filters optional; see the SDD
    // for the parameter contract.
    std::string start = req->getParameter("start");
    std::string end = req->getParameter("end");

    std::vector<std::string> types;
    std::istringstream ts(req->getParameter("types"));
    std::string t;
    while (std::getline(ts, t, ',')) {
        if (!t.empty()) types.push_back(t);
    }

    int min_duration = req->getOptionalParameter<int>("min_duration").value_or(0);
    int limit = req->getOptionalParameter<int>("limit").value_or(100);
    int offset = req->getOptionalParameter<int>("offset").value_or(0);
    limit = std::max(1, std::min(limit, 500));
    offset = std::max(0, offset);

    try {
        cb(jsonResp(qs_->getEvents(start, end, types, min_duration, limit, offset)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionOximetry(const drogon::HttpRequestPtr& req,
                                      std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                      const std::string& date) {
    int interval = 4;
    if (auto p = req->getOptionalParameter<int>("interval")) interval = *p;
    try {
        cb(jsonResp(qs_->getSessionOximetry(date, interval)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::realtime(const drogon::HttpRequestPtr&,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // Always an object: with no live session and no ring this used to answer
    // `null`, which the dashboard took for no answer and kept its live banner.
    Json::Value result(Json::objectValue);

    // Live session from most recent session
    if (qs_) {
        try {
            auto sessions = qs_->getSessions(1, 0);
            if (!sessions.empty()) {
                const auto& s0 = sessions[0];
                // SDD-008: the ledger-backed night_state is the authority on
                // liveness; has_live counts never-finalized segments, which is
                // what kept this banner up after the night had settled.
                const bool live =
                    s0.isMember("night_state") && !s0["night_state"].isNull()
                        ? s0["night_state"].asString() == "live"
                        : s0.isMember("has_live") &&
                              std::stoi(s0["has_live"].asString()) > 0;
                if (live) result["session"] = s0;
            }
        } catch (...) {}
    }

    // O2Ring live data from BurstCollectorService
    if (burst_service_ && burst_service_->getOximetryService()) {
        auto live = burst_service_->getOximetryService()->getLastLive();
        Json::Value oxi;
        oxi["active"] = live.active;
        oxi["spo2"] = live.spo2;
        oxi["hr"] = live.hr;
        oxi["motion"] = live.motion;
        oxi["valid"] = live.valid;
        result["oximetry"] = oxi;
    }

    cb(jsonResp(result));
}

void CpapController::getConfig(const drogon::HttpRequestPtr&,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!config_) {
        cb(jsonError("Config not initialized", drogon::k500InternalServerError));
        return;
    }
    auto resp_json = config_->toJson();
    Json::Value result;
    Json::CharReaderBuilder builder;
    std::string errs;
    std::istringstream stream(resp_json.dump());
    Json::parseFromStream(builder, stream, &result, &errs);
    // #94: what the dashboard's title names. device_name stays what is
    // configured, for Settings to edit; this is the machine when none was chosen.
    const auto identity =
        installIdentity(config_->legacySource() == "local" ? config_->local_dir : "", config_->archive_dir,
                        AppConfig::dataDir());
    result["machine_name"] = machineName(config_->device_name, identity);
    cb(jsonResp(result));
}

void CpapController::updateConfig(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!config_) {
        cb(jsonError("Config not initialized", drogon::k500InternalServerError));
        return;
    }
    auto body = req->getJsonObject();
    if (!body) {
        cb(jsonError("Invalid JSON body", drogon::k400BadRequest));
        return;
    }
    auto& j = *body;

    // SDD-090: while the CpapDash Home Assistant integration owns a machine,
    // MQTT is its connection and Settings shows it locked. A change to it is
    // refused (before anything else is applied, so nothing half-saves). The
    // page sends the whole config on every save, so an unchanged mqtt section
    // passes; only a real change is refused.
    if (j.isMember("mqtt") && j["mqtt"].isObject()) {
        const auto owners = HaWatch::instance().owners();
        if (!owners.empty()) {
            const auto& m = j["mqtt"];
            const auto& cur = config_->mqtt;
            const bool changed =
                (m.isMember("enabled") && m["enabled"].asBool() != cur.enabled) ||
                (m.isMember("broker") && m["broker"].asString() != cur.broker) ||
                (m.isMember("port") && m["port"].asInt() != cur.port) ||
                (m.isMember("username") && m["username"].asString() != cur.username) ||
                (m.isMember("client_id") && m["client_id"].asString() != cur.client_id) ||
                (m.isMember("password") && m["password"].asString() != "********" &&
                 m["password"].asString() != cur.password);
            if (changed) {
                const std::string who = owners.front().name.empty() ? owners.front().ha_id : owners.front().name;
                cb(jsonError("The CpapDash integration in Home Assistant (" + who +
                                 ") owns this connection, so MQTT cannot be changed here. Press Send over MQTT "
                                 "again on the Devices page first.",
                             drogon::k409Conflict));
                return;
            }
        }
    }

    // Update fields if present
    if (j.isMember("device_id")) config_->device_id = j["device_id"].asString();
    if (j.isMember("device_name")) config_->device_name = j["device_name"].asString();
    if (j.isMember("source")) config_->source = j["source"].asString();
    // SDD-037 D4 (ticket 129): the Settings page edits `transport` and `format`
    // (SDD-022 split the one question into two) and this handler read neither,
    // so the picker could not move the source on ANY install: the page sends
    // back the `source` it was given, and nothing else here touched it. The
    // collector's source is derived from the pair, the same rule AppConfig uses.
    {
        const bool has_t = j.isMember("transport");
        const bool has_f = j.isMember("format");
        if (has_t) config_->transport = AppConfig::supportedTransport(j["transport"].asString());
        if (has_f) config_->format    = j["format"].asString();
        if (has_t || has_f) {
            config_->source = AppConfig::collectorSource(config_->transport, config_->format);
            // Same reason archive_dir is re-exported below: the burst reads
            // CPAP_SOURCE through ConfigManager at use time, so exporting it
            // here is what makes a changed source take effect on the next
            // cycle instead of at the next restart.
#ifdef _WIN32
            _putenv_s("CPAP_SOURCE", config_->source.c_str());
            _putenv_s("CPAP_TRANSPORT", config_->transport.c_str());
            _putenv_s("CPAP_FORMAT", config_->format.c_str());
#else
            setenv("CPAP_SOURCE", config_->source.c_str(), 1);
            setenv("CPAP_TRANSPORT", config_->transport.c_str(), 1);
            setenv("CPAP_FORMAT", config_->format.c_str(), 1);
#endif
        }
    }
    if (j.isMember("ezshare_url")) config_->ezshare_url = j["ezshare_url"].asString();
    if (j.isMember("ezshare_range")) config_->ezshare_range = j["ezshare_range"].asBool();
    // SDD-074 decision 2: where times are shown.
    if (j.isMember("display_clock") && j["display_clock"].isString()) {
        config_->display_clock = j["display_clock"].asString() == "host" ? "host" : "machine";
        machine_clocks::setDisplayHost(config_->display_clock == "host");
    }
    // The dashboard's usage target ("Xh+ target met").
    if (j.isMember("usage_target_hours") && j["usage_target_hours"].isNumeric())
        config_->usage_target_hours = AppConfig::usageTargetHoursOf(j["usage_target_hours"].asInt64());
    if (j.isMember("flashair_url"))  config_->flashair_url = j["flashair_url"].asString();
    if (j.isMember("auto_update"))   config_->auto_update = j["auto_update"].asBool();
    if (j.isMember("local_dir")) {
        config_->local_dir = j["local_dir"].asString();
        // Ticket 210: re-exported as CPAP_SOURCE is above. The collector
        // follows the new folder at once; everything reading CPAP_LOCAL_DIR
        // (the SleepHQ export, the reports' STR) kept the old one until a
        // restart.
        if (!config_->local_dir.empty()) {
#ifdef _WIN32
            _putenv_s("CPAP_LOCAL_DIR", config_->local_dir.c_str());
#else
            setenv("CPAP_LOCAL_DIR", config_->local_dir.c_str(), 1);
#endif
        }
    }
    if (j.isMember("burst_interval")) config_->burst_interval = j["burst_interval"].asInt();
    // SDD-001: the desaturation threshold. Re-exported like archive_dir below,
    // so the next night saved uses it without a restart.
    if (j.isMember("desat_drop_pct") && j["desat_drop_pct"].isNumeric() &&
        hms_cpap::validDesatDropPct(j["desat_drop_pct"].asDouble())) {
        config_->desat_drop_pct = j["desat_drop_pct"].asDouble();
        const std::string pct = std::to_string(config_->desat_drop_pct);
#ifdef _WIN32
        _putenv_s("DESAT_DROP_PCT", pct.c_str());
#else
        setenv("DESAT_DROP_PCT", pct.c_str(), 1);
#endif
    }
    // SDD-012: archive_dir was reachable only through setupApply, so it could be
    // set during the wizard and never again. That is the one setting a Mule and
    // Miner install REQUIRES (AppConfig.h), which left onboarded users editing
    // config.json by hand to move where their nights land.
    //
    // It is NOT part of BurstCollectorService's ConfigSnapshot, so
    // markConfigDirty() cannot carry it. Every consumer instead reads
    // CPAP_ARCHIVE_DIR through ConfigManager at use time, and main.cpp writes
    // that env var once at startup. Re-exporting it here is what makes a folder
    // changed in Settings take effect on the next burst rather than at the next
    // restart, which matters because this is the setting people change most.
    if (j.isMember("archive_dir")) {
        config_->archive_dir = j["archive_dir"].asString();
        if (!config_->archive_dir.empty()) {
#ifdef _WIN32
            _putenv_s("CPAP_ARCHIVE_DIR", config_->archive_dir.c_str());
#else
            setenv("CPAP_ARCHIVE_DIR", config_->archive_dir.c_str(), 1);
#endif
        }
    }
    // web_port only takes effect on the next start; Drogon's listener is already
    // bound by the time any request reaches here.
    if (j.isMember("web_port")) config_->web_port = j["web_port"].asInt();
    // Likewise resolved once at startup by SetupService::resolveStaticDir().
    if (j.isMember("static_dir")) config_->static_dir = j["static_dir"].asString();

    if (j.isMember("database")) {
        auto& d = j["database"];
        if (d.isMember("type")) config_->database.type = d["type"].asString();
        if (d.isMember("sqlite_path")) config_->database.sqlite_path = d["sqlite_path"].asString();
        if (d.isMember("host")) config_->database.host = d["host"].asString();
        if (d.isMember("port")) config_->database.port = d["port"].asInt();
        if (d.isMember("name")) config_->database.name = d["name"].asString();
        if (d.isMember("user")) config_->database.user = d["user"].asString();
        if (d.isMember("password") && d["password"].asString() != "********")
            config_->database.password = d["password"].asString();
    }

    if (j.isMember("mqtt")) {
        auto& m = j["mqtt"];
        if (m.isMember("enabled")) config_->mqtt.enabled = m["enabled"].asBool();
        if (m.isMember("broker")) config_->mqtt.broker = m["broker"].asString();
        if (m.isMember("port")) config_->mqtt.port = m["port"].asInt();
        if (m.isMember("username")) config_->mqtt.username = m["username"].asString();
        if (m.isMember("client_id")) config_->mqtt.client_id = m["client_id"].asString();
        if (m.isMember("password") && m["password"].asString() != "********")
            config_->mqtt.password = m["password"].asString();
    }

    if (j.isMember("llm")) {
        auto& l = j["llm"];
        if (l.isMember("enabled")) config_->llm.enabled = l["enabled"].asBool();
        if (l.isMember("provider")) config_->llm.provider = l["provider"].asString();
        if (l.isMember("endpoint")) config_->llm.endpoint = l["endpoint"].asString();
        if (l.isMember("model")) config_->llm.model = l["model"].asString();
        if (l.isMember("max_tokens")) config_->llm.max_tokens = std::max(1, l["max_tokens"].asInt());
        if (l.isMember("prompt_file")) config_->llm.prompt_file = l["prompt_file"].asString();
        if (l.isMember("api_key") && l["api_key"].asString() != "********")
            config_->llm.api_key = l["api_key"].asString();
    }

    if (j.isMember("ml_training")) {
        auto& ml = j["ml_training"];
        if (ml.isMember("enabled")) config_->ml_training.enabled = ml["enabled"].asBool();
        if (ml.isMember("schedule")) config_->ml_training.schedule = ml["schedule"].asString();
        if (ml.isMember("model_dir")) config_->ml_training.model_dir = ml["model_dir"].asString();
        if (ml.isMember("min_days")) config_->ml_training.min_days = ml["min_days"].asInt();
        if (ml.isMember("max_training_days")) config_->ml_training.max_training_days = ml["max_training_days"].asInt();
    }

    if (j.isMember("o2ring")) {
        auto& o = j["o2ring"];
        if (o.isMember("enabled")) config_->o2ring.enabled = o["enabled"].asBool();
        if (o.isMember("mode")) config_->o2ring.mode = o["mode"].asString();
        if (o.isMember("mule_url")) config_->o2ring.mule_url = o["mule_url"].asString();
        if (o.isMember("set_clock")) config_->o2ring.set_clock = o["set_clock"].asBool();
    }

    if (j.isMember("airsense11_ble")) {
        auto& b = j["airsense11_ble"];
        if (b.isMember("enabled")) config_->airsense11_ble.enabled = b["enabled"].asBool();
        if (b.isMember("address")) config_->airsense11_ble.address = b["address"].asString();
        if (b.isMember("capture")) config_->airsense11_ble.capture = b["capture"].asBool();   // SDD-071
        if (b.isMember("strict_stream_gaps"))   // PR #106, applied live by the reload
            config_->airsense11_ble.strict_stream_gaps = b["strict_stream_gaps"].asBool();
        if (b.isMember("live_stats")) config_->airsense11_ble.live_stats = b["live_stats"].asBool();
    }

    if (j.isMember("ds2_ble")) {   // SDD-064
        auto& b = j["ds2_ble"];
        if (b.isMember("enabled")) config_->ds2_ble.enabled = b["enabled"].asBool();
        if (b.isMember("address")) config_->ds2_ble.address = b["address"].asString();
        // SDD-064 D5a: the owner's choice of when it is read.
        if (b.isMember("read_mode"))
            config_->ds2_ble.read_mode = hms_cpap::ds2time::normaliseMode(b["read_mode"].asString());
        if (b.isMember("read_at") && hms_cpap::ds2time::parseTimeOfDay(b["read_at"].asString()))
            config_->ds2_ble.read_at = b["read_at"].asString();
    }

    if (j.isMember("prisma_ble")) {   // SDD-085
        auto& b = j["prisma_ble"];
        if (b.isMember("enabled")) config_->prisma_ble.enabled = b["enabled"].asBool();
        if (b.isMember("address")) config_->prisma_ble.address = b["address"].asString();
        // D2: the DreamStation 2's rule and its two settings.
        if (b.isMember("read_mode"))
            config_->prisma_ble.read_mode = hms_cpap::ds2time::normaliseMode(b["read_mode"].asString());
        if (b.isMember("read_at") && hms_cpap::ds2time::parseTimeOfDay(b["read_at"].asString()))
            config_->prisma_ble.read_at = b["read_at"].asString();
    }

    if (j.isMember("agent")) {
        auto& a = j["agent"];
        if (a.isMember("enabled")) config_->agent.enabled = a["enabled"].asBool();
        if (a.isMember("embed_model")) config_->agent.embed_model = a["embed_model"].asString();
        if (a.isMember("temperature")) config_->agent.temperature = a["temperature"].asDouble();
        if (a.isMember("max_iterations")) config_->agent.max_iterations = a["max_iterations"].asInt();
    }

    if (j.isMember("sleep_stage")) {
        auto& ss = j["sleep_stage"];
        if (ss.isMember("enabled")) config_->sleep_stage.enabled = ss["enabled"].asBool();
        if (ss.isMember("live_inference")) config_->sleep_stage.live_inference = ss["live_inference"].asBool();
        if (ss.isMember("model_dir")) config_->sleep_stage.model_dir = ss["model_dir"].asString();
        if (ss.isMember("model_version")) config_->sleep_stage.model_version = ss["model_version"].asString();
    }

    if (j.isMember("cpapdash")) {
        auto& cd = j["cpapdash"];
        if (cd.isMember("enabled")) config_->cpapdash.enabled = cd["enabled"].asBool();
        if (cd.isMember("api_url")) config_->cpapdash.api_url = cd["api_url"].asString();
        if (cd.isMember("token") && cd["token"].asString() != "********")
            config_->cpapdash.token = cd["token"].asString();
        if (cd.isMember("auto_sync")) config_->cpapdash.auto_sync = cd["auto_sync"].asBool();
        if (cd.isMember("stream"))    config_->cpapdash.stream = cd["stream"].asBool();
        if (cd.isMember("support_logs")) config_->cpapdash.support_logs = cd["support_logs"].asBool();
        if (cd.isMember("remote"))    config_->cpapdash.remote = cd["remote"].asBool();
    }

    // SDD-078 D1/D4: the Garmin account, masked as the token is. A changed
    // email or password drops Garmin's tokens for the old one; the next event
    // (this save included, below) signs in with the new.
    bool garmin_changed = false;
    if (j.isMember("garmin")) {
        auto& g = j["garmin"];
        if (g.isMember("enabled")) {
            garmin_changed |= config_->garmin.enabled != g["enabled"].asBool();
            config_->garmin.enabled = g["enabled"].asBool();
        }
        bool account_changed = false;
        if (g.isMember("email") && g["email"].asString() != config_->garmin.email) {
            config_->garmin.email = g["email"].asString();
            account_changed = true;
        }
        if (g.isMember("password") && g["password"].asString() != "********" &&
            g["password"].asString() != config_->garmin.password) {
            config_->garmin.password = g["password"].asString();
            account_changed = true;
        }
        if (account_changed) {
            config_->garmin.access_token.clear();
            config_->garmin.refresh_token.clear();
            config_->garmin.client_id.clear();
            config_->garmin.display_name.clear();
            garmin_changed = true;
        }
    }

    // Support log. Saved here but applied on restart: the tee owns fd 1 and 2
    // for the whole process, and swapping those under a running service to
    // satisfy a settings save is not worth the risk of losing output mid-write.
    if (j.isMember("logging")) {
        auto& l = j["logging"];
        if (l.isMember("enabled")) config_->logging.enabled = l["enabled"].asBool();
        if (l.isMember("file"))    config_->logging.file    = l["file"].asString();
        if (l.isMember("max_mb"))  config_->logging.max_mb  = std::max(1, l["max_mb"].asInt());
        if (l.isMember("keep"))    config_->logging.keep    = std::max(0, l["keep"].asInt());
    }

    if (j.isMember("sleephq")) {
        auto& sh = j["sleephq"];
        if (sh.isMember("enabled")) config_->sleephq.enabled = sh["enabled"].asBool();
        if (sh.isMember("client_id")) config_->sleephq.client_id = sh["client_id"].asString();
        if (sh.isMember("client_secret") && sh["client_secret"].asString() != "********")
            config_->sleephq.client_secret = sh["client_secret"].asString();
        if (sh.isMember("auto_on_session")) config_->sleephq.auto_on_session = sh["auto_on_session"].asBool();
        if (sh.isMember("auto_on_backfill")) config_->sleephq.auto_on_backfill = sh["auto_on_backfill"].asBool();
        if (sh.isMember("quiet_minutes")) config_->sleephq.quiet_minutes = std::max(1, sh["quiet_minutes"].asInt());
    }

    // SDD-103 D5: read at every store, so no restart is needed.
    if (j.isMember("download_oximetry") && j["download_oximetry"].isMember("enabled")) {
        config_->download_oximetry.enabled = j["download_oximetry"]["enabled"].asBool();
        oximetry_files::setEnabled(config_->download_oximetry.enabled);
    }

    // SDD-104: the Settings switch for serving the card. The card routes and
    // the mDNS advertisement read the flag at every request, so no restart.
    if (j.isMember("serve_cards") && j["serve_cards"].isMember("enabled"))
        config_->serve_cards.enabled = j["serve_cards"]["enabled"].asBool();

    // Save to disk
    config_->save(config_path_);

    // Signal hot-reload to BurstCollectorService
    if (burst_service_) burst_service_->markConfigDirty();

    // SDD-006 section 5: the cloud mirror took its settings once, in main.cpp,
    // and nothing re-applied them. A token pasted into the Settings page
    // therefore reached the file and the in-memory config but never the running
    // service, so the next sync still used the old one. The wizard's restart hid
    // this; the Settings page does not restart.
    applyCpapDash(cpapdashSettingsOf(*config_));
    // SDD-078 D2: saved Garmin settings are an event: sign in, then fetch.
    if (garmin_ && garmin_changed) garmin_->onSettingsSaved();
    // SDD-084: a Settings save is the health model's event too: the source,
    // the devices the settings configure, MQTT on or off, the data folder's
    // space, and whether the dashboard is servable.
    health::feed::configure(health::model(), *config_, AppConfig::dataDir(),
                            BurstCollectorService::airSense11BleCompiled());
    health::model().uiReady(uiServable(config_));

    // Return redacted config
    auto resp_json = config_->toJson();
    Json::Value result;
    Json::CharReaderBuilder builder;
    std::string errs;
    std::istringstream stream(resp_json.dump());
    Json::parseFromStream(builder, stream, &result, &errs);

    cb(jsonResp(result));
    // SDD-092: another open tab shows Settings too; it reloads them.
    liveChanged("settings");
}

// ---------------------------------------------------------------------------
// SDD-006 phase 2: database provisioning and apply
//
// Thin passthroughs. Everything decidable lives in SetupService, because the
// test binary excludes src/controllers entirely, so logic placed here cannot be
// tested at all.
// ---------------------------------------------------------------------------

namespace {

/// All three endpoints refuse once setup is finished, so a completed install
/// does not leave database provisioning exposed on the LAN forever.
bool setupStillOpen(const hms_cpap::AppConfig* cfg) {
    return cfg && !cfg->setup_complete;
}

/// SDD-012: the restart half of setupApply, shared with POST /api/config/restart.
///
/// Extracted rather than duplicated because the two callers must agree on the
/// answer. The Settings page needs the same restart the wizard already performs,
/// and a second copy of the mode decision is a second thing to get wrong.
///
/// Answers the request FIRST and restarts on a detached thread afterwards, so
/// the 202 is flushed to the browser rather than dying with the process. The
/// caller supplies `result` so each endpoint can add its own fields.
void respondAndRestart(std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                       Json::Value result) {
    const auto mode = SetupService::restartMode(SetupService::isSupervised(),
                                                SetupService::executablePath());

    result["restarting"] = (mode != SetupService::RestartMode::Unsupported);
    result["restart_mode"] =
        mode == SetupService::RestartMode::SupervisedExit ? "supervised"
      : mode == SetupService::RestartMode::ReExec        ? "reexec"
                                                         : "manual";
    if (mode == SetupService::RestartMode::Unsupported) {
        // Said plainly rather than pretended: a database change cannot take
        // effect without a restart, and if we cannot perform one the user has to.
        result["message"] = "Settings saved. Restart hms_cpap for them to take effect.";
    }

    auto resp = drogon::HttpResponse::newHttpJsonResponse(result);
    resp->setStatusCode(drogon::k202Accepted);
    cb(resp);

    if (mode == SetupService::RestartMode::Unsupported) return;

    // Only AFTER the response has been handed back, and on a detached thread, so
    // the 202 is actually flushed to the browser rather than dying with us.
    const std::string exe = SetupService::executablePath();
    auto shutdown = CpapController::shutdown_with_code_;
    std::thread([mode, exe, shutdown]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(750));
        if (mode == SetupService::RestartMode::SupervisedExit) {
            // The supervisor respawns us on a CLEAN exit 0. std::exit from this
            // thread was not clean: it ran destructors under the live Drogon
            // loop and died with 139, which the supervisor reads as a crash.
            if (shutdown) shutdown(0);
            else std::exit(0);
            return;
        }
        // The log tee's fd 1 and 2 are the write end of a pipe whose reader is
        // a thread of THIS image. An exec keeps fd 1 and 2 and drops the thread,
        // so the new image would log into a pipe nobody reads and freeze once
        // it filled (6.4.2, hmscpap-tapper41, 2026-11-18). stop() puts the real
        // console back on fd 1 and 2 and lets the pump drain the last lines to
        // the file; the new image starts its own tee.
        FileLogger::stop();
        // execv on POSIX; on Windows a fresh process that waits for this one to
        // end before it binds the port (utils/ReExec.h).
        reexec::replaceSelf(exe);
        // Only returns on failure, and by now the old process is no longer
        // serving usefully, so exiting lets a supervisor notice.
        std::exit(1);
    }).detach();
}

}  // namespace

void CpapController::setupTestDb(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!setupStillOpen(config_)) {
        cb(jsonError("Setup is already complete", drogon::k403Forbidden));
        return;
    }
    auto body = req->getJsonObject();
    if (!body) { cb(jsonError("Invalid JSON body", drogon::k400BadRequest)); return; }
    auto& d = *body;

    const std::string type = d.get("type", "sqlite").asString();
    if (!SetupService::supportsBackend(type)) {
        cb(jsonError("This build cannot open '" + type + "'", drogon::k400BadRequest));
        return;
    }

    const auto probe = SetupService::probeDatabase(
        type, d.get("host", "").asString(), d.get("port", 0).asInt(),
        d.get("name", "").asString(), d.get("user", "").asString(),
        d.get("password", "").asString(), d.get("sqlite_path", "").asString());

    Json::Value result;
    result["ok"] = probe.ok;
    result["error"] = probe.error;
    result["schema_present"] = probe.schema_present;
    result["session_count"] = static_cast<Json::Int64>(probe.session_count);
    cb(drogon::HttpResponse::newHttpJsonResponse(result));
}

void CpapController::setupCreateDb(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!setupStillOpen(config_)) {
        cb(jsonError("Setup is already complete", drogon::k403Forbidden));
        return;
    }
    auto body = req->getJsonObject();
    if (!body) { cb(jsonError("Invalid JSON body", drogon::k400BadRequest)); return; }
    auto& d = *body;

    const std::string type = d.get("type", "").asString();
    if (!SetupService::supportsBackend(type)) {
        cb(jsonError("This build cannot open '" + type + "'", drogon::k400BadRequest));
        return;
    }

    // Admin credentials are read here and never leave this scope: not written to
    // config.json, not echoed in the response, not logged.
    const auto result_probe = SetupService::provisionDatabase(
        type, d.get("host", "").asString(), d.get("port", 0).asInt(),
        d.get("name", "").asString(), d.get("user", "").asString(),
        d.get("password", "").asString(),
        d.get("admin_user", "").asString(), d.get("admin_password", "").asString());

    Json::Value result;
    result["ok"] = result_probe.ok;
    result["error"] = result_probe.error;
    result["schema_present"] = result_probe.schema_present;
    result["session_count"] = static_cast<Json::Int64>(result_probe.session_count);
    cb(drogon::HttpResponse::newHttpJsonResponse(result));
}

void CpapController::setupApply(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!config_) {
        cb(jsonError("Config not initialized", drogon::k500InternalServerError));
        return;
    }
    if (!setupStillOpen(config_)) {
        cb(jsonError("Setup is already complete", drogon::k403Forbidden));
        return;
    }
    auto body = req->getJsonObject();
    if (!body) { cb(jsonError("Invalid JSON body", drogon::k400BadRequest)); return; }
    auto& j = *body;

    if (j.isMember("database")) {
        auto& d = j["database"];
        const std::string type = d.get("type", "sqlite").asString();
        if (!SetupService::supportsBackend(type)) {
            cb(jsonError("This build cannot open '" + type + "'; refusing to write "
                         "a config that would stop the service from starting",
                         drogon::k400BadRequest));
            return;
        }
        config_->database.type = type;
        if (d.isMember("sqlite_path")) config_->database.sqlite_path = d["sqlite_path"].asString();
        if (d.isMember("host")) config_->database.host = d["host"].asString();
        if (d.isMember("port")) config_->database.port = d["port"].asInt();
        if (d.isMember("name")) config_->database.name = d["name"].asString();
        if (d.isMember("user")) config_->database.user = d["user"].asString();
        if (d.isMember("password")) config_->database.password = d["password"].asString();
    }
    if (j.isMember("source"))      config_->source = j["source"].asString();
    // SDD-037 D4: the wizard sends the same pair the Settings page does.
    {
        const bool has_t = j.isMember("transport");
        const bool has_f = j.isMember("format");
        if (has_t) config_->transport = AppConfig::supportedTransport(j["transport"].asString());
        if (has_f) config_->format    = j["format"].asString();
        if (has_t || has_f)
            config_->source = AppConfig::collectorSource(config_->transport, config_->format);
    }
    if (j.isMember("ezshare_url")) config_->ezshare_url = j["ezshare_url"].asString();
    if (j.isMember("flashair_url")) config_->flashair_url = j["flashair_url"].asString();
    if (j.isMember("local_dir"))   config_->local_dir = j["local_dir"].asString();
    if (j.isMember("archive_dir")) config_->archive_dir = j["archive_dir"].asString();

    // SDD-006 phase 3: the advanced groups. Each is applied ONLY when the wizard
    // sent it, because an untouched section must not overwrite what an upgrading
    // user already has in config.json.
    if (j.isMember("mqtt")) {
        auto& m = j["mqtt"];
        if (m.isMember("enabled"))  config_->mqtt.enabled  = m["enabled"].asBool();
        if (m.isMember("broker"))   config_->mqtt.broker   = m["broker"].asString();
        if (m.isMember("port"))     config_->mqtt.port     = m["port"].asInt();
        if (m.isMember("username")) config_->mqtt.username = m["username"].asString();
        if (m.isMember("password")) config_->mqtt.password = m["password"].asString();
    }
    if (j.isMember("llm")) {
        auto& l = j["llm"];
        if (l.isMember("enabled"))  config_->llm.enabled  = l["enabled"].asBool();
        if (l.isMember("provider")) config_->llm.provider = l["provider"].asString();
        if (l.isMember("endpoint")) config_->llm.endpoint = l["endpoint"].asString();
        if (l.isMember("model"))    config_->llm.model    = l["model"].asString();
    }
    if (j.isMember("ml_training") && j["ml_training"].isMember("enabled"))
        config_->ml_training.enabled = j["ml_training"]["enabled"].asBool();
    if (j.isMember("sleep_stage") && j["sleep_stage"].isMember("enabled"))
        config_->sleep_stage.enabled = j["sleep_stage"]["enabled"].asBool();
    if (j.isMember("cpapdash")) {
        auto& c = j["cpapdash"];
        if (c.isMember("enabled"))   config_->cpapdash.enabled   = c["enabled"].asBool();
        if (c.isMember("api_url"))   config_->cpapdash.api_url   = c["api_url"].asString();
        if (c.isMember("token"))     config_->cpapdash.token     = c["token"].asString();
        if (c.isMember("auto_sync")) config_->cpapdash.auto_sync = c["auto_sync"].asBool();
        if (c.isMember("stream"))    config_->cpapdash.stream    = c["stream"].asBool();
        if (c.isMember("support_logs")) config_->cpapdash.support_logs = c["support_logs"].asBool();
        if (c.isMember("remote"))    config_->cpapdash.remote    = c["remote"].asBool();
    }
    // SDD-104 D3: read live by the card routes, so no restart is needed.
    if (j.isMember("serve_cards") && j["serve_cards"].isMember("enabled"))
        config_->serve_cards.enabled = j["serve_cards"]["enabled"].asBool();

    config_->setup_complete = true;
    config_->save(config_path_);

    Json::Value result;
    result["accepted"] = true;
    respondAndRestart(std::move(cb), result);
}

/// SDD-012: POST /api/config/restart
///
/// The Settings page counterpart to the wizard's restart. PUT /api/config
/// re-applies only the burst collector and the cloud mirror; every other
/// setting reaches the file and the in-memory config but never the running
/// service, and until now the page had no way to say so or fix it. setupApply
/// is gated by setupStillOpen(), so a completed install could not restart at
/// all.
///
/// This restarts and nothing else. It does not touch config, does not set
/// setup_complete, and does not reopen any of the SDD-006 provisioning surface
/// to a finished install.
void CpapController::configRestart(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    Json::Value result;
    result["accepted"] = true;
    respondAndRestart(std::move(cb), result);
}

/// SDD-073 D4, D8, D10: POST /api/sleepbridge/{sender}/use, {"restart": bool}
/// (true when left out). The one code path behind the installer's waiting
/// step, the web wizard, the Devices page and Settings > Source: the Local
/// folder source at the bridge's folder, with its card format
/// (sleepbridge/BridgeSource.h), saved and applied as PUT /api/config does.
/// The upload and the re-parse are wired at start from the card folder, so a
/// first bridge source needs the restart; the web wizard asks for none, since
/// its own finish restarts.
void CpapController::useSleepBridge(const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                    const std::string& sender) {
    if (!config_) {
        cb(jsonError("Config not initialized", drogon::k500InternalServerError));
        return;
    }
    std::string why;
    const auto src = sleepbridge::bridgeSource(sleepbridge_status_ ? sleepbridge_status_() : Json::Value(),
                                               sender, &why);
    if (!src) {
        Json::Value v;
        v["ok"]    = false;
        v["error"] = why;
        auto resp  = drogon::HttpResponse::newHttpJsonResponse(v);
        resp->setStatusCode(drogon::k404NotFound);
        cb(resp);
        return;
    }
    bool restart = true;
    if (auto body = req->getJsonObject(); body && body->isMember("restart")) restart = (*body)["restart"].asBool();

    config_->transport = "local";
    config_->format    = src->format;
    config_->local_dir = src->local_dir;
    config_->source    = AppConfig::collectorSource(config_->transport, config_->format);
    // Ticket 210: CPAP_LOCAL_DIR with the rest, or the SleepHQ export and the
    // reports keep reading the folder from before the switch.
#ifdef _WIN32
    _putenv_s("CPAP_SOURCE", config_->source.c_str());
    _putenv_s("CPAP_TRANSPORT", config_->transport.c_str());
    _putenv_s("CPAP_FORMAT", config_->format.c_str());
    _putenv_s("CPAP_LOCAL_DIR", config_->local_dir.c_str());
#else
    setenv("CPAP_SOURCE", config_->source.c_str(), 1);
    setenv("CPAP_TRANSPORT", config_->transport.c_str(), 1);
    setenv("CPAP_FORMAT", config_->format.c_str(), 1);
    setenv("CPAP_LOCAL_DIR", config_->local_dir.c_str(), 1);
#endif
    config_->save(config_path_);
    if (burst_service_) burst_service_->markConfigDirty();
    std::cout << "Sleep Bridge: " << sender << "'s folder is the source now (" << src->local_dir << ", "
              << src->format << ")" << std::endl;

    Json::Value result;
    result["ok"]           = true;
    result["sender"]       = sender;
    result["local_dir"]    = src->local_dir;
    result["format"]       = src->format;
    result["format_known"] = src->format_known;
    if (restart) {
        respondAndRestart(std::move(cb), result);
        return;
    }
    result["restarting"] = false;
    cb(jsonResp(result));
}

/// SDD-073 D3: GET /api/sleepbridge/qr?text=... -> {"size":N,"rows":["0101",...]}.
/// platform SDD-074 D6: POST /api/sleepbridge/{sender}/cards/forget, {"key":
/// "<spc>-<data begin>-<volume serial>"} as GET /api/sleepbridge lists it.
/// The card's image and kept card read go; it starts over when seen again.
void CpapController::forgetSleepBridgeCard(const drogon::HttpRequestPtr& req,
                                           std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                           const std::string& sender) {
    if (!sleepbridge_forget_card_) {
        cb(jsonError("The Sleep Bridge receiver is off", drogon::k404NotFound));
        return;
    }
    const auto body = req->getJsonObject();
    if (!body || !(*body)["key"].isString()) {
        cb(jsonError("key required", drogon::k400BadRequest));
        return;
    }
    const auto [status, out] = sleepbridge_forget_card_(sender, (*body)["key"].asString());
    auto resp = drogon::HttpResponse::newHttpJsonResponse(out);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(status));
    cb(resp);
}

void CpapController::sleepBridgeQr(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    const std::string text = req->getParameter("text");
    // Issue #225: 64 was a Sleep Bridge address's length, too short for the
    // Apple Watch's phone page on a long host name. The encoder takes up to
    // 213 bytes (version 10, level M) and refuses longer itself, below.
    if (text.empty() || text.size() > 213) {
        cb(jsonError("text: 1 to 213 characters", drogon::k400BadRequest));
        return;
    }
    const auto code = qr::encode(text);
    if (!code) {
        cb(jsonError("text does not fit a QR code", drogon::k400BadRequest));
        return;
    }
    Json::Value v;
    v["size"] = code->size;
    Json::Value rows(Json::arrayValue);
    for (const auto& r : qr::rows(*code)) rows.append(r);
    v["rows"] = rows;
    cb(jsonResp(v));
}

void CpapController::autostartState(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    const bool supervised = SetupService::isSupervised();
    const bool containerised = SetupService::isContainerised();
    const auto owner = SetupService::autostartOwner(supervised, containerised);
    const auto entry = SetupService::autostartEntry(SetupService::executablePath(),
                                                    hms_cpap::AppConfig::homeDir());

    Json::Value result;
    result["can_manage"] = (owner == SetupService::AutostartOwner::Us);
    result["owner"] = SetupService::autostartOwnerString(owner);
    result["supervised"] = supervised;
    result["containerised"] = containerised;
    // Said rather than left blank: a user who cannot tick the box deserves to
    // know what IS keeping the service running, and what to do if nothing is.
    if (owner == SetupService::AutostartOwner::Container) {
        result["message"] =
            "Docker starts this service, so there is nothing to enable here. "
            "To survive a reboot, make sure the container uses "
            "restart: unless-stopped and that Docker itself starts at boot.";
    } else if (owner == SetupService::AutostartOwner::DesktopShell) {
        result["message"] = "Managed by HmsCpap Installer.";
    }
    result["supported"] = entry.error.empty();
    result["error"] = entry.error;

    bool installed = false;
#ifndef _WIN32
    if (!entry.path.empty()) {
        std::error_code ec;
        installed = std::filesystem::exists(entry.path, ec) && !ec;
    }
#endif
    result["installed"] = installed;
    cb(drogon::HttpResponse::newHttpJsonResponse(result));
}

void CpapController::setupAutostart(const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto body = req->getJsonObject();
    const bool enable = body && body->isMember("enabled")
                        ? (*body)["enabled"].asBool() : true;

    const auto owner = SetupService::autostartOwner(SetupService::isSupervised(),
                                                    SetupService::isContainerised());
    if (owner != SetupService::AutostartOwner::Us) {
        // Not an error, a division of labour. Refusing with the reason beats
        // writing a systemd unit into a container that has no systemd, which
        // would silently look like it worked.
        cb(jsonError(owner == SetupService::AutostartOwner::Container
                         ? "Docker manages this service; use a restart policy instead"
                         : "Autostart is managed by HmsCpap Installer",
                     drogon::k409Conflict));
        return;
    }

    const bool boot = body && body->isMember("scope") &&
                      (*body)["scope"].asString() == "boot";
    const auto scope = boot ? SetupService::AutostartScope::Boot
                            : SetupService::AutostartScope::Login;

    const auto entry = SetupService::autostartEntry(SetupService::executablePath(),
                                                    hms_cpap::AppConfig::homeDir(),
                                                    scope);
    if (!entry.error.empty()) {
        cb(jsonError(entry.error, drogon::k400BadRequest));
        return;
    }

    Json::Value result;

    if (boot) {
        // A boot service lives somewhere only root can write, and this process
        // never elevates itself. So stage the generated file where the user can
        // reach it and hand back the exact command to run. Telling someone what
        // to run beats silently failing to write /Library or /etc.
        std::string staged;
        if (!entry.content.empty()) {
            staged = hms_cpap::AppConfig::dataDir() + "/" +
                     std::filesystem::path(entry.path).filename().string();
            try {
                std::filesystem::create_directories(hms_cpap::AppConfig::dataDir());
                std::ofstream out(staged);
                if (!out) throw std::runtime_error("cannot write " + staged);
                out << entry.content;
            } catch (const std::exception& e) {
                cb(jsonError(e.what(), drogon::k500InternalServerError));
                return;
            }
        }
        std::string cmd = enable ? entry.install_command : entry.uninstall_command;
        if (!staged.empty()) {
            const std::string ph = "<generated>";
            const auto pos = cmd.find(ph);
            if (pos != std::string::npos) cmd.replace(pos, ph.size(), staged);
        }

        result["ok"] = true;
        result["scope"] = "boot";
        result["needs_elevation"] = entry.needs_elevation;
        result["staged_file"] = staged;
        result["command"] = cmd;
        result["target_path"] = entry.path;
        result["requires_helper"] = entry.requires_helper;
        result["alternative_command"] = entry.alternative_command;
        result["note"] = "Starts at boot, before anyone logs in. Run the command "
                         "above once; it needs administrator rights.";
        cb(drogon::HttpResponse::newHttpJsonResponse(result));
        return;
    }
#ifdef _WIN32
    // Registry work is left to the installer rather than hand-rolled here; the
    // zip user on Windows is told what to do instead of being lied to.
    result["ok"] = false;
    result["message"] = "On Windows, use HmsCpap Installer to start at login.";
    cb(drogon::HttpResponse::newHttpJsonResponse(result));
    return;
#else
    try {
        const auto path = std::filesystem::path(entry.path);
        if (enable) {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream out(path);
            if (!out) throw std::runtime_error("cannot write " + entry.path);
            out << entry.content;
            out.close();
        } else {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
        result["ok"] = true;
        result["installed"] = enable;
        result["path"] = entry.path;
        // Said explicitly, because "autostart" reads as "on boot" to most people
        // and this is not that.
        result["note"] = enable
            ? "Starts when you log in, not when the machine boots."
            : "";
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
        return;
    }
    cb(drogon::HttpResponse::newHttpJsonResponse(result));
#endif
}

void CpapController::logs(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    namespace fs = std::filesystem;

    // The active path when logging is on; otherwise where it WOULD be written,
    // so the page can say "logging is off" and still name the file.
    std::string path = FileLogger::activePath();
    const bool active = !path.empty();
    if (path.empty()) path = FileLogger::defaultPath();

    int want = 2000;
    if (auto p = req->getParameter("lines"); !p.empty()) {
        try { want = std::max(1, std::min(50000, std::stoi(p))); } catch (...) {}
    }
    // SDD-059: a byte cursor. `after` asks for what is new since an answer's
    // `end` (with its `file_id`), `before` for the page ending at an answer's
    // `start`. Neither reads the file from its beginning.
    auto offsetParam = [&](const char* name) -> std::optional<std::uint64_t> {
        const auto p = req->getParameter(name);
        if (p.empty()) return std::nullopt;
        try { return static_cast<std::uint64_t>(std::stoull(p)); } catch (...) { return std::nullopt; }
    };
    const auto after  = offsetParam("after");
    const auto before = offsetParam("before");

    Json::Value result;
    result["path"]    = path;
    result["active"]  = active;

    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    result["size_bytes"] = ec ? 0 : static_cast<Json::UInt64>(size);

    namespace lt = hms_cpap::logtail;
    const lt::Chunk c = after  ? lt::after(path, *after, req->getParameter("file_id"),
                                           static_cast<std::size_t>(want))
                      : before ? lt::before(path, *before, static_cast<std::size_t>(want))
                               : lt::tail(path, static_cast<std::size_t>(want));
    if (!c.readable) {
        result["lines"]     = Json::Value(Json::arrayValue);
        result["truncated"] = false;
        result["error"]     = active ? "log file is not readable yet"
                                     : "logging is disabled";
        cb(jsonResp(result));
        return;
    }

    Json::Value arr(Json::arrayValue);
    for (const auto& l : c.lines) arr.append(l);
    result["lines"]      = arr;
    result["start"]      = static_cast<Json::UInt64>(c.start);
    result["end"]        = static_cast<Json::UInt64>(c.end);
    result["file_id"]    = c.file_id;
    result["size_bytes"] = static_cast<Json::UInt64>(c.size);
    result["truncated"]  = c.start > 0;   // older lines are in the file
    result["at_start"]   = c.start == 0;
    if (after) {
        result["rotated"] = c.rotated;
        result["more"]    = c.more;
    }
    if (!after && !before) {
        // Today's answer for a caller that sends `lines` alone (SDD-059 D6):
        // the file's line count, which only this form reads the file for.
        std::ifstream in(path, std::ios::binary);
        std::uintmax_t total = 0;
        std::string line;
        while (std::getline(in, line)) ++total;
        result["total_lines"] = static_cast<Json::UInt64>(total);
    }
    cb(jsonResp(result));
}

void CpapController::setMyAirService(std::shared_ptr<hms_cpap::MyAirService> svc) {
    myair_ = std::move(svc);
}

void CpapController::cpapdashStreamStatus(const drogon::HttpRequestPtr&,
                                          std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!stream_) {
        Json::Value j;
        j["stream"] = config_ ? config_->cpapdash.stream : false;
        j["state"] = "unavailable";
        cb(jsonResp(j));
        return;
    }
    cb(jsonResp(stream_->status().toJson()));
}

void CpapController::cpapdashDisconnect(const drogon::HttpRequestPtr& req,
                                        std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto d = disconnect_;
    if (!d) {
        cb(jsonError("CpapDash is not available on this instance", drogon::k503ServiceUnavailable));
        return;
    }
    // Paired phones reach this route through the relay's tunnel (SDD-105 Q2).
    const bool tunnel = remote::cameThroughTunnel(req->getHeader("X-Hms-Remote"));
    // The cloud call waits up to 15 s: off the event loop, as /api/remote is.
    std::thread([d, tunnel, cb = std::move(cb)] {
        const CpapDashDisconnect::Answer a = d->disconnect(tunnel);
        auto resp = drogon::HttpResponse::newHttpJsonResponse(a.body);
        resp->setStatusCode(static_cast<drogon::HttpStatusCode>(a.status));
        cb(resp);
    }).detach();
}

void CpapController::myairStatus(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!myair_) {
        // Not constructed, which is the ordinary state for the many installs
        // with no myAir account. Answer the shape rather than an error.
        Json::Value j;
        j["enabled"] = false;
        j["connected"] = false;
        j["available"] = false;
        cb(jsonResp(j));
        return;
    }
    auto j = myair_->status();
    j["available"] = true;
    cb(jsonResp(j));
}

void CpapController::myairConnect(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!myair_) {
        cb(jsonError("myAir support is not available on this instance",
                     drogon::k503ServiceUnavailable));
        return;
    }
    auto body = req->getJsonObject();
    if (!body) {
        cb(jsonError("JSON body required", drogon::k400BadRequest));
        return;
    }
    const std::string username = (*body)["username"].asString();
    const std::string password = (*body)["password"].asString();
    const std::string region = (*body).isMember("region") ? (*body)["region"].asString() : "NA";

    std::string err;
    const auto state = myair_->signIn(username, password, region, err);

    Json::Value j;
    if (state == hms_cpap::MyAirAuthState::Ok) {
        j["status"] = "connected";
        // Said back to the user because it is the reassuring half of handing
        // over a password: it is already gone.
        j["message"] = "Connected. The password has been replaced by a revocable "
                       "token and was not stored.";
    } else if (state == hms_cpap::MyAirAuthState::MfaRequired) {
        j["status"] = "code_required";
        j["message"] = "ResMed emailed a verification code. Enter it to finish.";
    } else {
        j["status"] = "failed";
        j["message"] = err;
    }
    cb(jsonResp(j));
}

void CpapController::myairVerify(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!myair_) {
        cb(jsonError("myAir support is not available on this instance",
                     drogon::k503ServiceUnavailable));
        return;
    }
    auto body = req->getJsonObject();
    if (!body) {
        cb(jsonError("JSON body required", drogon::k400BadRequest));
        return;
    }
    std::string err;
    const auto state = myair_->verifyMfa((*body)["code"].asString(), err);

    Json::Value j;
    if (state == hms_cpap::MyAirAuthState::Ok) {
        j["status"] = "connected";
        j["message"] = "Connected. The password has been replaced by a revocable "
                       "token and was not stored.";
    } else {
        j["status"] = "failed";
        j["message"] = err;
    }
    cb(jsonResp(j));
}

void CpapController::myairDisconnect(const drogon::HttpRequestPtr&,
                                      std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!myair_) {
        cb(jsonError("myAir support is not available on this instance",
                     drogon::k503ServiceUnavailable));
        return;
    }
    myair_->disconnect();
    Json::Value j;
    j["status"] = "disconnected";
    j["message"] = "Disconnected. Nights already fetched are kept.";
    cb(jsonResp(j));
}

// ── SDD-057: AirSense 11 pairing over this host's Bluetooth ──

namespace {

drogon::HttpResponsePtr as11Resp(const hms_cpap::as11api::Reply& r) {
    auto resp = jsonResp(r.body);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(r.status));
    return resp;
}

} // namespace

void CpapController::as11BleStatus(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto p = burst_service_ ? burst_service_->getAirSense11Pairing() : nullptr;
    const bool enabled = config_ && config_->airsense11_ble.enabled;
    auto r = hms_cpap::as11api::status(p.get(), BurstCollectorService::airSense11BleCompiled(), enabled);
    // SDD-062: the summary pulls, beside the link.
    const auto f = burst_service_ ? burst_service_->as11Facts() : BurstCollectorService::As11Facts{};
    r.body["last_summary_at"]    = static_cast<Json::Int64>(f.summary_at);
    r.body["last_summary_day"]   = f.summary_day;
    r.body["last_summary_error"] = f.error;
    r.body["pull_due"]           = f.pull_due;
    // SDD-071 D4: the capture file, so the person can find it to send.
    Json::Value cap(Json::objectValue);
    cap["enabled"] = config_ && config_->airsense11_ble.capture;
    cap["path"]    = "";
    cap["bytes"]   = static_cast<Json::Int64>(0);
#ifdef WITH_BLE
    if (auto ble = std::dynamic_pointer_cast<AirSense11BleClient>(p)) {
        cap["path"]  = ble->capturePath();
        cap["bytes"] = static_cast<Json::Int64>(ble->captureBytes());
    }
#endif
    r.body["capture"] = cap;
    cb(as11Resp(r));
}

// The two steps block for a scan, a connect and a reply (tens of seconds at
// worst), so they run off the web server's threads.
void CpapController::as11PairStart(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto p = burst_service_ ? burst_service_->getAirSense11Pairing() : nullptr;
    const bool enabled = config_ && config_->airsense11_ble.enabled;
    std::thread([p, enabled, cb = std::move(cb)]() {
        cb(as11Resp(hms_cpap::as11api::start(p.get(), BurstCollectorService::airSense11BleCompiled(),
                                             enabled)));
    }).detach();
}

void CpapController::as11PairConfirm(const drogon::HttpRequestPtr& req,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto p = burst_service_ ? burst_service_->getAirSense11Pairing() : nullptr;
    const bool enabled = config_ && config_->airsense11_ble.enabled;
    auto body = req->getJsonObject();
    const std::string code = (body && body->isMember("code")) ? (*body)["code"].asString() : "";
    std::thread([p, enabled, code, cb = std::move(cb)]() {
        cb(as11Resp(hms_cpap::as11api::confirm(p.get(), BurstCollectorService::airSense11BleCompiled(),
                                               enabled, code)));
    }).detach();
}

void CpapController::as11PairCancel(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto p = burst_service_ ? burst_service_->getAirSense11Pairing() : nullptr;
    cb(as11Resp(hms_cpap::as11api::cancel(p.get())));
}

// ── SDD-064: a DreamStation 2 over this host's Bluetooth ──

namespace {

drogon::HttpResponsePtr ds2Resp(const hms_cpap::ds2api::Reply& r) {
    auto resp = jsonResp(r.body);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(r.status));
    return resp;
}

} // namespace

void CpapController::ds2BleStatus(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    const bool enabled = config_ && config_->ds2_ble.enabled;
    const auto trigger = burst_service_ ? burst_service_->ds2Trigger() : hms_cpap::ds2api::Trigger{};
    cb(ds2Resp(hms_cpap::ds2api::status(r.get(), BurstCollectorService::ds2BleCompiled(), enabled, trigger)));
}

void CpapController::ds2ImportFrom(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    auto body = req->getJsonObject();
    cb(ds2Resp(hms_cpap::ds2api::setImportFrom(r.get(), body ? *body : Json::Value())));
}

void CpapController::ds2PairStart(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    const bool enabled = config_ && config_->ds2_ble.enabled;
    cb(ds2Resp(hms_cpap::ds2api::pairStart(r.get(), BurstCollectorService::ds2BleCompiled(), enabled)));
}

void CpapController::ds2PairConfirm(const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    auto body = req->getJsonObject();
    cb(ds2Resp(hms_cpap::ds2api::pairConfirm(r.get(), body ? *body : Json::Value())));
}

void CpapController::ds2PairCancel(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    cb(ds2Resp(hms_cpap::ds2api::pairCancel(r.get())));
}

void CpapController::ds2Read(const drogon::HttpRequestPtr&,
                             std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    const bool enabled = config_ && config_->ds2_ble.enabled;
    auto* svc = burst_service_;
    cb(ds2Resp(hms_cpap::ds2api::read(r.get(), BurstCollectorService::ds2BleCompiled(), enabled,
                                      [svc] { return svc && svc->requestDs2Read(); })));
}

void CpapController::ds2Forget(const drogon::HttpRequestPtr&,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getDs2Reader() : nullptr;
    cb(ds2Resp(hms_cpap::ds2api::forget(r.get())));
}

// ── SDD-085: a Löwenstein prisma over this host's Bluetooth ──

namespace {

drogon::HttpResponsePtr prismaResp(const hms_cpap::prismaapi::Reply& r) {
    auto resp = jsonResp(r.body);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(r.status));
    return resp;
}

} // namespace

void CpapController::prismaBleStatus(const drogon::HttpRequestPtr&,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    const bool enabled = config_ && config_->prisma_ble.enabled;
    const auto trigger = burst_service_ ? burst_service_->prismaTrigger() : hms_cpap::prismaapi::Trigger{};
    cb(prismaResp(hms_cpap::prismaapi::status(r.get(), BurstCollectorService::ds2BleCompiled(), enabled, trigger)));
}

void CpapController::prismaPairStart(const drogon::HttpRequestPtr& req,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    const bool enabled = config_ && config_->prisma_ble.enabled;
    auto body = req->getJsonObject();
    cb(prismaResp(hms_cpap::prismaapi::pairStart(r.get(), BurstCollectorService::ds2BleCompiled(), enabled,
                                                 body ? *body : Json::Value())));
}

void CpapController::prismaPairCode(const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    auto body = req->getJsonObject();
    cb(prismaResp(hms_cpap::prismaapi::pairCode(r.get(), body ? *body : Json::Value())));
}

void CpapController::prismaPairCancel(const drogon::HttpRequestPtr&,
                                      std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    cb(prismaResp(hms_cpap::prismaapi::pairCancel(r.get())));
}

void CpapController::prismaRead(const drogon::HttpRequestPtr&,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    const bool enabled = config_ && config_->prisma_ble.enabled;
    cb(prismaResp(hms_cpap::prismaapi::read(r.get(), BurstCollectorService::ds2BleCompiled(), enabled)));
}

void CpapController::prismaForget(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    cb(prismaResp(hms_cpap::prismaapi::forget(r.get())));
}

void CpapController::prismaLive(const drogon::HttpRequestPtr&,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto r = burst_service_ ? burst_service_->getPrismaReader() : nullptr;
    const bool enabled = config_ && config_->prisma_ble.enabled;
    cb(jsonResp(hms_cpap::prismaapi::live(r.get(), enabled)));
}

void CpapController::myairCompare(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    std::string start = req->getParameter("start");
    std::string end = req->getParameter("end");
    if (start.empty() || end.empty()) {
        cb(jsonError("start and end params required", drogon::k400BadRequest));
        return;
    }
    // Not configured is not an error. The dashboard already knows from
    // /api/capabilities whether to ask, and anything else that calls this gets
    // one shape back rather than having to tell 404 from empty.
    if (!config_ || !config_->myair.enabled) {
        Json::Value empty(Json::arrayValue);
        cb(jsonResp(empty));
        return;
    }
    try {
        cb(jsonResp(qs_->getMyAirComparison(start, end)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::capabilities(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    const auto caps = SetupService::capabilities();

    Json::Value result;
    result["version"] = caps.version;
    result["platform"] = caps.platform;
    result["data_dir"] = caps.data_dir;
    // SDD-067 D7: every page shows a banner while this run is a fallback.
    // Here and not in /api/config, which the Settings page writes back.
    if (caps.data_dir_fallback) {
        Json::Value fb;
        fb["wanted"] = caps.data_dir_fallback->wanted;
        fb["in_use"] = caps.data_dir_fallback->in_use;
        result["data_dir_fallback"] = fb;
    }

    Json::Value backends(Json::arrayValue);
    for (const auto& b : caps.backends) backends.append(b);
    result["backends"] = backends;

    Json::Value features;
    features["pdf_reports"] = caps.pdf_reports;
    features["mdns_discovery"] = caps.mdns_discovery;
    // SDD-090: /api/ha/watch and /api/ha/owner are served. The CpapDash Home
    // Assistant integration asks for this flag, not for a version number.
    features["ha_watch"] = true;
    // SDD-020. The dashboard gates its myAir card on this, so a user with no
    // myAir account never sees a panel about a service they do not use.
    //
    // Read from the live AppConfig rather than the environment, because that is
    // where config.json lands and where the settings page writes. Reported as
    // CONFIGURED rather than merely enabled: a toggle switched on with an empty
    // password is not a working integration and must not promise one.
    // A password OR a refresh token counts: after the first sign-in the password
    // is erased on purpose, and requiring it would hide the panel from exactly
    // the users for whom it is working.
    features["myair"] = config_ && config_->myair.enabled &&
                        !config_->myair.username.empty() &&
                        (!config_->myair.password.empty() ||
                         !config_->myair.refresh_token.empty());
    result["features"] = features;

    // SDD-010: the local folder must be the card ROOT, the folder holding both
    // STR.edf and DATALOG. When it is not, ingestion stops but the dashboard
    // keeps serving whatever is already stored, so the ONLY way the user learns
    // why nothing new is arriving is a banner. This is what feeds it.
    //
    // Computed here, on demand, rather than cached from the collector. It costs
    // a couple of stat calls, it can never go stale, and a share that mounts
    // late clears the banner on the next page load with no restart.
    //
    // ONLY for source=local. Lowenstein points local_dir at a Prisma tree that
    // has no DATALOG at all, so classifying it would hard-fail a setup that is
    // working perfectly well.
    // SDD-022: this classifier is FORMAT-specific, not transport-specific. It
    // looks for a ResMed DATALOG tree, and a Prisma or S.Box card has none, so
    // running it on those would hard-fail a setup that is working perfectly
    // well. The old comment said exactly that in prose; now the code says it.
    //
    // Read from the live config, as the collector does. CPAP_LOCAL_DIR is put
    // in the environment once at startup, so a folder changed in Settings
    // never reached this check: the banner kept describing the folder the
    // service started with.
    const std::string source = config_ ? config_->legacySource()
                                       : ConfigManager::get("CPAP_SOURCE", "ezshare");
    if (AppConfig::transportForSource(source) == "local"
        && AppConfig::formatForSource(source) == "resmed") {
        const std::string dir = config_ ? config_->local_dir
                                        : ConfigManager::get("CPAP_LOCAL_DIR", "");
        // Issue #59: no folder, with the AirSense 11 read over Bluetooth, is a
        // Bluetooth-only setup whose nights ARE being imported: no banner. A
        // folder that is set and wrong still raises it.
        if (const auto banner =
                localSourceBanner(dir, config_ && config_->airsense11_ble.enabled)) {
            Json::Value err;
            err["layout"]  = localDirLayoutString(banner->layout);
            err["path"]    = dir;
            err["problem"] = banner->problem;
            err["remedy"]  = banner->remedy;
            result["config_error"] = err;
        }
    }

    cb(jsonResp(result));
}

void CpapController::setupComplete(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!config_) {
        cb(jsonError("Config not initialized", drogon::k500InternalServerError));
        return;
    }
    config_->setup_complete = true;
    config_->save(config_path_);

    Json::Value result;
    result["status"] = "ok";
    result["setup_complete"] = true;
    cb(jsonResp(result));
}

void CpapController::testEzshare(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // SDD-062 D9: ?transport=flashair probes a FlashAir with its own listing;
    // anything else is the ez Share's probe, as before.
    const bool flashair = req->getParameter("transport") == "flashair";
    std::string url = req->getParameter("url");
    if (url.empty() && config_) url = flashair ? config_->flashair_url : config_->ezshare_url;

    // Blocks this Drogon worker for up to the client's 10 s connect timeout,
    // the same trade discoverDevices makes for its scan.
    const auto probe = flashair ? SetupService::probeFlashair(url) : SetupService::probeEzshare(url);

    Json::Value result;
    result["url"] = probe.url.empty() ? url : probe.url;
    result["transport"] = flashair ? "flashair" : "ezshare";
    result["configured"] = !url.empty();
    result["status"] = probe.ok ? "ok" : "failed";
    if (!probe.ok) result["error"] = probe.error;
    if (!probe.bridge_serial.empty()) {
        result["bridge_serial"] = probe.bridge_serial;
        result["bridge_fw"] = probe.bridge_fw;
    }
    result["tested_at"] = static_cast<Json::Int64>(std::time(nullptr));
    devices::rememberSourceProbe(result);
    cb(jsonResp(result));
}

void CpapController::testBle(const drogon::HttpRequestPtr&,
                              std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // The host's transport (BlueZ, CoreBluetooth or WinRT), asked without
    // switching anything on.
    const auto probe = hms_cpap::ble::probe();
    Json::Value result;
    result["compiled"] = probe.compiled;
    result["backend"] = probe.backend;
    if (!probe.compiled) {
        result["available"] = false;
        result["status"] = "not_compiled";
        cb(jsonResp(result));
        return;
    }
    using hms_cpap::ble::Radio;
    if (!probe.radio.adapter.empty()) result["adapter"] = probe.radio.adapter;
    // An adapter that is switched off is still an adapter: the direct mode
    // switches it on when it needs it where the OS allows (Linux).
    result["available"] = probe.radio.state == Radio::Ready || probe.radio.state == Radio::Off ||
                          probe.radio.state == Radio::RfKilled;
    switch (probe.radio.state) {
    case Radio::Ready:        result["status"] = "adapter_found"; break;
    case Radio::Off:
    case Radio::RfKilled:     result["status"] = "radio_off"; break;
    case Radio::Unauthorized: result["status"] = "unauthorized"; break;
    case Radio::NoAdapter:    result["status"] = "no_adapter"; break;
    case Radio::Failed:       result["status"] = "bluez_error"; break;
    }
    if (!probe.radio.detail.empty()) result["error"] = probe.radio.detail;
    cb(jsonResp(result));
}

void CpapController::triggerMlTrain(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (ml_train_trigger_) {
        ml_train_trigger_();
        Json::Value result;
        result["status"] = "training_started";
        cb(jsonResp(result));
    } else {
        cb(jsonError("ML training not configured", drogon::k503ServiceUnavailable));
    }
}

void CpapController::mlStatus(const drogon::HttpRequestPtr&,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (ml_status_getter_) {
        cb(jsonResp(ml_status_getter_()));
    } else {
        Json::Value result;
        result["status"] = "not_configured";
        result["last_trained"] = "never";
        result["models"] = Json::Value(Json::arrayValue);
        cb(jsonResp(result));
    }
}

void CpapController::getLlmPrompt(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // #77: the same file the summary generator reads.
    const std::string path = AppConfig::llmPromptPath(config_);

    Json::Value result;
    result["path"] = path;
    try {
        std::ifstream f(path);
        if (f.is_open()) {
            std::ostringstream ss;
            ss << f.rdbuf();
            result["prompt"] = ss.str();
        } else {
            result["prompt"] = "";
        }
    } catch (...) {
        result["prompt"] = "";
    }
    cb(jsonResp(result));
}

void CpapController::updateLlmPrompt(const drogon::HttpRequestPtr& req,
                                      std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    auto body = req->getJsonObject();
    if (!body || !(*body).isMember("prompt")) {
        cb(jsonError("Missing 'prompt' field", drogon::k400BadRequest));
        return;
    }

    // #77: the same file the summary generator reads, so a save takes effect
    // at the next summary with no restart.
    const std::string path = AppConfig::llmPromptPath(config_);

    try {
        std::error_code ec;
        const auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f << (*body)["prompt"].asString();
        f.close();
        if (!f) {
            cb(jsonError("Failed to write prompt to " + path, drogon::k500InternalServerError));
            return;
        }
        Json::Value result;
        result["status"] = "saved";
        result["path"] = path;
        cb(jsonResp(result));
    } catch (const std::exception& e) {
        cb(jsonError(std::string("Failed to write prompt: ") + e.what(),
                     drogon::k500InternalServerError));
    }
}

// ── Backfill ────────────────────────────────────────────────────────────

void CpapController::triggerBackfill(const drogon::HttpRequestPtr& req,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!backfill_trigger_) {
        cb(jsonError("Backfill not available (source is not local)",
                     drogon::k503ServiceUnavailable));
        return;
    }

    std::string start_date, end_date;
    auto body = req->getJsonObject();
    if (body) {
        if (body->isMember("start_date")) start_date = (*body)["start_date"].asString();
        if (body->isMember("end_date"))   end_date = (*body)["end_date"].asString();
    }

    std::string local_dir = config_ ? config_->local_dir : "";
    backfill_trigger_(start_date, end_date, local_dir);

    Json::Value result;
    result["status"] = "backfill_started";
    cb(jsonResp(result));
}

// SDD-005: both handlers below are deliberately thin. tests/CMakeLists.txt
// excludes src/controllers/ from the test binary, so anything with a decision
// in it belongs in the service layer where it can actually be covered.
void CpapController::discoverDevices(const drogon::HttpRequestPtr&,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // 2.5s: long enough for a unit on the same LAN to answer, short enough
    // that a user staring at a Scan button does not think it hung. This runs
    // on a Drogon worker thread and blocks it for the duration.
    auto svc = DeviceDiscoveryService::withMulticast();
    const auto devices = svc.browse(std::chrono::milliseconds(2500));

    Json::Value result;
    result["devices"] = Json::arrayValue;
    for (const auto& d : devices) {
        Json::Value j;
        j["instance"]       = d.instance;
        j["host"]           = d.host;
        j["port"]           = d.port;
        j["serial"]         = d.serial;
        j["fw"]             = d.fw;
        j["mode"]           = d.effectiveMode();
        j["local_capable"]  = d.isLocalCapable();
        j["base_url"]       = d.baseUrl();
        result["devices"].append(j);
    }
    // Nobody answering is a successful browse with nothing found, never an
    // error: multicast is routinely blocked and that is not a fault worth
    // showing a user a red box over.
    result["count"] = static_cast<int>(devices.size());
    cb(jsonResp(result));
}

void CpapController::recomputeDailySummary(const drogon::HttpRequestPtr&,
                                           std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!burst_service_) {
        cb(jsonError("Collector not available", drogon::k503ServiceUnavailable));
        return;
    }
    Json::Value result;
    result["accepted"] = burst_service_->requestDailySummaryRederive();
    cb(jsonResp(result));
}

void CpapController::syncNow(const drogon::HttpRequestPtr&,
                             std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!burst_service_) {
        cb(jsonError("Collector not available", drogon::k503ServiceUnavailable));
        return;
    }

    const auto outcome = burst_service_->requestSyncNow();

    Json::Value result;
    result["outcome"] = BurstCollectorService::syncNowOutcomeString(outcome);
    result["accepted"] =
        (outcome == BurstCollectorService::SyncNowOutcome::Requested ||
         outcome == BurstCollectorService::SyncNowOutcome::AlreadyRequested ||
         outcome == BurstCollectorService::SyncNowOutcome::AlreadyRunning);
    cb(jsonResp(result));
}

void CpapController::backfillStatus(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (backfill_status_getter_) {
        cb(jsonResp(backfill_status_getter_()));
    } else {
        Json::Value result;
        result["status"] = "not_available";
        cb(jsonResp(result));
    }
}

void CpapController::backfillScan(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!config_) {
        cb(jsonError("Not configured", drogon::k503ServiceUnavailable));
        return;
    }

    std::string local_dir = config_->local_dir;
    if (local_dir.empty()) {
        cb(jsonError("No local_dir configured", drogon::k400BadRequest));
        return;
    }

    if (!std::filesystem::exists(local_dir)) {
        cb(jsonError("Directory not found: " + local_dir, drogon::k404NotFound));
        return;
    }

    // Scan YYYYMMDD folders
    std::vector<std::string> folders;
    std::regex date_re(R"(^\d{8}$)");

    for (const auto& entry : std::filesystem::directory_iterator(local_dir)) {
        if (!entry.is_directory()) continue;
        std::string name = entry.path().filename().string();
        if (std::regex_match(name, date_re)) {
            folders.push_back(name);
        }
    }

    if (folders.empty()) {
        Json::Value result;
        result["folders"] = 0;
        result["message"] = "No date folders found in " + local_dir;
        cb(jsonResp(result));
        return;
    }

    std::sort(folders.begin(), folders.end());

    // Convert YYYYMMDD to YYYY-MM-DD
    auto toIso = [](const std::string& f) -> std::string {
        return f.substr(0, 4) + "-" + f.substr(4, 2) + "-" + f.substr(6, 2);
    };

    Json::Value result;
    result["folders"] = static_cast<int>(folders.size());
    result["start_date"] = toIso(folders.front());
    result["end_date"] = toIso(folders.back());
    result["local_dir"] = local_dir;
    cb(jsonResp(result));
}

// ── Sleep Stages ───────────────────────────────────────────────────────────

void CpapController::sessionSleepStages(
        const drogon::HttpRequestPtr&,
        std::function<void(const drogon::HttpResponsePtr&)>&& cb,
        const std::string& date) {
    try {
        if (!qs_) {
            cb(jsonError("QueryService not initialized", drogon::k500InternalServerError));
            return;
        }

        // Validate date format (YYYY-MM-DD)
        if (date.size() != 10 || date[4] != '-' || date[7] != '-') {
            cb(jsonError("Invalid date format, expected YYYY-MM-DD", drogon::k400BadRequest));
            return;
        }

        // Query sleep stage epochs joined with sessions for this date.
        // The cpap_sleep_stages table uses session_id FK to cpap_sessions.
        // SDD-098 5.3: the day of session_start in each engine's own words
        // (this was "::date", which only PostgreSQL takes), and the date as a
        // parameter.
        const auto sleepStagesSql = [](DbType dt) {
            const std::string day = dt == DbType::POSTGRESQL ? "s.session_start::date"
                                  : dt == DbType::MYSQL      ? "DATE(s.session_start)"
                                                             : "date(s.session_start)";
            return "SELECT ss.epoch_start_ts, ss.epoch_duration_sec, ss.stage, "
                   "ss.confidence, ss.provisional, ss.model_version "
                   "FROM cpap_sleep_stages ss "
                   "JOIN cpap_sessions s ON ss.session_id = s.id "
                   "WHERE " + day + " = " + sql::castDate(1, dt) + " "
                   "ORDER BY ss.epoch_start_ts";
        };

        // Use the raw DB connection via QueryService's db handle
        // Fall back to qs_ method if available, otherwise use static db_
        auto db = qs_->getDb();
        if (!db || !db->isConnected()) {
            cb(jsonError("Database not connected", drogon::k503ServiceUnavailable));
            return;
        }

        auto rows = db->executeQuery(sleepStagesSql(db->dbType()), {date});

        // Build epochs array
        Json::Value epochs(Json::arrayValue);
        int wake_epochs = 0, light_epochs = 0, deep_epochs = 0, rem_epochs = 0;
        int first_sleep = -1, first_rem = -1, first_deep = -1;
        std::string model_version;

        for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
            const auto& row = rows[i];
            Json::Value e;
            e["epoch_start"] = row.get("epoch_start_ts", "").asString();
            e["epoch_duration_sec"] = row.get("epoch_duration_sec", "30").asInt();

            int stage = 0;
            auto stage_val = row.get("stage", "0");
            if (stage_val.isString()) {
                try { stage = std::stoi(stage_val.asString()); } catch (...) {}
            } else {
                stage = stage_val.asInt();
            }
            e["stage"] = stage;

            // Stage name
            const char* stage_names[] = {"Wake", "Light", "Deep", "REM"};
            e["stage_name"] = (stage >= 0 && stage <= 3) ? stage_names[stage] : "Unknown";

            double confidence = 0;
            auto conf_val = row.get("confidence", "0");
            if (conf_val.isString()) {
                try { confidence = std::stod(conf_val.asString()); } catch (...) {}
            } else {
                confidence = conf_val.asDouble();
            }
            e["confidence"] = confidence;

            bool provisional = false;
            auto prov_val = row.get("provisional", "false");
            if (prov_val.isString()) {
                provisional = (prov_val.asString() == "true" || prov_val.asString() == "1" ||
                               prov_val.asString() == "t");
            } else {
                provisional = prov_val.asBool();
            }
            e["provisional"] = provisional;

            epochs.append(e);

            // Accumulate for summary
            switch (stage) {
                case 0: ++wake_epochs; break;
                case 1: ++light_epochs; break;
                case 2: ++deep_epochs; break;
                case 3: ++rem_epochs; break;
            }
            if (first_sleep < 0 && stage != 0) first_sleep = i;
            if (first_rem < 0 && stage == 3) first_rem = i;
            if (first_deep < 0 && stage == 2) first_deep = i;

            if (model_version.empty()) {
                model_version = row.get("model_version", "").asString();
            }
        }

        // Build summary
        Json::Value summary;
        int total = static_cast<int>(rows.size());
        summary["wake_minutes"] = wake_epochs / 2;
        summary["light_minutes"] = light_epochs / 2;
        summary["deep_minutes"] = deep_epochs / 2;
        summary["rem_minutes"] = rem_epochs / 2;
        summary["total_epochs"] = total;

        int sleep_min = (light_epochs + deep_epochs + rem_epochs) / 2;
        int total_min = total / 2;
        summary["sleep_efficiency_pct"] = total_min > 0
            ? std::round(1000.0 * sleep_min / total_min) / 10.0 : 0.0;

        summary["rem_latency_min"] = (first_sleep >= 0 && first_rem >= 0)
            ? (first_rem - first_sleep) / 2 : 0;
        summary["first_deep_min"] = (first_sleep >= 0 && first_deep >= 0)
            ? (first_deep - first_sleep) / 2 : 0;
        summary["model_version"] = model_version;

        Json::Value result;
        result["date"] = date;
        result["epochs"] = epochs;
        result["summary"] = summary;
        cb(jsonResp(result));

    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::insights(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    int days = 90;
    if (auto p = req->getOptionalParameter<int>("days")) days = *p;
    try {
        cb(jsonResp(qs_->getInsights(days)));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

void CpapController::sessionForceComplete(const drogon::HttpRequestPtr&,
                                           std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                           const std::string& date) {
    if (!burst_service_) {
        cb(jsonError("Service not available", drogon::k503ServiceUnavailable));
        return;
    }
    bool ok = burst_service_->forceCompleteSession(date);
    Json::Value result;
    result["status"] = ok ? "completed" : "already_completed";
    result["date"] = date;
    cb(jsonResp(result));
}

void CpapController::sessionGenerateSummary(const drogon::HttpRequestPtr&,
                                             std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                             const std::string& date) {
    if (!burst_service_) {
        cb(jsonError("Service not available", drogon::k503ServiceUnavailable));
        return;
    }
    bool ok = burst_service_->generateSummaryForDate(date);
    Json::Value result;
    result["status"] = ok ? "started" : "failed";
    result["date"] = date;
    cb(jsonResp(result));
}

void CpapController::sessionReparse(const drogon::HttpRequestPtr&,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                     const std::string& date) {
    // Reparse re-reads the night's files from the permanent archive and
    // rebuilds the DB rows for that sleep-day. We delegate to BackfillService
    // with a single-day range: that path works for sessions of ANY age,
    // unlike the burst collector which only revisits the last ~2 nights (so
    // an older session's reparse silently never ran). BackfillService maps
    // YYYY-MM-DD → folder YYYYMMDD and scopes delete+reparse to that one
    // folder, leaving the adjacent night untouched.
    if (!backfill_trigger_) {
        cb(jsonError("Reparse not available (archive source not configured)",
                     drogon::k503ServiceUnavailable));
        return;
    }
    // SDD-029 D3: reparsing a removed night is asking for it back, so the
    // record goes first or the backfill would skip the folder.
    if (night_restore_) night_restore_(date);
    // Empty local_dir → BackfillService uses its configured archive path.
    backfill_trigger_(date, date, "");
    Json::Value result;
    result["status"] = "queued";
    result["date"] = date;
    result["message"] = "Reparsing from archive; poll /api/backfill/status";
    cb(jsonResp(result));
}

void CpapController::sessionRemove(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                    const std::string& date) {
    if (!night_remove_) {
        cb(jsonError("Remove night not available", drogon::k503ServiceUnavailable));
        return;
    }
    if (!std::regex_match(date, std::regex(R"(\d{4}-\d{2}-\d{2})"))) {
        cb(jsonError("Expected a date as YYYY-MM-DD", drogon::k400BadRequest));
        return;
    }
    Json::Value result = night_remove_(date);
    if (result.isMember("error")) {
        cb(jsonError(result["error"].asString(), drogon::k500InternalServerError));
        return;
    }
    result["date"] = date;
    cb(jsonResp(result));
}

void CpapController::removedNights(const drogon::HttpRequestPtr&,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    // SDD-036: the Reparse that restores a removed night lived only on its
    // session row, which removing the night deletes. This is the list the
    // sessions page offers Restore from instead.
    Json::Value result;
    result["nights"] = Json::Value(Json::arrayValue);
    if (removed_nights_)
        for (const auto& d : removed_nights_()) result["nights"].append(d);
    cb(jsonResp(result));
}

// SDD-041: one shape for the banner and Settings, whatever the updater knows.
static Json::Value updateJson(const UpdateStatus& s) {
    Json::Value j;
    j["current"] = s.current;
    j["latest"] = s.latest;
    j["available"] = s.available;
    j["containerised"] = s.containerised;
    j["checked"] = s.checked;
    j["checked_at"] = s.checked_at;
    j["notes"] = s.notes;
    j["release_url"] = s.release_url;
    j["error"] = s.error;
    j["can_apply"] = s.can_apply;
    j["installer"] = s.installer;
    j["applying"] = s.applying;
    j["apply_step"] = s.apply_step;
    j["auto_update"] = s.auto_update;
    j["database"] = s.database;
    Json::Value last;
    last["present"] = s.last_result.present;
    last["ok"] = s.last_result.ok;
    last["version"] = s.last_result.version;
    last["step"] = s.last_result.step;
    last["message"] = s.last_result.message;
    last["at"] = s.last_result.at;
    j["last_result"] = last;
    Json::Value assets(Json::arrayValue);
    for (const auto& a : s.assets) {
        Json::Value aj;
        aj["platform"] = a.platform;
        aj["kind"] = a.kind;
        aj["name"] = a.name;
        aj["size"] = static_cast<Json::Int64>(a.size);
        assets.append(aj);
    }
    j["assets"] = assets;
    return j;
}

void CpapController::updateStatus(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!update_) {
        UpdateStatus none;
        none.current = HMS_CPAP_VERSION;
        cb(jsonResp(updateJson(none)));
        return;
    }
    cb(jsonResp(updateJson(update_->status())));
}

void CpapController::updateCheck(const drogon::HttpRequestPtr&,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!update_) {
        cb(jsonError("Updater not available", drogon::k503ServiceUnavailable));
        return;
    }
    // One GitHub request, at most two with the manifest, each capped at 30 s.
    // Off the event loop so a slow answer does not stall every other route.
    auto svc = update_;
    std::thread([svc, cb = std::move(cb)]() { cb(jsonResp(updateJson(svc->checkNow()))); })
        .detach();
}

void CpapController::updateApply(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!update_) {
        cb(jsonError("Updater not available", drogon::k503ServiceUnavailable));
        return;
    }
    bool now = false;
    if (auto body = req->getJsonObject(); body && body->isMember("now")) {
        now = (*body)["now"].asBool();
    }
    using R = UpdateService::ApplyRefusal;
    switch (update_->apply(now)) {
        case R::None: {
            auto resp = jsonResp(updateJson(update_->status()));
            resp->setStatusCode(drogon::k202Accepted);
            cb(resp);
            return;
        }
        case R::NotAvailable:
            cb(jsonError("No update is available", drogon::k409Conflict));
            return;
        case R::NoInstaller:
            cb(jsonError("Nothing on this install can apply an update; download it from the release page",
                         drogon::k409Conflict));
            return;
        case R::Busy:
            cb(jsonError("A night is still being collected. Try again later, or apply now anyway",
                         drogon::k409Conflict));
            return;
        case R::AlreadyApplying:
            cb(jsonError("An update is already being applied", drogon::k409Conflict));
            return;
    }
}

void CpapController::oximetryCollect(const drogon::HttpRequestPtr&,
                                      std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!burst_service_ || !burst_service_->getOximetryService()) {
        cb(jsonError("Oximetry service not available", drogon::k503ServiceUnavailable));
        return;
    }
    const auto r = burst_service_->getOximetryService()->collect();
    const std::string status = OximetryService::collectStatus(r);
    // A failure is not an empty ring: the caller is told, with a 502.
    if (status == "download_failed" || status == "ring_unreachable") {
        Json::Value body;
        body["error"] = status == "download_failed" ? "The ring's file could not be downloaded"
                                                    : "The ring did not answer";
        body["status"] = status;
        body["download_failed"] = r.download_failed;
        auto out = jsonResp(body);
        out->setStatusCode(drogon::k502BadGateway);
        cb(out);
        return;
    }
    Json::Value result;
    result["status"] = status;
    result["saved"] = r.saved;
    result["download_failed"] = r.download_failed;
    cb(jsonResp(result));
}

// SDD-103: GET /api/oximetry/files. Whether ring recordings are saved as files,
// and the folder they go to (shown on the Settings page).
void CpapController::oximetryFiles(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    Json::Value result;
    result["enabled"] = oximetry_files::enabled();
    result["folder"] = oximetry_files::root();
    cb(jsonResp(result));
}

// SDD-103 D5: POST /api/oximetry/files/write-past. Every stored recording once,
// at the person's press; the answer says how many were written.
void CpapController::oximetryFilesWritePast(const drogon::HttpRequestPtr&,
                                            std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!oximetry_files_write_past_) {
        cb(jsonError("Oximetry files not available", drogon::k503ServiceUnavailable));
        return;
    }
    cb(jsonResp(oximetry_files_write_past_()));
}

// Upload a Wellue / O2 Ring CSV export (multipart form field "file"). Parses
// server-side and stores it as an oximetry session, mirroring the cpapdash-api
// flow. Synchronous: returns the parsed summary.
void CpapController::uploadOximetryCsv(const drogon::HttpRequestPtr& req,
                                       std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!oxi_csv_import_) {
        cb(jsonError("Oximetry import not available", drogon::k503ServiceUnavailable));
        return;
    }
    drogon::MultiPartParser parser;
    if (parser.parse(req) != 0 || parser.getFiles().empty()) {
        cb(jsonError("No file uploaded (multipart field 'file')", drogon::k400BadRequest));
        return;
    }
    const auto& f = parser.getFiles()[0];
    std::string content(f.fileContent());
    std::string filename = f.getFileName();
    // SDD-078 D3: an outside importer may say where the recording came from.
    const auto& fields = parser.getParameters();
    const auto field = [&fields](const char* k) {
        const auto it = fields.find(k);
        return it == fields.end() ? std::string() : it->second;
    };
    try {
        Json::Value result = oxi_csv_import_(content, filename, field("source"), field("device_name"));
        if (result.isMember("error")) {
            cb(jsonError(result["error"].asString(), drogon::k400BadRequest));
            return;
        }
        cb(jsonResp(result));
    } catch (const std::exception& e) {
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

// Upload a compressed CPAP data set (multipart form field "file"): a zip of the
// SD card's DATALOG folders. Files are extracted into the archive and parsed
// asynchronously via the backfill pipeline; poll /api/backfill/status.
// SDD-061: a .cpapcard is that zip with the card's layout in it. The layout is
// read and handed on here, before the nights are queued, so the answer says
// at once what became of it ("card_layout"); a layout refused never refuses
// the nights.
void CpapController::uploadCpapZip(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!cpap_zip_import_) {
        cb(jsonError("CPAP upload not available (archive directory not configured)",
                     drogon::k503ServiceUnavailable));
        return;
    }
    drogon::MultiPartParser parser;
    if (parser.parse(req) != 0 || parser.getFiles().empty()) {
        cb(jsonError("No file uploaded (multipart field 'file')", drogon::k400BadRequest));
        return;
    }
    const auto& f = parser.getFiles()[0];
    static std::atomic<uint64_t> seq{0};
    std::filesystem::path tmp = std::filesystem::temp_directory_path() /
        ("cpap_upload_" + std::to_string(seq++) + ".zip");
    {
        auto content = f.fileContent();
        std::ofstream o(tmp, std::ios::binary);
        o.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    Json::Value layout(Json::nullValue);
    {
        std::string why;
        if (auto cbl1 = readCardLayout(tmp.string(), &why)) {
            if (card_layout_) {
                layout = card_layout_(*cbl1, f.getFileName(), tmp.string());
            } else {
                layout["error"] = "This build does not keep a card's layout";
            }
        } else if (!why.empty()) {
            layout["error"] = why;
        }
    }
    // SDD-039 D2 (CpapDash support 129): the import used to run right here, on
    // a web thread. Extracting and mirroring a card is filesystem work that can
    // block for as long as the destination takes -- on a network share, minutes
    // -- and with the server's small thread pool that is the whole app not
    // answering while the user watches a spinner. Queued on the backfill
    // worker, which already owns long ingest and already reports through
    // /api/backfill/status, which this page polls.
    if (cpap_zip_queue_) {
        const uint64_t upload_id = cpap_zip_queue_(tmp.string());
        Json::Value queued;
        queued["status"] = "queued";
        // What the page waits for in /api/backfill/status's "upload".
        if (upload_id) queued["upload_id"] = static_cast<Json::UInt64>(upload_id);
        queued["message"] = "Card uploaded; importing. Poll /api/backfill/status";
        if (!layout.isNull()) queued["card_layout"] = layout;
        cb(jsonResp(queued));
        return;
    }

    try {
        Json::Value result = cpap_zip_import_(tmp.string());
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        if (result.isMember("error")) {
            cb(jsonError(result["error"].asString(), drogon::k400BadRequest));
            return;
        }
        if (!layout.isNull()) result["card_layout"] = layout;
        cb(jsonResp(result));
    } catch (const std::exception& e) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        cb(jsonError(e.what(), drogon::k500InternalServerError));
    }
}

// Manual per-night export to SleepHQ (Sessions menu "Upload to SleepHQ").
// Fires the archive-based export for the given date (YYYYMMDD or YYYY-MM-DD);
// local-only setups are covered by the auto_on_backfill trigger.
void CpapController::sleephqExport(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                   const std::string& date) {
    if (!config_ || !config_->sleephq.enabled) {
        cb(jsonError("SleepHQ not enabled", drogon::k400BadRequest));
        return;
    }
    std::string folder;
    for (char c : date) if (c != '-') folder += c;   // accept YYYYMMDD or YYYY-MM-DD
    if (folder.size() != 8) {
        cb(jsonError("Invalid date (expected YYYYMMDD)", drogon::k400BadRequest));
        return;
    }
    // Parser SDD-015: a Bluetooth-only prisma night is for OSCAR only;
    // SleepHQ needs the card. Said at once, not queued.
    if (prisma_tree::bluetoothOnlyNight(ConfigManager::get("CPAP_ARCHIVE_DIR", ""), folder)) {
        SleepHqExportService::getInstance().recordSkipped(folder, prisma_tree::kSleepHqSkipReason);
        Json::Value skipped;
        skipped["status"] = "skipped";
        skipped["date"] = folder;
        skipped["reason"] = prisma_tree::kSleepHqSkipReason;
        cb(jsonResp(skipped));
        return;
    }
    SleepHqExportService::getInstance().exportDateAsync(folder);
    Json::Value result;
    result["status"] = "queued";
    result["date"]   = folder;
    cb(jsonResp(result));
}

// ----- Report endpoints ------------------------------------------------
#ifndef _WIN32

std::shared_ptr<ReportGeneratorService> CpapController::report_svc_;

void CpapController::setReportService(std::shared_ptr<ReportGeneratorService> svc) {
    report_svc_ = svc;
}

void CpapController::generateReport(const drogon::HttpRequestPtr& req,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!report_svc_) {
        cb(jsonError("Report service not available", drogon::k503ServiceUnavailable));
        return;
    }
    auto body = req->getJsonObject();
    if (!body || !(*body)["start"].isString() || !(*body)["end"].isString()) {
        cb(jsonError("Body must include 'start' and 'end' (YYYY-MM-DD)", drogon::k400BadRequest));
        return;
    }
    std::string start = (*body)["start"].asString();
    std::string end   = (*body)["end"].asString();
    if (start > end) {
        cb(jsonError("'start' must be before 'end'", drogon::k400BadRequest));
        return;
    }
    // SDD-082: the kind, a compliance report's rule (absent: the remembered
    // rule, D-082-2, else the usage target at 70 %, B5) and the PDF's language.
    ReportRequest request;
    const double default_hours = config_ ? config_->complianceRuleHoursOrTarget()
                                         : static_cast<double>(AppConfig::kDefaultUsageTargetHours);
    const int default_share = config_ ? config_->compliance_rule_share
                                      : AppConfig::kDefaultComplianceRuleShare;
    if (const auto bad = parseReportRequest(*body, default_hours, request, default_share)) {
        cb(jsonError(*bad, drogon::k400BadRequest));
        return;
    }
    // D-082-2: the rule a compliance report is generated with is remembered,
    // so the Reports page opens on it next time.
    if (request.kind == "compliance" && config_ &&
        (config_->compliance_rule_hours != request.rule_hours ||
         config_->compliance_rule_share != request.rule_share)) {
        config_->compliance_rule_hours = request.rule_hours;
        config_->compliance_rule_share = request.rule_share;
        if (!config_path_.empty()) config_->save(config_path_);
    }

    int id = report_svc_->triggerReport(start, end, request);
    if (id < 0) {
        cb(jsonError("Failed to create report job", drogon::k500InternalServerError));
        return;
    }
    Json::Value result;
    result["report_id"] = id;
    result["status"]    = "generating";
    result["start"]     = start;
    result["end"]       = end;
    result["kind"]      = request.kind;
    if (request.kind == "compliance") {
        result["rule"]["hours"] = request.rule_hours;
        result["rule"]["share"] = request.rule_share;
    }
    cb(jsonResp(result));
}

// SDD-082: a report as the list and the status answer it.
static Json::Value reportJobJson(const ReportJob& j) {
    Json::Value o;
    o["id"]           = j.id;
    o["range_start"]  = j.range_start;
    o["range_end"]    = j.range_end;
    o["nights_count"] = j.nights_count;
    o["filename"]     = j.filename;
    o["status"]       = j.status;
    o["error_msg"]    = j.error_msg;
    o["created_at"]   = j.created_at;
    o["completed_at"] = j.completed_at;
    o["kind"]         = j.kind;
    Json::Value rule(Json::nullValue);
    if (!j.rule.empty()) {
        Json::CharReaderBuilder rb;
        std::string errs;
        std::istringstream in(j.rule);
        Json::Value parsed;
        if (Json::parseFromStream(rb, in, &parsed, &errs) && parsed.isObject()) rule = parsed;
    }
    o["rule"] = rule;
    return o;
}

void CpapController::listReports(const drogon::HttpRequestPtr&,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
    if (!report_svc_) {
        cb(jsonError("Report service not available", drogon::k503ServiceUnavailable));
        return;
    }
    auto jobs = report_svc_->listReports(50);
    Json::Value arr(Json::arrayValue);
    for (const auto& j : jobs) arr.append(reportJobJson(j));
    cb(jsonResp(arr));
}

void CpapController::reportStatus(const drogon::HttpRequestPtr&,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                   const std::string& id) {
    if (!report_svc_) {
        cb(jsonError("Report service not available", drogon::k503ServiceUnavailable));
        return;
    }
    int rid = 0;
    try { rid = std::stoi(id); } catch (...) {
        cb(jsonError("Invalid report id", drogon::k400BadRequest));
        return;
    }
    auto job = report_svc_->getReport(rid);
    if (!job) {
        cb(jsonError("Report not found", drogon::k404NotFound));
        return;
    }
    cb(jsonResp(reportJobJson(*job)));
}

void CpapController::downloadReport(const drogon::HttpRequestPtr&,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                     const std::string& id) {
    if (!report_svc_) {
        cb(jsonError("Report service not available", drogon::k503ServiceUnavailable));
        return;
    }
    int rid = 0;
    try { rid = std::stoi(id); } catch (...) {
        cb(jsonError("Invalid report id", drogon::k400BadRequest));
        return;
    }
    auto job = report_svc_->getReport(rid);
    if (!job) {
        cb(jsonError("Report not found", drogon::k404NotFound));
        return;
    }
    if (job->status != "ready") {
        cb(jsonError("Report not ready (status: " + job->status + ")", drogon::k409Conflict));
        return;
    }
    if (!std::filesystem::exists(job->filepath)) {
        cb(jsonError("Report file missing from disk", drogon::k404NotFound));
        return;
    }
    auto resp = drogon::HttpResponse::newFileResponse(job->filepath);
    resp->addHeader("Content-Disposition",
                    "attachment; filename=\"" + job->filename + "\"");
    resp->setContentTypeString("application/pdf");
    cb(resp);
}

#endif // _WIN32

} // namespace hms_cpap

#endif // BUILD_WITH_WEB
