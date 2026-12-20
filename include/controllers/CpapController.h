#pragma once
#ifdef BUILD_WITH_WEB

#include <drogon/HttpController.h>
#include "web/QueryService.h"
#include "utils/AppConfig.h"
#include "services/BurstCollectorService.h"
#include "services/CpapDashDisconnect.h"
#include "services/CpapDashStream.h"
#include "services/CpapDashSyncService.h"
#include "services/GarminService.h"
#include "services/MyAirService.h"
#include "services/UpdateService.h"
#ifndef _WIN32
#include "services/ReportGeneratorService.h"
#endif
#include <functional>
#include <memory>
#include <string>

namespace hms_cpap {

class CpapController : public drogon::HttpController<CpapController> {
public:
    METHOD_LIST_BEGIN
    ADD_METHOD_TO(CpapController::health,        "/health",                 drogon::Get);
    // SDD-084 4.2: every part and every device; 503 when not ok.
    ADD_METHOD_TO(CpapController::healthDetails, "/health/details",         drogon::Get);
    ADD_METHOD_TO(CpapController::dashboard,     "/api/dashboard",          drogon::Get);
    ADD_METHOD_TO(CpapController::sessions,      "/api/sessions",           drogon::Get);
    ADD_METHOD_TO(CpapController::sessionDetail, "/api/sessions/{date}",    drogon::Get);
    ADD_METHOD_TO(CpapController::sessionRemove, "/api/sessions/{date}",    drogon::Delete);
    ADD_METHOD_TO(CpapController::removedNights, "/api/removed-nights",     drogon::Get);
    ADD_METHOD_TO(CpapController::updateStatus,  "/api/update",             drogon::Get);
    ADD_METHOD_TO(CpapController::updateCheck,   "/api/update/check",       drogon::Post);
    ADD_METHOD_TO(CpapController::updateApply,   "/api/update/apply",       drogon::Post);
    ADD_METHOD_TO(CpapController::dailySummary,  "/api/daily-summary",      drogon::Get);
    ADD_METHOD_TO(CpapController::trend,         "/api/trends/{metric}",    drogon::Get);
    ADD_METHOD_TO(CpapController::summaries,     "/api/summaries",          drogon::Get);
    ADD_METHOD_TO(CpapController::sessionSignals, "/api/sessions/{date}/signals", drogon::Get);
    ADD_METHOD_TO(CpapController::sessionVitals,  "/api/sessions/{date}/vitals",  drogon::Get);
    ADD_METHOD_TO(CpapController::sessionEvents,  "/api/sessions/{date}/events",  drogon::Get);
    ADD_METHOD_TO(CpapController::sessionBreaths, "/api/sessions/{date}/breaths", drogon::Get);
    ADD_METHOD_TO(CpapController::events,         "/api/events",                  drogon::Get);
    ADD_METHOD_TO(CpapController::sessionOximetry, "/api/sessions/{date}/oximetry", drogon::Get);
    ADD_METHOD_TO(CpapController::realtime,      "/api/realtime",            drogon::Get);
    ADD_METHOD_TO(CpapController::getConfig,     "/api/config",              drogon::Get);
    ADD_METHOD_TO(CpapController::updateConfig,  "/api/config",              drogon::Put);
    ADD_METHOD_TO(CpapController::setupComplete, "/api/setup",               drogon::Post);
    ADD_METHOD_TO(CpapController::capabilities,  "/api/capabilities",        drogon::Get);
    ADD_METHOD_TO(CpapController::myairCompare,  "/api/myair/compare",       drogon::Get);
    ADD_METHOD_TO(CpapController::myairStatus,   "/api/myair/status",        drogon::Get);
    ADD_METHOD_TO(CpapController::cpapdashStreamStatus, "/api/cpapdash/stream", drogon::Get);
    // hms-cpap SDD-105: the install unlinks itself from CpapDash, then stops dialling.
    ADD_METHOD_TO(CpapController::cpapdashDisconnect, "/api/cpapdash/disconnect", drogon::Post);
    ADD_METHOD_TO(CpapController::myairConnect,  "/api/myair/connect",       drogon::Post);
    ADD_METHOD_TO(CpapController::myairVerify,   "/api/myair/verify",        drogon::Post);
    ADD_METHOD_TO(CpapController::myairDisconnect, "/api/myair/disconnect",  drogon::Post);
    ADD_METHOD_TO(CpapController::as11BleStatus,   "/api/airsense11/ble/status",       drogon::Get);
    ADD_METHOD_TO(CpapController::as11PairStart,   "/api/airsense11/ble/pair/start",   drogon::Post);
    ADD_METHOD_TO(CpapController::as11PairConfirm, "/api/airsense11/ble/pair/confirm", drogon::Post);
    ADD_METHOD_TO(CpapController::as11PairCancel,  "/api/airsense11/ble/pair/cancel",  drogon::Post);
    // SDD-064: a DreamStation 2 over this host's Bluetooth.
    ADD_METHOD_TO(CpapController::ds2BleStatus,    "/api/ds2/ble/status",              drogon::Get);
    ADD_METHOD_TO(CpapController::ds2PairStart,    "/api/ds2/ble/pair/start",          drogon::Post);
    ADD_METHOD_TO(CpapController::ds2PairConfirm,  "/api/ds2/ble/pair/confirm",        drogon::Post);
    ADD_METHOD_TO(CpapController::ds2PairCancel,   "/api/ds2/ble/pair/cancel",         drogon::Post);
    ADD_METHOD_TO(CpapController::ds2Read,         "/api/ds2/ble/read",                drogon::Post);
    ADD_METHOD_TO(CpapController::ds2Forget,       "/api/ds2/ble/pairing",             drogon::Delete);
    ADD_METHOD_TO(CpapController::ds2ImportFrom,   "/api/ds2/ble/import-from",         drogon::Post);
    // SDD-085: a Löwenstein prisma over this host's Bluetooth.
    ADD_METHOD_TO(CpapController::prismaBleStatus,  "/api/prisma/ble/status",          drogon::Get);
    ADD_METHOD_TO(CpapController::prismaPairStart,  "/api/prisma/ble/pair/start",      drogon::Post);
    ADD_METHOD_TO(CpapController::prismaPairCode,   "/api/prisma/ble/pair/code",       drogon::Post);
    ADD_METHOD_TO(CpapController::prismaPairCancel, "/api/prisma/ble/pair/cancel",     drogon::Post);
    ADD_METHOD_TO(CpapController::prismaRead,       "/api/prisma/ble/read",            drogon::Post);
    ADD_METHOD_TO(CpapController::prismaForget,     "/api/prisma/ble/pairing",         drogon::Delete);
    ADD_METHOD_TO(CpapController::prismaLive,       "/api/prisma/live",                drogon::Get);
    ADD_METHOD_TO(CpapController::logs,          "/api/logs",                drogon::Get);
    // SDD-006 phase 2. All three refuse once setup_complete is true, so a
    // finished install does not expose database provisioning on the LAN forever.
    ADD_METHOD_TO(CpapController::setupTestDb,   "/api/setup/test-db",       drogon::Post);
    ADD_METHOD_TO(CpapController::setupCreateDb, "/api/setup/create-db",     drogon::Post);
    ADD_METHOD_TO(CpapController::setupApply,    "/api/setup/apply",         drogon::Post);
    ADD_METHOD_TO(CpapController::setupAutostart,"/api/setup/autostart",     drogon::Post);
    ADD_METHOD_TO(CpapController::autostartState,"/api/setup/autostart",     drogon::Get);
    ADD_METHOD_TO(CpapController::configRestart, "/api/config/restart",      drogon::Post);
    // SDD-073 D4/D8/D10: "Use this bridge as my source", and D3's QR code.
    ADD_METHOD_TO(CpapController::useSleepBridge, "/api/sleepbridge/{sender}/use", drogon::Post);
    ADD_METHOD_TO(CpapController::sleepBridgeQr,  "/api/sleepbridge/qr",           drogon::Get);
    ADD_METHOD_TO(CpapController::forgetSleepBridgeCard, "/api/sleepbridge/{sender}/cards/forget",
                  drogon::Post);
    ADD_METHOD_TO(CpapController::testEzshare,   "/api/config/test-ezshare", drogon::Get);
    ADD_METHOD_TO(CpapController::testBle,       "/api/config/test-ble",     drogon::Get);
    ADD_METHOD_TO(CpapController::triggerMlTrain, "/api/ml/train",     drogon::Post);
    ADD_METHOD_TO(CpapController::mlStatus,       "/api/ml/status",    drogon::Get);
    ADD_METHOD_TO(CpapController::getLlmPrompt,   "/api/llm-prompt",   drogon::Get);
    ADD_METHOD_TO(CpapController::updateLlmPrompt,"/api/llm-prompt",   drogon::Put);
    ADD_METHOD_TO(CpapController::discoverDevices, "/api/discover/devices", drogon::Get);
    ADD_METHOD_TO(CpapController::syncNow,         "/api/sync/now",         drogon::Post);
    ADD_METHOD_TO(CpapController::recomputeDailySummary, "/api/daily-summary/recompute", drogon::Post);
    ADD_METHOD_TO(CpapController::triggerBackfill, "/api/backfill",        drogon::Post);
    ADD_METHOD_TO(CpapController::backfillStatus,  "/api/backfill/status", drogon::Get);
    ADD_METHOD_TO(CpapController::backfillScan,    "/api/backfill/scan",   drogon::Get);
    ADD_METHOD_TO(CpapController::sessionSleepStages, "/api/sessions/{date}/sleep_stages", drogon::Get);
    ADD_METHOD_TO(CpapController::insights,           "/api/insights",                     drogon::Get);
    ADD_METHOD_TO(CpapController::sessionForceComplete,   "/api/sessions/{date}/force-complete",   drogon::Post);
    ADD_METHOD_TO(CpapController::sessionGenerateSummary, "/api/sessions/{date}/generate-summary", drogon::Post);
    ADD_METHOD_TO(CpapController::sessionReparse,         "/api/sessions/{date}/reparse",          drogon::Post);
    ADD_METHOD_TO(CpapController::oximetryCollect,   "/api/oximetry/collect",       drogon::Post);
    ADD_METHOD_TO(CpapController::uploadOximetryCsv,  "/api/upload/oximetry",        drogon::Post);
    ADD_METHOD_TO(CpapController::oximetryFiles,        "/api/oximetry/files",            drogon::Get);
    ADD_METHOD_TO(CpapController::oximetryFilesWritePast, "/api/oximetry/files/write-past", drogon::Post);
    ADD_METHOD_TO(CpapController::uploadCpapZip,      "/api/upload/cpap",            drogon::Post);
    ADD_METHOD_TO(CpapController::sleephqExport,      "/api/sleephq/export/{date}",  drogon::Post);
#ifndef _WIN32
    ADD_METHOD_TO(CpapController::generateReport,    "/api/reports/generate",       drogon::Post);
    ADD_METHOD_TO(CpapController::listReports,       "/api/reports",                drogon::Get);
    ADD_METHOD_TO(CpapController::reportStatus,      "/api/reports/{id}/status",    drogon::Get);
    ADD_METHOD_TO(CpapController::downloadReport,    "/api/reports/{id}/download",  drogon::Get);
#endif
    METHOD_LIST_END

    void health(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void healthDetails(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void dashboard(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void sessions(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void sessionDetail(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                       const std::string& date);
    void dailySummary(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void trend(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& cb,
               const std::string& metric);
    void summaries(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    void sessionSignals(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                        const std::string& date);
    void sessionVitals(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                       const std::string& date);
    void sessionEvents(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                       const std::string& date);
    void sessionBreaths(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                        const std::string& date);
    void events(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void sessionOximetry(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                          const std::string& date);

    void realtime(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void getConfig(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void updateConfig(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void setupComplete(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// SDD-006 phase 2. Connect with the candidate credentials and report
    /// whether the target already holds sessions, so the wizard can say "this
    /// database already has 412 sessions, they will be reused" instead of
    /// leaving the user to guess whether they are merging into someone's data.
    void setupTestDb(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// SDD-006 phase 2. Provision the database and its owner using
    /// REQUEST-SCOPED admin credentials, then reconnect as the ordinary user to
    /// prove the result is usable: a successful CREATE DATABASE followed by a
    /// failed GRANT otherwise looks like success and fails at first boot.
    /// Admin credentials are never written to config.json, never returned and
    /// never logged.
    void setupCreateDb(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// SDD-006 phase 2. Write config.json, set setup_complete, answer 202, and
    /// only THEN restart, so the response is not lost with the process.
    void setupApply(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// SDD-006 phase 4. Install or remove the start-at-login entry.
    /// Starts at LOGIN, not at boot; the wizard's label says so.
    void setupAutostart(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// Whether autostart is installed, and whether we may manage it at all
    /// (the SDD-005 shell owns it when there is an installer).
    void autostartState(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-006: what this build can actually do. Thin passthrough to
    /// SetupService, where the logic is testable; the test binary excludes
    /// this file.
    /// SDD-020: our nights beside ResMed's, per component. 200 with an empty
    /// array when myAir is not configured, so the frontend has one shape to
    /// handle rather than a special case.
    void myairCompare(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// platform SDD-059: where "Send my nights to CpapDash" stands (connected,
    /// refused with a 401, unreachable), for Settings.
    void cpapdashStreamStatus(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// hms-cpap SDD-105: POST /api/cpapdash/disconnect. Asks CpapDash to unlink
    /// this install, then clears the token and stops the services that dial.
    void cpapdashDisconnect(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// SDD-020 settings page. connect takes the password ONCE and exchanges it
    /// for a refresh token; nothing here ever returns a credential back.
    void myairStatus(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void myairConnect(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void myairVerify(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void myairDisconnect(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    // SDD-057: pairing an AirSense 11 over this host's own Bluetooth. The
    // answers come from web/As11PairingApi.
    void as11BleStatus(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void as11PairStart(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void as11PairConfirm(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void as11PairCancel(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    // SDD-064: a DreamStation 2 read over this host's Bluetooth.
    void ds2BleStatus(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void ds2PairStart(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void ds2PairConfirm(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void ds2PairCancel(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void ds2Read(const drogon::HttpRequestPtr& req,
                 std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void ds2Forget(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void ds2ImportFrom(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    // SDD-085: a Löwenstein prisma read over this host's Bluetooth.
    void prismaBleStatus(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void prismaPairStart(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void prismaPairCode(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void prismaPairCancel(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void prismaRead(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void prismaForget(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void prismaLive(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// The live service, so the settings page acts on the running instance
    /// rather than only on the file (SDD-006 section 5).
    static void setMyAirService(std::shared_ptr<hms_cpap::MyAirService> svc);

    void capabilities(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// The tail of the support log, for the Logs page.
    ///
    /// It exists so that "send me your log" needs neither a shell nor a file
    /// manager: the user opens a tab and presses Copy. ?lines=N caps how much
    /// is returned (default 2000) so a rotated-but-large file cannot be turned
    /// into an unbounded response.
    void logs(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-012: restart the process so restart-required settings take effect.
    /// The Settings-page counterpart to the wizard's setupApply, which refuses
    /// once setup_complete. Restarts only; touches no config.
    void configRestart(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void testEzshare(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void testBle(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    void triggerMlTrain(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void mlStatus(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void getLlmPrompt(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void updateLlmPrompt(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    /// SDD-005: browse the LAN for CpapDash Mule and Miner units. Thin
    /// passthrough to DeviceDiscoveryService; all the logic lives there
    /// because the test binary excludes this file.
    void discoverDevices(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-005: force one burst cycle now. Deliberately NOT /api/backfill,
    /// which means "go re-read historical data" in this codebase.
    /// Settings, "Recompute every night's summary": queued for the collector,
    /// which does it between two cycles.
    void recomputeDailySummary(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void syncNow(const drogon::HttpRequestPtr& req,
                 std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    void triggerBackfill(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void backfillStatus(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void backfillScan(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);

    void sessionSleepStages(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                            const std::string& date);
    void insights(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void sessionForceComplete(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                              const std::string& date);
    void sessionGenerateSummary(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                                const std::string& date);
    void sessionReparse(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                        const std::string& date);
    /// SDD-029 (#31): remove the night from the database, and keep it removed
    /// (every re-ingest path skips it) until a Reparse of it restores it.
    void sessionRemove(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                       const std::string& date);
    /// SDD-036: the removed nights, newest first, for the sessions page to restore.
    void removedNights(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-041: what the last update check found, for the dashboard banner and
    /// Settings. Never touches the network; the daily check does that.
    void updateStatus(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-041 D2: "check now". Asks GitHub and answers with the result.
    void updateCheck(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-041 D1: the one click. {"now": true} skips the wait for an idle
    /// collector. 202 once started (follow it on GET /api/update), 409 with the
    /// reason when refused.
    void updateApply(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void oximetryCollect(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void uploadOximetryCsv(const drogon::HttpRequestPtr& req,
                           std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-103: whether ring recordings are saved as files, and the folder.
    void oximetryFiles(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    /// SDD-103 D5: "Write past recordings", on the Settings page.
    void oximetryFilesWritePast(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void uploadCpapZip(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void useSleepBridge(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                        const std::string& sender);
    void sleepBridgeQr(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void forgetSleepBridgeCard(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                               const std::string& sender);
    void sleephqExport(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                       const std::string& date);

#ifndef _WIN32
    void generateReport(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void listReports(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb);
    void reportStatus(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                      const std::string& id);
    void downloadReport(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb,
                        const std::string& id);

    static void setReportService(std::shared_ptr<ReportGeneratorService> svc);
#endif

    static void setQueryService(std::shared_ptr<QueryService> qs);
    static void setConfig(hms_cpap::AppConfig* cfg, const std::string& config_path);
    static void setBurstService(BurstCollectorService* svc);

    /// SDD-006 section 5: the live cloud-mirror instance, so PUT /api/config can
    /// re-apply changed sync settings instead of only writing them to disk.
    static void setSyncService(std::shared_ptr<CpapDashSyncService> sync);

    /// platform SDD-059: the live uploader, so PUT /api/config re-applies the
    /// switch and the token to it.
    static void setStreamService(std::shared_ptr<CpapDashStreamer> stream);

    /// hms-cpap SDD-105: the install's id and version, for "Disconnect from
    /// CpapDash". The config and the live services are the statics above.
    static void setDisconnectInstall(std::string install_id, std::string version);

    /// hms-cpap SDD-100 R1: told the remote switch and the token after every
    /// save, so the relay socket follows Settings with no restart.
    static void setRemoteApply(std::function<void(bool enabled, const std::string& token)> apply) {
        remote_apply_ = std::move(apply);
    }

    /// SDD-078: told when the dashboard or the night list is opened and when
    /// the Garmin settings are saved (D2's events).
    static void setGarminService(std::shared_ptr<GarminService> garmin) { garmin_ = std::move(garmin); }

    /// SDD-041: the updater's check. Absent in a build or test that has none,
    /// which the routes answer as "no updater" rather than an error.
    static void setUpdateService(std::shared_ptr<UpdateService> svc);

    static std::function<void()> ml_train_trigger_;
    static std::function<Json::Value()> ml_status_getter_;
    static std::function<void(const std::string&, const std::string&, const std::string&)> backfill_trigger_;
    static std::function<Json::Value()> backfill_status_getter_;
    // CSV content + filename + the optional source and device_name fields
    // (SDD-078 D3) -> result Json ("error" key on failure).
    static std::function<Json::Value(const std::string&, const std::string&,
                                     const std::string&, const std::string&)> oxi_csv_import_;
    // SDD-103 D5: writes every stored recording to the oximetry folder once ->
    // {"written", "enabled"}. Absent in a build that has no database to read.
    static std::function<Json::Value()> oximetry_files_write_past_;
    // Path to an uploaded zip on disk -> result Json ("error" key on failure).
    static std::function<Json::Value(const std::string&)> cpap_zip_import_;
    // SDD-039 D2: the same import, queued on the backfill worker. Set whenever
    // that worker exists; the inline path above stays for a build without one.
    // Returns the upload's id, which /api/backfill/status reports its outcome
    // under ("upload"); 0 when nothing was queued.
    static std::function<uint64_t(const std::string&)> cpap_zip_queue_;
    // SDD-061: a .cpapcard's layout (the CBL1 payload) and the uploaded file's
    // name -> what became of it ("error" key when it was not kept).
    /// (layout, file name, the uploaded zip's path): SDD-061, D9 for the files.
    static std::function<Json::Value(const std::string&, const std::string&, const std::string&)> card_layout_;
    // SDD-029: "YYYY-MM-DD" -> {"removed": counts} ("error" key on failure).
    static std::function<Json::Value(const std::string&)> night_remove_;
    // SDD-029 D3: "YYYY-MM-DD" -> the removed-night record cleared, before a reparse.
    static std::function<void(const std::string&)> night_restore_;
    // SDD-036: the removed nights as YYYY-MM-DD, newest first.
    static std::function<std::vector<std::string>()> removed_nights_;
    // Shut down in order and make main return this code. A supervised restart
    // (0) must not std::exit from a worker thread: that tore Drogon down under
    // its own loop and died with 139, so the supervisor never restarted it.
    static std::function<void(int)> shutdown_with_code_;
    // SDD-073: GET /api/sleepbridge's body, for "Use this bridge"; empty
    // when the Sleep Bridge receiver is off.
    static std::function<Json::Value()> sleepbridge_status_;
    // platform SDD-074 D6: forgets a card a bridge has seen; (status, body).
    static std::function<std::pair<int, Json::Value>(const std::string& sender, const std::string& key)>
        sleepbridge_forget_card_;

private:
    static std::shared_ptr<QueryService>          qs_;
#ifndef _WIN32
    // The PDF report stack is POSIX-only (gnuplot + libharu), so this member is
    // genuinely platform-gated.
    static std::shared_ptr<ReportGeneratorService> report_svc_;
#endif
    // NOT gated: the cloud mirror works on every platform. It briefly lived
    // inside the guard above and broke the MSVC build with "sync_ undeclared",
    // which no macOS or Linux build could have caught.
    static std::shared_ptr<CpapDashSyncService>   sync_;
    static std::shared_ptr<CpapDashStreamer>      stream_;
    static std::function<void(bool, const std::string&)> remote_apply_;
    static std::shared_ptr<CpapDashDisconnect>    disconnect_;
    /// SDD-105: the mirror, the stream and the relay take this block now. Save
    /// and Disconnect both go through here.
    static void applyCpapDash(const CpapDashDisconnect::Settings& s);
    static std::shared_ptr<GarminService>         garmin_;
    static std::shared_ptr<hms_cpap::MyAirService> myair_;
    static std::shared_ptr<UpdateService>         update_;
    static hms_cpap::AppConfig* config_;
    static std::string config_path_;
    static BurstCollectorService* burst_service_;
};

} // namespace hms_cpap

#endif // BUILD_WITH_WEB
