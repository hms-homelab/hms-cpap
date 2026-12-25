// TimeCompat brings fileStat/setFileMtime; <utime.h> does not exist on MSVC.
#include <chrono>
#include <thread>
#include "utils/TimeCompat.h"
#include "services/LiveHub.h"
#include "utils/KbRepairStore.h"
#include "utils/StrMaskOff.h"
#include "utils/OximetryDevice.h"
#include "utils/MachineClocks.h"
#include "utils/ActiveTherapy.h"
#include "services/PrismaRuns.h"
#include <cpapdash/parser/WallClock.h>
#include "services/BurstCollectorService.h"
#include "services/InsightsEngine.h"
#include "services/SleepHqExportService.h"
#include "services/CleaningPublisher.h"
#include "clients/FlashAirClient.h"
#include "clients/LocalDataSource.h"
#include "clients/O2RingClient.h"
#include "clients/AirSense11Client.h"
#include "services/As11StrWriter.h"
#include "services/CardFileFeed.h"
#include "services/OximetryOutbox.h"
#include "services/SummaryRefresh.h"
#include "model/NarrationService.h"
#include "health/Health.h"
#ifdef WITH_BLE
#include "clients/O2RingBleClient.h"
#include "clients/AirSense11BleClient.h"
#endif
#include "utils/ConfigManager.h"
#include "utils/AppConfig.h"
#include "utils/FileUtils.h"
#include "utils/CheckpointSizes.h"
#include "utils/NightEnd.h"
#include "utils/NightQuiet.h"
#include "utils/As11OpenNights.h"
#include "services/As11StoredNight.h"
#include "utils/SessionEnd.h"
#include "services/Ds2BluetoothNight.h"
#include "utils/SessionFileRefs.h"
#include "utils/MisfiledSessionPaths.h"
#include "utils/CardLayout.h"
#include "database/SqlDialect.h"
#include "utils/CardResidue.h"
#include "utils/ArchiveRecordCount.h"
#include "services/OximetryImport.h"
#include "services/O2RingFileWatch.h"
#include "services/OximetryRingNight.h"
#include "services/RemovedNights.h"
#include "services/SetupService.h"
#include "services/Ds2ReadTime.h"
#include "services/PrismaNightImport.h"
#include "services/PrismaCardTree.h"
#include "services/SefamCardMirror.h"
#include "services/BmcCardMirror.h"
#include "services/PhilipsCardMirror.h"
#include "services/NightFacts.h"
#include "services/NightLanded.h"
#include "services/AiGrounding.h"
#include "database/SQLiteDatabase.h"
#include "database/DatabaseFactory.h"
#ifdef WITH_POSTGRESQL
#include "database/DatabaseService.h"
#endif
#ifdef WITH_MYSQL
#include "database/MySQLDatabase.h"
#endif
#include <cstdio>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <set>

namespace hms_cpap {

namespace {

/// SDD-013 D-701-3: the nights of [saved] (an import's stored, closed
/// sessions) landed.
void announceSaved(const std::vector<CPAPSession>& saved) {
    std::vector<std::chrono::system_clock::time_point> starts;
    for (const auto& s : saved)
        if (s.session_start) starts.push_back(*s.session_start);
    night_landed::announceStarts(starts);
}

/// Issue #172: true when a folder holds a BRP, PLD or oximetry file, the files
/// discovery builds sessions from (case-insensitive, as discovery matches).
/// A folder without one (only CSL and EVE) gives no session, so its CPAP EDFs
/// are fetched by the second pass, the way its other files are.
bool makesSessions(const std::vector<EzShareFileEntry>& files) {
    for (const auto& f : files) {
        if (f.is_dir) continue;
        std::string n = f.name;
        std::transform(n.begin(), n.end(), n.begin(), ::tolower);
        if (n.find("_brp.edf") != std::string::npos || n.find("_pld.edf") != std::string::npos ||
            isOximetryFile(n))
            return true;
    }
    return false;
}

/// SDD-054: a folder listing's signature: how many files, how many KB, the
/// newest stamp. Two listings with the same one show the same folder.
std::string listingSig(const std::vector<EzShareFileEntry>& files) {
    long long total_kb = 0, newest = 0;
    int count = 0;
    for (const auto& f : files) {
        if (f.is_dir) continue;
        ++count;
        total_kb += f.size_kb;
        newest = std::max(newest, machine_clock::stampOf(f));
    }
    return std::to_string(count) + "|" + std::to_string(total_kb) + "|" + std::to_string(newest);
}

/// Say so when a download lands empty. A zero-byte .edf is a faulty file, not a
/// small one, and it is deliberately left unstamped -- which means we re-fetch
/// it every burst. Without a line in the log that looks exactly like the
/// sidecar treadmill we just removed, and someone will "fix" it by stamping the
/// file, which is the one thing that must not happen: a stamped empty file
/// matches forever, so if the machine later writes it properly we skip it and
/// the night's data never arrives.
void warnIfEmpty(const std::string& local_path, const std::string& name) {
    std::time_t mtime = 0;
    long long size = 0;
    if (fileStat(local_path.c_str(), mtime, size) && size == 0) {
        std::cerr << "⚠️  CPAP: " << name << " came back EMPTY (0 bytes). A valid EDF "
                  << "always has a header, so the card's copy is faulty. Left unstamped "
                  << "and will be retried." << std::endl;
    }
}

/// True when a partial copy on disk cannot be the start of the card's file,
/// so resuming it would be wrong. Older builds appended a bridge's error reply
/// to the partial file on every failed burst and resumed past it, which left
/// two kinds of copy behind: longer than the card's own file (listed in whole
/// KB, so anything past the next KB is impossible), and made of nothing but
/// that text (an EDF always opens with its version field, "0" and seven
/// spaces). The card's file only grows, so a sound copy is never either.
/// SDD-056 D2 (b): a source that lists exact sizes holds the copy to them, so
/// anything past the listed byte is impossible, not just past the next KB.
bool partialCopyIsDamaged(const std::string& local_path, size_t size, int listed_kb,
                          uint64_t listed_bytes = 0) {
    if (listed_bytes > 0 && size > listed_bytes) return true;
    if (listed_kb >= 0 && size > (static_cast<size_t>(listed_kb) + 1) * 1024) return true;
    if (size < 8) return false;
    char head[8];
    std::ifstream f(local_path, std::ios::binary);
    return f.read(head, sizeof(head)) && std::string(head, sizeof(head)) != "0       ";
}

// SDD-072 D3: the summary after the grounding check, logged as it goes.
// [given] is the whole prompt: every figure the model was handed.
std::string groundSummary(const std::string& summary, const std::string& given,
                          hms::LLMClient& llm, const std::string& what) {
    const auto r = grounding::check(summary, given, [&](const std::string& p) {
        return llm.generate(p);
    });
    if (r.regenerated > 0 || r.unverified > 0) {
        std::cout << "LLM: " << what << " grounding: " << r.checked
                  << " sentence(s) with numbers, " << r.regenerated << " regenerated, "
                  << r.unverified << " kept unverified" << std::endl;
    }
    return r.text;
}

// The night a session start belongs to, as a summary names it (YYYY-MM-DD).
// Passed to generateAndPublishSummary, whose "now - 12 h" fallback is the
// night only when the summary is written the morning after.
std::string nightOf(std::chrono::system_clock::time_point session_start) {
    const std::string d = strDayForSessionStart(session_start);
    return d.substr(0, 4) + "-" + d.substr(4, 2) + "-" + d.substr(6, 2);
}

} // namespace

std::string BurstCollectorService::currentNightFolder(const std::vector<std::string>& card_folders,
                                                     const std::vector<SessionFileSet>& sessions) {
    // Date folders are YYYYMMDD, so the newest is the greatest.
    std::string newest;
    for (const auto& f : card_folders) newest = std::max(newest, f);
    for (const auto& s : sessions) newest = std::max(newest, s.date_folder);
    return newest;
}

BurstCollectorService::BurstCollectorService(int burst_interval_seconds)
    : burst_interval_seconds_(burst_interval_seconds),
      running_(false) {
    device_id_ = ConfigManager::get("CPAP_DEVICE_ID", AppConfig::kDefaultDeviceId);
    device_name_ = ConfigManager::get("CPAP_DEVICE_NAME", AppConfig::kDefaultDeviceName);
    machine_clocks::setPrimaryDevice(device_id_);   // SDD-074
}

void BurstCollectorService::initialize(AppConfig* cfg) {
    app_config_ = cfg;

    initDataSource();
    initDatabase();
    // After initDatabase: the export reads cpap_session_files to decide which
    // files a night is made of (SDD-014), so it needs the connection.
    SleepHqExportService::getInstance().initialize(cfg, db_service_.get());
    initMqtt();
    initDataPublisher();
    initLlm();
    initO2Ring();
    initAirSense11();
    initDs2Ble();
    initPrismaBle();
    setupMqttSubscriptions();

    if (cfg) snapshotConfig(last_config_);

    std::cout << "BurstCollectorService worker thread started" << std::endl;

    // Clear any stale session_active state from a previous run
    if (data_publisher_ && mqtt_client_ && mqtt_client_->canPublish()) {
        std::cout << "Startup: Clearing stale session_active state..." << std::endl;
        data_publisher_->publishSessionCompleted();
        recovery_logged_ = true;
    }
}

namespace {

/// The source everything downstream of the copy sees. SDD-031: a Sefam card
/// behind an ez Share is still a Sefam source (no STR, sessions as the daily
/// summary's writer); SDD-060: a Luna behind one is still a BMC source; and
/// either behind a FlashAir is the same.
std::string downstreamSource(const std::string& source) {
    if (source == "sefam_ezshare" || source == "sefam_flashair") return "sefam";
    if (source == "bmc_ezshare" || source == "bmc_flashair") return "bmc";
    if (source == "philips_ezshare") return "philips";
    return source;
}

}  // namespace

void BurstCollectorService::initDataSource() {
    // SDD-022: two questions. CPAP_TRANSPORT/CPAP_FORMAT win when set; a config
    // or environment carrying only CPAP_SOURCE maps through the SAME table
    // AppConfig uses, never a copy of it.
    const std::string legacy   = ConfigManager::get("CPAP_SOURCE", "ezshare");
    const std::string transport = AppConfig::supportedTransport(ConfigManager::get(
        "CPAP_TRANSPORT", AppConfig::transportForSource(legacy)));
    const std::string format = ConfigManager::get(
        "CPAP_FORMAT", AppConfig::formatForSource(legacy));

    // cpap_source_ stays the legacy string: it is what the rest of this class,
    // the reconfigure path and the tests still compare against. Derived from the
    // pair so it cannot contradict them.
    std::string source = AppConfig::collectorSource(transport, format);
    cpap_source_ = downstreamSource(source);
    if (source == "local") {
        local_source_dir_ = ConfigManager::get("CPAP_LOCAL_DIR", "");
        // SDD-010: local_source_dir_ is the card ROOT. A wrong layout is NOT
        // thrown on, deliberately: throwing here takes the web server down with
        // it, and the web server is the only thing that can tell the user what
        // to fix. Record the verdict, refuse to ingest, keep serving.
        local_layout_ = classifyLocalDir(local_source_dir_);
        if (isBluetoothOnly(local_source_dir_,
                            app_config_ && app_config_->airsense11_ble.enabled)) {
            // Issue #59: a Bluetooth-only setup. Not a fault; see
            // localSourceIsReady().
            std::cout << "CPAP: no card folder set; nights arrive from the AirSense 11 "
                         "over Bluetooth" << std::endl;
        } else if (local_layout_ != LocalDirLayout::Root) {
            std::cerr << "CPAP: " << localDirProblem(local_layout_, local_source_dir_)
                      << ". " << localDirRemedy(local_layout_, local_source_dir_)
                      << " Nothing will be imported until this is corrected."
                      << std::endl;
        } else {
            std::cout << "CPAP: Local source mode, card root " << local_source_dir_
                      << ", sessions under " << datalogDirFor(local_source_dir_)
                      << std::endl;
        }
        // SDD-040: the folder answers the same interface every other transport
        // does, so one cycle can serve it. Built even when the layout is wrong,
        // because a listing of a bad root is empty rather than fatal, and the
        // refusal above is what the user is told about.
        data_source_ = std::make_unique<LocalDataSource>(local_source_dir_);
        discovery_service_ = std::make_unique<SessionDiscoveryService>(*data_source_);
    } else if (source == "lowenstein") {
        std::string data_dir = ConfigManager::get("CPAP_LOCAL_DIR", "");
        if (data_dir.empty()) {
            std::cerr << "format=lowenstein but CPAP_LOCAL_DIR not set!" << std::endl;
            throw std::runtime_error("CPAP_LOCAL_DIR required when format=lowenstein");
        }
        prisma_ingestion_ = std::make_unique<PrismaIngestion>(data_dir);
        std::cout << "CPAP: Lowenstein Prisma mode — reading from " << data_dir << std::endl;
    } else if (source == "sefam") {
        std::string data_dir = ConfigManager::get("CPAP_LOCAL_DIR", "");
        if (data_dir.empty()) {
            std::cerr << "format=sefam but CPAP_LOCAL_DIR not set!" << std::endl;
            throw std::runtime_error("CPAP_LOCAL_DIR required when format=sefam");
        }
        sefam_ingestion_ = std::make_unique<SefamIngestion>(data_dir);
        std::cout << "CPAP: Sefam S.Box mode — reading from " << data_dir << std::endl;
    } else if (source == "bmc") {
        std::string data_dir = ConfigManager::get("CPAP_LOCAL_DIR", "");
        if (data_dir.empty()) {
            std::cerr << "format=bmc but CPAP_LOCAL_DIR not set!" << std::endl;
            throw std::runtime_error("CPAP_LOCAL_DIR required when format=bmc");
        }
        bmc_ingestion_ = std::make_unique<BmcIngestion>(data_dir);
        std::cout << "CPAP: BMC / React Health Luna mode — reading from " << data_dir << std::endl;
    } else if (source == "sefam_ezshare" || source == "sefam_flashair") {
        startSefamOverCard(ConfigManager::get("CPAP_ARCHIVE_DIR", ""),
                           source == "sefam_flashair");
    } else if (source == "bmc_ezshare" || source == "bmc_flashair") {
        startBmcOverCard(ConfigManager::get("CPAP_ARCHIVE_DIR", ""), source == "bmc_flashair");
    } else if (source == "philips") {
        // A Philips card with plain files in a folder: a card reader, a card
        // shared on the network, or a folder a Mule & Miner fills.
        std::string data_dir = ConfigManager::get("CPAP_LOCAL_DIR", "");
        if (data_dir.empty()) {
            std::cerr << "format=philips but CPAP_LOCAL_DIR not set!" << std::endl;
            throw std::runtime_error("CPAP_LOCAL_DIR required when format=philips");
        }
        philips_ingestion_ = std::make_unique<PhilipsCardIngestion>(data_dir);
        std::cout << "CPAP: Philips card mode — reading from " << data_dir << std::endl;
    } else if (source == "philips_ezshare") {
        startPhilipsOverEzShare(ConfigManager::get("CPAP_ARCHIVE_DIR", ""));
    } else if (source == "resvent") {
        // SDD-095: a Resvent iBreeze card in a folder: a card reader, or the
        // folder a Sleep Bridge rebuilds.
        std::string data_dir = ConfigManager::get("CPAP_LOCAL_DIR", "");
        if (data_dir.empty()) {
            std::cerr << "format=resvent but CPAP_LOCAL_DIR not set!" << std::endl;
            throw std::runtime_error("CPAP_LOCAL_DIR required when format=resvent");
        }
        resvent_ingestion_ = std::make_unique<ResventIngestion>(data_dir);
        std::cout << "CPAP: Resvent iBreeze card mode — reading from " << data_dir << std::endl;
    } else if (source == "flashair") {
        // SDD-056: a FlashAir card answers the same interface as an ez Share.
        data_source_ = std::make_unique<FlashAirClient>();
        discovery_service_ = std::make_unique<SessionDiscoveryService>(*data_source_);
    } else {
        auto ez = std::make_unique<EzShareClient>();
        if (app_config_ && !app_config_->ezshare_range) {
            ez->setSupportsRange(false);
        }
        data_source_ = std::move(ez);
        discovery_service_ = std::make_unique<SessionDiscoveryService>(*data_source_);
    }
}

std::unique_ptr<IDataSource> BurstCollectorService::makeWifiCardClient(bool flashair) const {
    // SDD-056: a FlashAir answers the same interface as an ez Share.
    if (flashair) return std::make_unique<FlashAirClient>();
    auto ez = std::make_unique<EzShareClient>();
    if (app_config_ && !app_config_->ezshare_range) ez->setSupportsRange(false);
    return ez;
}

void BurstCollectorService::startSefamOverCard(const std::string& archive_dir, bool flashair) {
    // SDD-031: the card's client (an ez Share or a FlashAir) lists and fetches
    // the S.Box card into the archive; the Sefam ingestion reads the archive
    // like a local folder.
    local_source_dir_.clear();
    prisma_ingestion_.reset();
    discovery_service_.reset();   // the ResMed DATALOG discovery is not used
    data_source_ = makeWifiCardClient(flashair);
    const std::string over = flashair ? "a FlashAir" : "ez Share";
    sefam_archive_dir_ = archive_dir;
    sefam_over_ezshare_ = true;
    sefam_ingestion_ = std::make_unique<SefamIngestion>(archive_dir);
    if (archive_dir.empty()) {
        std::cerr << "CPAP: Sefam S.Box over " << over
                  << " needs an archive folder (archive_dir) to copy the card into; nothing "
                     "will be imported until one is set"
                  << std::endl;
    } else {
        std::cout << "CPAP: Sefam S.Box over " << over << " — copying the card into "
                  << archive_dir << std::endl;
    }
}

void BurstCollectorService::startBmcOverCard(const std::string& archive_dir, bool flashair) {
    // SDD-060: the card's client (an ez Share, a Mule and Miner in local mode,
    // or a FlashAir) copies the Luna's root files into <archive>/bmc; the BMC
    // ingestion reads that folder exactly as it reads a local card.
    local_source_dir_.clear();
    prisma_ingestion_.reset();
    sefam_ingestion_.reset();
    discovery_service_.reset();   // the ResMed DATALOG discovery is not used
    data_source_ = makeWifiCardClient(flashair);
    const std::string over = flashair ? "a FlashAir" : "ez Share";
    bmc_mirror_dir_ =
        archive_dir.empty() ? std::string() : (std::filesystem::path(archive_dir) / "bmc").string();
    bmc_over_ezshare_ = true;
    bmc_ingestion_ = std::make_unique<BmcIngestion>(bmc_mirror_dir_);
    if (bmc_mirror_dir_.empty()) {
        std::cerr << "CPAP: BMC / React Health Luna over " << over
                  << " needs an archive folder (archive_dir) to copy the card into; nothing "
                     "will be imported until one is set"
                  << std::endl;
    } else {
        std::cout << "CPAP: BMC / React Health Luna over " << over << " — copying the card into "
                  << bmc_mirror_dir_ << std::endl;
    }
}

void BurstCollectorService::startPhilipsOverEzShare(const std::string& archive_dir) {
    // The ez Share client (the card, or a Mule & Miner in proxy mode) copies
    // the card's P-SERIES session files into <archive>/philips; the Philips
    // ingestion reads that folder exactly as it reads a local card.
    local_source_dir_.clear();
    prisma_ingestion_.reset();
    sefam_ingestion_.reset();
    bmc_ingestion_.reset();
    discovery_service_.reset();   // the ResMed DATALOG discovery is not used
    auto ez = std::make_unique<EzShareClient>();
    if (app_config_ && !app_config_->ezshare_range) ez->setSupportsRange(false);
    data_source_ = std::move(ez);
    philips_mirror_dir_ =
        archive_dir.empty() ? std::string() : (std::filesystem::path(archive_dir) / "philips").string();
    philips_over_ezshare_ = true;
    philips_ingestion_ = std::make_unique<PhilipsCardIngestion>(philips_mirror_dir_);
    if (philips_mirror_dir_.empty()) {
        std::cerr << "CPAP: a Philips card over ez Share needs an archive folder (archive_dir) "
                     "to copy the card into; nothing will be imported until one is set"
                  << std::endl;
    } else {
        std::cout << "CPAP: Philips card over ez Share — copying the card into "
                  << philips_mirror_dir_ << std::endl;
    }
}

void BurstCollectorService::initDatabase() {
    // Backend selection lives in the shared factory so CLI tools (--backfill,
    // --reparse) and this service can never disagree on which DB to use (issue #8).
    std::string db_type = ConfigManager::get("DB_TYPE", "sqlite");
    db_service_ = makeDatabaseFromConfig();
    if (db_service_->connect()) {
        std::cout << "✅ DB: connected (" << db_type << ")" << std::endl;
    } else {
        std::cerr << "⚠️  DB: connection failed (" << db_type << ", will retry)" << std::endl;
    }
}

void BurstCollectorService::initMqtt() {
    std::string mqtt_enabled_env = ConfigManager::get("MQTT_ENABLED", "true");
    if (mqtt_enabled_env != "true") {
        // SDD-090: an offline client (no broker), so the data publisher still
        // runs and the Home Assistant integration still gets every entity
        // through the publish tap. Nothing reaches a broker.
        hms::MqttConfig offline;
        offline.broker = "";
        mqtt_client_ = std::make_shared<hms::MqttClient>(offline);
        std::cout << "ℹ️  MQTT: Disabled (entities reach the Home Assistant integration only)" << std::endl;
        return;
    }

    std::string mqtt_broker    = ConfigManager::get("MQTT_BROKER", "127.0.0.1");
    std::string mqtt_port      = ConfigManager::get("MQTT_PORT", "1883");
    std::string mqtt_user      = ConfigManager::get("MQTT_USER", "");
    std::string mqtt_password  = ConfigManager::get("MQTT_PASSWORD", "");
    std::string mqtt_client_id = ConfigManager::get("MQTT_CLIENT_ID", "hms_cpap_service");

    hms::MqttConfig mqtt_config;
    mqtt_config.broker    = mqtt_broker;
    mqtt_config.port      = std::stoi(mqtt_port);
    mqtt_config.username  = mqtt_user;
    mqtt_config.password  = mqtt_password;
    mqtt_config.client_id = mqtt_client_id;

    mqtt_client_ = std::make_shared<hms::MqttClient>(mqtt_config);
    if (mqtt_client_->connect()) {
        std::cout << "✅ MQTT: Connected to tcp://" << mqtt_broker << ":" << mqtt_port << std::endl;
    } else {
        std::cerr << "⚠️  MQTT: Connection failed (will retry)" << std::endl;
    }
}

void BurstCollectorService::initDataPublisher() {
    data_publisher_ = std::make_unique<DataPublisherService>(mqtt_client_, db_service_);
    data_publisher_->setOnHomeAssistantOnline([this] { as11LiveStatsHomeAssistantOnline(); });
    // SDD-050: before initialize(), so the first announce already names the
    // machine rather than announcing a bare device and correcting it.
    refreshCardIdentity();
    data_publisher_->initialize();
}

std::string BurstCollectorService::haDeviceName() const {
    // #94 follow-up: the one name every publisher of this device gives it.
    if (data_publisher_) return data_publisher_->deviceName();
    return machineName(app_config_ ? app_config_->device_name : std::string(), {});
}

void BurstCollectorService::refreshCardIdentity() {
    if (!data_publisher_) return;
    data_publisher_->setIdentity(installIdentity(local_source_dir_, ConfigManager::get("CPAP_ARCHIVE_DIR", ""),
                                                 hms_cpap::AppConfig::dataDir()));
}

void BurstCollectorService::initLlm() {
    std::string llm_enabled_str = ConfigManager::get("LLM_ENABLED", "false");
    llm_enabled_ = (llm_enabled_str == "true" || llm_enabled_str == "1");
    if (!llm_enabled_) return;

    hms::LLMConfig llm_config;
    llm_config.enabled          = true;
    llm_config.provider         = hms::LLMClient::parseProvider(ConfigManager::get("LLM_PROVIDER", "ollama"));
    llm_config.endpoint         = ConfigManager::get("LLM_ENDPOINT", "http://127.0.0.1:11434");
    llm_config.model            = ConfigManager::get("LLM_MODEL", "llama3.1:8b-instruct-q4_K_M");
    llm_config.api_key          = ConfigManager::get("LLM_API_KEY", "");
    llm_config.max_tokens       = ConfigManager::getInt("LLM_MAX_TOKENS", 1024);
    llm_config.keep_alive_seconds = ConfigManager::getInt("LLM_KEEP_ALIVE", 0);

    llm_client_ = std::make_unique<hms::LLMClient>(llm_config);

    std::cout << "LLM: Enabled (" << hms::LLMClient::providerName(llm_config.provider)
              << " / " << llm_config.model << " at " << llm_config.endpoint << ")" << std::endl;
}

// #77: read at every summary from AppConfig::llmPromptPath, the file the
// Settings editor saves, so a path set in Settings or an edited prompt is used
// at the next summary with no restart. No file there: the built-in prompt.
std::string BurstCollectorService::summaryPromptTemplate(const AppConfig* cfg, std::string* source) {
    const std::string path = AppConfig::llmPromptPath(cfg);
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
        std::string tmpl = hms::LLMClient::loadPromptFile(path);
        if (!tmpl.empty()) {
            if (source) *source = path;
            return tmpl;
        }
    }
    if (source) *source = "built-in (no prompt file at " + path + ")";
    return
            "You are a CPAP therapy analyst. Summarize this CPAP session using "
            "this exact markdown structure:\n\n"
            "**Overall**\n"
            // SDD-024: the session data says whether an AHI exists, and for a
            // machine that detects no hypopneas it says explicitly that one
            // cannot be formed. This bullet used to read "AHI assessment
            // (good/moderate/elevated) with value", which INSTRUCTS the grading
            // the data block refuses -- and an instruction to assess beats a
            // note saying the number is missing. Ask for the index that is
            // there, and let the data decide whether it may be characterised.
            "* The event index reported below, with its value, and an "
            "assessment ONLY if the data gives an AHI\n"
            "* Usage hours and compliance vs the usage target the data states\n"
            "* Leak control assessment\n\n"
            "**Events**\n"
            "* Breakdown of event types, using only the types the data reports\n"
            "* Any concerning patterns\n\n"
            "**Recommendations**\n"
            "* 1-2 actionable suggestions based on the data\n\n"
            "Use bullet points with * prefix. Keep it concise.\n\n"
            "Session data:\n{metrics}";
}

#ifdef WITH_BLE
namespace {
// With set_clock (Settings, o2ring.set_clock), an O2Ring-S found off its clock
// is set to the time now on the ring clock's setting (the Devices page);
// without, it is left as the ring's own app set it. Unless the Ring clock is a
// named time zone, only a small difference is set
// (O2RingBleClient::kDefaultZoneLimitS): the default (the Machine clock) may not
// be the ring's zone, and a fixed offset does not follow its daylight saving.
// SDD-074 (amended 2026-12-14): with no Ring clock the ring is aimed at the
// Machine clock, as its recordings are read on it.
std::shared_ptr<O2RingBleClient> makeO2RingBleClient(bool set_clock) {
    auto client = std::make_shared<O2RingBleClient>();
    if (set_clock)
        client->setWallNow(
            [] {
                const bool own = !machine_clocks::zoneFor(kOximetryDeviceId).isHost();
                return machine_clocks::nowWall(own ? std::string(kOximetryDeviceId)
                                                   : machine_clocks::primaryDevice(),
                                               static_cast<long long>(std::time(nullptr)));
            },
            [] { return machine_clocks::zoneFor(kOximetryDeviceId).isNamed(); });
    return client;
}
}  // namespace
#endif

// SDD-107: the O2 ring's source. initO2Ring applies the Settings as they are at
// start, reloadConfig applies a change, and each burst cycle follows the
// connected Mule & Miner (D2) through refreshO2Ring.
void BurstCollectorService::initO2Ring() {
    O2Settings cfg;
    if (app_config_) {
        cfg.policy    = app_config_->o2ring.source;
        cfg.enabled   = app_config_->o2ring.enabled;
        cfg.mode      = app_config_->o2ring.mode;
        cfg.url       = app_config_->o2ring.mule_url;
        cfg.set_clock = app_config_->o2ring.set_clock;
    }
    applyO2Ring(cfg, true);
}

void BurstCollectorService::applyO2Ring(const O2Settings& cfg, bool force) {
    {
        std::lock_guard<std::mutex> lk(o2_mtx_);
        o2_cfg_ = cfg;
    }
    refreshO2Ring(force);
}

O2RingSource BurstCollectorService::resolveO2Ring(const std::vector<MuleUnitFacts>& mules) const {
    // The environment's address stands in for an empty Settings one, as before.
    std::string url = o2_cfg_.url;
    if (url.empty()) url = ConfigManager::get("O2RING_MULE_URL", "");
#ifdef WITH_BLE
    const bool ble_compiled = true;
#else
    const bool ble_compiled = false;
#endif
    return resolveO2RingSource(
        o2RingChoiceOf(o2_cfg_.policy, o2_cfg_.enabled, o2_cfg_.mode, url), ble_compiled, mules);
}

void BurstCollectorService::refreshO2Ring(bool force) {
    const auto mules = muleUnits();
    const O2RingSource src = resolveO2Ring(mules);
    // SDD-107 D5: every machine a Mule & Miner streams takes a stored ring
    // recording of its nights. Set each cycle, so a restart is covered.
    {
        std::set<std::string> machines;
        for (const auto& m : mules)
            if (!m.machine.empty()) machines.insert(m.machine);
        std::shared_ptr<As11NightWriter> writer;
        {
            std::lock_guard<std::mutex> lk(airsense11_mtx_);
            writer = as11_night_writer_;
        }
        if (writer) writer->setRingMachines(std::move(machines));
    }
    // Only the burst thread writes o2_source_ and o2_mule_streaming_, so it
    // reads them here without the lock.
    o2_mule_streaming_ = false;
    if (src.source == "mule")
        for (const auto& m : mules)
            if (m.serial == src.serial) o2_mule_streaming_ = m.night_open;
    if (!force && src == o2_source_) return;
    buildO2Ring(src);
}

void BurstCollectorService::buildO2Ring(const O2RingSource& src) {
    std::shared_ptr<IO2RingClient> client;
#ifdef WITH_BLE
    if (src.source == "ble") {
        client = makeO2RingBleClient(o2_cfg_.set_clock);
        std::cout << "O2Ring: Enabled (mode=ble, direct Bluetooth)" << std::endl;
    }
#else
    // Without this warning the config silently lies: `mode: "ble"` produced a
    // working HTTP client and a `mode=http` log line, so anyone reading the
    // config believed BLE was in use and would debug a BLE problem that does
    // not exist. Say so out loud instead.
    if (o2_cfg_.mode == "ble") {
        std::cout << "O2Ring: config requests mode=ble, but this build has BLE "
                     "disabled (BUILD_WITH_BLE=OFF) - falling back to HTTP via the mule"
                  << std::endl;
    }
#endif
    if (!client && !src.url.empty()) {
        client = std::make_shared<O2RingClient>(src.url);
        if (src.source == "mule")
            std::cout << "O2Ring: Enabled (mode=http, read by Mule & Miner " << src.serial
                      << ", mule=" << src.url << ")" << std::endl;
        else
            std::cout << "O2Ring: Enabled (mode=http, mule=" << src.url << ")" << std::endl;
    }
    if (!client)
        std::cout << "O2Ring: no ring source (" << src.reason << ") - oximetry is OFF" << std::endl;
    {
        std::lock_guard<std::mutex> lk(o2_mtx_);
        o2_source_ = src;
    }
    if (!client) {
        oximetry_service_.reset();
        return;
    }
    oximetry_service_ = std::make_unique<OximetryService>(client, db_service_, device_id_);
    oximetry_service_->setArchiveDirProvider(
        [] { return ConfigManager::get("CPAP_ARCHIVE_DIR", ""); });
    // SDD-107 D5: a stored ring file reaches the night a Mule & Miner streamed.
    oximetry_service_->setStoredHook([this](const std::string& night) { onRingStored(night); });
}

void BurstCollectorService::setMuleUnits(std::function<std::vector<MuleUnitFacts>()> units) {
    std::lock_guard<std::mutex> lk(o2_mtx_);
    mule_units_ = std::move(units);
}

std::vector<MuleUnitFacts> BurstCollectorService::muleUnits() const {
    // Held across the call: setMuleUnits(nullptr) at shutdown then waits for a
    // call in flight, so the Mule & Miner service is not read once let go.
    // Lock order: o2_mtx_, then the Mule & Miner service's own lock; the
    // service never calls back into this one under its lock.
    std::lock_guard<std::mutex> lk(o2_mtx_);
    return mule_units_ ? mule_units_() : std::vector<MuleUnitFacts>{};
}

void BurstCollectorService::muleNightLanded(const std::string& serial) {
    std::lock_guard<std::mutex> lk(o2_mtx_);
    mule_landed_.insert(serial);
}

Json::Value BurstCollectorService::o2RingSource() const {
    O2RingSource src;
    O2Settings   cfg;
    {
        std::lock_guard<std::mutex> lk(o2_mtx_);
        src = o2_source_;
        cfg = o2_cfg_;
    }
    Json::Value v(Json::objectValue);
    v["source"]  = src.source;
    v["serial"]  = src.serial;
    v["url"]     = src.url;
    v["reason"]  = src.reason;
    v["policy"]  = cfg.policy;   // SDD-107 D7: "auto", "off" or "set"
    v["enabled"] = cfg.enabled;
    v["mode"]    = cfg.mode;
    // D4: the Mule & Miners connected with their O2 ring on.
    Json::Value on(Json::arrayValue);
    for (const auto& m : muleUnits())
        if (m.connected && m.ring_on) on.append(m.serial);
    v["mule_ring_on"] = on;
    return v;
}

void BurstCollectorService::onRingStored(const std::string& night) {
    std::shared_ptr<As11NightWriter> writer;
    {
        std::lock_guard<std::mutex> lk(airsense11_mtx_);
        writer = as11_night_writer_;
    }
    if (!writer) return;
    // The recording itself is read back from the database by the writer.
    for (const auto& u : muleUnits()) {
        if (u.machine.empty()) continue;
        const int n = writer->rewriteRingNight(u.machine, night);
        if (n > 0)
            std::cout << "O2Ring: night " << night << " of " << u.machine << " (Mule & Miner "
                      << u.serial << "): " << n << " segment(s) rewritten from the ring's recording"
                      << std::endl;
    }
}

bool BurstCollectorService::airSense11BleCompiled() {
#ifdef WITH_BLE
    return true;
#else
    return false;
#endif
}

std::shared_ptr<IAs11NightSink> BurstCollectorService::getAs11NightSink() {
    std::lock_guard<std::mutex> lk(airsense11_mtx_);
    if (!as11_night_writer_) {
        // PR #106: the gap policy from Settings (or HMS_CPAP_STRICT_STREAM_GAPS,
        // through AppConfig::applyEnvFallbacks); a change reaches it live in
        // reloadConfig().
        as11_night_writer_ = std::make_shared<As11NightWriter>(AppConfig::dataDir(), hostLocalClock(),
            app_config_ && app_config_->airsense11_ble.strict_stream_gaps);
        // SDD-107 D5: a night's O2 ring recording is read back from the database
        // every time its SA2 is written, so it survives a restart.
        if (db_service_) {
            std::shared_ptr<IDatabase> db = db_service_;
            as11_night_writer_->setRingReader([db](const std::string& night) {
                return ringReadingsOfNight(*db, night);
            });
        }
        // SDD-057 D9: a night whose files are complete is imported by the
        // worker, whichever source streamed it. Only a flag here: the hook
        // runs on the stream's thread.
        as11_night_writer_->setNightEndedHook([this](const std::string&) { as11_import_due_ = true; });
    }
    return as11_night_writer_;
}

As11NightImport::Result BurstCollectorService::importAs11Nights() {
    As11NightImport::Result r;
    if (!db_service_) return r;
    if (!as11_import_)
        as11_import_ = std::make_unique<As11NightImport>(AppConfig::dataDir(), db_service_,
                                                         device_id_, device_name_);
    try {
        r = as11_import_->run(removedNightSet(*db_service_, device_id_));
    } catch (const std::exception& e) {
        std::cerr << "AirSense11 night: import failed (non-fatal): " << e.what() << std::endl;
        return r;
    }
    if (r.saved.empty()) return r;
    last_data_at_.store(std::chrono::steady_clock::now().time_since_epoch().count());
    db_service_->updateDeviceLastSeen(device_id_);
    announceSaved(r.saved);   // SDD-013 D-701-3

    // Issue #214: a stream ending is not the night ending. The machine drops
    // the link and takes it back within seconds while therapy goes on, and
    // each drop lands here. So the night is in progress, published partial,
    // until the machine's Summary says it is over (endAs11Nights). A night
    // already over that grows again (the mask back on) is in progress again.
    const auto now = std::chrono::system_clock::now();
    std::set<std::string> opened;
    for (std::size_t i = 0; i < r.saved.size() && i < r.saved_nights.size(); ++i) {
        if (!r.saved[i].session_start) continue;
        noteAs11NightOpen(*db_service_, device_id_, r.saved_nights[i], *r.saved[i].session_start, now);
        opened.insert(r.saved_nights[i]);
    }
    for (const auto& night : opened) {
        if (data_publisher_) data_publisher_->publishNightPartial(night, true);
        std::cout << "AirSense11: night " << night
                  << " in progress until the machine's Summary says it is over" << std::endl;
    }

    // What is stored is still shown at once: the session itself.
    const auto& latest = r.saved.back();
    if (!latest.session_start || !data_publisher_) return r;
    // The night's machine may have named itself since start-up (its
    // Identification.json is written on the first connect), so the announce
    // that goes with this session carries the model.
    refreshCardIdentity();
    data_publisher_->publishSession(latest);
    return r;
}

// ── SDD-064: a DreamStation 2 over this host's Bluetooth ────────────────────

void BurstCollectorService::initDs2Ble() {
    joinDs2Thread();
    std::lock_guard<std::mutex> lk(ds2_mtx_);
    ds2_reader_.reset();
    ds2_night_ended_ = false;
    ds2_daily_checked_ = 0;
    ds2_next_read_at_ = 0;
    if (!app_config_ || !app_config_->ds2_ble.enabled) return;
#ifdef WITH_BLE
    ds2_reader_ = std::make_shared<Ds2BleReader>(AppConfig::dataDir(), app_config_->ds2_ble.address);
    // Records a read stored before hms-cpap stopped are nights to import.
    ds2_import_due_ = true;
    std::cout << "DS2 Bluetooth: Enabled ("
              << (ds2time::normaliseMode(app_config_->ds2_ble.read_mode) == "manual"
                      ? std::string("read only when asked")
                      : "read once a day at " + app_config_->ds2_ble.read_at)
              << ", and when another source says a night ended; never while a mask is on"
              << (ds2_reader_->paired() ? "" : "; not paired yet: pair it from the Devices page") << ")"
              << std::endl;
#else
    std::cout << "DS2 Bluetooth: ds2_ble is on, but this build has BLE disabled (BUILD_WITH_BLE=OFF)"
              << std::endl;
#endif
}

void BurstCollectorService::joinDs2Thread() {
    if (ds2_thread_.joinable()) ds2_thread_.join();
}

bool BurstCollectorService::requestDs2Read() { return startDs2Read("asked from the Devices page"); }

bool BurstCollectorService::startDs2Read(const char* why) {
    auto reader = getDs2Reader();
    if (!reader || reader->busy()) return false;
    std::lock_guard<std::mutex> lk(ds2_mtx_);
    // The last read has returned (busy() is false), so its thread is done.
    if (ds2_thread_.joinable()) ds2_thread_.join();
    std::cout << "DS2 Bluetooth: reading now (" << why << ")" << std::endl;
    ds2_thread_ = std::thread([this, reader] {
        try {
            const auto r = reader->read();
            // Records stored before a read failed are still nights.
            if (r.records > 0) ds2_import_due_ = true;
        } catch (const std::exception& e) {
            std::cerr << "DS2 Bluetooth: read failed (non-fatal): " << e.what() << std::endl;
        }
    });
    return true;
}

void BurstCollectorService::ds2NightEnded(const std::string& source) {
    {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        ds2_ended_by_ = source;
        prisma_ended_by_ = source;   // SDD-085 D2: the same event reads a prisma
    }
    ds2_night_ended_ = true;
    prisma_night_ended_ = true;
}

std::vector<std::string> BurstCollectorService::ds2NightSources() const {
    std::set<std::string> s;
    {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        s = ds2_sources_heard_;
    }
    if (app_config_ && o2RingNamedInSettings(o2RingChoiceOf(app_config_->o2ring.source,
                                                            app_config_->o2ring.enabled,
                                                            app_config_->o2ring.mode,
                                                            app_config_->o2ring.mule_url)))
        s.insert("o2ring");
    return {s.begin(), s.end()};
}

std::pair<std::string, std::string> BurstCollectorService::ds2ReadSchedule() const {
    if (!app_config_) return {"daily", ds2time::kDefaultReadAt};
    const auto& b = app_config_->ds2_ble;
    return {ds2time::normaliseMode(b.read_mode),
            ds2time::parseTimeOfDay(b.read_at) ? b.read_at : std::string(ds2time::kDefaultReadAt)};
}

ds2api::Trigger BurstCollectorService::ds2Trigger() const {
    ds2api::Trigger t;
    t.sources = ds2NightSources();
    if (app_config_) {
        t.read_mode = ds2time::normaliseMode(app_config_->ds2_ble.read_mode);
        t.read_at = ds2time::parseTimeOfDay(app_config_->ds2_ble.read_at) ? app_config_->ds2_ble.read_at
                                                                           : ds2time::kDefaultReadAt;
    }
    t.next_read_at = t.read_mode == "daily" ? ds2_next_read_at_.load() : 0;
    return t;
}

void BurstCollectorService::ds2DailyCheck(long long now) {
    if (now - ds2_daily_checked_ < 30) return;
    ds2_daily_checked_ = now;
    if (!app_config_) {
        ds2_next_read_at_ = 0;
        return;
    }
    ds2time::Input in;
    in.now = now;
    in.read_mode = app_config_->ds2_ble.read_mode;
    in.read_at = app_config_->ds2_ble.read_at;
    const auto live = liveState();
    in.mask_on = live && live->maskOn();
    // SDD-065 D4a: the same choice for a DreamStation 2 read through a Mule &
    // Miner; each one decides from its own last read and pairing.
    std::vector<std::function<void(const ds2time::Input&)>> daily;
    {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        daily = ds2_daily_listeners_;
    }
    for (const auto& l : daily) l(in);
    auto reader = getDs2Reader();
    if (!reader) {
        ds2_next_read_at_ = 0;
        return;
    }
    const auto st = reader->store().load();
    if (!st.paired) {
        ds2_next_read_at_ = 0;
        return;
    }
    in.paired_at = st.paired->paired_at;
    if (auto it = st.machines.find(st.paired->serial); it != st.machines.end())
        in.last_attempt_at = it->second.last_attempt_at;
    const auto d = ds2time::decide(in);
    ds2_next_read_at_ = d.next_at;
    if (d.due && !reader->busy()) startDs2Read(("the owner's daily read at " + in.read_at).c_str());
}

void BurstCollectorService::ds2OnNightEnded() {
    if (!ds2_night_ended_.exchange(false)) return;
    std::string by;
    std::vector<std::function<void(const std::string&)>> listeners;
    {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        by        = ds2_ended_by_;
        listeners = ds2_night_listeners_;
    }
    auto reader = getDs2Reader();
    if ((!reader || !reader->paired()) && listeners.empty()) return;
    // Another machine (or the ring on its own) may say its night ended while a
    // mask is still on somewhere: never read during therapy.
    const auto live = liveState();
    if (live && live->maskOn()) {
        std::cout << "DS2 Bluetooth: " << by << " said a night ended, but a mask is on: not reading" << std::endl;
        return;
    }
    // SDD-065: a DreamStation 2 read through a Mule & Miner, on the same event.
    for (const auto& l : listeners) l(by);
    if (!reader || !reader->paired()) return;
    if (!startDs2Read(("the night ended (" + by + ")").c_str()))
        std::cout << "DS2 Bluetooth: " << by << " said a night ended; a read or a pairing is already running"
                  << std::endl;
}

Ds2NightImport::Result BurstCollectorService::importDs2Nights() {
    Ds2NightImport::Result r;
    if (!db_service_) return r;
    if (!ds2_import_)
        ds2_import_ = std::make_unique<Ds2NightImport>(AppConfig::dataDir(), db_service_, device_id_, device_name_);
    try {
        r = ds2_import_->run(removedNightSet(*db_service_, device_id_));
    } catch (const std::exception& e) {
        std::cerr << "DS2 Bluetooth: import failed (non-fatal): " << e.what() << std::endl;
        return r;
    }
    if (r.saved.empty()) return r;
    last_data_at_.store(std::chrono::steady_clock::now().time_since_epoch().count());
    db_service_->updateDeviceLastSeen(device_id_);
    // No STR from Bluetooth: the daily summary comes from the sessions, and
    // the newest night is published as a BMC night is. No SleepHQ (D8).
    processSessionSummary();
    announceSaved(r.saved);   // SDD-013 D-701-3
    const auto& latest = r.saved.back();
    if (latest.session_start && data_publisher_ && mqtt_client_ && mqtt_client_->canPublish()) {
        data_publisher_->publishSession(latest);
        if (auto metrics = db_service_->getNightlyMetrics(device_id_, *latest.session_start)) {
            data_publisher_->publishHistoricalState(*metrics);
            if (r.imported > 0 && llm_enabled_ && llm_client_)
                generateAndPublishSummary(*metrics, nullptr, nightOf(*latest.session_start));
        }
        data_publisher_->publishSessionCompleted();
    }
    return r;
}

// ── SDD-085: a Löwenstein prisma over this host's Bluetooth ─────────────────

void BurstCollectorService::initPrismaBle() {
    std::shared_ptr<PrismaBleReader> old;
    {
        std::lock_guard<std::mutex> lk(prisma_mtx_);
        old.swap(prisma_reader_);
        prisma_night_ended_ = false;
        prisma_daily_checked_ = 0;
        prisma_next_read_at_ = 0;
    }
    if (old) old->stop();   // lets go of its link before another reader takes it
    old.reset();
    if (!app_config_ || !app_config_->prisma_ble.enabled) return;
#ifdef WITH_BLE
    auto reader = std::make_shared<PrismaBleReader>(AppConfig::dataDir(), app_config_->prisma_ble.address);
    reader->setNightListener([this](const Json::Value& night) {
        std::cout << "prisma Bluetooth: summary-only night " << night["sleep_day"].asString() << " ("
                  << night["usage_hours"].asDouble() << " h of therapy)" << std::endl;
        prisma_import_due_ = true;   // into the night list, on the worker
        // Parser SDD-015 W10: and as card files for OSCAR and SleepHQ.
        std::lock_guard<std::mutex> lk(prisma_mtx_);
        prisma_tree_due_.insert({std::string(), night["sleep_day"].asString()});
    });
    // Nights written before hms-cpap stopped go into the night list too.
    prisma_import_due_ = true;
    reader->start();
    std::cout << "prisma Bluetooth: Enabled (live values while the blower runs; after the night "
              << (ds2time::normaliseMode(app_config_->prisma_ble.read_mode) == "manual"
                      ? std::string("read only when asked")
                      : "read once a day at " + app_config_->prisma_ble.read_at)
              << ", and when another source says a night ended; never while therapy runs"
              << (reader->paired() ? "" : "; not paired yet: pair it from the Devices page") << ")" << std::endl;
    std::lock_guard<std::mutex> lk(prisma_mtx_);
    prisma_reader_ = std::move(reader);
#else
    std::cout << "prisma Bluetooth: prisma_ble is on, but this build has BLE disabled (BUILD_WITH_BLE=OFF)"
              << std::endl;
#endif
}

prismaapi::Trigger BurstCollectorService::prismaTrigger() const {
    prismaapi::Trigger t;
    t.sources = ds2NightSources();
    if (app_config_) {
        t.read_mode = ds2time::normaliseMode(app_config_->prisma_ble.read_mode);
        t.read_at = ds2time::parseTimeOfDay(app_config_->prisma_ble.read_at) ? app_config_->prisma_ble.read_at
                                                                              : ds2time::kDefaultReadAt;
    }
    t.next_read_at = t.read_mode == "daily" ? prisma_next_read_at_.load() : 0;
    return t;
}

void BurstCollectorService::prismaDailyCheck(long long now) {
    if (now - prisma_daily_checked_ < 30) return;
    prisma_daily_checked_ = now;
    auto reader = getPrismaReader();
    if (!app_config_ || !reader) {
        prisma_next_read_at_ = 0;
        return;
    }
    const auto st = reader->store().load();
    if (!st.paired || !reader->paired()) {
        prisma_next_read_at_ = 0;
        return;
    }
    ds2time::Input in;
    in.now = now;
    in.read_mode = app_config_->prisma_ble.read_mode;
    in.read_at = app_config_->prisma_ble.read_at;
    const auto live = liveState();
    // Never while a mask is on: another source's, or the prisma's own therapy.
    in.mask_on = (live && live->maskOn()) || reader->linkStatus().therapy == "therapy";
    in.paired_at = st.paired->paired_at;
    if (auto it = st.machines.find(st.paired->serial); it != st.machines.end())
        in.last_attempt_at = it->second.last_attempt_at;
    const auto d = ds2time::decide(in);
    prisma_next_read_at_ = d.next_at;
    if (d.due && !reader->readPending()) reader->requestRead("the owner's daily read at " + in.read_at);
}

void BurstCollectorService::prismaNightWritten(const std::string& serial, const std::string& sleep_day) {
    {
        std::lock_guard<std::mutex> lk(prisma_mtx_);
        if (!serial.empty() && !sleep_day.empty()) prisma_tree_due_.insert({serial, sleep_day});
    }
    prisma_import_due_ = true;
}

void BurstCollectorService::importPrismaNights() {
    auto reader = getPrismaReader();
    if (!db_service_) return;
    // The direct reader's store, or the same directory a Mule & Miner's
    // prisma nights are written into.
    const PrismaStore local(AppConfig::dataDir());
    const PrismaStore& store = reader ? reader->store() : local;
    try {
        const auto r = prisma_import::importAll(*db_service_, device_id_, store,
                                                removedNightSet(*db_service_, device_id_));
        if (r.imported + r.updated + r.failed > 0)
            std::cout << "prisma Bluetooth: night list: " << r.imported << " summary-only night(s) added, "
                      << r.updated << " updated, " << r.skipped << " left to another source, " << r.failed
                      << " failed" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "prisma Bluetooth: night list import failed (non-fatal): " << e.what() << std::endl;
    }
    writePrismaTrees();
}

void BurstCollectorService::writePrismaTrees() {
    auto reader = getPrismaReader();
    if (!app_config_) return;
    std::set<std::pair<std::string, std::string>> due;
    {
        std::lock_guard<std::mutex> lk(prisma_mtx_);
        due.swap(prisma_tree_due_);
    }
    if (due.empty()) return;
    const PrismaStore local(AppConfig::dataDir());
    const PrismaStore& store = reader ? reader->store() : local;
    std::string direct;   // the machine this host pairs itself
    if (reader) {
        const auto st = reader->store().load();
        if (st.paired) direct = st.paired->serial;
    }
    const std::string root = prisma_tree::treeRoot(app_config_->archive_dir);
    for (const auto& [who, day] : due) {
        // A Mule & Miner's night is written at its stop: therapy is off then.
        const std::string serial = who.empty() ? direct : who;
        const bool therapy_on = who.empty() && reader && reader->linkStatus().therapy == "therapy";
        if (serial.empty() || day.empty()) continue;
        // The card wins: a night with card sessions, or card files of this
        // machine and day in the card or archive folder.
        bool card = cardNightAnywhere(serial, day);
        if (!card && db_service_) {
            try {
                card = night_facts::hasSessions(*db_service_, device_id_, day);
            } catch (const std::exception&) {
            }
        }
        const auto r = prisma_tree::writeNight(store, serial, day, root, therapy_on, card,
                                               prisma_tree::hostOffsetMs());
        for (const auto& w : r.warnings) std::cout << "prisma files: " << day << ": " << w << std::endl;
        if (r.outcome == prisma_tree::Outcome::TherapyOn) {
            std::lock_guard<std::mutex> lk(prisma_mtx_);
            prisma_tree_due_.insert({who, day});   // the stop's own night event brings it back
            continue;
        }
        if (r.outcome != prisma_tree::Outcome::Written) {
            std::cout << "prisma files: " << day << " not written (" << prisma_tree::outcomeName(r.outcome)
                      << (r.error.empty() ? "" : ": " + r.error) << ")" << std::endl;
            continue;
        }
        std::cout << "prisma files: the Bluetooth night " << day << " written to " << r.night_dir << " ("
                  << r.files.size() << " files)" << std::endl;
        // For OSCAR only: SleepHQ refuses a Bluetooth-written night (parser
        // SDD-015, Albin 2026-12-01). Recorded as skipped, never sent.
        if (app_config_->sleephq.enabled) {
            std::string compact_day;
            for (char c : day)
                if (c != '-') compact_day.push_back(c);
            SleepHqExportService::getInstance().recordSkipped(compact_day, prisma_tree::kSleepHqSkipReason);
        }
    }
}

bool BurstCollectorService::cardNightAnywhere(const std::string& serial, const std::string& sleep_day) const {
    if (!app_config_) return false;
    return prisma_tree::cardNightExists({app_config_->local_dir, app_config_->archive_dir}, serial, sleep_day);
}

void BurstCollectorService::prismaOnNightEnded() {
    if (!prisma_night_ended_.exchange(false)) return;
    std::string by;
    {
        std::lock_guard<std::mutex> lk(ds2_src_mtx_);
        by = prisma_ended_by_;
    }
    auto reader = getPrismaReader();
    if (!reader || !reader->paired()) return;
    const auto live = liveState();
    if (live && live->maskOn()) {
        std::cout << "prisma Bluetooth: " << by << " said a night ended, but a mask is on: not reading" << std::endl;
        return;
    }
    // The reader itself waits for the prisma's own therapy to be off.
    if (!reader->readPending()) reader->requestRead("the night ended (" + by + ")");
}

// ── SDD-080: a DreamStation 2 card read through the user's OSCAR ───────────

void BurstCollectorService::oscarCardSeen(const std::string& card_root) {
    if (card_root.empty() || !db_service_) return;
    std::shared_ptr<oscar::OscarCardReader> reader;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        oscar_card_root_ = card_root;
        reader = oscarReaderLocked();
    }
    reader->noteCloses(card_root);
}

std::shared_ptr<oscar::OscarCardReader> BurstCollectorService::oscarReaderLocked() {
    if (!db_service_) return nullptr;
    {   // oscar_mu_ is held by the caller
        if (!oscar_settings_set_ && app_config_) {
            oscar_settings_.program  = app_config_->oscar.program;
            oscar_settings_.data_dir = app_config_->oscar.data_dir;
            oscar_settings_.profile  = app_config_->oscar.profile;
            oscar_settings_set_ = true;
        }
        if (!oscar_reader_) {
            oscar::OscarCardReader::Options o;
            o.settings = [this] {
                std::lock_guard<std::mutex> l(oscar_mu_);
                oscar::Settings s = oscar_settings_;
                // Left empty: where this OS's installer puts it (D7).
                if (s.program.empty()) s.program = oscar::findProgram();
                return s;
            };
            // SDD-083: with no card in the source, "Read now" and a helper's
            // hello read the uploaded card.
            o.card_root = [this] {
                std::lock_guard<std::mutex> l(oscar_mu_);
                return oscar_card_root_.empty() ? oscar_upload_root_ : oscar_card_root_;
            };
            o.db          = db_service_;
            o.device_id   = device_id_;
            o.device_name = device_name_;
            o.runner      = oscar_runner_;
            o.removed     = [db = db_service_, id = device_id_] { return removedNightSet(*db, id); };
            o.on_stored   = [this](const CPAPSession& newest, int stored) {
                std::lock_guard<std::mutex> l(oscar_mu_);
                oscar_pending_publish_ = newest;
                oscar_pending_count_ += stored;
                oscar_publish_due_ = true;
            };
            o.containerised = SetupService::isContainerised();
            o.remote        = oscar_remote_;      // SDD-081
            o.slice_dir     = oscar_slice_dir_;
            oscar_reader_ = std::make_shared<oscar::OscarCardReader>(std::move(o));
            oscar_reader_->start();
        }
    }
    return oscar_reader_;
}

bool BurstCollectorService::oscarSourcePaired() const {
    std::lock_guard<std::mutex> lk(oscar_mu_);
    // SDD-081: a helper paired to this hms-cpap.
    if (oscar_remote_ && oscar_remote_->remembered()) return true;
    // SDD-080: OSCAR on this computer, never inside a container.
    if (SetupService::isContainerised()) return false;
    oscar::Settings s = oscar_settings_;
    if (!oscar_settings_set_ && app_config_) {
        s.program  = app_config_->oscar.program;
        s.data_dir = app_config_->oscar.data_dir;
        s.profile  = app_config_->oscar.profile;
    }
    if (s.program.empty()) s.program = oscar::findProgram();
    return s.set_up();
}

bool BurstCollectorService::oscarHelperPaired() const {
    std::lock_guard<std::mutex> lk(oscar_mu_);
    return oscar_remote_ && oscar_remote_->remembered();
}

std::optional<oscar::OscarCardReader::ReadResult> BurstCollectorService::readUploadedOscarCard(
    const std::string& card_root) {
    if (!oscarSourcePaired()) return std::nullopt;
    std::shared_ptr<oscar::OscarCardReader> reader;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        oscar_upload_root_ = card_root;
        reader = oscarReaderLocked();
    }
    if (!reader) {
        oscar::OscarCardReader::ReadResult r;
        r.outcome = oscar::Outcome::Failed;
        r.message = "the database is not ready";
        return r;
    }
    // The read's end is the event; nothing here waits on a clock.
    return reader->readCard(card_root, "a card was uploaded").get();
}

void BurstCollectorService::oscarCardWritten(const std::string& card_root, const std::vector<std::string>& rels) {
    std::shared_ptr<oscar::OscarCardReader> reader;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        reader = oscar_reader_;
    }
    // No reader yet: the burst the rebuild asks for finds the card and builds it.
    if (reader) reader->noteCloses(card_root, rels);
}

bool BurstCollectorService::requestOscarRead(const std::string& why) {
    std::shared_ptr<oscar::OscarCardReader> reader;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        reader = oscar_reader_;
    }
    if (!reader) return false;
    reader->request(why);
    return true;
}

Json::Value BurstCollectorService::oscarStatus() const {
    std::shared_ptr<oscar::OscarCardReader> reader;
    std::string root;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        reader = oscar_reader_;
        root = oscar_card_root_;
    }
    if (!reader) return Json::Value(Json::nullValue);
    Json::Value v = reader->status();
    v["card_root"] = root;
    return v;
}

void BurstCollectorService::setOscarSettings(const oscar::Settings& s) {
    std::lock_guard<std::mutex> lk(oscar_mu_);
    oscar_settings_ = s;
    oscar_settings_set_ = true;
}

void BurstCollectorService::publishOscarNight() {
    std::optional<CPAPSession> latest;
    int stored = 0;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        latest = std::move(oscar_pending_publish_);
        oscar_pending_publish_.reset();
        stored = oscar_pending_count_;
        oscar_pending_count_ = 0;
    }
    if (!latest || !db_service_) return;
    last_data_at_.store(std::chrono::steady_clock::now().time_since_epoch().count());
    db_service_->updateDeviceLastSeen(device_id_);
    // No STR on a Philips card: the daily summary comes from the sessions.
    processSessionSummary();
    if (latest->session_start && data_publisher_ && mqtt_client_ && mqtt_client_->canPublish()) {
        data_publisher_->publishSession(*latest);
        if (auto metrics = db_service_->getNightlyMetrics(device_id_, *latest->session_start)) {
            data_publisher_->publishHistoricalState(*metrics);
            if (stored > 0 && llm_enabled_ && llm_client_)
                generateAndPublishSummary(*metrics, nullptr, nightOf(*latest->session_start));
        }
        data_publisher_->publishSessionCompleted();
    }
}

// ── the live night's shared topics (mqtt/LiveState.h) ──────────────────────

void BurstCollectorService::setLiveState(std::shared_ptr<LiveState> live) {
    std::lock_guard<std::mutex> lk(live_mtx_);
    live_ = live;
    as11_live_.reset();
    if (!live_) return;
    // The night's own topics (therapy, event count, AHI, last event) go out
    // on the shared broker and device, as the Mule's do.
    as11_live_ = std::make_shared<mule::LivePublisher>(live_->publisher(), live_->deviceId(),
                                                       live_->deviceName());
    as11_live_->setState(live_, LiveState::kAs11Ble);
    as11_live_->announce();
    // The AirSense 11's live figures go out on the same broker and device.
    as11_stats_pub_ = std::make_shared<As11LiveStatsPublisher>(live_->publisher(), live_->deviceId(),
                                                               live_->deviceName());
    if (as11LiveStatsEnabled()) {
        // The sensors exist in Home Assistant before a night streams. A
        // broker that is away now is tried again, once a minute at most.
        as11_stats_pub_->announceIfDue(static_cast<long long>(std::time(nullptr)));
    }
    // SDD-064 D5: the device's mask going off is a night's end, whichever
    // source saw it; it is what starts a DreamStation 2 read.
    live_->setMaskHook([this](const LiveState::MaskChange& c, bool night_ended) {
        {
            std::lock_guard<std::mutex> lk(ds2_src_mtx_);
            ds2_sources_heard_.insert(c.source);
        }
        if (night_ended) ds2NightEnded(c.source);
    });
}

std::shared_ptr<LiveState> BurstCollectorService::liveState() const {
    std::lock_guard<std::mutex> lk(live_mtx_);
    return live_;
}

std::shared_ptr<mule::LivePublisher> BurstCollectorService::as11Live() const {
    std::lock_guard<std::mutex> lk(live_mtx_);
    return as11_live_;
}

bool BurstCollectorService::as11BleEnabled() const {
    return app_config_ && app_config_->airsense11_ble.enabled;
}

bool BurstCollectorService::as11LiveStatsEnabled() const {
    return app_config_ && app_config_->airsense11_ble.live_stats;
}

std::shared_ptr<As11LiveStatsPublisher> BurstCollectorService::as11StatsPublisher() const {
    std::lock_guard<std::mutex> lk(live_mtx_);
    return as11_stats_pub_;
}

bool BurstCollectorService::announceAs11LiveStats() {
    const auto pub = as11StatsPublisher();
    // Once it has succeeded, nothing; while the broker is away, a try at
    // most once a minute (not with every one-second block).
    return pub && pub->announceIfDue(static_cast<long long>(std::time(nullptr)));
}

void BurstCollectorService::as11LiveStatsHomeAssistantOnline() {
    if (const auto pub = as11StatsPublisher()) pub->homeAssistantOnline(as11LiveStatsEnabled());
}

void BurstCollectorService::applyAs11LiveStats(bool on) {
    if (const auto pub = as11StatsPublisher()) {
        if (on) pub->announce();   // switched on: said now, not when due
        else    pub->retract();
    }
    std::cout << "Config reload: AirSense11 live figures -> "
              << (on ? "on, announced to Home Assistant" : "off, removed from Home Assistant") << std::endl;
}

void BurstCollectorService::as11LiveBlock(const as11::StreamBlock& b) {
    // Where the night stands on the machine's clock: the live AHI is events
    // over the hours so far, and without this it has none.
    if (auto p = as11Live()) p->block(b.serial, b.start_ms, b.endMs());
    // Always kept (it is a few assignments a second); the option decides
    // whether anyone is shown it.
    as11_stats_->block(b);
    if (!as11LiveStatsEnabled()) return;
    // Announced at start and when the option is switched on; a broker that was
    // away then is tried again here, once a minute at most.
    if (!announceAs11LiveStats()) return;
    if (const auto pub = as11StatsPublisher()) pub->offer(as11_stats_->snapshot(), static_cast<long long>(std::time(nullptr)));
}

std::string BurstCollectorService::cardMaskSource() const {
    if (cpap_source_ == "ezshare") return LiveState::kEzShare;
    if (cpap_source_ == "flashair") return LiveState::kFlashAir;
    if (cpap_source_ != "local") return "";
    // A folder a live source writes is that source's to report, at once.
    std::error_code ec;
    const auto dir  = std::filesystem::weakly_canonical(local_source_dir_, ec).string();
    const auto data = std::filesystem::weakly_canonical(AppConfig::dataDir(), ec);
    for (const char* live : {"sleepbridge", "as11"}) {
        const std::string root = (data / live).string();
        if (dir.compare(0, root.size(), root) == 0) return "";
    }
    return LiveState::kLocal;
}

void BurstCollectorService::observeCardSession(const SessionFileSet& session,
                                               const std::string& session_dir, long long now_s) {
    const auto live = liveState();
    if (!live || session.brp_files.empty()) return;
    // SDD-069 D1: no mask events from a card that cannot hold timestamps.
    if (data_source_ && !data_source_->givesFileStamps()) return;
    const std::string source = cardMaskSource();
    if (source.empty()) return;

    // The newest BRP is the session the mask is on now: one per mask-on.
    std::string brp = *std::max_element(session.brp_files.begin(), session.brp_files.end());
    brp = std::filesystem::path(brp).filename().string();
    const std::string stem = brp.substr(0, std::min<size_t>(15, brp.size()));
    const long long name_s = machine_clock::nameTimeOf(brp);
    if (name_s == 0) return;
    // The machine names it on its clock; read on the real one (SDD-054 D3),
    // the owner's clock setting first (SDD-074).
    const long long start_s =
        name_s - machineOffset(machine_clock_, machine_clocks::zoneFor(device_id_), now_s);
    long long end_s = 0;
    long long records = -1;   // not read
    EDFFile edf;
    if (edf.open((std::filesystem::path(session_dir) / brp).string()) && edf.record_duration > 0) {
        end_s   = start_s + static_cast<long long>(edf.actual_records * edf.record_duration);
        records = edf.actual_records;
    }

    // SDD-068 D3: a header-only BRP is no mask-on. D4: a new session is the
    // off of the one before, then its on.
    const auto changes = card_mask_.grew(stem, start_s, end_s, now_s, records);
    if (changes.empty()) return;
    live->sourceSeen("card");
    for (const auto& change : changes) {
        std::cout << "CPAP: mask " << (change.on ? "on" : "off") << " (" << source << ", session "
                  << change.session << ", " << (now_s - change.occurred_s) << " s ago"
                  << (change.on ? "" : "; a later session began") << ")" << std::endl;
        live->mask({source, "card", change.on,
                    LiveState::Clock::time_point(std::chrono::seconds(change.occurred_s)),
                    change.session},
                   LiveState::Clock::time_point(std::chrono::seconds(now_s)));
    }
}

void BurstCollectorService::observeCardListing(
    const std::map<std::string, std::vector<EzShareFileEntry>>& listings,
    const std::string& archive, bool in_place, long long now_s) {
    const auto live = liveState();
    if (!live) return;
    // SDD-069 D1: no mask events from a card that cannot hold timestamps.
    if (data_source_ && !data_source_->givesFileStamps()) return;
    const std::string source = cardMaskSource();
    if (source.empty()) return;

    for (const auto& [folder, files] : listings) {
        for (const auto& f : files) {
            // YYYYMMDD_HHMMSS_BRP.edf, and only it: the .crc beside it shares the
            // stem, and its size would read as the BRP changing.
            if (f.is_dir || f.name.size() != 23 || f.name[15] != '_') continue;
            std::string type = f.name.substr(16);
            std::transform(type.begin(), type.end(), type.begin(), ::toupper);
            if (type != "BRP.EDF") continue;
            const std::string stem = f.name.substr(0, 15);
            if (!card_mask_.session().empty() && stem < card_mask_.session()) continue;

            // At EOF: what is stored holds what the listing shows, within its
            // grain (KB on an ez Share, the byte where the listing is exact).
            bool at_eof = in_place;
            if (!in_place) {
                std::error_code ec;
                const auto bytes = std::filesystem::file_size(
                    std::filesystem::path(archive) / "DATALOG" / folder / f.name, ec);
                at_eof = !ec && bytes > 0 &&
                         bytes + 1023 >= static_cast<uintmax_t>(f.size_kb) * 1024 &&
                         (f.size_bytes == 0 || bytes >= f.size_bytes);
            }
            const std::string sig = std::to_string(f.size_kb) + "|" + std::to_string(f.size_bytes) +
                                    "|" + std::to_string(machine_clock::stampOf(f));
            auto change = card_mask_.listed(stem, at_eof, sig);
            bool by_str = false;
            // SDD-093 D2: at the first listing that shows the BRP at EOF and
            // unchanged, the machine's STR is read once (once each time the
            // BRP stops growing, never each burst).
            if (!change && card_mask_.on() && stem == card_mask_.session() &&
                card_mask_.unchangedListings() == 1) {
                const std::string key = stem + "|" + std::to_string(card_mask_.endS());
                if (key != str_read_key_) {
                    str_read_key_ = key;
                    change = strMaskOff(stem, in_place, now_s);
                    by_str = change.has_value();
                }
            }
            if (!change) continue;
            if (by_str)
                std::cout << "CPAP: mask off (" << source << ", session " << change->session
                          << ": its STR's MaskOff is the BRP's end, " << (now_s - change->occurred_s)
                          << " s ago)" << std::endl;
            else
                std::cout << "CPAP: mask off (" << source << ", session " << change->session
                          << ": its BRP is at EOF and unchanged across " << CardMask::kUnchangedLists
                          << " listings, " << (now_s - change->occurred_s) << " s ago)" << std::endl;
            live->mask({source, "card", false,
                        LiveState::Clock::time_point(std::chrono::seconds(change->occurred_s)),
                        change->session},
                       LiveState::Clock::time_point(std::chrono::seconds(now_s)));
        }
    }
}

std::optional<CardMask::Change> BurstCollectorService::strMaskOff(const std::string& stem,
                                                                 bool in_place, long long now_s) {
    // The machine's STR: in place on a card read where it is, else pulled
    // from the card's root into the working folder.
    std::string path;
    if (in_place) {
        const std::string root = data_source_ ? data_source_->rootPath() : local_source_dir_;
        for (const char* name : {"STR.edf", "STR.EDF"}) {
            std::error_code ec;
            const auto p = std::filesystem::path(root) / name;
            if (std::filesystem::exists(p, ec)) { path = p.string(); break; }
        }
    } else if (data_source_) {
        std::error_code ec;
        std::filesystem::create_directories(workingDir(), ec);
        const std::string dest = workingDir() + "/STR.edf";
        if (data_source_->downloadRootFile("STR.edf", dest) ||
            data_source_->downloadRootFile("STR.EDF", dest))
            path = dest;
    }
    if (path.empty()) return std::nullopt;

    const auto read = str_mask::readStrLastPair(path);
    // D5: an AirSense 10's STR only; any other keeps the two listings.
    if (!str_mask::ruleApplies(read) || !read.last) return std::nullopt;
    // The BRP's start and end as labels, the STR's own clock (SDD-074 D4).
    const long long start_label = machine_clock::nameTimeOf(stem + "_BRP.edf");
    if (start_label == 0) return std::nullopt;
    const long long end_label = start_label + (card_mask_.endS() - card_mask_.startS());
    const auto off = str_mask::strSaysOff(*read.last, start_label, end_label,
                                          /*str_after_brp=*/true, /*grid_from_s=*/std::nullopt);
    if (!off) return std::nullopt;   // a checkpoint: the second listing still decides
    // D4: the machine's MaskOff, read on the real clock.
    const long long offset = machineOffset(machine_clock_, machine_clocks::zoneFor(device_id_), now_s);
    auto change = card_mask_.strOff(stem, *off - offset);
    // D3: the STR read now is the night's, stored as the hour read stores it
    // (that read stays, for a later session the same day).
    if (change && db_service_) str_summary_ok_ = processSTRFile(in_place ? std::string() : path);
    return change;
}

void BurstCollectorService::cardMaskTick(long long now_s) {
    // SDD-068: the card's off comes from its listings (observeCardListing),
    // never from a timer. What is left is the live state's own settling.
    const auto live = liveState();
    if (!live) return;
    live->tick(LiveState::Clock::time_point(std::chrono::seconds(now_s)));
    // The live-figure sensors announced late: the broker was away at start.
    if (as11LiveStatsEnabled()) announceAs11LiveStats();
}

void BurstCollectorService::applyAirSense11Capture(bool on) {
    std::shared_ptr<IAirSense11Pairing> client;
    {
        std::lock_guard<std::mutex> lk(airsense11_mtx_);
        client = airsense11_pairing_;
    }
    if (!client) return;
    client->setCapture(on);
    std::cout << "Config reload: AirSense11 recording each night for support -> "
              << (on ? "on, from the next stream" : "off, from the next stream") << std::endl;
}

void BurstCollectorService::initAirSense11() {
    {
        std::lock_guard<std::mutex> lk(airsense11_mtx_);
        airsense11_pairing_.reset();
    }
    if (!app_config_) return;
    const int hours = app_config_->airsense11.pull_hours > 0 ? app_config_->airsense11.pull_hours : 6;

    // SDD-057: hms-cpap reads the machine over Bluetooth itself. It wins over
    // the bridge: the machine holds one pairing at a time.
    if (app_config_->airsense11_ble.enabled) {
#ifdef WITH_BLE
        auto client = std::make_shared<AirSense11BleClient>(AppConfig::dataDir(),
                                                            app_config_->airsense11_ble.address);
        client->setCapture(app_config_->airsense11_ble.capture);   // SDD-071
        // #108: only the paired machine. The one the pairing turns out to
        // belong to is saved in the config by the worker.
        client->setPairedSerial(app_config_->airsense11_ble.paired_serial);
        client->setMachineSavedHook([this](const std::string& address, const std::string& serial) {
            {
                std::lock_guard<std::mutex> lk(as11_machine_mtx_);
                as11_machine_address_ = address;
                as11_machine_serial_ = serial;
            }
            as11_machine_due_ = true;
        });
        getAs11NightSink();   // makes the shared writer
        {
            std::lock_guard<std::mutex> lk(airsense11_mtx_);
            airsense11_pairing_ = client;
        }
        // The night, live: the stream into the shared writer; its end asks
        // for the Summary (the STR day) on the worker. Therapy and the
        // machine's events go to the house's MQTT as they arrive.
        client->setLiveHooks({
            [this](const std::string& serial, bool on) {
                if (auto p = as11Live()) {
                    if (on) p->announce();   // again: a broker that was away at start
                    p->therapy(serial, serial, on);
                }
                as11_stats_->therapy(on);
                if (!on) {
                    // Only when the sensors were ever announced.
                    const auto pub = as11StatsPublisher();
                    if (pub && pub->announced()) pub->ended();
                }
                // Issue #50: no burst reads this night while it streams (it
                // is imported when the stream ends), so the session's own
                // topics are said here: ON while the machine streams, OFF
                // when it stops. Through LiveState, whose client lives as
                // long as the process; the burst's publisher can be replaced
                // by a config reload on another thread.
                if (auto l = liveState()) l->session(on);
            },
            [this](const std::string& serial, const as11::RespEvent& e) {
                if (auto p = as11Live()) p->event(serial, serial, e);
            },
            [this](const as11::StreamBlock& b) { as11LiveBlock(b); },
        });
        client->startNightLoop(as11_night_writer_, [this] { as11_summary_due_ = true; });
        airsense11_pull_ = std::make_unique<AirSense11Pull>(client, db_service_, device_id_,
                                                            std::chrono::hours(hours));
        // The day's settings, from the STR the pull has just written.
        airsense11_pull_->setStrPathProvider([] { return newestBluetoothStr(AppConfig::dataDir()); });
        std::cout << "AirSense11: Enabled (direct Bluetooth"
                  << (app_config_->airsense11_ble.address.empty()
                          ? std::string()
                          : ", address " + app_config_->airsense11_ble.address)
                  << ", every " << hours << " h"
                  << (client->paired() ? "" : ", not paired yet: pair it from the Devices page") << ")"
                  << std::endl;
        return;
#else
        std::cout << "AirSense11: airsense11_ble is on, but this build has BLE disabled "
                     "(BUILD_WITH_BLE=OFF)"
                  << (app_config_->airsense11.enabled ? " - using the bridge" : " - the summary is not pulled")
                  << std::endl;
#endif
    }

    if (!app_config_->airsense11.enabled) return;
    // The same bridge as the ring unless the config names another.
    std::string url = app_config_->airsense11.mule_url;
    if (url.empty()) url = app_config_->o2ring.mule_url;
    if (url.empty()) url = ConfigManager::get("O2RING_MULE_URL", "");
    if (url.empty()) {
        std::cout << "AirSense11: enabled but no bridge URL (airsense11.mule_url or "
                     "o2ring.mule_url) - the summary is not pulled" << std::endl;
        return;
    }
    airsense11_pull_ = std::make_unique<AirSense11Pull>(
        std::make_shared<AirSense11Client>(url), db_service_, device_id_,
        std::chrono::hours(hours));
    std::cout << "AirSense11: Enabled (bridge=" << url << ", every " << hours << " h)" << std::endl;
}

BurstCollectorService::~BurstCollectorService() {
    // The live state may outlive this service: its hook must not call into it.
    if (auto live = liveState()) live->setMaskHook(nullptr);
    stop();
    // SDD-080: its callback calls into this service.
    std::shared_ptr<oscar::OscarCardReader> reader;
    {
        std::lock_guard<std::mutex> lk(oscar_mu_);
        reader = std::move(oscar_reader_);
    }
    if (reader) reader->stop();
}

void BurstCollectorService::start() {
    if (running_) {
        std::cout << "⚠️  BurstCollectorService already running" << std::endl;
        return;
    }

    // SDD-026's re-derive of every night's daily summary used to run here, at
    // every start. It was an upgrade step for installs older than 5.2.4 and
    // has been redundant since: every save re-derives its own night. It ran
    // on the caller's thread before the web server was up, and on a small
    // computer with a large database the service answered nothing for
    // minutes. It is an action in Settings now (requestDailySummaryRederive).
    running_ = true;
    worker_thread_ = std::thread(&BurstCollectorService::runLoop, this);
    std::cout << "✅ BurstCollectorService started" << std::endl;
}

void BurstCollectorService::stop() {
    if (!running_) {
        return;
    }

    std::cout << "🛑 Stopping BurstCollectorService..." << std::endl;
    running_ = false;

    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    joinDs2Thread();
    if (auto p = getPrismaReader()) p->stop();   // SDD-085: its link goes with the service

    std::cout << "✅ BurstCollectorService stopped" << std::endl;
}

bool BurstCollectorService::isRunning() const {
    return running_;
}

void BurstCollectorService::injectDependenciesForTest(
    std::shared_ptr<IDatabase> db,
    std::unique_ptr<IDataSource> source,
    std::unique_ptr<DataPublisherService> publisher,
    std::unique_ptr<SessionDiscoveryService> discovery,
    std::unique_ptr<PrismaIngestion> prisma) {
    // Test-only: wire collaborators without initialize(). Optional members
    // (mqtt_client_, oximetry_service_, llm_client_) stay null and are guarded
    // in executeBurstCycle(). Pass `prisma` to exercise the Lowenstein branch.
    db_service_ = std::move(db);
    data_source_ = std::move(source);
    data_publisher_ = std::move(publisher);
    if (discovery) discovery_service_ = std::move(discovery);
    if (prisma) prisma_ingestion_ = std::move(prisma);
}

bool BurstCollectorService::forceCompleteSession(const std::string& sleep_day) {
    auto session_start = db_service_->getSessionStartForSleepDay(device_id_, sleep_day, true);
    if (!session_start) {
        // No open session — try any session for that day to still publish metrics
        session_start = db_service_->getSessionStartForSleepDay(device_id_, sleep_day, false);
        if (!session_start) {
            std::cerr << "forceCompleteSession: no session found for " << sleep_day << std::endl;
            return false;
        }
    }
    closeOnStoredSpan(session_start.value());   // the data's end, not the click
    db_service_->setForceCompleted(device_id_, session_start.value());
    if (data_publisher_) {
        data_publisher_->publishSessionCompleted();
        processSessionSummary();
        auto metrics = db_service_->getNightlyMetrics(device_id_, session_start.value());
        if (metrics) {
            data_publisher_->publishHistoricalState(metrics.value());
            if (llm_enabled_ && llm_client_) {
                generateAndPublishSummary(metrics.value(),
                                          strRecordForNight(session_start.value()),
                                          nightOf(session_start.value()));
            }
        }
    }
    closeNightByHand(session_start.value());
    return true;
}

std::vector<std::string> BurstCollectorService::nightFoldersOf(
    std::chrono::system_clock::time_point session_start) {
    // #136: the night is stored under its card folder (#126), which the
    // sessions page reads its state from: the ledger row whose str_day is the
    // night's sleep day. A night that starts after midnight is in the folder
    // of the day before its start, not the folder of the start's date.
    const std::string day = strDayForSessionStart(session_start);
    std::set<std::string> folders;
    for (const auto& f : db_service_->listSyncFolders())
        if (f.str_day == day) folders.insert(f.date_folder);
    // A ledger row has its str_day only once its folder has settled, and a
    // Remove night / Reparse deletes the row; the restart after one brings it
    // back without it. The night's hour row says where the collector stored
    // the night: the folder whose newest session start is in this night.
    night_quiet::ensureTable(*db_service_);
    const DbType dt = db_service_->dbType();
    for (const auto& n : night_quiet::rowsOf(db_service_->executeQuery(
             "SELECT date_folder, last_growth, newest_start, announced, str_sig "
             "FROM cpap_night_quiet WHERE device_id = " + sql::param(1, dt),
             {device_id_}))) {
        if (n.newest_start > 0 &&
            strDayForSessionStart(wall::point(n.newest_start)) == day)
            folders.insert(n.date_folder);
    }
    if (!folders.empty()) return {folders.begin(), folders.end()};

    // No ledger row: the folder of the start's own date, as before.
    const std::tm tm = wall::fieldsOf(wall::seconds(session_start));   // SDD-074 D4
    char folder[9];
    std::strftime(folder, sizeof(folder), "%Y%m%d", &tm);
    return {folder};
}

void BurstCollectorService::closeNightByHand(std::chrono::system_clock::time_point session_start) {
    // SDD-046: a forced night is announced, so its hour does not announce it
    // a second time, and the sessions page shows it complete.
    const auto now = std::chrono::system_clock::now();
    const STRDailyRecord* rec = strRecordForNight(session_start);
    for (const auto& folder : nightFoldersOf(session_start)) {
        noteNightSeen(*db_service_, device_id_, folder, session_start, now,
                      /*already_closed=*/true);
        markNightAnnounced(*db_service_, device_id_, folder, now, rec ? strSignature(*rec) : "");
    }
    // SDD-013 D-701-3: closed by hand is closed: it landed.
    night_landed::announce(strDayForSessionStart(session_start),
                           rec ? std::optional<STRDailyRecord>(*rec) : std::nullopt);
}

bool BurstCollectorService::forceCompleteLastSession() {
    auto last_start = db_service_->getLastSessionStart(device_id_);
    if (!last_start) return false;
    closeOnStoredSpan(last_start.value());   // the data's end, not the click
    db_service_->setForceCompleted(device_id_, last_start.value());
    if (data_publisher_) {
        data_publisher_->publishSessionCompleted();
        processSessionSummary();
        auto metrics = db_service_->getNightlyMetrics(device_id_, last_start.value());
        if (metrics) {
            data_publisher_->publishHistoricalState(metrics.value());
            if (llm_enabled_ && llm_client_) {
                const STRDailyRecord* str_rec = strRecordForNight(last_start.value());
                generateAndPublishSummary(metrics.value(), str_rec, nightOf(last_start.value()));
            }
        }
    }
    // #136: the MQTT command closes the night too, as the HTTP one does.
    closeNightByHand(last_start.value());
    return true;
}

bool BurstCollectorService::generateSummaryForDate(const std::string& sleep_day) {
    if (!llm_enabled_ || !llm_client_) {
        // No LLM configured: the model on this computer writes it, when it is
        // on and in place. The button used to fail here on an install that
        // summarizes its nights by itself.
        if (summary_fallback_) {
            const std::string why_not = summary_fallback_(sleep_day);
            if (why_not.empty()) {
                std::cout << "generateSummaryForDate: no LLM, the model on this computer was asked for "
                          << sleep_day << std::endl;
                return true;
            }
            std::cerr << "generateSummaryForDate: no LLM, and " << why_not << std::endl;
            return false;
        }
        std::cerr << "generateSummaryForDate: LLM not enabled" << std::endl;
        return false;
    }
    auto session_start = db_service_->getSessionStartForSleepDay(device_id_, sleep_day, false);
    if (!session_start) {
        // Issue #74: no session, but maybe a daily record (myAir, or the STR).
        // D-082-6: Regenerate always writes a new text.
        const auto r = summarizeDailyOnlyNight(sleep_day, /*force=*/true);
        if (r.written || r.skipped) return true;
        std::cerr << "generateSummaryForDate: no session found for " << sleep_day << " (" << r.why
                  << ")" << std::endl;
        return false;
    }
    auto metrics = db_service_->getNightlyMetrics(device_id_, session_start.value());
    if (!metrics) {
        std::cerr << "generateSummaryForDate: no metrics for " << sleep_day << std::endl;
        return false;
    }
    // The requested night's STR row, or none: the newest row (back()) put the
    // latest night's official numbers into an older night's summary.
    const STRDailyRecord* str_rec = strRecordForNight(session_start.value());
    generateAndPublishSummary(metrics.value(), str_rec, sleep_day);
    return true;
}

daily_only::Result BurstCollectorService::summarizeDailyOnlyNight(const std::string& sleep_day, bool force) {
    daily_only::Result r;
    if (!llm_enabled_ || !llm_client_ || !db_service_) {
        r.why = "LLM not enabled";
        return r;
    }
    r = daily_only::summarize(*db_service_, device_id_, sleep_day, summaryPromptTemplate(app_config_),
                              [this](const std::string& p) { return llm_client_->generate(p); }, force);
    if (r.written && data_publisher_) data_publisher_->publishSessionSummary(r.text);
    return r;
}

bool BurstCollectorService::downloadSessionFiles(
    const SessionFileSet& session,
    const std::string& local_base_dir,
    const std::function<void()>& on_checkpoint_stored) {

    std::cout << "📥 CPAP: Downloading session " << session.session_prefix
              << " (" << session.total_size_kb << " KB)" << std::endl;
    std::cout << "    Files: CSL=" << session.csl_files.size()
              << ", EVE=" << session.eve_files.size()
              << ", BRP=" << session.brp_files.size()
              << ", PLD=" << session.pld_files.size()
              << ", SAD=" << session.sad_files.size() << std::endl;

    // Keep original structure: all sessions from same date in same folder (like ez Share)
    std::string local_dir = local_base_dir + "/" + session.date_folder;
    std::filesystem::create_directories(local_dir);

    checkpoints_missed_.clear();
    int downloaded = 0;
    int range_downloads = 0;
    int full_downloads = 0;
    int held_checkpoints = 0;   // SDD-054: current on disk, not requested
    int fetched_checkpoints = 0;   // each one handed to the caller as it landed

    // Helper lambda for smart download (Range if supported, full otherwise).
    //
    // *** WHAT LANDED IS KEPT. *** A weak link can cut a transfer part way, and
    // this used to delete the partial file and start the next burst from byte
    // 0, so a big BRP on such a link might never finish. A ranged transfer that
    // fails now keeps its bytes and the next burst resumes from them. Only a
    // server that does not honour Range (the client turns supportsRange off)
    // falls back to a full download, which replaces the copy once it lands.
    //
    // SDD-056 D2 (b): the exact size the card lists for a file, or 0 when its
    // listing gives KB only.
    auto listedBytes = [&](const std::string& filename) -> uint64_t {
        const auto it = session.file_sizes_bytes.find(filename);
        return it == session.file_sizes_bytes.end() ? 0 : it->second;
    };
    auto smartDownload = [&](const std::string& filename, const std::string& local_path) -> bool {
        bool file_exists = std::filesystem::exists(local_path);
        size_t existing_size = file_exists ? std::filesystem::file_size(local_path) : 0;

        // A file we hold none of is asked as a range from byte 0 too, so its
        // first transfer is also resumable, but only when the card lists it
        // at 1 KB or more (or at any exact size): a range at or past a file's
        // end can wedge the card, and a 0 KB listing may be an empty file.
        const auto listed = session.file_sizes_kb.find(filename);
        const uint64_t exact = listedBytes(filename);
        const bool listed_nonempty =
            exact > 0 || (listed != session.file_sizes_kb.end() && listed->second > 0);

        const bool rewritten = data_source_->needsFullRefresh(
            "DATALOG/" + session.date_folder + "/" + filename, local_path);
        if (existing_size > 0 && rewritten && exact > 0 && existing_size >= exact) {
            return fetchWholeFile(session.date_folder, filename, local_path,
                                  listed != session.file_sizes_kb.end() ? listed->second : -1, exact);
        }

        if (existing_size > 0 &&
            partialCopyIsDamaged(local_path, existing_size,
                                 listed != session.file_sizes_kb.end() ? listed->second : -1,
                                 exact)) {
            std::cerr << "⚠️  " << filename << " on disk (" << existing_size
                      << " bytes) is not the card's file; fetching it again" << std::endl;
            std::filesystem::remove(local_path);
            file_exists = false;
            existing_size = 0;
        }

        // Issue #164: with a KB-only listing, a copy inside the listed KB may
        // already be the card's whole file, and a range at or past a file's
        // end can wedge the card. It is asked from one byte back, a byte the
        // card always has, and the card answers with that byte plus whatever
        // was written after it.
        size_t backed_off = 0;
        if (data_source_->supportsRange() && existing_size > 0 && exact == 0 &&
            listed != session.file_sizes_kb.end() &&
            static_cast<uintmax_t>(listed->second) * 1024 < existing_size + 1024) {
            std::error_code rec;
            std::filesystem::resize_file(local_path, existing_size - 1, rec);
            if (!rec) {
                existing_size -= 1;
                backed_off = 1;
            }
        }

        if (data_source_->supportsRange() &&
            ((file_exists && existing_size > 0) || listed_nonempty)) {
            size_t bytes_downloaded = 0;
            bool success = data_source_->downloadFileRange(
                session.date_folder, filename, local_path, existing_size, bytes_downloaded
            );

            if (success) {
                if (bytes_downloaded > backed_off) {
                    range_downloads++;
                    std::cout << "  📥 Range: " << filename << " +" << (bytes_downloaded - backed_off)
                              << " bytes (from byte " << (existing_size + backed_off) << ")" << std::endl;
                } else {
                    std::cout << "  ✓ " << filename << " unchanged" << std::endl;
                }
                return true;
            }

            if (data_source_->supportsRange()) {
                std::error_code ec;
                const auto now_size = std::filesystem::file_size(local_path, ec);
                std::cerr << "⚠️  " << filename << " stopped at byte " << (ec ? 0 : now_size)
                          << "; keeping it, the next burst resumes from there" << std::endl;
                return false;
            }

            std::cerr << "⚠️  Range not honoured for " << filename << ", trying full download..." << std::endl;
        }

        // Full download (new file, Range not supported, or Range fallback)
        if (fetchWholeFile(session.date_folder, filename, local_path,
                           listed != session.file_sizes_kb.end() ? listed->second : -1, exact)) {
            full_downloads++;
            return true;
        }

        return false;
    };

    // Download the CSL and EVE files the session covers, but only the ones the
    // card has written since we last stored them. A pair belongs to the card
    // session, not to a mask-on, so every stretch of the day lists the day's
    // pairs (SDD-047); a pair another stretch already fetched is unchanged
    // here and skipped.
    //
    // These used to be re-downloaded unconditionally every burst, on a comment
    // asserting they "don't grow". They do grow, all night, and the reason
    // nobody noticed is that the only test available -- size -- rounds them to
    // the same 0 KB whatever they do.
    int skipped_unchanged = 0;
    auto downloadSmall = [&](const char* label, const std::vector<std::string>& names) {
        for (const auto& name : names) {
            std::string local_path = local_dir + "/" + name;
            const std::time_t card_stamp = cardStampFor(session, name);

            // SDD-054 D9: done on record, so already in the archive.
            if (fileDoneOnRecord(session.date_folder, name) ||
                (holdCurrentCopy(card_stamp, local_path) && !data_source_->needsFullRefresh(
                    "DATALOG/" + session.date_folder + "/" + name, local_path))) {
                skipped_unchanged++;
                continue;
            }

            const auto listed_small = session.file_sizes_kb.find(name);
            if (fetchWholeFile(session.date_folder, name, local_path,
                               listed_small != session.file_sizes_kb.end() ? listed_small->second : -1,
                               listedBytes(name))) {
                stampLocalCopy(card_stamp, local_path);
                fetched_this_burst_.insert(session.date_folder + "/" + fileStem(name));
                warnIfEmpty(local_path, name);
                downloaded++;
                full_downloads++;
            } else {
                std::cerr << "⚠️  CPAP: Failed to download " << label << ": "
                          << name << std::endl;
            }
        }
    };
    downloadSmall("CSL", session.csl_files);
    downloadSmall("EVE", session.eve_files);

    // Download ALL checkpoint files (use Range for growing files). Every file
    // that lands is handed to the caller straight away, so the session is
    // parsed and stored as it grows on disk instead of after its last file.
    auto downloadCheckpoints = [&](const char* label, const std::vector<std::string>& names) {
        for (const auto& filename : names) {
            std::string local_path = local_dir + "/" + filename;
            // SDD-054 D4: only a file that grew. Its card stamp moves whenever
            // the machine writes it; one that still carries the stamp recorded
            // on our copy and is not a full KB larger (the listing is
            // KB-rounded) has nothing new, and used to cost a ranged request
            // on every burst.
            const std::time_t card_stamp = cardStampFor(session, filename);
            // SDD-054 D9: done on record, so already in the archive.
            if (fileDoneOnRecord(session.date_folder, filename)) {
                skipped_unchanged++;
                held_checkpoints++;
                continue;
            }
            // One way to survive an ez Share, D7: a file that failed three times
            // in a row waits an hour.
            const std::string file_key = session.date_folder + "/" + filename;
            if (const auto parked = file_parked_until_.find(file_key);
                parked != file_parked_until_.end() && parked->second > nowSeconds()) {
                checkpoints_missed_.insert(filename);
                continue;
            }
            // D6: never ask at or past the end. A copy we hold is asked for
            // more only when the listing is a full KB larger, whatever its
            // stamp (an unstamped copy used to be ranged from its size blind).
            // A copy that cannot be the card's file goes to smartDownload,
            // which discards it and fetches from 0.
            //
            // SDD-056 D2 (b): with an exact listing the copy is current only at
            // the listed byte. Within a KB is not enough there: the night's
            // last write can be a few hundred bytes, and a transfer cut inside
            // it was never resumed. A FlashAir answers a range at the file's
            // end with no reply at all, so a copy that is exactly the listing
            // is still never asked for more.
            {
                std::error_code ec;
                const auto have = std::filesystem::file_size(local_path, ec);
                const auto listed = session.file_sizes_kb.find(filename);
                const uint64_t exact = listedBytes(filename);
                // Issue #164: held to KB, a file written inside the same KB
                // still looks current. Its card stamp shows the write, so a
                // KB-only copy is current only while it carries the stamp
                // listed.
                const bool current =
                    exact > 0 ? have == exact
                              : listed != session.file_sizes_kb.end() &&
                                    static_cast<uintmax_t>(listed->second) * 1024 < have + 1024 &&
                                    (card_stamp == 0 || holdCurrentCopy(card_stamp, local_path));
                if (!ec && have > 0 && listed != session.file_sizes_kb.end() &&
                    !partialCopyIsDamaged(local_path, have, listed->second, exact) && current &&
                    !data_source_->needsFullRefresh("DATALOG/" + session.date_folder + "/" + filename,
                                                   local_path)) {
                    skipped_unchanged++;
                    held_checkpoints++;
                    continue;
                }
            }
            if (smartDownload(filename, local_path)) {
                stampLocalCopy(card_stamp, local_path);
                fetched_this_burst_.insert(session.date_folder + "/" + fileStem(filename));
                file_failures_.erase(file_key);
                file_parked_until_.erase(file_key);
                downloaded++;
                fetched_checkpoints++;
                if (on_checkpoint_stored) on_checkpoint_stored();
            } else {
                std::cerr << "⚠️  CPAP: Failed to download " << label << ": " << filename << std::endl;
                checkpoints_missed_.insert(filename);
                if (++file_failures_[file_key] >= kFailuresBeforePark) {
                    file_parked_until_[file_key] =
                        nowSeconds() + std::chrono::duration_cast<std::chrono::seconds>(kParkFor).count();
                    std::cerr << "CPAP: " << file_key << " failed " << file_failures_[file_key]
                              << " times in a row; not asked again for an hour" << std::endl;
                }
                // D7 / SDD-054 D6: a failed file lists its folder again.
                folder_watch_[session.date_folder].relist = true;
            }
        }
    };
    downloadCheckpoints("BRP", session.brp_files);
    downloadCheckpoints("PLD", session.pld_files);
    downloadCheckpoints("SAD", session.sad_files);
    // SDD-033: the 11 series' TCV grows all night like the rest. It used to be
    // swept up as a card leftover, which re-downloaded every one of them whole
    // on every burst; nothing here parses it, but OSCAR and SleepHQ get the
    // card's files, so it is fetched and resumed like a checkpoint.
    downloadCheckpoints("TCV", session.tcv_files);

    // SDD-054: checkpoints we already hold in full are the session on disk
    // just the same. Parsed from there when nothing new landed, so a night
    // whose files are all current (a database rebuilt over a staged card) is
    // still stored.
    // Issue #158: when no CHECKPOINT landed, not when no file did. A CSL or
    // EVE fetched beside checkpoints we already hold counts as a download,
    // and then the night was never parsed at all: a split folder that an
    // earlier run downloaded but could not store stayed unstored.
    if (fetched_checkpoints == 0 && held_checkpoints > 0 && on_checkpoint_stored)
        on_checkpoint_stored();

    // Accept ANY downloaded files (even partial/in-progress sessions)
    bool success = downloaded > 0 || held_checkpoints > 0;

    if (success) {
        std::cout << "✅ CPAP: Session " << session.session_prefix
                  << " downloaded (" << downloaded << " file(s)"
                  << " - " << range_downloads << " Range, " << full_downloads << " Full";
        if (skipped_unchanged > 0) {
            std::cout << ", " << skipped_unchanged << " unchanged";
        }
        std::cout << ")" << std::endl;
    } else {
        std::cerr << "❌ CPAP: Session " << session.session_prefix
                  << " - no files downloaded" << std::endl;
    }

    return success;
}

/*static*/ bool BurstCollectorService::sessionFilesArchived(
    const SessionFileSet& session,
    const std::string& archive_base_dir) {

    // SDD-011. "The files stopped changing" is NOT the same question as "there
    // is nothing left to do", and the gap between those two lost Michael his
    // night of 2026-08-03 (ticket 67): the session was complete in SQLite, the
    // dashboard rendered it, and the folder was never written to disk. Every
    // consumer that reads FILES rather than the database (OSCAR, the zip
    // export, SleepHQ) silently got nothing, while the product reported success.
    //
    // The archive block only runs on a burst that downloads something, so once
    // a session goes stable an unarchived night can never be archived again.
    // This is the question that has to be asked before skipping it.
    //
    // Derived from disk rather than tracked as a debt flag on purpose: the disk
    // IS the fact being asserted, a flag can disagree with reality and a stat
    // cannot, and there is nothing to migrate for existing installs. Same
    // reasoning as all_files_stored in updateFolderLedgers.
    if (archive_base_dir.empty()) return true;  // no archive configured, nothing to assert

    const auto dir = std::filesystem::path(archive_base_dir) / "DATALOG" / session.date_folder;

    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return false;

    for (const auto& [filename, size_kb] : session.file_sizes_kb) {
        // Presence and non-emptiness, not a size match: the listing is
        // KB-rounded, so comparing it against the byte size on disk reports a
        // mismatch for every file that is actually fine.
        const auto p = dir / filename;
        if (!std::filesystem::exists(p, ec)) return false;
        const auto bytes = std::filesystem::file_size(p, ec);
        if (ec || bytes == 0) return false;
        // But a copy that cannot be the card's file is not archived either.
        // Before 5.4.9 a failed download left a bridge's error text in the
        // copy, and a settled night with such a copy was never looked at
        // again. Not archived, it is fetched and parsed again.
        if (partialCopyIsDamaged(p.string(), bytes, size_kb)) return false;
    }
    return true;
}

bool BurstCollectorService::archiveSessionFiles(
    const std::string& date_folder,
    const std::string& temp_base_dir,
    const std::string& archive_base_dir) {

    std::string temp_dir = temp_base_dir + "/" + date_folder;
    std::string archive_dir = archive_base_dir + "/DATALOG/" + date_folder;

    // Check if temp directory exists
    if (!std::filesystem::exists(temp_dir)) {
        std::cout << "📦 Archive: No temp files for " << date_folder << ", skipping" << std::endl;
        return true;  // Not an error, just nothing to archive
    }

    // Create archive directory
    std::filesystem::create_directories(archive_dir);

    int copied_count = 0;
    int skipped_count = 0;
    size_t total_bytes = 0;

    try {
        // Iterate through all files in temp directory
        for (const auto& entry : std::filesystem::directory_iterator(temp_dir)) {
            if (!entry.is_regular_file()) continue;

            std::string filename = entry.path().filename().string();
            std::string dest_path = archive_dir + "/" + filename;

            // SDD-054 D5: a .crc (or any non-EDF) is rewritten in place at the
            // same size, so size alone kept the first copy forever. Those are
            // compared by the card stamp too, which the temp copy carries and
            // the archive copy now keeps. EDF content is compared too: a
            // same-length finalisation must reach the archive.
            const bool edf = isCpapEdf(filename);
            std::time_t temp_mtime = 0, archive_mtime = 0;
            long long temp_bytes = 0, archive_bytes = 0;
            const bool temp_ok = fileStat(entry.path().string().c_str(), temp_mtime, temp_bytes);

            // Check if file already exists in archive
            if (std::filesystem::exists(dest_path)) {
                // Compare sizes - only skip if identical
                auto temp_size = std::filesystem::file_size(entry.path());
                auto archive_size = std::filesystem::file_size(dest_path);
                const bool same_stamp =
                    edf || (temp_ok && fileStat(dest_path.c_str(), archive_mtime, archive_bytes) &&
                            archive_mtime == temp_mtime);

                bool same_record_count = true;
                if (temp_size == archive_size && edf && temp_size >= 244) {
                    // Finalisation rewrites this fixed EDF header field without
                    // changing the length. Avoid reading the signal payload.
                    std::ifstream from(entry.path(), std::ios::binary);
                    std::string source_count(8, ' ');
                    from.seekg(236); from.read(source_count.data(), source_count.size());
                    same_record_count = from && signalEdfRecordCountMatches(dest_path, source_count);
                }
                if (temp_size == archive_size && same_stamp && same_record_count) {
                    // Issue #164: the same EDF; the archive copy takes the card
                    // stamp the working copy carries, which a KB-only listing
                    // holds it to.
                    if (edf && temp_ok && temp_mtime > 0 &&
                        (!fileStat(dest_path.c_str(), archive_mtime, archive_bytes) ||
                         archive_mtime != temp_mtime))
                        setFileMtime(dest_path.c_str(), temp_mtime);
                    skipped_count++;
                    continue;
                }
                // A night's EDF only grows. A working copy shorter than the
                // archive's is a transfer still under way (a range resumes it
                // next burst), never a reason to cut the archive back.
                if (edf && temp_size < archive_size) {
                    std::cerr << "📦 Archive: " << filename << " working copy (" << temp_size
                              << " bytes) is shorter than the archive's (" << archive_size
                              << "); the archive keeps its copy" << std::endl;
                    skipped_count++;
                    continue;
                }
            }

            // Copy file to archive
            std::filesystem::copy_file(
                entry.path(),
                dest_path,
                std::filesystem::copy_options::overwrite_existing
            );
            if (temp_ok && temp_mtime > 0) setFileMtime(dest_path.c_str(), temp_mtime);

            auto file_size = std::filesystem::file_size(dest_path);
            total_bytes += file_size;
            copied_count++;
        }

        // SDD-032 (ticket 127): the copy just made, or skipped as the same size,
        // carries the header the Range download read mid-recording, whose
        // record count OSCAR trusts. Repaired here, same size or not: the
        // machine's own finalize changes bytes, never the size.
        const auto repair = repairSignalEdfsIn(archive_dir);

        if (copied_count > 0 || skipped_count > 0) {
            size_t total_kb = total_bytes / 1024;
            std::cout << "📦 Archive: " << date_folder
                      << " - Copied: " << copied_count
                      << ", Skipped: " << skipped_count
                      << " (" << total_kb << " KB)";
            if (repair.repaired > 0)
                std::cout << ", record count repaired in " << repair.repaired << " file(s)";
            std::cout << std::endl;
        }

        return true;

    } catch (const std::exception& e) {
        std::cerr << "❌ Archive: Failed to archive " << date_folder
                  << ": " << e.what() << std::endl;
        return false;
    }
}

void BurstCollectorService::downloadDatalogResidue(const std::string& date_folder,
                                                   const std::string& local_dir,
                                                   const std::vector<EzShareFileEntry>& files) {
    // SDD-054: the burst's own listing of the folder, never a second one.
    int captured = 0;
    std::set<std::string> fetched_stems;   // D5: this folder's files fetched on this burst
    const std::string prefix = date_folder + "/";
    for (const auto& k : fetched_this_burst_)
        if (k.rfind(prefix, 0) == 0) fetched_stems.insert(k.substr(prefix.size()));
    // Issue #172: a folder no session comes from has its CSL/EVE fetched here,
    // since downloadSessionFiles() never sees them.
    const bool sessions = makesSessions(files);
    for (const auto& f : files) {
        if (f.is_dir) continue;
        if (sessions && isCpapEdf(f.name)) continue;  // analytical — already pulled by downloadSessionFiles()
        uint64_t size_bytes = static_cast<uint64_t>(f.size_kb) * 1024;
        if (residualSkip(f.name, size_bytes)) continue;  // junk / >20 MB

        std::string local_path = local_dir + "/" + f.name;
        // .crc rides the night's EDFs and changes with them. SDD-054: fetched
        // when the card's stamp is not the one on our copy, instead of on every
        // burst that downloaded something.
        const std::time_t card_stamp = static_cast<std::time_t>(machine_clock::stampOf(f));
        if (fileDoneOnRecord(date_folder, f.name)) continue;   // D9: already archived
        if (holdCurrentCopy(card_stamp, local_path)) continue;
        // D5: its EDF was fetched on this burst, so it is still being written;
        // the .crc is taken on a burst where the EDF stood still (the close).
        if (crcWaitsForNextBurst(f.name, fetched_stems)) continue;
        if (data_source_->downloadFile(date_folder, f.name, local_path)) {
            stampLocalCopy(card_stamp, local_path);
            captured++;
        } else {
            std::cerr << "📎 Residue: failed " << f.name << " in " << date_folder << std::endl;
        }
    }

    if (captured > 0)
        std::cout << "📎 Residue: captured " << captured << " non-EDF file(s) in "
                  << date_folder << std::endl;
}

std::optional<std::vector<std::string>> BurstCollectorService::captureCardResidue(
    const std::string& archive_root, const std::string& start_dir) {
    if (archive_root.empty()) return std::nullopt;

    // Breadth-first walk: "" is the card root; every non-DATALOG subdir is enqueued.
    std::vector<std::string> queue = {start_dir};
    size_t head = 0;
    int captured = 0, dirs_listed = 0;
    constexpr int kMaxDirs = 256;  // guard against pathological / looping listings
    std::optional<std::vector<std::string>> start_names;

    while (head < queue.size() && dirs_listed < kMaxDirs) {
        const std::string dir = queue[head++];
        dirs_listed++;

        std::vector<EzShareFileEntry> entries;
        try {
            entries = data_source_->listDir(dir);  // no-op ({}) on transports w/o support
        } catch (const std::exception& e) {
            std::cerr << "📎 Residue: listDir failed '" << dir << "': " << e.what() << std::endl;
            continue;
        }
        if (dir == start_dir) {
            start_names.emplace();
            for (const auto& e : entries)
                if (!e.is_dir) start_names->push_back(e.name);
        }

        std::vector<PendingResidue> wanted;   // this directory's new or changed files
        for (const auto& e : entries) {
            if (e.name == "." || e.name == "..") continue;
            const std::string rel = dir.empty() ? e.name : (dir + "\\" + e.name);

            if (e.is_dir) {
                if (!e.name.empty() && e.name[0] == '.') continue;     // .Spotlight-V100, .fseventsd
                if (dir.empty() && e.name == "DATALOG") continue;      // analytical walk owns DATALOG
                // SDD-054 D5: SETTINGS has its own pass and reasons; the whole
                // card's walk listing it as well listed it twice after a fault.
                if (dir.empty() && start_dir.empty() && e.name == "SETTINGS") continue;
                queue.push_back(rel);
                continue;
            }

            std::string lname = e.name;
            std::transform(lname.begin(), lname.end(), lname.begin(), ::tolower);
            if (dir.empty() && lname == "str.edf") continue;           // analytical (processSTRFile)
            uint64_t size_bytes = static_cast<uint64_t>(e.size_kb) * 1024;
            if (residualSkip(e.name, size_bytes)) continue;            // junk / >20 MB

            // Mirror the card layout under the OSCAR archive root (\\ -> /).
            std::string rel_os = rel;
            std::replace(rel_os.begin(), rel_os.end(), '\\', '/');
            std::filesystem::path local_path = std::filesystem::path(archive_root) / rel_os;

            // SDD-054 D5, as a DATALOG folder: fetched when the listed size OR
            // the card's stamp is not the one on our copy. Size alone (it used
            // to be the only test) never saw DLL.log, Journal.dat or a .crc
            // change: each is rewritten in place at the same size, so the
            // archive kept its first copy for months. The stamp is recorded on
            // the copy when it lands; with no stamp listed, size decides.
            const auto card_stamp = static_cast<std::time_t>(machine_clock::stampOf(e));
            if (card_stamp != 0) {
                if (holdCurrentCopy(card_stamp, local_path.string()) &&
                    !data_source_->needsFullRefresh(rel, local_path.string())) continue;
            } else {
                std::error_code ec;
                auto local_sz = std::filesystem::file_size(local_path, ec);
                if (!ec && (e.size_bytes > 0 ? local_sz == e.size_bytes :
                            (local_sz + 1023) / 1024 == static_cast<uint64_t>(e.size_kb)) &&
                    !data_source_->needsFullRefresh(rel, local_path.string()))
                    continue;
            }
            wanted.push_back({rel, local_path.string(), card_stamp});
        }

        // D5: the changed files first; a .crc whose file changed with it is
        // left for the next burst, which fetches it from this listing.
        std::set<std::string> fetched_stems;
        std::set<std::string> failed_stems;
        std::set<std::string> paired_json_stems;
        auto lastPart = [](const std::string& card_path) {
            const auto slash = card_path.rfind('\\');
            return slash == std::string::npos ? card_path : card_path.substr(slash + 1);
        };
        for (const auto& w : wanted) {
            const std::string name = lastPart(w.card_path);
            if (isCrcFile(name)) continue;   // every .crc, below
            if (data_source_->downloadByPath(w.card_path, w.local_path)) {
                stampLocalCopy(w.card_stamp, w.local_path);
                fetched_stems.insert(fileStem(name));
                // A listing-free JSON's CRC is its version. Store the pair
                // in this pass, only after the JSON transfer succeeded.
                if (w.card_stamp == 0 && std::filesystem::path(name).extension() == ".json")
                    paired_json_stems.insert(fileStem(name));
                captured++;
            } else {
                failed_stems.insert(fileStem(name));
            }
        }
        for (const auto& w : wanted) {
            const std::string name = lastPart(w.card_path);
            if (!isCrcFile(name)) continue;
            if (failed_stems.count(fileStem(name))) continue;
            if (!paired_json_stems.count(fileStem(name)) && crcWaitsForNextBurst(name, fetched_stems)) {
                pending_residue_.push_back(w);
                continue;
            }
            if (data_source_->downloadByPath(w.card_path, w.local_path)) {
                stampLocalCopy(w.card_stamp, w.local_path);
                captured++;
            }
        }
    }

    if (dirs_listed >= kMaxDirs)
        std::cerr << "📎 Residue: sweep hit dir cap (" << kMaxDirs << "), stopping" << std::endl;
    if (captured > 0)
        std::cout << "📎 Residue: captured " << captured
                  << (start_dir.empty() ? " card-root" : " " + start_dir)
                  << " file(s) into archive" << std::endl;
    return start_names;
}

// ── SDD-054 helpers ──────────────────────────────────────────────────────────

/*static*/ bool BurstCollectorService::wholeFileIsShort(const std::string& path, int listed_kb,
                                                       uint64_t listed_bytes) {
    if (listed_kb <= 0 && listed_bytes == 0) return false;   // nothing listed to hold it to
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec) return true;
    // SDD-056 D2 (b): an exact listing holds it to the byte.
    if (listed_bytes > 0) return bytes < listed_bytes;
    // The listing is KB-rounded, so a file a full KB under it did not arrive.
    return bytes + 1024 < static_cast<uintmax_t>(listed_kb) * 1024;
}

bool BurstCollectorService::fetchWholeFile(const std::string& folder, const std::string& name,
                                           const std::string& local_path, int listed_kb,
                                           uint64_t listed_bytes) {
    // A whole-file transfer that the link cut short used to come back as a
    // success: the short file replaced the copy we held and then the archive's
    // (a PLD stopped at 8192 bytes of 29916 on the 2026-10-17 night). It lands
    // beside the copy first, and replaces it only when it holds what the
    // listing shows.
    const std::string part = local_path + ".part";
    std::error_code ec;
    if (!data_source_->downloadFile(folder, name, part)) {
        std::filesystem::remove(part, ec);
        return false;
    }
    if (wholeFileIsShort(part, listed_kb, listed_bytes)) {
        const auto got = std::filesystem::file_size(part, ec);
        std::cerr << "⚠️  CPAP: " << name << " arrived short (" << (ec ? 0 : got) << " bytes, listed "
                  << (listed_bytes > 0 ? std::to_string(listed_bytes) + " bytes"
                                       : std::to_string(listed_kb) + " KB")
                  << "); keeping the copy we had" << std::endl;
        std::filesystem::remove(part, ec);
        return false;
    }
    std::filesystem::rename(part, local_path, ec);
    if (ec) {
        std::cerr << "⚠️  CPAP: could not move " << part << " into place: " << ec.message() << std::endl;
        std::filesystem::remove(part, ec);
        health::model().storageWrite(false);   // SDD-084: the data folder not writable
        return false;
    }
    health::model().storageWrite(true);
    return true;
}

/*static*/ std::string BurstCollectorService::workingDir() {
    return ConfigManager::get(
        "CPAP_TEMP_DIR", (std::filesystem::path(hms_cpap::AppConfig::dataDir()) / "work").string());
}

long long BurstCollectorService::nowSeconds() const {
    if (now_for_test_) return now_for_test_();
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void BurstCollectorService::markRecentForRelist(long long now, long long offset,
                                                const std::set<std::string>& also) {
    for (const auto& f : card_folders_)
        if (isRecentFolder(f, now, offset) || also.count(f)) folder_watch_[f].relist = true;
    for (const auto& f : also) folder_watch_[f].relist = true;
}

void BurstCollectorService::reportCardHealth(long long now, bool answering) {
    if (card_watch_started_ == 0) card_watch_started_ = now;
    if (answering) card_last_answered_ = now;
    const std::string health = cardHealth(answering, card_last_answered_, now, card_watch_started_);
    if (health != card_health_said_)
        std::cout << "CPAP: card health: " << health << std::endl;
    if (data_publisher_ && (health != card_health_said_ || now - card_health_said_at_ >= 15 * 60)) {
        data_publisher_->publishCardHealth(answering, card_last_answered_, health);
        card_health_said_at_ = now;
    }
    card_health_said_ = health;
    // SDD-084: each collection's outcome is the source's and the card's.
    hms_cpap::health::model().cardAnswered(answering, health);
    std::lock_guard<std::mutex> lk(facts_mtx_);
    card_facts_.last_attempt         = now;
    card_facts_.answering            = answering;
    card_facts_.last_answered        = card_last_answered_;
    card_facts_.health               = health;
    card_facts_.consecutive_failures = consecutive_failures_;
}

BurstCollectorService::CardFacts BurstCollectorService::cardFacts() const {
    std::lock_guard<std::mutex> lk(facts_mtx_);
    return card_facts_;
}

BurstCollectorService::As11Facts BurstCollectorService::as11Facts() const {
    std::lock_guard<std::mutex> lk(facts_mtx_);
    As11Facts f = as11_facts_;
    f.pull_due  = as11_summary_due_.load();
    return f;
}

bool BurstCollectorService::requestAs11Pull() {
    // The config says whether a pull is set up; the worker, which owns the
    // pull, runs it within a second (and skips it when there is none).
    if (!app_config_) return false;
    // Over this host's Bluetooth only in a Bluetooth build; else through a bridge.
    const bool direct = app_config_->airsense11_ble.enabled && airSense11BleCompiled();
    if (!direct && !app_config_->airsense11.enabled) return false;
    as11_summary_due_ = true;
    return true;
}

void BurstCollectorService::noteAs11Pull(const AirSense11Pull::Result& r) {
    if (!r.asked) return;
    {
        std::lock_guard<std::mutex> lk(facts_mtx_);
        as11_facts_.summary_at   = nowSeconds();
        as11_facts_.days_written = r.written;
        as11_facts_.error        = r.error;
        if (!r.newest_day.empty()) as11_facts_.summary_day = r.newest_day;
    }
    // SDD-084: a pull's outcome. Over this host's Bluetooth it is the
    // machine heard or not; through a Mule & Miner, an answer is the pairing
    // there working.
    if (app_config_ && app_config_->airsense11_ble.enabled) {
        const std::string& serial = app_config_->airsense11_ble.paired_serial;
        const std::string id = serial.empty() ? std::string("as11_ble") : serial;
        if (r.error.empty()) health::model().deviceHeard("as11_ble", id);
        else health::model().deviceAway("as11_ble", id);
    } else if (r.error.empty()) {
        health::model().bluetoothPaired(true);
    }
}

int BurstCollectorService::requestAs11Recover(const std::string& night) {
    // Bluetooth mode only: the machine read over this host's own Bluetooth.
    if (!app_config_ || !app_config_->airsense11_ble.enabled || !airSense11BleCompiled() || !db_service_)
        return 409;
    if (night.size() != 8 || !std::all_of(night.begin(), night.end(), ::isdigit)) return 400;
    bool open = false;
    for (const auto& n : as11OpenNights(*db_service_, device_id_)) open = open || n.date_folder == night;
    if (!open) return 404;   // only a night still partial is recovered
    // The marker goes for every machine kept here (normally the one): the
    // next Summary read that reaches the machine pulls the night again.
    std::error_code ec;
    const std::filesystem::path as11_root = std::filesystem::path(AppConfig::dataDir()) / "as11";
    for (const auto& d : std::filesystem::directory_iterator(as11_root, ec))
        if (d.is_directory(ec)) clearStoredNightDone(d.path().string(), night);
    {
        std::lock_guard<std::mutex> lk(as11_recover_mtx_);
        const std::string day = night.substr(0, 4) + "-" + night.substr(4, 2) + "-" + night.substr(6, 2);
        if (as11_reach_back_.empty() || day < as11_reach_back_) as11_reach_back_ = day;
    }
    std::cout << "AirSense11: night " << night
              << " is to be recovered from the machine the next time it answers" << std::endl;
    as11_summary_due_ = true;
    return 202;
}

void BurstCollectorService::applyAs11ReachBack() {
    if (!airsense11_pull_) return;
    std::lock_guard<std::mutex> lk(as11_recover_mtx_);
    if (as11_reach_back_.empty()) return;
    airsense11_pull_->reachBackTo(as11_reach_back_);
    as11_reach_back_.clear();
}

void BurstCollectorService::afterAs11Pull(const AirSense11Pull::Result& r) {
    noteAs11Pull(r);
    if (!r.asked) return;
    // Issue #212: the read recovered minutes the stream missed from the
    // machine's stored pages and wrote them into the night, which asks for an
    // import. They are imported now, before the Summary may say the night is
    // over: imported after, they would be growth that reopens a night the
    // same read has just finished. They come from that same read, so the
    // Summary still speaks for them.
    if (as11_import_due_.exchange(false)) importAs11Nights();
    // Issue #214: the Summary is the machine's word on the nights in progress.
    endAs11Nights(r, std::chrono::system_clock::now());
}

bool BurstCollectorService::fileDoneOnRecord(const std::string& folder,
                                             const std::string& name) const {
    const auto it = stored_listings_.find(folder);
    return it != stored_listings_.end() && it->second.done_files.count(name) > 0;
}

void BurstCollectorService::fetchPendingResidue() {
    std::vector<PendingResidue> due;
    due.swap(pending_residue_);
    int captured = 0;
    for (const auto& p : due) {
        // Fetched by an earlier pass in the meantime (the same stamp is on it).
        if (holdCurrentCopy(p.card_stamp, p.local_path)) continue;
        if (data_source_->downloadByPath(p.card_path, p.local_path)) {
            stampLocalCopy(p.card_stamp, p.local_path);
            captured++;
        }
        // A failure is not queued again: the next listing that is due finds the
        // stamp still different and asks for it then.
    }
    if (captured > 0)
        std::cout << "📎 Residue: captured " << captured << " .crc file(s) left from the last burst"
                  << std::endl;
}

void BurstCollectorService::repairKbOnlyArchive(const std::string& archive_root) {
    namespace fs = std::filesystem;
    if (!data_source_ || !data_source_->supportsRange() || !db_service_) return;
    if (!kb_repair_loaded_) {
        kb_repair_ = kb_repair::load(*db_service_, device_id_);
        kb_repair_loaded_ = true;
    }

    // A repaired night goes to the re-parse, one per burst, when it is free:
    // the re-parse holds a single pending request, so a second would replace
    // the first.
    if (reparse_night_) {
        for (auto& [folder, state] : kb_repair_) {
            if (state != kb_repair::kReparse) continue;
            const std::string date = kb_repair::folderDate(folder);
            if (date.empty() || !reparse_night_(date)) break;
            state = kb_repair::kReparsed;
            kb_repair::save(*db_service_, device_id_, folder, state);
            std::cout << "CPAP: " << folder << " is re-parsed from its repaired archive (issue #164)"
                      << std::endl;
            break;
        }
    }

    // Done folders of a KB-only listing, newest first, a few per burst. Only
    // a done EDF can hold a short copy: one not done is still fetched by the
    // burst, and held to the stamp now.
    int taken = 0;
    for (auto it = stored_listings_.rbegin();
         it != stored_listings_.rend() && taken < kKbRepairFoldersPerBurst; ++it) {
        const std::string& folder = it->first;
        const StoredListing& st = it->second;
        if (!st.edf_done || kb_repair_.count(folder)) continue;
        std::vector<const EzShareFileEntry*> edfs;
        for (const auto& f : st.files)
            if (!f.is_dir && f.size_bytes == 0 && isCpapEdf(f.name) && st.done_files.count(f.name))
                edfs.push_back(&f);
        if (edfs.empty()) continue;
        ++taken;

        std::error_code ec;
        const std::string work_dir = workingDir() + "/kb-repair";
        fs::create_directories(work_dir, ec);
        int repaired = 0;
        bool failed = false;
        for (const auto* f : edfs) {
            const std::string arc = (fs::path(archive_root) / "DATALOG" / folder / f->name).string();
            std::time_t mtime = 0;
            long long have = 0;
            if (!fileStat(arc.c_str(), mtime, have) || have <= 0) continue;
            // Archived since the fix: it carries the stamp it was held to.
            const auto stamp = static_cast<std::time_t>(machine_clock::stampOf(*f));
            if (stamp != 0 && mtime == stamp) continue;

            // From one byte before the copy's end: a byte the card has, so the
            // request is never at or past the end of the file.
            const std::string work = work_dir + "/" + f->name;
            fs::copy_file(arc, work, fs::copy_options::overwrite_existing, ec);
            if (!ec) fs::resize_file(work, static_cast<uintmax_t>(have - 1), ec);
            size_t got = 0;
            if (ec || !data_source_->downloadFileRange(folder, f->name, work,
                                                       static_cast<size_t>(have - 1), got)) {
                fs::remove(work, ec);
                failed = true;
                break;
            }
            if (got > 1) {
                fs::copy_file(work, arc, fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    fs::remove(work, ec);
                    failed = true;
                    break;
                }
                ++repaired;
                std::cout << "CPAP: " << folder << "/" << f->name << " was " << (got - 1)
                          << " byte(s) short in the archive; repaired (issue #164)" << std::endl;
            }
            if (stamp != 0) setFileMtime(arc.c_str(), stamp);
            fs::remove(work, ec);
        }
        if (failed) {
            std::cerr << "CPAP: " << folder << ": the card did not answer the archive check; "
                      << "it is checked again on a later burst (issue #164)" << std::endl;
            break;
        }
        const char* state = repaired > 0 ? kb_repair::kReparse : kb_repair::kProbed;
        kb_repair_[folder] = state;
        kb_repair::save(*db_service_, device_id_, folder, state);
    }
}

void BurstCollectorService::captureSettings(const std::string& archive_root, long long now) {
    const auto names = captureCardResidue(archive_root, "SETTINGS");
    settings_state_.reason = false;
    settings_state_.last_listed = now;
    if (!names) return;   // the listing failed: the floor tries again
    const bool logs = settingsListingHasLogs(*names);
    if (logs != settings_state_.logs_on_card)
        std::cout << "CPAP: SETTINGS "
                  << (logs ? "holds the machine's logs: listed on its pace"
                           : "holds only the current settings: listed only on a reason")
                  << std::endl;
    settings_state_.logs_on_card = logs;
}

void BurstCollectorService::processSessionSummary(
    const std::vector<std::chrono::system_clock::time_point>& stored) {
    // STR.edf is a ResMed artefact. A Lowenstein or Sefam card has no equivalent,
    // so there is nothing for processSTRFile() to read and cpap_daily_summary can
    // only come from the sessions we just parsed.
    if (cpap_source_ == "lowenstein" || cpap_source_ == "sefam" || cpap_source_ == "bmc" ||
        cpap_source_ == "philips" || cpap_source_ == "resvent") {
        // TODO(#15): avg_mask_pressure/avg_spo2/avg_epr_pressure etc. are always 0 in
        // cpap_session_metrics because PrismaParser never aggregates the per-minute
        // WMEDF signal samples (pressure/leak/SpO2/HR) into those fields. Once that
        // lands, the aggregation below will pick up real values.
        // TODO: parse statistics_year.bin for the device's own daily aggregated
        // stats + trend data, instead of re-deriving cpap_daily_summary from sessions.
        //
        // Only the nights of the sessions just stored. Every night of the
        // history used to be re-derived here on every cycle that parsed one.
        db_service_->aggregateDailySummaryForNights(device_id_, stored);
        return;
    }

    // ResMed (and default): STR.edf is the preferred source for
    // cpap_daily_summary — it carries the machine's own nightly aggregates
    // (mask pairs, leak percentiles, mode) that the per-session rows do not.
    //
    // But STR is not always reachable: the card may be mounted at DATALOG with
    // no SD root above it, the ezShare fetch may fail, or the machine may not
    // have written it yet. When that happens the sessions still parse and land
    // in cpap_sessions, so the UI has data to show while getDashboard() — which
    // reads cpap_daily_summary exclusively — renders an empty dashboard. That
    // combination reads as "it imported my data and then lost it" (issue #16).
    //
    // Derive the summary from the sessions instead. It is strictly worse than
    // STR (no mask pairs, leak from our own percentiles), and a later STR upserts
    // over it on (device_id, record_date), so this only ever fills a gap.
    const std::vector<STRDailyRecord> held_before = last_str_records_;
    str_summary_ok_ = processSTRFile();
    // SDD-026: always, not only when the STR is missing. The STR fills the
    // _str columns and the nights we have no sessions for; the session
    // writer then re-asserts our index and duration on every night that has
    // them, so ours wins whichever of the two arrived last.
    //
    // With no STR read, only the nights the caller stored: a ResMed session
    // re-derives its own night where it is saved, so there is usually none.
    // With one, only the nights whose STR day changed since the last read:
    // the STR's save leaves a computed night's own figures alone, and a
    // night's sessions re-derive it when they are stored. Re-deriving every night of a long history on
    // every read took a minute on a Raspberry Pi Zero 2 W, and held the
    // collector while a Sleep Bridge's steps and its mask-off waited
    // (2026-12-09: a close 83 s after the machine's own). The whole history
    // is re-derived when Settings asks for it (rederiveDailySummaryIfAsked),
    // never by itself.
    if (!str_summary_ok_) {
        db_service_->aggregateDailySummaryForNights(device_id_, stored);
        return;
    }
    std::map<long long, std::string> before;
    for (const auto& r : held_before) before[wall::seconds(r.record_date)] = strSignature(r);
    // The first read since the start has nothing to compare with. The STR's
    // two newest days are the ones the machine may have written while this
    // was not running; older days do not change.
    const std::size_t newest_from =
        held_before.empty() && last_str_records_.size() > 2 ? last_str_records_.size() - 2 : 0;
    for (std::size_t i = newest_from; i < last_str_records_.size(); ++i) {
        const auto& r = last_str_records_[i];
        const auto was = before.find(wall::seconds(r.record_date));
        if (was != before.end() && was->second == strSignature(r)) continue;
        // record_date is noon of its day: six hours on is inside its night.
        db_service_->aggregateDailySummaryForNight(device_id_, r.record_date + std::chrono::hours(6));
    }
}

bool BurstCollectorService::processSTRFile(const std::string& pulled) {
    try {
        std::string str_local_path;

        if (cpap_source_ == "local") {
            // SDD-010: STR.edf sits at the card ROOT, beside DATALOG, and
            // local_source_dir_ IS that root. It is looked for there and
            // nowhere else.
            //
            // There used to be a fallback that searched inside DATALOG. ResMed
            // never writes STR there, so it could not succeed; all it did was
            // turn a misconfigured path into a "missing file" message and send
            // the reader looking for a data problem that did not exist. A
            // wrong root is now caught by classifyLocalDir() before ingestion
            // runs at all, so this function no longer has to guess.
            for (auto& name : {"STR.edf", "STR.EDF"}) {
                auto p = std::filesystem::path(local_source_dir_) / name;
                if (std::filesystem::exists(p)) { str_local_path = p.string(); break; }
            }
            if (str_local_path.empty()) {
                // Not an error. A card root legitimately has no STR yet if the
                // machine has not written one, and Lowenstein never writes one
                // at all. The caller falls back to per-session CSL/EVE
                // aggregation, which is the same path ezShare mode uses.
                std::cerr << "STR: none at " << local_source_dir_
                          << "; deriving the daily summary from sessions instead."
                          << std::endl;
                return false;
            }
        } else {
            // ezShare mode: download from SD card root.
            //
            // Only the network sources build a data_source_ here. A format that ingests off a
            // directory (lowenstein, sefam) leaves it null, and reaching here
            // with it null used to segfault the collector thread mid-cycle —
            // taking the whole service down on a card that had just parsed
            // perfectly well. The caller is expected to have returned before
            // this point; refuse rather than trust that it did.
            if (!data_source_) {
                std::cerr << "STR: no network source for '" << cpap_source_
                          << "'; deriving the daily summary from sessions instead."
                          << std::endl;
                return false;
            }
            std::string local_base = workingDir();
            std::filesystem::create_directories(local_base);
            str_local_path = local_base + "/STR.edf";
            // SDD-093 D3: one just pulled at mask-off is read as it is.
            // Else both cases are tried (ResMed uses STR.edf on newer firmware).
            if (!pulled.empty()) {
                str_local_path = pulled;
            } else if (!data_source_->downloadRootFile("STR.edf", str_local_path) &&
                       !data_source_->downloadRootFile("STR.EDF", str_local_path)) {
                std::cerr << "STR: Download failed (non-fatal)" << std::endl;
                return false;
            }
            // Archive to permanent storage alongside DATALOG
            std::string archive_dir = ConfigManager::get("CPAP_ARCHIVE_DIR", "");
            if (!archive_dir.empty()) {
                auto dest = std::filesystem::path(archive_dir) / "STR.edf";
                std::filesystem::copy_file(str_local_path, dest,
                    std::filesystem::copy_options::overwrite_existing);
                // platform SDD-059 D3, SDD-079 D1. 7.1.2: only when the archive
                // IS the card root (ez Share). A local card is read in place and
                // its own STR.edf is noted with the burst; this copy is a backup.
                if (cpap_source_ != "local")
                    card_feed::fileWritten(archive_dir, "STR.edf", "", card_feed::kSourceCard);
            }
        }

        // Parse all daily records, as labels (SDD-074 D4)
        auto all_records = [&] {
            cpapdash::parser::WallClockLabels labels;
            return EDFParser::parseSTRFile(str_local_path, device_id_);
        }();
        if (all_records.empty()) {
            std::cerr << "STR: No therapy days found" << std::endl;
            return false;
        }
        // SDD-086 P3, P4: each day keeps its active therapy's pressures, read
        // in the family the machine's identity names (and, for a folder an
        // AirSense 11's Bluetooth writes, the therapy its settings history
        // names), as CpapDash's ingest reads the same STR.
        if (const int n = keepActiveTherapyAt(
                all_records, cpap_source_ == "local" ? local_source_dir_ : std::string(),
                installIdentity(local_source_dir_, ConfigManager::get("CPAP_ARCHIVE_DIR", ""),
                                AppConfig::dataDir()));
            n > 0)
            std::cout << "STR: " << n << " day(s) keep only their active therapy's pressures" << std::endl;

        // Persist the STR history: all of it on the first read since the start,
        // then only the days that are new or differ from what was last written.
        // saveSTRDailyRecords is a single-transaction idempotent upsert
        // (ON CONFLICT(device_id,record_date) DO UPDATE), and the first read's
        // full write back-fills any gap. (A trailing 7-day window, saved
        // whatever the database held, left cpap_daily_summary stuck whenever STR
        // processing lagged and made the dashboard depend on a separate
        // backfill, issue #8. Here a day is only left out once it was written
        // as it is: a write that fails is not remembered, so the same days go
        // again on the next read.) Every day on every cycle was a few hundred
        // upserts a cycle on a small computer, for rows that had not changed.
        // SDD-029: minus the nights an operator removed, so a removed day's
        // summary row is never written back (#31). A night that is restored is
        // in this list again and not in what was last written, so it is saved.
        // Issue #74: and an STR-only night it closed is announced.
        {
            auto days = withoutRemovedNights(all_records, removedNightSet(*db_service_, device_id_));
            const auto changed = strDaysToSave(days, str_days_saved_ ? &*str_days_saved_ : nullptr);
            if (changed.empty() || night_landed::saveStrDaysAndAnnounce(*db_service_, changed))
                str_days_saved_ = std::move(days);
        }

        // SDD-008: an STR that parses is the ONLY thing that clears the STR
        // debt. Doing it here means the retry happens ON RECOVERY rather than on
        // a timer, so an unreachable card is never hammered and "not here yet"
        // stays distinguishable from "never coming".
        {
            std::vector<std::string> parsed_days;
            parsed_days.reserve(all_records.size());
            for (const auto& r : all_records) {
                const std::tm tm = wall::fieldsOf(wall::seconds(r.record_date));
                char buf[9];
                std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
                parsed_days.emplace_back(buf);
            }
            clearStrDebtForParsedDays(parsed_days);
        }

        // Publish latest therapy day to MQTT
        const auto& latest = all_records.back();
        // SDD-030: the machine family comes from the STR's signal set; the
        // publisher needs it before this day's state to add a bi-level's
        // pressures, and to announce them the first time.
        if (data_publisher_) data_publisher_->setMachineFamily(latest.family);
        if (data_publisher_ && mqtt_client_ && mqtt_client_->canPublish()) {
            // Get our calculated nightly AHI for delta comparison
            double nightly_ahi = 0;
            auto nightly = db_service_->getNightlyMetrics(device_id_, latest.record_date);
            if (nightly.has_value()) {
                nightly_ahi = nightly->ahi;
            }
            data_publisher_->publishSTRState(latest, nightly_ahi);
        }

        // Cache for on-demand regeneration via MQTT command
        last_str_records_ = all_records;

        // SDD-046 D4: the STR moved the newest announced night: publish it again.
        republishRevisedNight();

        // Run insights engine on full STR history
        if (data_publisher_ && mqtt_client_ && mqtt_client_->canPublish()) {
            auto insights = InsightsEngine::analyze(all_records);
            data_publisher_->publishInsights(insights);
        }

        std::cout << "STR: Processed and saved " << all_records.size()
                  << " therapy days to DB" << std::endl;
        return true;

    } catch (const std::exception& e) {
        std::cerr << "STR: Processing failed (non-fatal): " << e.what() << std::endl;
        return false;
    }
}

// ---------------------------------------------------------------------------
// Card-stamp change detection
//
// One test, used by both paths that pull a sidecar: the per-burst download and
// the close-time refetch below. They MUST agree -- the burst path stamps what
// it stores and the close path reads that stamp back -- and they only stayed
// in step for as long as one of them was the only one that looked.
// ---------------------------------------------------------------------------

/*static*/ std::time_t BurstCollectorService::cardStampFor(
    const SessionFileSet& session, const std::string& filename) {
    auto it = session.card_stamps.find(filename);
    return it == session.card_stamps.end() ? 0 : it->second;
}

/*static*/ bool BurstCollectorService::holdCurrentCopy(
    std::time_t card_stamp, const std::string& local_path) {
    if (card_stamp == 0) return false;          // unknown stamp: fetch

    std::time_t mtime = 0;
    long long size = 0;
    if (!fileStat(local_path.c_str(), mtime, size)) return false;   // absent: fetch
    if (size == 0) return false;                                    // empty: fetch

    return mtime == card_stamp;
}

/*static*/ void BurstCollectorService::stampLocalCopy(
    std::time_t card_stamp, const std::string& local_path) {
    if (card_stamp == 0) return;

    // Never stamp an empty file.
    //
    // A zero-byte .edf is not a small file, it is a BROKEN one: every valid EDF
    // carries a header even when it holds no data, so zero bytes means the
    // write never happened or was lost. One exists on the real card
    // (20260321_042955_CSL.edf, 1 in 253 sidecars), so this is not theoretical.
    //
    // Stamping it would be the worst outcome available. From the next burst on,
    // its stamp would match and holdCurrentCopy would say we already hold the
    // current copy -- so if the machine later WROTE that file properly, we
    // would skip it forever and the night's data would never arrive. Refusing
    // the stamp costs a redundant fetch per burst on a file that is already
    // broken, and keeps the door open for the good copy.
    std::time_t mtime = 0;
    long long size = 0;
    if (!fileStat(local_path.c_str(), mtime, size) || size == 0) return;

    setFileMtime(local_path.c_str(), card_stamp);   // best effort
}

// ---------------------------------------------------------------------------
// SDD-008: per-folder transfer ledger
// ---------------------------------------------------------------------------

bool BurstCollectorService::refetchSidecars(
    const std::vector<const SessionFileSet*>& sets,
    const std::string& local_base_dir) {

    if (!data_source_) return false;

    bool all_ok = true;
    int  fetched = 0;
    int  unchanged = 0;

    for (const auto* s : sets) {
        const std::string local_dir = local_base_dir + "/" + s->date_folder;
        std::filesystem::create_directories(local_dir);

        std::vector<std::string> sidecars = s->csl_files;
        sidecars.insert(sidecars.end(), s->eve_files.begin(), s->eve_files.end());
        for (const auto& name : sidecars) {
            if (name.empty()) continue;

            const std::string local_path = local_dir + "/" + name;
            const std::time_t card_stamp = cardStampFor(*s, name);

            // The session is over and the card has stopped writing this file.
            // If the copy on disk carries the card's current stamp it IS the
            // final copy, and pulling it again returns the same bytes.
            //
            // Not a saving worth a comment on its own: this runs on the same
            // folder every burst until the ledger retires it, so the refetch
            // it replaces was every CSL and EVE of the night, over and over,
            // back-to-back full downloads at the card. That is the shape that
            // wedged the ezShare on the bench.
            if (holdCurrentCopy(card_stamp, local_path) &&
                !data_source_->needsFullRefresh("DATALOG/" + s->date_folder + "/" + name, local_path)) {
                ++unchanged;
                continue;
            }

            // downloadFile, deliberately, NEVER downloadFileRange: a ranged
            // request at or past the card's real EOF hangs the ezShare, and a
            // KB-rounded listing cannot prove where the real end is.
            if (data_source_->downloadFile(s->date_folder, name, local_path)) {
                stampLocalCopy(card_stamp, local_path);
                warnIfEmpty(local_path, name);
                ++fetched;
            } else {
                std::cerr << "⚠️  CPAP: sidecar refetch failed: " << name << std::endl;
                all_ok = false;
            }
        }
    }

    if (fetched > 0 || unchanged > 0) {
        std::cout << "CPAP: refetched " << fetched << " sidecar file(s) at close";
        if (unchanged > 0) std::cout << " (" << unchanged << " already current)";
        std::cout << std::endl;
    }
    return all_ok;
}

void BurstCollectorService::updateFolderLedgers(
    const std::vector<SessionFileSet>& sessions,
    const std::string& local_base_dir) {

    if (!db_service_) return;

    // Group this burst's sessions by the folder they live in. A date folder
    // holds every session of one night, and the transfer either finished for
    // the whole folder or it did not.
    std::map<std::string, std::vector<const SessionFileSet*>> by_folder;
    for (const auto& s : sessions) {
        if (!s.date_folder.empty()) by_folder[s.date_folder].push_back(&s);
    }

    for (const auto& [date_folder, sets] : by_folder) {
        // SDD-029: a removed night keeps no ledger row either, and gets no
        // sidecar refetch at close; the collector leaves it alone entirely.
        if (removed_nights_.count(date_folder)) continue;

        FolderObservation obs;
        obs.all_files_stored = true;

        const std::string local_dir = local_base_dir + "/" + date_folder;
        for (const auto* s : sets) {
            for (const auto& [filename, size_kb] : s->file_sizes_kb) {
                ++obs.file_count;
                obs.total_size += size_kb;
                // Existence and non-emptiness, not a size match: the listing is
                // KB-rounded, so comparing it against the byte size on disk
                // would report a mismatch for every file that is actually fine.
                std::error_code ec;
                const auto p = std::filesystem::path(local_dir) / filename;
                if (!std::filesystem::exists(p, ec) ||
                    std::filesystem::file_size(p, ec) == 0) {
                    obs.all_files_stored = false;
                }
                // SDD-069 P8: a card with no listing gives the exact size, and
                // its night is whole only when every file is held to its end.
                // A BRP the card never lets reach EOF leaves it partial after
                // the night's hour, until a later burst gets the rest.
                const auto exact = s->file_sizes_bytes.find(filename);
                if (data_source_ && !data_source_->givesFileStamps() &&
                    exact != s->file_sizes_bytes.end() &&
                    std::filesystem::file_size(p, ec) < exact->second) {
                    obs.all_files_stored = false;
                }
            }
        }

        FolderLedger prev;
        prev.date_folder = date_folder;
        if (auto stored = db_service_->getSyncFolder(date_folder)) prev = *stored;

        auto t = advanceFolder(prev, obs);

        if (t.closed) {
            std::cout << "CPAP: folder " << date_folder << " settled ("
                      << obs.file_count << " files, " << obs.total_size << " KB)"
                      << std::endl;
        }

        if (t.armed_debt) {
            // Record WHICH STR day this folder is waiting for, using the earliest
            // session in it. Derived once, at arm time, from the session's own
            // start rather than from the folder name, because the two differ for
            // any night that crosses midnight.
            auto earliest = sets.front()->session_start;
            for (const auto* s : sets) {
                if (s->session_start < earliest) earliest = s->session_start;
            }
            t.next.str_day = strDayForSessionStart(earliest);

            // Belt and braces at the close edge. It used to be the only chance
            // to catch a sidecar that grew inside a single KB bucket, because
            // the regular path could not see sub-KB growth at all; now that
            // path pulls on the card's stamp and has usually already stored the
            // final copy. What is left here is the retry: a folder this burst
            // never walked, or a download that failed. Both paths read the same
            // stamps from the same listing, so when there is nothing new this
            // is a no-op that still clears the debt.
            if (refetchSidecars(sets, local_base_dir)) {
                t.next = clearSidecarDebt(t.next);
            }
            // str_due stays armed. Only a parsed STR clears it, and that
            // happens in processSTRFile, never on a timer.
        }

        if (t.resync_exhausted) {
            // Reported rather than silent: a night that stops retrying with
            // nobody able to say why is how one folder got re-pulled 339 times
            // before anyone noticed the loop.
            std::cerr << "CPAP: folder " << date_folder << " has re-armed "
                      << kMaxResyncArms << " times at the same signature and is not "
                      << "converging; leaving it as it stands" << std::endl;
        }

        db_service_->upsertSyncFolder(t.next);
    }
}

bool BurstCollectorService::publishNightOutcome(
    const std::chrono::system_clock::time_point& session_start, bool with_summary) {

    if (!data_publisher_ || !db_service_) return false;

    const std::tm tm = wall::fieldsOf(wall::seconds(session_start));   // SDD-074 D4
    char buf[9];
    std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
    const std::string date_folder = buf;

    const bool partial = isNightPartial(session_start);

    // Published either way, so a night that recovers flips its sensor back
    // rather than leaving a stale ON in Home Assistant forever.
    data_publisher_->publishNightPartial(date_folder, partial);

    if (partial) {
        std::cout << "   Night " << date_folder << " is PARTIAL (transfer settled "
                  << "without its STR); metrics and summary suppressed" << std::endl;
        return false;
    }

    auto metrics = db_service_->getNightlyMetrics(device_id_, session_start);
    if (!metrics.has_value()) return false;

    data_publisher_->publishHistoricalState(metrics.value());
    std::cout << "   Nightly metrics published ("
              << metrics.value().usage_hours.value_or(0.0) << "h, AHI "
              << metrics.value().ahi << ")" << std::endl;

    if (with_summary && llm_enabled_ && llm_client_) {
        // The record for THIS night's therapy day, not the newest the STR
        // holds, which is another day's whenever the night is not the last.
        generateAndPublishSummary(metrics.value(), strRecordForNight(session_start),
                                  nightOf(session_start));
    }
    return true;
}

bool BurstCollectorService::isNightPartial(
    const std::chrono::system_clock::time_point& session_start) const {

    if (!db_service_) return false;

    // The folder is named for the LOCAL calendar date the session started, which
    // is the same derivation downloadSessionFiles and the archive path use.
    const std::tm tm = wall::fieldsOf(wall::seconds(session_start));   // SDD-074 D4
    char buf[9];
    std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);

    auto ledger = db_service_->getSyncFolder(buf);
    // No row means no transfer was ever tracked for this night, and the only
    // source that now produces none is Lowenstein.
    //
    // This used to read "the local directory and Prisma sources read from a
    // filesystem, where there is no transfer that can stall". That was wrong
    // for local mode: amanuense streams from the CPAP into the share long after
    // therapy ends, so a local folder absolutely can be a transfer in progress
    // that happens to be reachable through a mount point. SDD-010 gives local
    // nights ledger rows for exactly that reason.
    //
    // Lowenstein and Sefam still get none, deliberately. Neither writes an
    // STR.edf, and processSessionSummary() early-returns for both before
    // processSTRFile(), the sole caller of clearStrDebtForParsedDays(). An
    // armed debt there could never be cleared, so keeping those cards out of
    // the ledger is what stops every one of their nights latching Partial
    // forever. False here is the correct answer for them.
    if (!ledger) return false;

    // SDD-046 D3: partial is the transfer never finishing, which only the
    // night's hour of quiet can say. announceQuietNights records the hour
    // before it publishes, so the outcome it publishes reads it here.
    return nightState(*ledger, nightHourPassed(nightHourStates(*db_service_, device_id_),
                                               buf)) == NightState::Partial;
}

void BurstCollectorService::clearStrDebtForParsedDays(
    const std::vector<std::string>& record_dates) {

    if (!db_service_ || record_dates.empty()) return;

    std::set<std::string> parsed(record_dates.begin(), record_dates.end());
    for (const auto& f : db_service_->listSyncFolders()) {
        if (!f.str_due) continue;
        // Match on the STR day recorded when the debt was armed, never on
        // date_folder: for a night that crosses midnight the two differ by one.
        if (f.str_day.empty() || parsed.count(f.str_day) == 0) continue;
        db_service_->upsertSyncFolder(clearStrDebt(f));
        std::cout << "CPAP: STR arrived for " << f.date_folder
                  << " (therapy day " << f.str_day << "), night is no longer partial"
                  << std::endl;
    }
}

bool BurstCollectorService::anyNightLive() {
    if (!db_service_) return false;
    const auto hours = nightHourStates(*db_service_, device_id_);
    for (const auto& f : db_service_->listSyncFolders())
        if (nightState(f, nightHourPassed(hours, f.date_folder)) == NightState::Live) return true;
    return false;
}

void BurstCollectorService::tellLiveNight() {
    std::vector<std::function<void(bool)>> to;
    {
        std::lock_guard<std::mutex> lk(night_closed_mu_);
        if (live_night_.empty()) return;
        to = live_night_;
    }
    const int live = anyNightLive() ? 1 : 0;
    if (live == live_night_told_) return;
    live_night_told_ = live;
    for (const auto& f : to) f(live == 1);
}

bool BurstCollectorService::executeBurstCycle() {
    // SDD-074 D4: every machine time this burst parses is a label.
    cpapdash::parser::WallClockLabels labels;
    auto cycle_start = std::chrono::steady_clock::now();
    // A backlog's turn (historyCatchUpFolders) ends with the cycle, however
    // the cycle ends.
    struct EndTurn {
        std::unique_ptr<RunLock>& turn;
        ~EndTurn() { turn.reset(); }
    } end_turn{backlog_turn_};

    std::cout << "\n" << std::string(60, '=') << std::endl;
    std::cout << "🔄 CPAP: Starting burst cycle..." << std::endl;
    std::cout << std::string(60, '=') << std::endl;
    fetched_this_burst_.clear();   // SDD-054 D5

    // ── O2 Ring State Machine ──────────────────────────────────────────
    //
    // Ring has two mutually exclusive states:
    //   ACTIVE  (on finger) → live SpO2/HR available, no files to download
    //   INACTIVE (off finger) → .vld files available, no live data
    //
    // We always poll /o2ring/live to detect the current state.
    // File download is owed from the active→inactive transition on
    // (session just ended, file freshly written to ring storage), and only
    // while it is owed: the ring can take a few seconds to list it, so
    // each poll where it answers asks again, up to O2RingFileWatch::kMaxTries.
    //
    // Three outcomes from pollLive():
    //   1. active=true  → ring on finger, save live sample + MQTT
    //   2. active=false, reachable → ring off finger (spo2=255)
    //   3. unreachable (timeout) → mule can't connect to ring, all zeros
    //
    // Edge case: if ring is unreachable (off/out of range), O2RingFileWatch
    // keeps its state, so the end of a session is not lost: the download
    // happens once the ring answers again as inactive.
    //
    // SDD-107: the source follows the connected Mule & Miners (D2), and a night
    // that landed on the default source owes its files (D3).
    refreshO2Ring(false);
    {
        bool landed = false;
        {
            std::lock_guard<std::mutex> lk(o2_mtx_);
            if (o2_source_.source == "mule") landed = mule_landed_.count(o2_source_.serial) > 0;
            mule_landed_.clear();
        }
        if (landed) mule_night_ask_.landed();
    }
    bool ring_night_saved = false;
    if (oximetry_service_) {
        try {
            static O2RingFileWatch o2ring_watch;

            auto live = oximetry_service_->pollLive();

            // Always publish to MQTT (active ON/OFF + raw values)
            if (data_publisher_) {
                data_publisher_->publishOximetryLive(device_id_, live);
            }

            // Reachable = mule responded with real data (not a timeout)
            // Timeout: getLive() returns spo2=0, hr=0, active=false
            // Inactive but reachable: mule returns spo2=255, active=false
            bool reachable = live.answered();

            if (live.active) {
                // STATE: Ring on finger, recording. Stamped on this host's
                // wall clock in the ring-file shape, so the sample sits where the
                // ring's own file for the night will put it (and where the CPAP
                // side puts the same minute), whatever zone the database is in.
                // SDD-074: the CPAP machine's clock, which the night's
                // oximetry is lined up on (the host's when it has no setting).
                if (live.valid) {
                    const auto read_at = std::chrono::system_clock::now();
                    const auto wall = machine_clocks::nowWall(device_id_, read_at);
                    if (db_service_->saveLiveOximetrySample(kOximetryDeviceId, wall, live.spo2,
                                                            live.hr, live.motion)) {
                        // SDD-079 D4: one line on the live spool, stamped with
                        // the instant it was read, never the wall-clock shape.
                        oximetry_outbox::liveSample(read_at, wall, live.spo2, live.hr, live.motion);
                    }
                }
            }
            // The ring's own run status, logged whenever it changes, so the
            // seconds around a session's end say when its file becomes ready.
            static int o2ring_run = -2;
            if (reachable && live.run != o2ring_run) {
                std::cout << "O2Ring: run status " << live.run << " (was " << o2ring_run
                          << "), active=" << live.active << std::endl;
                o2ring_run = live.run;
            }
            // The end of a session owes its file. The ring may not list it for
            // a few seconds, so each poll where it answers and is off the
            // finger asks again, until a new file is saved or the tries are
            // spent. No wait: the next cycle is the retry.
            //
            // A ring that answers off the finger after a long time out of
            // reach is asked as well: its link can drop early in the night and
            // the ring not be found again until it is off, and then no end of
            // a session is ever seen (O2RingFileWatch::kLongAbsence).
            // SDD-107 D3: while the default Mule & Miner streams its night, the
            // ring is not asked for files (live readings above are unchanged).
            // The watch still keeps its state; a landed night asks on its own.
            const bool streaming = o2_source_.source == "mule" && o2_mule_streaming_;
            const bool watch_due = o2ring_watch.shouldCollect(live.active, reachable);
            const bool landed_due = o2_source_.source == "mule" && mule_night_ask_.due(streaming);
            if ((watch_due && !streaming) || landed_due) {
                if (watch_due && !streaming)
                    std::cout << "O2Ring: checking for new files (try " << o2ring_watch.tries()
                              << " of " << O2RingFileWatch::kMaxTries
                              << (o2ring_watch.afterAbsence() ? ", back after a long time out of reach" : "")
                              << ", run status " << live.run << ")" << std::endl;
                else
                    std::cout << "O2Ring: checking for the files of a night its Mule & Miner just landed"
                              << std::endl;
                const bool saved = oximetry_service_->collectAndPublish();
                if (watch_due && !streaming) o2ring_watch.collected(saved);
                if (landed_due) mule_night_ask_.asked(saved);
                ring_night_saved = saved;
                // The ring's night is published when its file lands: the
                // average SpO2 and heart rate, ODI and desaturation count.
                // It was only done at the end of the nightly summary, under
                // that summary's own day, which can be a day off the ring's.
                for (const auto& night : oximetry_service_->takeSavedNights())
                    if (data_publisher_) data_publisher_->publishOximetrySummary(night);
                // SDD-064 D5: the ring's night ended too. Back from a long
                // absence, only a night actually found says so.
                if (watch_due && !streaming && (o2ring_watch.afterAbsence() ? saved : o2ring_watch.firstTry()))
                    ds2NightEnded("o2ring");
            }
        } catch (const std::exception& e) {
            std::cerr << "O2Ring: Failed (non-fatal): " << e.what() << std::endl;
        }
    }

    // ── An AirSense 11 over its own Bluetooth ───────────────────────────
    //
    // The machine's daily summary through the bridge, on its own pace. Its
    // days land in cpap_daily_summary as STR days; the card walk below is
    // unchanged, and on a machine whose card cannot be read it finds nothing.
    if (airsense11_pull_) {
        try {
            applyAs11ReachBack();   // issue #212
            afterAs11Pull(airsense11_pull_->run(std::chrono::steady_clock::now()));
        } catch (const std::exception& e) {
            std::cerr << "AirSense11: Failed (non-fatal): " << e.what() << std::endl;
        }
    }

    // Step 1: Query DB for last stored session (delta collection)
    auto last_session_start = db_service_->getLastSessionStart(device_id_);

    // The ring's recording just landed, after its night's summary was written:
    // the summary is written again, with the oximetry. Once, on the save. After
    // the pull above, which may have closed the night with the recording in
    // hand. The newest night only: a summary is also published as the current
    // one, which an older night's is not.
    if (ring_night_saved && last_session_start) {
        try {
            const std::string night = nightOf(*last_session_start);
            // generateSummaryForDate's own choice of writer.
            const std::string source =
                llm_enabled_ && llm_client_ ? daily_only::kLlmSource : model::kLocalSummarySource;
            if (summary_refresh::oximetryLandedAfterSummary(*db_service_, device_id_, kOximetryDeviceId,
                                                            night, source)) {
                std::cout << "O2Ring: " << night << "'s summary was written before the ring's recording "
                          << "landed; writing it again" << std::endl;
                generateSummaryForDate(night);
            }
        } catch (const std::exception& e) {
            std::cerr << "O2Ring: the summary was not written again (non-fatal): " << e.what() << std::endl;
        }
    }

    // SDD-029: what the operator removed, for every branch of this burst.
    removed_nights_ = removedNightSet(*db_service_, device_id_);

    // SDD-043: before anything can return early, close the nights that have
    // settled, whichever path stored them and whenever.
    closeSettledOpenNights(std::chrono::system_clock::now());

    // SDD-010: the retention anchor. Everything else that decides whether to
    // re-check a session is anchored on the CURRENT DATE (today's folder, or
    // "started within 48 hours"), so once a night ages past that it is never
    // looked at again. Settling requires two observations of the same
    // signature, so on a card that stopped being written to, or an archive
    // copied once off an old SD card, folders sit at Live forever and never
    // resolve to Complete or Partial.
    //
    // Anchoring on what is PERSISTED instead of on the clock is what keeps
    // hms-cpapdash's dashboard populated regardless of how stale the data is.
    // The 2nd most recent stored session is the cutoff, so the two newest
    // nights are always re-checked: the current night plus the one before it,
    // which is also the pair a post-midnight session can be split across.
    auto retain_from = db_service_->getNthLatestSessionStart(device_id_, 2);

    if (last_session_start.has_value()) {
        std::cout << "📊 CPAP: Last stored session: " << wall::text(last_session_start.value())
                  << std::endl;
    } else {
        std::cout << "📊 CPAP: No previous sessions in DB (first run)" << std::endl;
    }

    // Step 2-5: Discover sessions and prepare for parsing
    // Modes: ezShare (HTTP), local filesystem, Lowenstein Prisma, or Sefam
    std::vector<SessionFileSet> new_sessions;
    std::vector<std::pair<std::string, SessionFileSet>> downloaded_sessions;
    auto download_start = std::chrono::steady_clock::now();

    // An ezShare session is parsed and stored after EVERY checkpoint file it
    // downloads (parseAndStoreSession, from the loop below), the way a later
    // burst re-parses a night after a Range download. A first run against a
    // card holding many nights used to download every one of them, then the
    // sidecars, then archive, and only then parse, so the dashboard stayed
    // empty until the last folder was in; over a real ez Share, which serves
    // about one file per second, that was half an hour. Slower in total,
    // but there are results from the first file on.
    // Local mode stages its sessions first and parses them at Step 6;
    // stored_inline is what Step 6 skips, saved_inline what it counts.
    std::vector<CPAPSession> parsed_sessions;
    std::set<std::chrono::system_clock::time_point> stored_inline;
    std::set<std::chrono::system_clock::time_point> saved_inline;
    int saved_count = 0;
    // SDD-077 D5: the newest night folder on the source, and the stored
    // sessions this burst saved again and kept completed (a repair, D4, or an
    // older night, D5), which Step 8 does not publish as a session in progress.
    std::string current_night;
    std::set<std::chrono::system_clock::time_point> kept_completed;

    if (prisma_ingestion_) {
        // ===== LOWENSTEIN PRISMA MODE =====
        if (!prisma_ingestion_->initialize()) {
            // A Line card whose therapy.pdat has not landed yet is waiting,
            // not failing: PrismaIngestion said so (SDD-054 D7).
            if (prisma_ingestion_->waitingForTherapy()) return true;
            std::cerr << "CPAP: Lowenstein data initialization failed" << std::endl;
            return false;
        }

        // SDD-086 P8, P9: every run read from its cursors, parsed again on the
        // cloud's rule as it grows, and closed on the machine's stop write
        // (services/PrismaRuns.h). A stored run is no longer done.
        if (!db_service_) return false;
        const auto look = prisma_runs::look(*db_service_, *prisma_ingestion_, device_id_, device_name_,
                                            removed_nights_);
        if (!look.ok) {
            std::cerr << "CPAP: Lowenstein parser not available (not compiled in?)" << std::endl;
            return false;
        }
        std::cout << "CPAP: Lowenstein: " << look.runs << " run(s), " << look.read << " read, "
                  << look.parsed << " parsed, " << look.waiting << " waiting, " << look.closed
                  << " closed on the machine's stop write, " << look.reopened << " open again"
                  << (look.adopted ? ", " + std::to_string(look.adopted) + " stored run(s) given cursors" : "")
                  << std::endl;
        if (look.parsed == 0 && look.reopened == 0) return true;

        // cpap_daily_summary has no other writer for Lowenstein (no STR.edf) --
        // re-aggregate from the sessions just saved (issue #14), their nights
        // only.
        std::vector<std::chrono::system_clock::time_point> stored;
        for (const auto& s : look.saved)
            if (s.session_start) stored.push_back(*s.session_start);
        processSessionSummary(stored);

        if (data_publisher_) {
            for (size_t i = 0; i < look.saved.size(); ++i) {
                const auto& s = look.saved[i];
                // The live minute, events and AHI of the run as it grows (P10).
                data_publisher_->publishSession(s);
                if (!look.saved_closed[i] || !s.session_start) continue;
                // A closed run: the night's figures and summary, once per stop.
                auto metrics = db_service_->getNightlyMetrics(device_id_, *s.session_start);
                if (metrics) {
                    data_publisher_->publishHistoricalState(*metrics);
                    if (llm_enabled_ && llm_client_) {
                        const STRDailyRecord* str_rec = strRecordForNight(*s.session_start);
                        generateAndPublishSummary(*metrics, str_rec, nightOf(*s.session_start));
                    }
                }
            }
        }
        // SDD-013 D-701-3: a run closed on the stop write, so its night landed.
        night_landed::announceStarts(look.landed);

        if (data_publisher_ && !look.any_open && look.closed > 0) {
            data_publisher_->publishSessionCompleted();
        }

        auto cycle_end = std::chrono::steady_clock::now();
        auto cycle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            cycle_end - cycle_start).count();
        std::cout << "CPAP: Lowenstein burst cycle completed in " << cycle_ms << " ms" << std::endl;
        return true;

    } else if (sefam_ingestion_) {
        // ===== SEFAM S.BOX MODE =====
        //
        // No staging step, unlike Prisma: the parser reads a session in place.
        // A session is a folder AND a manifest name, because the older 1200R
        // layout puts every recording that started on one day in one folder.

        // SDD-031: behind an ez Share, copy the card into the archive first.
        // D4: the whole card while the device has no history, then
        // only the card's last two nights.
        if (sefam_over_ezshare_) {
            if (!data_source_ || sefam_archive_dir_.empty()) {
                std::cerr << "CPAP: Sefam over "
                          << (data_source_ ? data_source_->sourceName() : std::string("the card"))
                          << " is not ready (no archive folder)" << std::endl;
                return false;
            }
            const auto m = mirrorSefamCard(*data_source_, sefam_archive_dir_,
                                           !last_session_start.has_value());
            if (!m.ok) {
                std::cerr << "CPAP: Sefam card copy failed: " << m.error << std::endl;
                return false;
            }
        }

        // SDD-031: walked every burst. The walk used to be kept from the first
        // one, so a night added to the folder after startup was never seen.
        if (!sefam_ingestion_->rescan()) {
            std::cerr << "CPAP: Sefam data initialization failed" << std::endl;
            return false;
        }

        auto sefam_sessions = sefam_ingestion_->discoverSessions(last_session_start);
        if (sefam_sessions.empty()) {
            std::cout << "CPAP: No new Sefam sessions found" << std::endl;
            return true;
        }

        std::cout << "CPAP: Found " << sefam_sessions.size()
                  << " Sefam session(s) to process" << std::endl;

        auto base = createParser(DeviceManufacturer::SEFAM);
        if (!base) {
            std::cerr << "CPAP: Sefam parser not available (not compiled in?)" << std::endl;
            return false;
        }
        auto* parser = dynamic_cast<cpapdash::parser::SefamParser*>(base.get());
        if (!parser) {
            std::cerr << "CPAP: Sefam parser is not a SefamParser" << std::endl;
            return false;
        }

        int parsed_count = 0, refused_count = 0;
        std::vector<std::chrono::system_clock::time_point> landed;   // SDD-013 D-701-3

        for (const auto& ss : sefam_sessions) {
            if (isRemovedNight(removed_nights_, ss.session_start)) {
                continue;  // SDD-029: an operator removed this night
            }
            if (db_service_->sessionExists(device_id_, ss.session_start)) {
                continue;
            }

            auto parsed = parser->parseSessionNamed(ss.dir, ss.stem,
                                                    device_id_, device_name_);
            if (!parsed) {
                // Already explained on stderr by the parser, and a refusal is a
                // deliberate outcome here rather than a failure: a session it
                // cannot verify is one it will not report.
                ++refused_count;
                continue;
            }
            ++parsed_count;

            const auto& notes = parser->lastNotes();
            std::cout << "CPAP: Parsed Sefam session " << ss.stem;
            if (parsed->duration_seconds)
                std::cout << " (" << (*parsed->duration_seconds / 60) << " min)";
            std::cout << " framing=" << notes.layout.seconds << "s/"
                      << notes.layout.trailer_bytes << "B";
            std::cout << std::endl;

            if (db_service_) {
                db_service_->saveSession(*parsed);
                db_service_->markSessionCompleted(device_id_, ss.session_start);
                landed.push_back(ss.session_start);
            }

            if (data_publisher_) {
                data_publisher_->publishSession(*parsed);
                auto metrics = db_service_->getNightlyMetrics(device_id_, ss.session_start);
                if (metrics) {
                    data_publisher_->publishHistoricalState(*metrics);
                    if (llm_enabled_ && llm_client_) {
                        const STRDailyRecord* str_rec = strRecordForNight(ss.session_start);
                        generateAndPublishSummary(*metrics, str_rec, nightOf(ss.session_start));
                    }
                }
            }
        }

        // Same reason as Lowenstein: a Sefam card has no STR.edf equivalent, so
        // nothing else writes cpap_daily_summary. [landed] is every session
        // saved above, so only their nights are re-derived.
        processSessionSummary(landed);
        night_landed::announceStarts(landed);   // SDD-013 D-701-3

        if (data_publisher_) {
            data_publisher_->publishSessionCompleted();
        }

        auto cycle_end = std::chrono::steady_clock::now();
        auto cycle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            cycle_end - cycle_start).count();
        std::cout << "CPAP: Sefam burst cycle completed in " << cycle_ms << " ms ("
                  << parsed_count << " parsed, " << refused_count << " refused)"
                  << std::endl;
        return true;

    } else if (bmc_ingestion_) {
        // ===== BMC / REACT HEALTH LUNA (SDD-049) =====
        return executeBmcBurst();

    } else if (philips_ingestion_) {
        // ===== PHILIPS CARD, PLAIN FILES =====
        return executePhilipsBurst();

    } else if (resvent_ingestion_) {
        // ===== RESVENT iBREEZE CARD (SDD-095) =====
        return executeResventBurst();

    } else if (cpap_source_ == "local" && !localSourceIsReady()) {
        // SDD-010: the folder is unset or wrong. Nothing is inserted while the
        // configuration is broken, and nights already in the database keep
        // rendering; the UI carries the banner. Keyed on the SOURCE, not on
        // local_source_dir_ being non-empty, so a wrong folder stops HERE
        // rather than falling into a card path and talking to hardware that is
        // not there.
        return true;

    } else {
        // ===== ONE CYCLE, EVERY TRANSPORT (SDD-040) =====
        //
        // This block used to be the ez Share path, with a second copy of it for
        // a local folder. The copy is gone: a folder answers IDataSource like
        // any card (LocalDataSource), and the three steps that only make sense
        // across a transport -- fetching, mirroring into the archive, and the
        // residual walk -- are skipped when the source's files are already
        // where the archive would put them.
        // SDD-096: a Sleep Bridge tells, so its card is not walked on the
        // clock. What only time can say still runs: a night quiet for its
        // hour is announced (SDD-046).
        if (bridgeFed() && !walk_this_cycle_) {
            announceQuietNights(std::chrono::system_clock::now());
            return true;
        }
        const bool local = (cpap_source_ == "local");
        if (local) {
            std::cout << "CPAP: Scanning local card root " << local_source_dir_
                      << " (sessions under " << datalogDirFor(local_source_dir_) << ")"
                      << std::endl;

            // STR.edf (issue #8) used to be read on every cycle. SDD-054 D8: a
            // local folder follows the same plan as a card, so it is read
            // below, on the plan's reasons (the index, a checkpoint, a close).
            // The ring's .vld files (SDD-028, #32) are scanned every burst.
        } else if (cpap_source_ == "ezshare" || cpap_source_ == "sefam") {
            std::cout << "CPAP: Accessing ez Share at "
                      << ConfigManager::get("EZSHARE_BASE_URL", "http://192.168.4.1") << std::endl;
        } else if (cpap_source_ == "flashair") {
            std::cout << "CPAP: Accessing the FlashAir at "
                      << ConfigManager::get("FLASHAIR_BASE_URL", "http://flashair.local") << std::endl;
        } else {
            // Not an ez Share: naming one here would send a user looking for
            // HTTP calls that were never made.
            std::cout << "CPAP: Reading from " << cpap_source_ << std::endl;
        }

        // Belt and braces after the SIGSEGV above: a cycle with no data source
        // is a configuration that has not finished being applied, not a crash.
        if (!discovery_service_ || !data_source_) {
            std::cerr << "CPAP: no data source for " << cpap_source_
                      << " yet; skipping this cycle" << std::endl;
            return true;
        }

        // SDD-011 / SDD-040: resolved up here because SDD-054's SETTINGS and
        // residue steps run before the session loop.
        const std::string default_archive =
            (std::filesystem::path(hms_cpap::AppConfig::dataDir()) / "cpap_data").string();
        const std::string permanent_archive =
            ConfigManager::get("CPAP_ARCHIVE_DIR", default_archive);
        const bool in_place = data_source_ && data_source_->filesAreInPlace();

        // ===== SDD-054: a folder is listed for a reason =====
        const long long now_s = nowSeconds();
        if (!machine_clock_loaded_ && db_service_) {
            machine_clock_ = loadMachineClock(*db_service_, device_id_);
            machine_clock_loaded_ = true;
            // Issue #95: a learning from before 7.0.0 (no source recorded) on
            // a Sleep Bridge's folder came from stamps this computer wrote,
            // never the machine's: it is dropped, the setting kept. One that
            // says where it came from was not learned here (a bridge folder
            // teaches nothing now) and stays.
            if (!data_source_->stampsAreTheMachines() && machine_clock_.zone_known &&
                machine_clock_.from.empty() &&
                forgetMachineClockLearning(*db_service_, device_id_)) {
                std::cout << "CPAP: dropped the machine's clock learned from " << cpap_source_
                          << " (drift " << machine_clock_.drift_s << " s, zone " << machine_clock_.zone_s
                          << " s): its files are written by this computer, so their stamps are not "
                             "the machine's" << std::endl;
                machine_clock_ = MachineClock{};
            }
            reportLearnedClock();   // SDD-101 D2
        }
        if (!stored_listings_loaded_ && db_service_) {
            // D9: a folder with a stored listing has been looked at. Its
            // listing stays true (ResMed writes only tonight's folder), so a
            // restart does not list it again.
            stored_listings_ = loadFolderListings(*db_service_, device_id_);
            for (const auto& [f, s] : stored_listings_) {
                auto& w = folder_watch_[f];
                w.last_listed = s.listed_at;
                w.sig = listingSig(s.files);
            }
            stored_listings_loaded_ = true;
            if (!stored_listings_.empty())
                std::cout << "CPAP: " << stored_listings_.size()
                          << " folder listing(s) on record; old folders are not listed again"
                          << std::endl;
        }
        const long long offset =
            machineOffset(machine_clock_, machine_clocks::zoneFor(device_id_), now_s);   // SDD-074
        if (sync_now_taken_) {
            // D6: a Sync now lists everything recent, the index and SETTINGS.
            index_state_.reason = true;
            settings_state_.reason = true;
            relist_recent_ = true;
            sync_now_taken_ = false;
        }
        bool night_growing = false;
        for (const auto& [f, w] : folder_watch_) {
            (void)f;
            if (w.growing) night_growing = true;
        }

        std::map<std::string, std::vector<EzShareFileEntry>> listings;
        // platform SDD-059: a card read of this burst failed (a folder refused
        // or listed empty against its record, a download that failed). Such a
        // burst tells CpapDash nothing: a card that does not answer never
        // ends a session (SDD-053 D2). A listing that throws never reaches
        // finishPasses at all.
        bool card_read_failed = false;
        // D9: this burst's listings plus the stored listings of folders not done.
        std::map<std::string, std::vector<EzShareFileEntry>> discover_in;
        // Each listed folder's row as it was before this burst listed it.
        std::map<std::string, FolderWatch> watch_before;
        std::vector<PlannedListing> plan;
        bool index_listed = false;
        std::set<std::string> catch_up;
        const std::string tonight = tonightFolder(now_s, offset);

        // SDD-069: what this burst is for, for a card with no listing, which
        // chooses what to ask from it. All of it from this burst's own state:
        // the 65-min checkpoint is the burst that first passes the mark.
        IDataSource::BurstScope scope;
        scope.now_s = now_s;
        scope.night_growing = night_growing;
        for (const auto& [f, w] : folder_watch_) {
            (void)f;
            if (w.stopped_at <= 0) continue;
            const long long at = w.stopped_at +
                std::chrono::duration_cast<std::chrono::seconds>(std::end(kGrowthCheckpoints)[-1]).count();
            if (now_s >= at && w.last_listed < at) scope.str_checkpoint = true;
        }

        try {
            data_source_->setBurstScope(scope);
            data_source_->beginRefresh();
            // D1: the DATALOG index once per start (until one succeeds), once
            // a day at the machine's noon, and on a reason. It used to be
            // listed twice on every burst.
            // A local card root is also asked each burst whether its folders
            // changed (indexDueLocal): that is a directory read, and it finds
            // a night copied in after tonight's folder rolled over.
            auto folders = std::vector<std::string>();
            bool index_due;
            if (local && index_state_.ok_this_run) {
                folders = discovery_service_->listDateFolders();
                std::sort(folders.begin(), folders.end());
                index_due = indexDueLocal(index_state_, now_s, offset, night_growing,
                                          card_folders_, folders);
            } else {
                index_due = indexDue(index_state_, now_s, offset, night_growing);
            }
            if (index_due) {
                if (!local || !index_state_.ok_this_run) {
                    folders = discovery_service_->listDateFolders();
                    std::sort(folders.begin(), folders.end());
                }
                bool gone = false;
                if (index_state_.ok_this_run)
                    for (const auto& f : card_folders_)
                        if (!std::binary_search(folders.begin(), folders.end(), f)) gone = true;
                // D9: a stored listing of a folder no longer on the card is dropped.
                for (auto it = stored_listings_.begin(); it != stored_listings_.end();) {
                    if (!folders.empty() &&
                        !std::binary_search(folders.begin(), folders.end(), it->first) &&
                        it->first != tonightFolder(now_s, offset)) {
                        if (db_service_) forgetFolderListing(*db_service_, device_id_, it->first);
                        folder_watch_.erase(it->first);
                        it = stored_listings_.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (gone) {
                    // D6: a folder vanished, so the card was swapped or edited.
                    std::cout << "CPAP: a folder on the card is gone since the last index; "
                                 "listing everything recent again" << std::endl;
                    relist_recent_ = true;
                    settings_state_.reason = true;
                }
                card_folders_ = std::move(folders);
                index_state_.ok_this_run = true;
                index_state_.last_index = now_s;
                index_state_.reason = false;
                index_listed = true;
                if (card_folders_.empty()) {
                    // D7: said once per index; tonight's folder is still asked
                    // for by name, which is how a first night is found.
                    if (!no_datalog_logged_)
                        std::cout << "CPAP: " << data_source_->sourceName()
                                  << " has no DATALOG night folders" << std::endl;
                    no_datalog_logged_ = true;
                } else {
                    no_datalog_logged_ = false;
                    std::cout << "CPAP: DATALOG index: " << card_folders_.size()
                              << " folder(s)" << std::endl;
                }
            }

            // SDD-038 D2: a folder takes ALL of its missing history in one
            // pass, where the cost is a directory read. A card takes the oldest
            // three per cycle, because there every extra folder is a listing
            // plus its downloads over its own WiFi and the live night is what
            // this cycle is for. SDD-054: from the last index, not a new one.
            catch_up = historyCatchUpFolders(card_folders_, local ? 0 : kEzShareCatchUpPerCycle);

            // Issue #126: a folder the catch-up asks for has no night in the
            // database. Done on record, it was neither listed nor read from
            // its stored listing, and its done files were not fetched, so it
            // yielded nothing. Its done marks are dropped: it is listed again
            // and its files fetched, like a folder never seen.
            for (const auto& f : catch_up) {
                const auto it = stored_listings_.find(f);
                if (it == stored_listings_.end()) continue;
                auto& st = it->second;
                if (!st.edf_done && !st.fully_done && st.done_files.empty()) continue;
                st.done_files.clear();
                st.edf_done = false;
                st.fully_done = false;
                folder_watch_[f].relist = true;
                if (db_service_) saveFolderListing(*db_service_, device_id_, f, st);
                std::cout << "CPAP: " << f << " is done on record but its night is not in "
                          << "the database; fetching it again" << std::endl;
            }

            // What may hold something new: on or after the anchor (SDD-010's
            // two newest stored nights included), and the nights never imported.
            const auto folder_anchor =
                (retain_from.has_value() &&
                 (!last_session_start.has_value() || *retain_from < *last_session_start))
                    ? retain_from
                    : last_session_start;
            std::set<std::string> anchored;
            for (const auto& f : SessionDiscoveryService::foldersFromAnchor(card_folders_, folder_anchor))
                anchored.insert(f);
            std::set<std::string> candidates = anchored;
            candidates.insert(catch_up.begin(), catch_up.end());

            if (relist_recent_) {
                markRecentForRelist(now_s, offset, anchored);
                relist_recent_ = false;
            }

            // D9: a fully done folder is never listed again.
            std::set<std::string> done;
            for (const auto& [f, s] : stored_listings_)
                if (s.fully_done) done.insert(f);

            plan = planFolderListings(now_s, offset, card_folders_, candidates, folder_watch_, done);
            std::ostringstream said;
            // One way to survive an ez Share, D7: a failure counted against the
            // folder, which is parked for an hour after three in a row.
            auto countFailure = [&](const std::string& folder, const std::string& why) {
                card_read_failed = true;
                auto& w = folder_watch_[folder];
                w.relist = true;
                if (++w.list_failures >= kFailuresBeforePark && folder != tonight) {
                    w.parked_until = now_s + std::chrono::duration_cast<std::chrono::seconds>(kParkFor).count();
                    std::cerr << "CPAP: " << folder << " " << why << " " << w.list_failures
                              << " times in a row; not asked again for an hour" << std::endl;
                } else {
                    std::cerr << "CPAP: " << folder << " " << why << "; asked again next burst"
                              << std::endl;
                }
            };
            for (const auto& p : plan) {
                std::vector<EzShareFileEntry> files;
                // SDD-069 P1: the full alias scan with the index and on D6's
                // reasons; tonight, a live folder and a checkpoint ask less.
                scope.full_scan = index_listed || p.reason == ListReason::FirstLook ||
                                  p.reason == ListReason::Relist || p.reason == ListReason::Ceiling;
                scope.tonight = p.folder == tonight;   // #249: where a new night appears
                data_source_->setBurstScope(scope);
                try {
                    files = data_source_->listFiles(p.folder);
                } catch (const ListingRefused&) {
                    // D2: the card answered, but not with a listing. This folder
                    // only: the burst goes on with the others.
                    countFailure(p.folder, "was refused");
                    continue;
                }
                // D3: a folder that had files never lists empty. The last
                // listing and its done marks stay; it is asked again.
                const auto known = stored_listings_.find(p.folder);
                const auto hasFiles = [](const std::vector<EzShareFileEntry>& v) {
                    return std::any_of(v.begin(), v.end(),
                                       [](const EzShareFileEntry& e) { return !e.is_dir; });
                };
                if (!hasFiles(files) && known != stored_listings_.end() && hasFiles(known->second.files)) {
                    countFailure(p.folder, "listed empty after listing files");
                    continue;
                }
                folder_watch_[p.folder].list_failures = 0;
                folder_watch_[p.folder].parked_until = 0;
                // D9: stored the moment it lands, so a card that drops part way
                // keeps every listing it gave. A file that changed loses its
                // done mark; one that did not keeps it.
                auto& st = stored_listings_[p.folder];
                st = relisted(st, files, now_s);
                for (const auto& file : files) {
                    if (file.is_dir) continue;
                    const auto local = (std::filesystem::path(permanent_archive) / "DATALOG" /
                                        p.folder / file.name).string();
                    if (data_source_->needsFullRefresh("DATALOG/" + p.folder + "/" + file.name, local)) {
                        st.done_files.erase(file.name);
                        st.edf_done = false;
                        st.fully_done = false;
                    }
                }
                if (db_service_) saveFolderListing(*db_service_, device_id_, p.folder, st);
                // And looked at, the same moment: a burst that fails at the
                // next folder must not list this one again. The growth test
                // below compares against the row as it was before.
                watch_before[p.folder] = folder_watch_[p.folder];
                folder_watch_[p.folder].last_listed = now_s;
                folder_watch_[p.folder].relist = false;
                listings[p.folder] = std::move(files);
                said << (said.tellp() > 0 ? ", " : "") << p.folder << " ("
                     << listReasonString(p.reason) << ")";
            }
            // #249: tonight is for its own listing; later reads of the source see no tonight.
            scope.tonight = false;
            data_source_->setBurstScope(scope);
            std::cout << "CPAP: listing " << said.str() << std::endl;

            // D9: a folder listed before whose nights are not all stored is
            // imported from its stored listing, not listed again, and is let
            // past the "newer than the newest stored night" test, as SDD-038's
            // catch-up is: a walk back that stopped half way resumes here.
            discover_in = listings;
            std::set<std::string> resume = catch_up;
            int from_record = 0;
            for (const auto& [f, s] : stored_listings_) {
                if (s.edf_done || discover_in.count(f)) continue;
                // Issue #179: a folder that listed empty has nothing to
                // import. It stays not done, so it is listed again when a
                // reason comes, but it is not imported from nothing on every
                // burst.
                if (std::none_of(s.files.begin(), s.files.end(),
                                 [](const EzShareFileEntry& e) { return !e.is_dir; }))
                    continue;
                discover_in[f] = s.files;
                resume.insert(f);
                ++from_record;
            }
            if (from_record > 0)
                std::cout << "CPAP: importing " << from_record
                          << " folder(s) from their stored listing" << std::endl;

            // "Today" and "recent" on the clock this burst planned on (now_s),
            // not a second read of the host's.
            new_sessions = discovery_service_->discoverInListings(
                discover_in, last_session_start, retain_from, resume,
                std::chrono::system_clock::time_point(std::chrono::seconds(now_s)));

            if (fault_streak_) {
                // D6: the card answers again after a failure streak. Once per
                // streak: everything recent, the index and SETTINGS, next burst.
                std::cout << "CPAP: " << data_source_->sourceName()
                          << " answers again; listing everything recent once" << std::endl;
                relist_recent_ = true;
                index_state_.reason = true;
                settings_state_.reason = true;
                fault_streak_ = false;
            }
            consecutive_failures_ = 0;
            recovery_logged_ = false;
            reportCardHealth(now_s, true);
        } catch (const std::exception& e) {
            fault_streak_ = true;
            consecutive_failures_++;
            reportCardHealth(now_s, false);

            if (!recovery_logged_) {
                std::cerr << "CPAP: Session discovery failed: " << e.what() << std::endl;
                std::cerr << "   Consecutive failures: " << consecutive_failures_
                          << "/" << MAX_FAILURES_BEFORE_RESET << std::endl;
            }

            if (consecutive_failures_ >= MAX_FAILURES_BEFORE_RESET && !recovery_logged_) {
                std::cout << "RECOVERY: Device unreachable after "
                          << consecutive_failures_ << " consecutive failures. "
                          << "Suppressing further logs until device is reachable again." << std::endl;
                // TODO: Publish device health telemetry (device_reachable=OFF,
                // last_successful_contact, consecutive_failures) instead of
                // faking session completion. Session state should stay untouched.
                // See: device health telemetry design in claude-mem.
                recovery_logged_ = true;
            }

            return false;
        }

        // ── SDD-054: what this burst's listings say ─────────────────────────
        bool checkpoint_listed = false;
        bool therapy_started = false;
        for (const auto& p : plan) {
            // A folder refused or listed empty against its record (D2, D3)
            // has no listing this burst: nothing to learn from it.
            const auto listed_now = listings.find(p.folder);
            if (listed_now == listings.end()) continue;
            if (p.reason == ListReason::Checkpoint) checkpoint_listed = true;
            const auto& files = listed_now->second;

            // D3: a fresh listing (a stamp moved) teaches the machine's clock,
            // when the stamps are the machine's (issue #95: never a Sleep
            // Bridge's folder, whose files this computer wrote).
            const auto prev_stamps = folder_stamps_.find(p.folder);
            if (prev_stamps != folder_stamps_.end() && data_source_->stampsAreTheMachines()) {
                if (auto learned = learnMachineClock(machine_clock_, prev_stamps->second, files, now_s)) {
                    const MachineClock noted =
                        noteLearning(machine_clock_, *learned, machine_clock::kFromCardStamps, p.folder);
                    const bool changed = noted.drift_s != machine_clock_.drift_s ||
                                         noted.zone_s != machine_clock_.zone_s ||
                                         noted.zone_known != machine_clock_.zone_known;
                    if (changed)
                        std::cout << "CPAP: the machine's clock: drift " << noted.drift_s
                                  << " s, zone " << (noted.zone_known
                                                         ? std::to_string(noted.zone_s) + " s"
                                                         : std::string("not known yet"))
                                  << " (learned from " << p.folder << ")" << std::endl;
                    // Also stored when the same clock is learned on another
                    // night: two nights agreeing is what offers "Use this".
                    if (changed || noted.from != machine_clock_.from || noted.night != machine_clock_.night ||
                        noted.nights != machine_clock_.nights) {
                        machine_clock_ = noted;
                        if (db_service_) saveMachineClock(*db_service_, device_id_, machine_clock_, now_s);
                        reportLearnedClock();   // SDD-101 D2
                    }
                }
            }
            folder_stamps_[p.folder] = stampsOf(files);

            int count = 0;
            for (const auto& f : files)
                if (!f.is_dir) ++count;
            const auto was = watch_before.find(p.folder);
            const FolderWatch before = was != watch_before.end() ? was->second : FolderWatch{};
            folder_watch_[p.folder] = observeFolder(before, listingSig(files), false, now_s);

            // D5: tonight's first growth is the therapy start (an AirSense 10
            // flushes its log at a start, never at a stop).
            if (p.folder == tonight && count > 0 && folder_watch_[p.folder].growing &&
                therapy_night_ != tonight) {
                therapy_night_ = tonight;
                therapy_started = true;
            }
            // Tonight's folder enters the index's list as soon as it exists.
            if (count > 0 && !std::binary_search(card_folders_.begin(), card_folders_.end(), p.folder)) {
                card_folders_.push_back(p.folder);
                std::sort(card_folders_.begin(), card_folders_.end());
            }
        }

        // SDD-069 P5: a card with no stamps teaches the machine's clock from
        // a BRP its probes saw grow, drift and zone as one offset, into the
        // same row SDD-054 D3 keeps. It decides which folder is tonight's.
        long long seen_offset = 0;
        if (data_source_->takeMachineOffset(seen_offset) &&
            (!machine_clock_.zone_known ||
             machine_clock_.drift_s + machine_clock_.zone_s != seen_offset)) {
            MachineClock seen;
            seen.zone_s = seen_offset;
            seen.zone_known = true;
            machine_clock_ = noteLearning(machine_clock_, seen, machine_clock::kFromBrpGrowth, tonight);
            std::cout << "CPAP: the machine's clock is " << seen_offset
                      << " s from UTC (learned from the BRP it is writing)" << std::endl;
            if (db_service_) saveMachineClock(*db_service_, device_id_, machine_clock_, now_s);
        }

        // D5: the .crc files the last residue walk left for this burst, before
        // this burst's walks can leave new ones.
        if (!in_place && !pending_residue_.empty()) fetchPendingResidue();

        // D1: the whole card's residue (root, Identification, JOURNAL, ...)
        // with the index, not after every burst that downloaded.
        if (index_listed && !in_place) {
            captureCardResidue(permanent_archive);
            refreshCardIdentity();   // SDD-050: the sweep may have just landed it
        }

        // D5: SETTINGS\ on its reasons and floors. A local folder has its
        // SETTINGS already in place, so only its pace is kept.
        {
            const auto t = folder_watch_.find(tonight);
            const bool night_in_progress =
                night_growing ||
                (t != folder_watch_.end() && t->second.last_growth > 0 &&
                 now_s - t->second.last_growth <
                     std::chrono::duration_cast<std::chrono::seconds>(kNightQuiet).count());
            if (settingsDue(settings_state_, now_s, night_in_progress, therapy_started,
                            checkpoint_listed)) {
                if (!in_place) {
                    captureSettings(permanent_archive, now_s);
                } else {
                    settings_state_.reason = false;
                    settings_state_.last_listed = now_s;
                }
            }
        }

        // SDD-028 (#32): the ring's .vld files beside DATALOG. A directory read
        // costs nothing and the scan skips what it has stored (size and time),
        // so a local folder is scanned every burst, not on SETTINGS' pace: a
        // night copied in by hand is found within a burst, not at the next hour.
        if (local && in_place && db_service_)
            importVldFolder(*db_service_, local_source_dir_, vld_scan_, removed_nights_);

        // D8: a local folder's STR.edf (issue #8) with the index and at the
        // checkpoints; a close reads it too, below.
        if (local && (index_listed || checkpoint_listed)) processSessionSummary();

        // D9: done, per file and per folder, in two passes.
        //
        // A file is done when its archive copy exists, is not damaged and holds
        // at least what the listing shows (KB-rounded); in place, by being
        // there; a junk file the residue rules skip, by definition. The folder
        // is edf_done when every EDF is done and its night is over (it has
        // files, is dated before tonight, is not growing, is past its last
        // checkpoint, and no download from it failed on this burst), and
        // fully_done when every file is done too. Fully done is never listed
        // again. An empty folder is never done, so a night whose folder appears
        // late is still found.
        std::set<std::string> failed_folders;
        auto fileIsDone = [&](const std::string& folder, const EzShareFileEntry& f) {
            const bool edf = isCpapEdf(f.name);
            if (!edf && residualSkip(f.name, static_cast<uint64_t>(f.size_kb) * 1024)) return true;
            if (in_place) return true;
            const auto p = std::filesystem::path(permanent_archive) / "DATALOG" / folder / f.name;
            std::error_code ec;
            const auto bytes = std::filesystem::file_size(p, ec);
            if (ec || bytes == 0) return false;
            if (bytes + 1023 < static_cast<uintmax_t>(f.size_kb) * 1024) return false;
            // SDD-056 D2 (b): with an exact listing, a copy short by any byte
            // is not done.
            if (f.size_bytes > 0 && bytes < f.size_bytes) return false;
            if (!edf || f.size_bytes == 0) {
                // D5: a .crc keeps its size when rewritten; done only when the
                // archive copy carries the stamp this listing shows. Issue
                // #164: so is an EDF listed in KB only, whose growth inside
                // the same KB only the stamp shows.
                const auto stamp = static_cast<std::time_t>(machine_clock::stampOf(f));
                std::time_t mtime = 0;
                long long size = 0;
                if (stamp != 0 && (!fileStat(p.string().c_str(), mtime, size) || mtime != stamp))
                    return false;
            }
            if (data_source_->needsFullRefresh("DATALOG/" + folder + "/" + f.name, p.string()))
                return false;
            return !(edf && partialCopyIsDamaged(p.string(), bytes, f.size_kb, f.size_bytes));
        };
        auto finishPasses = [&]() {
            // Second pass: an edf_done folder's remaining files, from its
            // stored listing, a few folders per burst, no new listing.
            if (!in_place) {
                const std::string temp_dir = workingDir();
                int taken = 0;
                for (const auto& [f, st] : stored_listings_) {
                    if (!st.edf_done || st.fully_done || taken >= kSecondPassPerBurst) continue;
                    ++taken;
                    downloadDatalogResidue(f, temp_dir + "/" + f, st.files);
                    archiveSessionFiles(f, temp_dir, permanent_archive);
                }
            }

            const long long last_checkpoint =
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::end(kGrowthCheckpoints)[-1]).count();
            int edf_now = 0, fully_now = 0;
            for (auto& [f, st] : stored_listings_) {
                if (st.fully_done) continue;
                bool changed = false;
                for (const auto& file : st.files) {
                    if (file.is_dir || st.done_files.count(file.name)) continue;
                    if (fileIsDone(f, file)) {
                        st.done_files.insert(file.name);
                        changed = true;
                    }
                }
                int count = 0;
                bool edfs = true, everything = true;
                // Issue #172: in a folder no session comes from, the CSL/EVE
                // wait for the second pass like any other file, so they do not
                // hold edf_done (which the second pass needs) back forever.
                const bool sessions = makesSessions(st.files);
                for (const auto& file : st.files) {
                    if (file.is_dir) continue;
                    ++count;
                    const bool d = st.done_files.count(file.name) > 0;
                    if (!d) everything = false;
                    if (!d && sessions && isCpapEdf(file.name)) edfs = false;
                }
                bool night_over = count > 0 && f < tonight && !failed_folders.count(f);
                const auto w = folder_watch_.find(f);
                if (night_over && w != folder_watch_.end()) {
                    if (w->second.growing) night_over = false;
                    if (w->second.stopped_at > 0 && now_s < w->second.stopped_at + last_checkpoint)
                        night_over = false;
                }
                const bool edf_done = night_over && edfs;
                const bool fully_done = edf_done && everything;
                if (edf_done && !st.edf_done) ++edf_now;
                if (fully_done && !st.fully_done) ++fully_now;
                if (edf_done != st.edf_done || fully_done != st.fully_done) changed = true;
                st.edf_done = edf_done;
                st.fully_done = fully_done;
                if (changed && db_service_) saveFolderListing(*db_service_, device_id_, f, st);
                // The working copy outlives a restart now, so a night that is
                // in the archive in full gives its working folder back.
                if (fully_done && !in_place) {
                    std::error_code rm_ec;
                    std::filesystem::remove_all(std::filesystem::path(workingDir()) / f, rm_ec);
                }
            }
            // The ledger reads the working copy, before a download and after a
            // done folder gives it back, and a done folder gets no second look,
            // so it is completed here. Only one that closed once (str_day): its
            // debts are armed at that close.
            if (db_service_ && !in_place) {
                for (auto ledger : db_service_->listSyncFolders()) {
                    if (ledger.complete || ledger.str_day.empty()) continue;
                    const auto it = stored_listings_.find(ledger.date_folder);
                    if (it == stored_listings_.end() || !it->second.edf_done) continue;
                    ledger.stable = ledger.complete = true;
                    db_service_->upsertSyncFolder(ledger);
                }
            }
            if (edf_now > 0 || fully_now > 0)
                std::cout << "CPAP: folders done: " << edf_now << " with every EDF stored, "
                          << fully_now << " complete (not listed again)" << std::endl;

            // platform SDD-059 D3: this burst's ranges, residue, SETTINGS and
            // STR are on disk in the card root. The uploader looks at what
            // changed there; the burst does not wait on it.
            const std::string card_root =
                in_place ? (data_source_ ? data_source_->rootPath() : std::string()) : permanent_archive;
            card_feed::rootWritten(card_root, "", card_feed::kSourceCard);   // SDD-079 D1
            // Issue #164: with this burst's done marks set, a few done folders
            // are checked for a copy an earlier build kept short.
            if (!in_place && !card_read_failed) repairKbOnlyArchive(permanent_archive);

            // The pass is over, found something or not: said after this
            // burst's files, in order. The burst is the only clock there is.
            // Only for a burst whose card reads all answered (SDD-053 D2).
            if (!card_read_failed) card_feed::burstEnded(card_root);
        };

        // SDD-068 D1: this burst's listings, before anything is downloaded,
        // say whether the open session's BRP is at EOF and unchanged.
        observeCardListing(listings, permanent_archive, in_place, now_s);

        if (new_sessions.empty()) {
            finishPasses();
            std::cout << "CPAP: No new sessions to download" << std::endl;
            // SDD-046: a night can reach its hour on a burst that finds nothing.
            announceQuietNights(std::chrono::system_clock::now());
            return true;
        }

        std::cout << "CPAP: Found " << new_sessions.size() << " new session(s)" << std::endl;

        // SDD-026: the STR comes FIRST on a run that has not read one yet. It
        // is one 96 KB file and it carries every therapy day the machine
        // remembers, so the trends fill with the card's whole history before
        // the first session downloads. It no longer moves our numbers: since
        // 2026-09-13 the session writer divides by our own spans, and the
        // STR only fills nights we have no sessions for and the figures we do
        // not compute. Once an STR has parsed, the read stays at session close.
        if (!str_summary_ok_) processSessionSummary();

        std::string local_base_dir = workingDir();

        // SDD-040 D1: a source whose files are ALREADY where the archive would
        // put them is read where it lies. The staging directory IS its DATALOG,
        // nothing is fetched, nothing is mirrored, and the residual walk has
        // nothing to walk: those three steps exist to bring a card's bytes
        // ACROSS a transport, and there is no across here.
        if (in_place) local_base_dir = datalogDirFor(data_source_->rootPath());

        // The night's files, ready to parse. A fetch for a card, a no-op for a
        // folder: either way the caller is told once, in the same place it was
        // told before, so the store path below does not care which it is.
        auto fetchNight = [&](const SessionFileSet& session,
                              const std::function<void()>& store) -> bool {
            if (!in_place) {
                const bool fetched = downloadSessionFiles(session, local_base_dir, store);
                // SDD-053 D2: a session counts as fetched when any of its
                // files came, but a file the card stopped sending part way
                // (or one parked after failing) is a read that did not
                // answer. Such a burst ends no round, so ingest never judges
                // a night from a copy shorter than the card's. The next burst
                // that reads it to the end ends its round as any other.
                if (fetched && !checkpoints_missed_.empty()) {
                    card_read_failed = true;
                    std::cerr << "CPAP: " << checkpoints_missed_.size() << " file(s) of session "
                              << session.session_prefix
                              << " not read to the end; this burst ends no round" << std::endl;
                }
                return fetched;
            }
            store();
            // SDD-037 lives in step 6, which only sees sessions that were NOT
            // stored inline -- and everything a folder yields is stored inline,
            // because there is no download to wait for. Without this a local
            // import parses every night and closes none of them, which is the
            // exact defect SDD-037 shipped to fix (13 of 15 nights sat at Live
            // when this was missed here).
            closeIfSettledLocalNight(session.session_start, parsed_sessions);
            return true;
        };

        // SDD-011: permanent_archive is resolved above, BEFORE the session loop,
        // because the loop has to ask whether a night is already on disk before
        // it is allowed to skip downloading it.

        // SDD-008: fold this burst's view of the card into the per-folder ledger
        // BEFORE the session loop below, not after.
        //
        // The loop is where a settling session publishes its completion, and
        // that publish asks the ledger whether the night is partial. Updating
        // the ledger afterwards means the answer is always one cycle stale, so
        // the night that just went partial gets published as complete WITH its
        // short metrics -- on exactly the cycle the suppression exists for.
        //
        // Observing before the downloads is not a compromise. all_files_stored
        // reads as false on the cycle a file first lands, so the folder stays
        // live and closes on the next burst instead; settling already requires
        // two observations of the same signature, so nothing is lost.
        // SDD-040, and NOT what D4 first proposed. The ledger is a record of a
        // TRANSFER: a folder settles only when two cycles see the same
        // signature, which is how a card that is still being written is told
        // from one that has finished. A folder read in place has no transfer to
        // record, and the catch-up reads such a folder ONCE (after that the
        // night is stored, so it is no longer missing and the anchor never
        // returns to it) -- so its ledger row would never get a second
        // observation and every night would sit at Live for ever.
        //
        // Measured, not reasoned: with ledgers written for a local source, 13
        // of 15 imported nights stayed Live through repeated cycles. Without
        // them night_state falls back to the open-session test, which SDD-037
        // already answers correctly the moment the night is stored.
        if (!in_place) updateFolderLedgers(new_sessions, local_base_dir);

        // Newest first. On a first run the latest night is the one worth
        // seeing, and with sessions stored file by file it reaches the
        // dashboard within seconds instead of after every older night on the
        // card. Nothing below depends on the order: the most-recent check is
        // a max over the whole list, and the ledgers were folded in above.
        std::stable_sort(new_sessions.begin(), new_sessions.end(),
            [](const SessionFileSet& a, const SessionFileSet& b) {
                return a.session_start > b.session_start;
            });

        // SDD-053: a session that closed on this burst has its STR read on
        // this burst too, once however many closed.
        bool session_closed = false;
        // SDD-054 D7: an idle burst is not an error; a failed download is.
        int download_failures = 0;
        // SDD-077 D5: only a session in the night the machine is writing may
        // reopen. The newest night folder on the source, on the machine's clock.
        current_night = currentNightFolder(card_folders_, new_sessions);

        for (const auto& session : new_sessions) {
            // SDD-029: an operator removed this night; discovery must not store it again.
            if (isRemovedNight(removed_nights_, session.session_start)) {
                std::cout << "CPAP: Session " << session.session_prefix
                          << " is on a removed night, skipping" << std::endl;
                continue;
            }

            // #167: Force done ends the waiting, never the fetching. A forced
            // session is still read for what the archive lacks or the card
            // added, so its folder completes; it is skipped below once there
            // is nothing to fetch, and it is never reopened. Skipping it here,
            // before any download, left a night Partial for good when a file
            // of it had not reached the archive yet.
            const bool forced = db_service_->isForceCompleted(device_id_, session.session_start);

            bool exists_in_db = db_service_->sessionExists(device_id_, session.session_start);

            if (!exists_in_db) {
                std::cout << "CPAP: New session " << session.session_prefix
                          << " (not in DB, " << session.total_size_kb << " KB)" << std::endl;

                // SDD-040 D7: the folder is the night when it holds one group;
                // a split folder gets this group staged, or every group would
                // parse the whole folder and store the same night twice. Staged
                // when it is parsed, from what has been downloaded by then: on a
                // card nothing of this group is on disk before fetchNight.
                const bool one_group = folderHasOneGroup(new_sessions, session.date_folder);
                auto storeWhatIsOnDisk = [&]() {
                    const std::string session_dir = parseDirForNight(
                        session, local_base_dir + "/" + session.date_folder, one_group);
                    if (parseAndStoreSession(session_dir, session, parsed_sessions))
                        saved_inline.insert(session.session_start);
                };

                if (fetchNight(session, storeWhatIsOnDisk)) {
                    // The group's parse directory as the download left it.
                    const std::string session_dir = parseDirForNight(
                        session, local_base_dir + "/" + session.date_folder, one_group);
                    auto checkpoint_sizes = checkpointSizes(session);
                    for (const auto& missed : checkpoints_missed_) checkpoint_sizes.erase(missed);
                    db_service_->updateCheckpointFileSizes(device_id_, session.session_start, checkpoint_sizes);
                    // SDD-046: a new session is the night growing.
                    noteNightGrowth(*db_service_, device_id_, session.date_folder,
                                    session.session_start, std::chrono::system_clock::now());
                    downloaded_sessions.push_back({session_dir, session});
                    stored_inline.insert(session.session_start);

                    // The mask, as the card shows it: a new session is growth.
                    if (session.date_folder == current_night)
                        observeCardSession(session, session_dir, nowSeconds());
                } else {
                    std::cerr << "CPAP: Failed to download session " << session.session_prefix << std::endl;
                    // SDD-054 D6: a failed download lists its folder again.
                    folder_watch_[session.date_folder].relist = true;
                    failed_folders.insert(session.date_folder);
                    ++download_failures;
                    card_read_failed = true;
                }
                continue;
            }

            auto db_checkpoint_sizes = db_service_->getCheckpointFileSizes(device_id_, session.session_start);

            const std::map<std::string, int> current_checkpoint_sizes = checkpointSizes(session);

            // SDD-077 D3: the one compare, against the one shape every writer
            // stores. A row written in the old KB shape reads as unchanged once.
            const auto compared = compareCheckpoints(db_checkpoint_sizes, session);
            bool all_unchanged = compared.all_unchanged;
            const bool has_new_files = compared.has_new_files;

            // SDD-011: unchanged is not the same as done. Skipping the download
            // also skips the archive, so a session that goes stable while its
            // files are still missing from disk would strand them there
            // permanently. Ticket 67: the night showed in the dashboard, the
            // folder never appeared, and OSCAR, the zip export and SleepHQ all
            // silently had nothing to read.
            // SDD-040: a source read in place has nowhere to be archived TO,
            // and its files are on disk by definition, which is the question
            // this asks (SDD-011). Without this a local night could never
            // satisfy the settle test and would sit at Live for ever, the
            // defect SDD-037 exists for.
            const bool archived =
                in_place || sessionFilesArchived(session, permanent_archive);
            if (all_unchanged && !in_place) {
                for (const auto& file : current_checkpoint_sizes) {
                    const auto local = (std::filesystem::path(local_base_dir) /
                                        session.date_folder / file.first).string();
                    if (data_source_->needsFullRefresh("DATALOG/" + session.date_folder + "/" + file.first,
                                                       local)) {
                        all_unchanged = false;
                        break;
                    }
                }
            }
            if (forced && all_unchanged && !has_new_files && archived) {
                std::cout << "CPAP: Session " << session.session_prefix
                          << " force_completed and whole, skipping" << std::endl;
                continue;
            }
            // Issue #191: the machine writes a night's CSL and EVE again after
            // its checkpoint files stopped (the morning's block). They are no
            // checkpoint files, so nothing above sees it, while the folder is
            // done only once its copies carry the listed stamps (#164). A copy
            // held under another stamp is fetched: a repair, the session stays
            // as it is. Once per stamp.
            bool sidecar_rewritten = false;
            if (all_unchanged && !has_new_files && archived && !in_place) {
                auto look = [&](const std::vector<std::string>& names) {
                    for (const auto& name : names) {
                        const std::time_t stamp = cardStampFor(session, name);
                        if (stamp == 0 || fileDoneOnRecord(session.date_folder, name)) continue;
                        const auto local = (std::filesystem::path(local_base_dir) /
                                            session.date_folder / name).string();
                        // The working copy, or the archive's when the working
                        // folder is gone (the download then starts from none).
                        const auto kept = (std::filesystem::path(permanent_archive) / "DATALOG" /
                                           session.date_folder / name).string();
                        std::time_t mtime = 0;
                        long long size = 0;
                        if (!fileStat(local.c_str(), mtime, size) &&
                            (permanent_archive.empty() || !fileStat(kept.c_str(), mtime, size)))
                            continue;
                        if (size == 0 || mtime == stamp) continue;
                        auto& tried = sidecar_refetched_at_[session.date_folder + "/" + name];
                        if (tried == stamp) continue;
                        tried = stamp;
                        sidecar_rewritten = true;
                    }
                };
                look(session.csl_files);
                look(session.eve_files);
            }
            if (all_unchanged && !has_new_files && archived && !sidecar_rewritten) {
                // SDD-096 D2: a Sleep Bridge step stored this session, which
                // is why it compares unchanged. Its stream is still running:
                // it ends when its bridge says the mask is off (D3), never
                // because time passed.
                if (heldOpenByItsSteps(session.session_start)) {
                    std::cout << "CPAP: Session " << session.session_prefix
                              << " is being stored by its Sleep Bridge's steps, left open" << std::endl;
                    continue;
                }
                std::cout << "CPAP: Session " << session.session_prefix
                          << " stopped (all checkpoint files unchanged)" << std::endl;

                // SDD-077 D3: a KB-shape row is rewritten in bytes, so it is
                // read by its KB rounding this once and exactly after.
                if (compared.legacy_kb)
                    db_service_->updateCheckpointFileSizes(device_id_, session.session_start,
                                                           current_checkpoint_sizes);

                // markSessionCompleted returns true only the FIRST time
                // (when session_end was not yet set). Returns false if already completed.
                // SDD-043: a night ends where its data ends (SDD-037 D2), not
                // at the moment this pass noticed it. On a card too: one read
                // days late (away, or its history read at install) otherwise
                // ended when it was read.
                bool newly_completed = closeOnStoredSpan(session.session_start);
                if (newly_completed) session_closed = true;

                // SDD-046: the SESSION is closed; the NIGHT is not over until its
                // folder has been quiet for an hour, and announceQuietNights does
                // what used to happen here (SleepHQ, the outcome, the range
                // summaries). One unchanged burst is a minute on a 65 s
                // cycle, so this used to announce a night at every pause in it.
                // The STR is not held for the hour: the machine writes it at
                // mask-off, so it is read on this burst (SDD-053).
                // A night this collector had already closed before the rule
                // existed is recorded as announced, so an upgrade does not
                // announce it a second time.
                noteNightSeen(*db_service_, device_id_, session.date_folder,
                              session.session_start, std::chrono::system_clock::now(),
                              /*already_closed=*/!newly_completed);

                // Issue #57: streamed, the end is known now (mask off on the
                // stream, files stopped), so Home Assistant hears it now.
                publishStreamedSessionEnd(session.session_start);

                std::cout << "   No changes, skipping download" << std::endl;
                continue;
            }

            std::cout << "CPAP: Session " << session.session_prefix
                      << (archived ? " files changed, downloading updates"
                                   : " downloading to repair the archive") << std::endl;

            // SDD-040 D7, as above: staged when parsed, after the download.
            const bool one_group = folderHasOneGroup(new_sessions, session.date_folder);
            auto storeWhatIsOnDisk = [&]() {
                const std::string session_dir = parseDirForNight(
                    session, local_base_dir + "/" + session.date_folder, one_group);
                if (parseAndStoreSession(session_dir, session, parsed_sessions))
                    saved_inline.insert(session.session_start);
            };

            if (fetchNight(session, storeWhatIsOnDisk)) {
                // The group's parse directory as the download left it.
                const std::string session_dir = parseDirForNight(
                    session, local_base_dir + "/" + session.date_folder, one_group);
                auto checkpoint_sizes = checkpointSizes(session);
                for (const auto& missed : checkpoints_missed_) checkpoint_sizes.erase(missed);
                db_service_->updateCheckpointFileSizes(device_id_, session.session_start, checkpoint_sizes);

                // SDD-077 D4: a download that only repaired the archive is not
                // the mask going back on; it stores what it fetched and keeps
                // session_end. D5: growth reopens only in the night the machine
                // is writing.
                // #167: a forced session never grows: what it fetched is stored
                // and it stays completed, as a repair does.
                const bool grew = (!all_unchanged || has_new_files) && !forced;
                const bool in_current_night = session.date_folder == current_night;
                if (grew && in_current_night) {
                    // Session resumed (mask put back on) — clear session_end so
                    // markSessionCompleted() can fire again when it truly stops.
                    db_service_->reopenSession(device_id_, session.session_start);
                    // SDD-046: and the night's hour starts again.
                    noteNightGrowth(*db_service_, device_id_, session.date_folder,
                                    session.session_start, std::chrono::system_clock::now());
                } else if (in_current_night) {
                    // D4: a repair keeps its session_end, so it is not
                    // published as a session in progress either.
                    kept_completed.insert(session.session_start);
                } else {
                    // D5: an older night is repaired and reparsed, and stays
                    // completed, at the end its data now says (SDD-037 D2).
                    kept_completed.insert(session.session_start);
                    const auto parsed = std::find_if(
                        parsed_sessions.begin(), parsed_sessions.end(), [&](const CPAPSession& s) {
                            return s.session_start.has_value() &&
                                   *s.session_start == session.session_start;
                        });
                    if (saved_inline.count(session.session_start) && parsed != parsed_sessions.end())
                        closeWithDataEnd(*db_service_, device_id_, session.session_start, *parsed);
                    std::cout << "CPAP: Session " << session.session_prefix << " is in night "
                              << session.date_folder << ", not the current one ("
                              << current_night << "); stored and kept completed" << std::endl;
                }

                downloaded_sessions.push_back({session_dir, session});
                stored_inline.insert(session.session_start);

                // The mask, as the card shows it: a session that grew. Not a
                // download that only repaired the archive, nor an older night.
                if (grew && in_current_night)
                    observeCardSession(session, session_dir, nowSeconds());
            } else {
                std::cerr << "CPAP: Failed to download session " << session.session_prefix << std::endl;
                // SDD-054 D6: a failed download lists its folder again.
                folder_watch_[session.date_folder].relist = true;
                failed_folders.insert(session.date_folder);
                ++download_failures;
                card_read_failed = true;
            }
        }

        // SDD-054: a folder something was stored from grew, whatever its
        // listing's signature said (a first look, a repaired archive), so it
        // is listed again and settles: tonight, a recent folder, or one of the
        // card's two newest (SDD-010: on a card the machine stopped writing to,
        // the newest nights are old and must still close). NOT an older night
        // the walk back just imported: a fresh card with 300 nights would
        // otherwise list all 300 again on the next burst and three times more
        // at the checkpoints.
        std::set<std::string> newest_two;
        for (auto it = card_folders_.rbegin(); it != card_folders_.rend() && newest_two.size() < 2; ++it)
            newest_two.insert(*it);
        for (const auto& [dir, s] : downloaded_sessions) {
            (void)dir;
            if (s.date_folder != tonight && !newest_two.count(s.date_folder) &&
                !isRecentFolder(s.date_folder, now_s, offset))
                continue;
            // Only on the folder's first look this run, which has no earlier
            // listing to compare with. After that the listing's own signature
            // says whether it grew; a session stored again from files we
            // already hold is not growth.
            const auto was = watch_before.find(s.date_folder);
            if (was == watch_before.end() || was->second.last_listed != 0) continue;
            auto& w = folder_watch_[s.date_folder];
            if (!w.growing) {
                w.growing = true;
                w.last_growth = now_s;
                w.stopped_at = 0;
            }
        }

        // SDD-053: the STR a closing session left on the card, read now rather
        // than at the night's hour. SDD-054 D8: a local folder too, which no
        // longer reads it on every cycle.
        if (session_closed) processSessionSummary();

        // SDD-046: after this burst's growth is recorded, and before the return
        // below, which every burst whose sessions were all unchanged takes.
        announceQuietNights(std::chrono::system_clock::now());

        if (downloaded_sessions.empty()) {
            // SDD-054 D7: an idle burst is not an error. Only a download that
            // was tried and failed is.
            finishPasses();
            if (download_failures > 0) {
                std::cerr << "CPAP: No sessions downloaded successfully" << std::endl;
                return false;
            }
            std::cout << "CPAP: nothing new to download" << std::endl;
            return true;
        }

        auto download_end = std::chrono::steady_clock::now();
        // SDD-041 §3.5: the updater waits while data is still arriving.
        last_data_at_ = download_end.time_since_epoch().count();
        auto download_ms = std::chrono::duration_cast<std::chrono::milliseconds>(download_end - download_start).count();
        std::cout << "CPAP: Downloaded " << downloaded_sessions.size()
                  << " session(s) in " << download_ms << " ms" << std::endl;

        // Archive downloaded files to permanent storage. SDD-011: the path is
        // resolved once above the session loop now, because the loop needs it
        // to decide whether a settled night still has to be fetched.
        //
        // SDD-040 D1: skipped entirely for a source read in place. Its folder
        // IS the card layout OSCAR reads, so mirroring would copy the user's
        // own files onto themselves, and the residual walk would read them to
        // write them back unchanged. SDD-037 D3: "local is already a copy", "would
        // not need to walk on residual since is there already".
        std::set<std::string> date_folders;
        for (const auto& session : new_sessions) {
            date_folders.insert(session.date_folder);
        }
        for (const auto& date_folder : date_folders) {
            if (in_place) break;
            // SDD-002: pull the per-night .crc (and any non-junk metadata) into the
            // temp folder first, so archiveSessionFiles() lands it in the OSCAR layout.
            // SDD-054: from this burst's listing of the folder.
            const auto listed = discover_in.find(date_folder);
            if (listed != discover_in.end())
                downloadDatalogResidue(date_folder, local_base_dir + "/" + date_folder, listed->second);
            archiveSessionFiles(date_folder, local_base_dir, permanent_archive);
        }

        // SDD-002's full-card residue sweep (Identification.*, SETTINGS/,
        // JOURNAL, …) used to run here after every burst that downloaded.
        // SDD-054 runs it with the index (D1) and SETTINGS on its own reasons
        // (D5), above.

        // SDD-054 D9: with this burst's files archived, mark what is done.
        finishPasses();
    }

    // Step 6: Parse and store whatever the loops above staged but did not
    // store inline (local mode). ezShare sessions were handled file by file as
    // they downloaded, so this is a no-op for them.
    auto parse_start = std::chrono::steady_clock::now();
    saved_count += static_cast<int>(saved_inline.size());

    for (const auto& [session_dir, session] : downloaded_sessions) {
        if (stored_inline.count(session.session_start)) continue;
        if (parseAndStoreSession(session_dir, session, parsed_sessions)) {
            saved_count++;
            closeIfSettledLocalNight(session.session_start, parsed_sessions);
        }
    }

    if (parsed_sessions.empty()) {
        std::cerr << "❌ CPAP: No sessions parsed successfully" << std::endl;
        return false;
    }

    auto parse_end = std::chrono::steady_clock::now();
    auto parse_ms = std::chrono::duration_cast<std::chrono::milliseconds>(parse_end - parse_start).count();

    std::cout << "💾 CPAP: Saved " << saved_count << "/" << parsed_sessions.size()
              << " session(s) to database" << std::endl;

    // Step 8: Publish LATEST session to MQTT (most recent by session_start).
    // SDD-077 D4/D5: never a session this burst kept completed; publishing
    // it would say a session is in progress that has ended.
    std::vector<CPAPSession> publishable;
    for (const auto& s : parsed_sessions)
        if (!s.session_start.has_value() || !kept_completed.count(*s.session_start))
            publishable.push_back(s);
    if (!publishable.empty() && data_publisher_) {
        // Find latest session
        auto latest = std::max_element(
            publishable.begin(),
            publishable.end(),
            [](const CPAPSession& a, const CPAPSession& b) {
                if (!a.session_start.has_value()) return true;
                if (!b.session_start.has_value()) return false;
                return a.session_start.value() < b.session_start.value();
            }
        );

        if (latest->session_start.has_value()) publishSessionInProgress(*latest);
    }

    // Step 9: Update device last_seen
    db_service_->updateDeviceLastSeen(device_id_);

    // Cleanup temp symlink dirs (local mode only)
    if (cpap_source_ == "local") {
        std::filesystem::remove_all(std::filesystem::temp_directory_path() / "cpap_local");
    }

    auto cycle_end = std::chrono::steady_clock::now();
    auto cycle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(cycle_end - cycle_start).count();

    std::cout << "\n" << std::string(60, '=') << std::endl;
    std::cout << "CPAP: Burst cycle completed successfully" << std::endl;
    std::cout << "   Processed: " << downloaded_sessions.size() << " sessions" << std::endl;
    std::cout << "   Parsed: " << parsed_sessions.size() << " sessions" << std::endl;
    std::cout << "   Saved to DB: " << saved_count << " sessions" << std::endl;
    std::cout << "   Parse=" << parse_ms << "ms, Total=" << cycle_ms << "ms" << std::endl;
    if (cycle_ms > 60000) {
        std::cout << "   WARNING: Cycle took >" << (cycle_ms/1000) << "s! Consider increasing BURST_INTERVAL" << std::endl;
    }
    std::cout << std::string(60, '=') << std::endl << std::endl;

    return true;
}

/*
 * SDD-040 D7: the directory to parse for one night.
 *
 * EDFParser::parseSession() reads EVERY EDF in the directory it is given and
 * merges them into one session: measured on two real nights, the duration is
 * the sum of their therapy time, the events are the union, the breaths add up.
 * That merge IS the night, which is the unit parsing is about.
 *
 * So a date folder that discovery resolved to ONE group is parsed where it
 * lies, with no copy: on a local source that means the user's own folder is
 * read in place, and on an ez Share the staging directory the download already
 * filled.
 *
 * A folder that genuinely split into several groups is the only case that needs
 * isolation, and it needs it badly: handing the whole folder to each group in
 * turn returns the SAME merged night every time and stores it once per group,
 * double-counting its events. That is live today on the ez Share path and is
 * the thing this rule closes before one cycle inherits it.
 */
std::string BurstCollectorService::parseDirForNight(const SessionFileSet& session,
                                                    const std::string& folder_dir,
                                                    bool folder_has_one_group) {
    if (folder_has_one_group) return folder_dir;

    const std::string staged = (std::filesystem::temp_directory_path() /
                                "cpap_group" /
                                (session.date_folder + "_" + session.session_prefix)).string();
    std::error_code ec;
    std::filesystem::create_directories(staged, ec);
    for (std::filesystem::directory_iterator it(staged, ec), end; !ec && it != end; it.increment(ec))
        std::filesystem::remove(it->path(), ec);

    auto stage = [&](const std::string& filename) {
        const auto src = std::filesystem::path(folder_dir) / filename;
        std::error_code fe;
        if (std::filesystem::exists(src, fe))
            std::filesystem::copy_file(src, std::filesystem::path(staged) / filename,
                                       std::filesystem::copy_options::overwrite_existing, fe);
    };
    for (const auto& f : session.brp_files) stage(f);
    for (const auto& f : session.pld_files) stage(f);
    for (const auto& f : session.sad_files) stage(f);
    for (const auto& f : session.csl_files) stage(f);
    for (const auto& f : session.eve_files) stage(f);

    std::cout << "CPAP: " << session.date_folder << " holds more than one block; parsing "
              << session.session_prefix << " on its own" << std::endl;
    return staged;
}

/// SDD-040 D7: how many groups discovery resolved [date_folder] into, so the
/// caller knows whether the folder IS the night or only part of it.
/*static*/ bool BurstCollectorService::folderHasOneGroup(
    const std::vector<SessionFileSet>& sessions, const std::string& date_folder) {
    int n = 0;
    for (const auto& s : sessions)
        if (s.date_folder == date_folder && ++n > 1) return false;
    return true;
}

/*
 * SDD-038 (#34, support 129): the nights the anchor cannot reach.
 *
 * "Which folders has this database no night for" is one question the burst
 * never asked. It asks for what is NEWER than the newest stored session, so a
 * card holding history the database does not have is invisible: todd3835 kept
 * his database, rebuilt his container, and watched 13 of 16 folders go unread
 * on every cycle for ever.
 *
 * The night key and the folder name are the same string (SDD-029 section 7,
 * checked against a real card), so the comparison is a set difference and no
 * date arithmetic is needed here.
 */
/*
 * SDD-040: is the local folder usable this cycle?
 *
 * SDD-010: re-classified every burst rather than trusted from startup, so a
 * share that mounts late, or a folder corrected in Settings, recovers on its
 * own without a restart. False means nothing is ingested while the setting is
 * wrong; the nights already stored keep rendering and the UI carries the
 * banner.
 */
bool BurstCollectorService::localSourceIsReady() {
    // Issue #59: no folder, and the AirSense 11 is read over Bluetooth. Those
    // nights are imported when their stream ends (importAs11Nights), not by
    // the burst, so there is no card to list and nothing is wrong. Not ready,
    // so the burst reads nothing; said once, not as a fault.
    if (isBluetoothOnly(local_source_dir_,
                        app_config_ && app_config_->airsense11_ble.enabled)) {
        local_layout_ = LocalDirLayout::Unusable;
        if (!bluetooth_only_logged_) {
            std::cout << "CPAP: no card folder set; nights arrive from the AirSense 11 "
                         "over Bluetooth, so no folder is read" << std::endl;
            bluetooth_only_logged_ = true;
        }
        return false;
    }
    bluetooth_only_logged_ = false;
    local_layout_ = classifyLocalDir(local_source_dir_);
    // SDD-084: the SDD-010 check at each collection is the source's.
    health::model().folderChecked(local_layout_ == LocalDirLayout::Root);
    if (local_layout_ != LocalDirLayout::Root) {
        const auto d = local_layout_log_.onFailure(
            localDirProblem(local_layout_, local_source_dir_) + ". " +
            localDirRemedy(local_layout_, local_source_dir_));
        if (d.log) std::cerr << "CPAP: " << d.message << std::endl;
        return false;
    }
    if (const auto rec = local_layout_log_.onSuccess(); rec.log)
        std::cout << "CPAP: local folder " << rec.message << std::endl;
    return true;
}

std::set<std::string> BurstCollectorService::historyCatchUpFolders(
    const std::vector<std::string>& card_folders, size_t cap) {

    if (card_folders.empty() || !db_service_) return {};

    // What the last cycle asked for and did not get. Marked before computing
    // this cycle's set, so a folder that yields nothing is asked for exactly
    // once (D4).
    std::set<std::string> stored;
    {
        const auto p = sql::param(1, db_service_->dbType());
        const std::string q =
            "SELECT DISTINCT " + sql::sleepDay("session_start", db_service_->dbType()) +
            " AS night FROM cpap_sessions WHERE device_id = " + p;
        for (const auto& row : db_service_->executeQuery(q, {device_id_})) {
            std::string night = row["night"].isNull() ? std::string() : row["night"].asString();
            night.erase(std::remove_if(night.begin(), night.end(),
                                       [](unsigned char c) { return !std::isdigit(c); }),
                        night.end());
            if (night.size() >= 8) stored.insert(night.substr(0, 8));
        }
    }

    for (const auto& asked : history_requested_) {
        if (!stored.count(asked)) {
            history_tried_.insert(asked);
            std::cout << "CPAP: " << asked
                      << " yielded no night, not asking for it again this run" << std::endl;
        }
    }
    history_requested_.clear();

    const auto removed = removedNightSet(*db_service_, device_id_);

    std::vector<std::string> missing;
    for (const auto& folder : card_folders) {
        if (stored.count(folder) || removed.count(folder) || history_tried_.count(folder))
            continue;
        missing.push_back(folder);
    }
    std::sort(missing.begin(), missing.end());     // oldest first: the folder name IS the date

    if (missing.empty()) return {};

    const size_t take = (cap == 0) ? missing.size() : std::min(cap, missing.size());
    std::set<std::string> picked(missing.begin(), missing.begin() + static_cast<long>(take));

    // On a small computer a backlog and a night's summary take turns: each
    // takes every core, and together they starved the sync reading tonight
    // (a Raspberry Pi Zero 2 W, 2026-12-08: two summaries beside a backlog
    // took twenty minutes each and the bursts came five minutes apart). The
    // backlog loses nothing by waiting a cycle; tonight is read either way.
    if (one_heavy_job_ && !backlog_turn_) {
        if (run_lock_path_.empty()) run_lock_path_ = summaryRunLockPath(AppConfig::dataDir());
        backlog_turn_ = RunLock::tryTake(run_lock_path_);
        if (!backlog_turn_) {
            std::cout << "CPAP: " << missing.size() << " night(s) on the card are not in the database; "
                      << "a night's summary is being written, so they wait for the next cycle" << std::endl;
            return {};
        }
    }

    std::cout << "CPAP: " << missing.size() << " night(s) on the card are not in the database; "
              << "importing " << picked.size() << " this cycle (" << *picked.begin()
              << " first)" << std::endl;

    history_requested_ = picked;
    return picked;
}

/*
 * SDD-037 D1 (ticket 129): a local folder that is days old is a finished night,
 * and nothing was ever going to close it.
 *
 * The local branch inherited the ezShare contract -- store it open, close it on
 * a LATER cycle once its files stop changing -- without inheriting a way to look
 * at an old night twice: discovery only returns the newest night and the one
 * before it (SessionDiscoveryService, the last_session_start/retain_from
 * anchor), so a first import of 20 nights left 18 of them at night_state "live"
 * forever. Every other bulk path (backfill, the reparse CLI, the card upload)
 * already closes what it saves.
 *
 * The window is 5 days (SDD-037 D1): inside it the checkpoint path still owns the
 * night, because a local folder can be a mounted card or the target of a sync
 * that writes on a lag, and calling that Done mid-night is the worse error.
 * The end comes from the data (D2), never the clock, so 18 nights imported in
 * one pass do not all get the timestamp of the pass.
 */
void BurstCollectorService::closeIfSettledLocalNight(
    const std::chrono::system_clock::time_point& session_start,
    const std::vector<CPAPSession>& parsed_sessions) {

    if (cpap_source_ != "local") return;
    if (!localNightHasSettled(session_start,
                              machine_clocks::nowWall(device_id_, std::chrono::system_clock::now()),
                              kLocalSettledAfter))
        return;

    auto it = std::find_if(parsed_sessions.begin(), parsed_sessions.end(),
                           [&](const CPAPSession& s) {
                               return s.session_start.has_value() &&
                                      s.session_start.value() == session_start;
                           });
    if (it == parsed_sessions.end()) return;

    const auto end = dataEndOf(*it);
    if (!end.has_value()) return;   // nothing the data knows: leave it open

    if (db_service_->markSessionCompletedAt(device_id_, session_start, end.value())) {
        std::cout << "CPAP: Local night settled, closed on its own data" << std::endl;
        if (app_config_ && app_config_->sleephq.auto_on_session) {
            std::ostringstream folder;
            const std::tm tm = wall::fieldsOf(wall::seconds(session_start));   // SDD-074 D4
            folder << std::put_time(&tm, "%Y%m%d");
            SleepHqExportService::getInstance().markDirty(folder.str());
        }
    }
}

int BurstCollectorService::closeSettledOpenNights(std::chrono::system_clock::time_point now) {
    // The sources the burst lists folder by folder. The others close their own.
    if (cpap_source_ != "local" && cpap_source_ != "ezshare" && cpap_source_ != "flashair") return 0;
    if (!db_service_) return 0;
    int closed = 0;
    // The starts are the machine's clock: so is the cutoff (SDD-074 D7).
    const auto machine_now = machine_clocks::nowWall(device_id_, now);
    for (const auto& s : openSessionsStartedBefore(*db_service_, device_id_, machine_now - kLocalSettledAfter)) {
        // Issue #163: a span of 0 closes too, at its start. A block whose BRPs
        // hold only the header has no records, so it ends where it starts, and
        // the sweep is the only close a settled night gets (a folder past its
        // checkpoints is not listed again). Skipping it kept its night Live
        // for good. Still never the clock (SDD-037).
        if (db_service_->markSessionCompletedAt(device_id_, s.start,
                                                s.start + std::chrono::seconds(s.duration_seconds))) {
            ++closed;
        }
    }
    if (closed > 0) {
        std::cout << "CPAP: closed " << closed << " settled night(s) on their own data" << std::endl;
    }
    return closed;
}

void BurstCollectorService::publishSessionInProgress(const CPAPSession& latest) {
    if (!data_publisher_ || !latest.session_start.has_value()) return;
    std::cout << "📡 CPAP: Publishing latest session to MQTT..." << std::endl;

    // Display session summary
    std::cout << "\n" << std::string(60, '-') << std::endl;
    std::cout << "📋 Latest Session Summary:" << std::endl;
    std::cout << std::string(60, '-') << std::endl;
    {
        // Issue #200: the session's times are labels (SDD-074 D4), so
        // they read back as the machine's wall clock in their frame.
        cpapdash::parser::WallClockLabels labels;
        std::cout << latest.toString() << std::endl;
    }
    std::cout << std::string(60, '-') << std::endl;

    data_publisher_->publishSession(latest);
    // In progress again: the next end is said again (issue #57).
    session_end_said_.reset();

    // Also publish nightly aggregated metrics.
    //
    // SDD-008: not for a night already known to be partial. This is the
    // in-progress path, so it normally runs while a night is genuinely
    // live and publishing running metrics is correct; the guard covers
    // the case where a settled, STR-less night gets re-parsed later and
    // would otherwise push its short usage hours into Home Assistant's
    // retained history, which is the thing decision 2 exists to prevent.
    auto metrics = isNightPartial(latest.session_start.value())
                       ? std::nullopt
                       : db_service_->getNightlyMetrics(device_id_, latest.session_start.value());
    if (metrics.has_value()) {
        data_publisher_->publishHistoricalState(metrics.value());
        std::cout << "   Nightly metrics updated (" << metrics.value().usage_hours.value_or(0.0)
                  << "h, AHI " << metrics.value().ahi << ")" << std::endl;
    }

    // Session is always IN_PROGRESS during parsing.
    // Completion (metrics, STR, summary) fires from the checkpoint
    // path when file sizes stop changing between cycles.
    std::cout << "  Session status: in_progress (files still growing)" << std::endl;
}

// ── SDD-096 D2: a Sleep Bridge's step is stored when it lands ────────────────

void BurstCollectorService::noteBridgeStep(const std::string& card_root,
                                           const std::vector<std::string>& written_paths) {
    std::lock_guard<std::mutex> lk(bridge_steps_mu_);
    for (const auto& rel : written_paths) {
        // "DATALOG/<night>/<file>": anything else on the card (the STR, the
        // settings) is the cycle's to read.
        const std::filesystem::path p(rel);
        std::vector<std::string> parts;
        for (const auto& part : p) parts.push_back(part.string());
        if (parts.size() != 3 || parts[0] != "DATALOG") continue;
        bridge_steps_[card_root][parts[1]].insert(parts[2]);
    }
}

bool BurstCollectorService::bridgeFed() const {
    if (cpap_source_ != "local" || local_source_dir_.empty()) return false;
    std::error_code ec;
    const auto dir  = std::filesystem::weakly_canonical(local_source_dir_, ec).string();
    const auto root = (std::filesystem::weakly_canonical(AppConfig::dataDir(), ec) / "sleepbridge").string();
    return dir.size() > root.size() && dir.compare(0, root.size(), root) == 0;
}

bool BurstCollectorService::takeBridgeEvents() {
    storeBridgeSteps();
    // After the steps, so the step that carried the mask-off is stored first.
    if (!bridge_ended_.exchange(false)) return false;
    // The bridge's mask-off closes the sessions its steps were holding open,
    // here and now, at the end of what is stored. Nothing else does this; no
    // time passing does. Not left to the walk: the walk lists "tonight's"
    // folder by this computer's clock, and on a computer in another zone
    // than the machine (a container on UTC) that is the wrong folder for
    // five hours a day, so the session stayed open.
    bool closed = false;
    if (db_service_) {
        for (const auto& [start, folder] : held_open_) {
            const bool newly = closeOnStoredSpan(start);
            closed = closed || newly;
            noteNightSeen(*db_service_, device_id_, folder, start, std::chrono::system_clock::now(),
                          /*already_closed=*/!newly);
            publishStreamedSessionEnd(start);
            if (newly)
                std::cout << "CPAP: Session " << wall::text(start)
                          << " closed at its Sleep Bridge's mask-off" << std::endl;
        }
    }
    held_open_.clear();
    // The STR the machine wrote at this mask-off, as the walk reads it for a
    // session it closes.
    if (closed) processSessionSummary();
    sync_now_requested_.store(true);
    return true;
}

bool BurstCollectorService::heldOpenByItsSteps(
    const std::chrono::system_clock::time_point& session_start) const {
    return held_open_.count(session_start) > 0;
}

int BurstCollectorService::storeBridgeSteps() {
    std::map<std::string, std::map<std::string, std::set<std::string>>> taken;
    {
        std::lock_guard<std::mutex> lk(bridge_steps_mu_);
        taken.swap(bridge_steps_);
    }
    if (taken.empty()) return 0;
    // Only the folder this collector reads, and only the way a cycle would
    // read it (ResMed files in place). Anything else is dropped here and found
    // by the cycle, which stays the net (D5).
    if (cpap_source_ != "local" || !db_service_ || !discovery_service_ || !data_source_ ||
        device_id_.empty() || !data_source_->filesAreInPlace())
        return 0;
    if (prisma_ingestion_ || sefam_ingestion_ || bmc_ingestion_ || philips_ingestion_ ||
        resvent_ingestion_)
        return 0;
    std::error_code ec;
    const auto mine = std::filesystem::weakly_canonical(local_source_dir_, ec);
    int stored = 0;
    try {
        const auto removed = removedNightSet(*db_service_, device_id_);
        for (const auto& [root, folders] : taken) {
            if (std::filesystem::weakly_canonical(root, ec) != mine) continue;
            for (const auto& [folder, written] : folders)
                stored += storeBridgeFolder(folder, written, removed);
        }
        if (stored > 0) db_service_->updateDeviceLastSeen(device_id_);
    } catch (const std::exception& e) {
        // The files are on disk and their sizes were not recorded: the next
        // cycle finds them changed and stores them.
        std::cerr << "CPAP: a Sleep Bridge step was not stored (" << e.what()
                  << "); the next cycle reads it" << std::endl;
    }
    return stored;
}

int BurstCollectorService::storeBridgeFolder(const std::string& date_folder,
                                             const std::set<std::string>& written,
                                             const std::set<std::string>& removed_nights) {
    const auto sessions = discovery_service_->groupSessionsInFolder(date_folder);
    if (sessions.empty()) return 0;
    const bool one_group = folderHasOneGroup(sessions, date_folder);
    const std::string folder_dir =
        (std::filesystem::path(datalogDirFor(data_source_->rootPath())) / date_folder).string();
    const bool in_current_night = date_folder == currentNightFolder(card_folders_, sessions);

    auto wrote = [&](const std::vector<std::string>& names) {
        return std::any_of(names.begin(), names.end(),
                           [&](const std::string& n) { return written.count(n) > 0; });
    };
    int stored = 0;
    std::optional<CPAPSession> latest;
    std::vector<CPAPSession> parsed;
    for (const auto& session : sessions) {
        // Therapy written is the mask on; an EVE or a CSL alone is the
        // machine adding to a session it may have closed (issue #191).
        const bool therapy = wrote(session.brp_files) || wrote(session.pld_files) ||
                             wrote(session.sad_files) || wrote(session.tcv_files);
        const bool sidecar = wrote(session.eve_files) || wrote(session.csl_files);
        if (!therapy && !sidecar) continue;
        if (isRemovedNight(removed_nights, session.session_start)) continue;   // SDD-029
        // #167: a forced session never grows; the cycle repairs it.
        if (db_service_->isForceCompleted(device_id_, session.session_start)) continue;

        const bool existed = db_service_->sessionExists(device_id_, session.session_start);
        if (existed && !sidecar) {
            // A cycle got here first (a step that landed while one ran).
            const auto compared = compareCheckpoints(
                db_service_->getCheckpointFileSizes(device_id_, session.session_start), session);
            if (compared.all_unchanged && !compared.has_new_files) {
                held_open_[session.session_start] = date_folder;
                continue;
            }
        }

        const auto t0 = std::chrono::steady_clock::now();
        const std::string dir = parseDirForNight(session, folder_dir, one_group);
        if (!parseAndStoreSession(dir, session, parsed)) {
            std::cerr << "CPAP: Sleep Bridge step: session " << session.session_prefix
                      << " was not stored; the next cycle reads it" << std::endl;
            continue;
        }
        db_service_->updateCheckpointFileSizes(device_id_, session.session_start,
                                               checkpointSizes(session));
        const auto now = std::chrono::system_clock::now();
        if (!existed) {
            noteNightGrowth(*db_service_, device_id_, date_folder, session.session_start, now);
            // SDD-037: a night days old is closed as it is stored.
            closeIfSettledLocalNight(session.session_start, parsed);
        } else if (therapy && in_current_night) {
            // The mask is on again: the same rule a cycle applies (SDD-077 D5).
            db_service_->reopenSession(device_id_, session.session_start);
            noteNightGrowth(*db_service_, device_id_, date_folder, session.session_start, now);
        }
        if (therapy) held_open_[session.session_start] = date_folder;
        ++stored;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();
        std::cout << "CPAP: Sleep Bridge step: session " << session.session_prefix
                  << (existed ? " stored again" : " stored") << " in " << ms << " ms ("
                  << session.total_size_kb << " KB)" << std::endl;
        if (!therapy || !in_current_night) continue;
        for (const auto& p : parsed) {
            if (!p.session_start.has_value() || *p.session_start != session.session_start) continue;
            if (!latest || *latest->session_start < *p.session_start) latest = p;
        }
    }
    // Home Assistant hears the session in progress as it hears it from a cycle.
    if (latest) publishSessionInProgress(*latest);
    return stored;
}

bool BurstCollectorService::closeOnStoredSpan(const std::chrono::system_clock::time_point& session_start) {
    // The 5 s either side matches the tolerance every backend's close uses.
    for (const auto& s : openSessionsStartedBefore(*db_service_, device_id_,
                                                   session_start + std::chrono::seconds(5))) {
        const auto gap = s.start > session_start ? s.start - session_start : session_start - s.start;
        if (gap <= std::chrono::seconds(5) && s.duration_seconds > 0) {
            return db_service_->markSessionCompletedAt(
                device_id_, session_start, s.start + std::chrono::seconds(s.duration_seconds));
        }
    }
    return db_service_->markSessionCompleted(device_id_, session_start);
}

int BurstCollectorService::announceQuietNights(std::chrono::system_clock::time_point now) {
    if (!db_service_) return 0;
    const auto pending = pendingNights(*db_service_, device_id_);
    if (pending.empty()) return 0;

    // SDD-099 H6: SleepHQ keeps its own quiet window (sleephq.quiet_minutes),
    // not tied to the close: a night is queued once, and the export waits for
    // its folder to be quiet that long, completed or partial. Not a night whose
    // transfer never finished (SDD-046 D3): its files are still arriving.
    if (app_config_ && app_config_->sleephq.auto_on_session) {
        for (const auto& n : pending) {
            if (n.announced > 0) continue;
            const std::chrono::system_clock::time_point start{std::chrono::seconds(n.newest_start)};
            if (!isNightPartial(start))
                SleepHqExportService::getInstance().markDirtyIfNotExported(n.date_folder);
        }
    }

    // SDD-099 H1: a night ends when the machine says so: the STR's last
    // mask-off is the stored end of its newest session (utils/NightEnd.h).
    struct Judged { QuietNight n; NightTail tail; bool ended = false; };
    const auto judge = [&] {
        std::vector<Judged> out;
        for (const auto& n : pending) {
            Judged j{n, {}, false};
            const std::chrono::system_clock::time_point start{std::chrono::seconds(n.newest_start)};
            j.tail = nightTail(*db_service_, device_id_, start);
            const STRDailyRecord* rec = j.tail.found ? strRecordForNight(start) : nullptr;
            j.ended = rec && strEndsNight(*rec, j.tail.end);
            out.push_back(std::move(j));
        }
        return out;
    };
    auto judged = judge();

    // The STR is read when a session closes (SDD-053). A night whose newest
    // session has closed and that the STR held does not end yet is read once
    // more, once per growth: the machine may have written the STR after that
    // read. No clock decides this.
    bool reread = false;
    for (const auto& j : judged) {
        if (j.ended || !j.tail.found || !j.tail.closed) continue;
        auto& seen = str_reread_growth_[j.n.date_folder];
        if (seen != j.n.last_growth) {
            seen   = j.n.last_growth;
            reread = true;
        }
    }
    if (reread) {
        // D2 still holds: read before anything is published, without
        // republishing the previous night on the way.
        announcing_ = true;
        processSessionSummary();
        announcing_ = false;
        judged = judge();
    }

    std::vector<Judged> ended;
    const long long hour_ago = night_quiet::epochOf(now - kNightQuiet);
    for (const auto& j : judged) {
        if (j.ended) { ended.push_back(j); continue; }
        if (j.n.announced > 0 || j.n.last_growth > hour_ago) continue;
        if (!j.tail.found) {
            // Removed since its growth was recorded (SDD-029): nothing to wait for.
            markNightAnnounced(*db_service_, device_id_, j.n.date_folder, now, "");
            continue;
        }
        // H4: an hour quiet and no word from the machine. Partial: its hour has
        // passed and its exports may run, but it is not a completed night, and
        // an STR that ends it later completes it then.
        markNightAnnounced(*db_service_, device_id_, j.n.date_folder, now, kNightPartialSig);
        {
            // SDD-078 D2: its Garmin SpO2 is data, asked for as at a close.
            std::lock_guard<std::mutex> lk(night_closed_mu_);
            for (const auto& f : night_closed_) f(j.n.date_folder);
        }
        std::cout << "CPAP: night " << j.n.date_folder << " had no growth for "
                  << kNightQuiet.count()
                  << " min and the machine has not ended it (no STR mask-off at its end): partial"
                  << std::endl;
    }
    if (ended.empty()) return 0;

    int announced = 0;
    for (std::size_t i = 0; i < ended.size(); ++i) {
        const auto& j = ended[i];
        const std::chrono::system_clock::time_point start{std::chrono::seconds(j.n.newest_start)};
        // The outcome once, for the newest night ended (pending is newest first).
        if (!announceNight(j.n.date_folder, start, now, i == 0,
                           /*garmin_asked=*/j.n.announced > 0))
            continue;
        str_reread_growth_.erase(j.n.date_folder);
        ++announced;
        std::cout << "CPAP: night " << j.n.date_folder
                  << " is over: the STR's mask-off is the end of its data"
                  << (j.n.announced > 0 ? " (it was partial)" : "") << std::endl;
    }
    return announced;
}

bool BurstCollectorService::announceNight(const std::string& date_folder,
                                          std::chrono::system_clock::time_point start,
                                          std::chrono::system_clock::time_point now, bool with_outcome,
                                          bool garmin_asked) {
    // A night removed since its growth was recorded (SDD-029) has nothing
    // to announce; it is still marked, so it is not asked about again.
    const bool exists = db_service_->sessionExists(device_id_, start);
    const STRDailyRecord* rec = exists ? strRecordForNight(start) : nullptr;
    markNightAnnounced(*db_service_, device_id_, date_folder, now, rec ? strSignature(*rec) : "");
    if (!exists) return false;

    // SDD-078 D2: the night's close is when its Garmin SpO2 is asked for
    // (already asked when the night went partial, SDD-099 H4).
    {
        std::lock_guard<std::mutex> lk(night_closed_mu_);
        if (!garmin_asked)
            for (const auto& f : night_closed_) f(date_folder);
        // SDD-099 H5: the machine ended it: a Sleep Bridge stops recording now.
        for (const auto& f : night_ended_) f(local_source_dir_, date_folder);
    }
    // SDD-013 D-701-3: and it landed, with its STR row, which the local
    // sleep model writes its summary from.
    night_landed::announce(date_folder, strRecordForDay(date_folder));

    // SDD-099 H6: SleepHQ keeps its own quiet window and is not sent on the
    // close; queued here only if nothing queued it yet. Not a night whose
    // transfer never finished (SDD-046 D3): its files are still arriving.
    if (app_config_ && app_config_->sleephq.auto_on_session && !isNightPartial(start))
        SleepHqExportService::getInstance().markDirtyIfNotExported(date_folder);

    if (with_outcome && data_publisher_) {
        const bool full = publishNightOutcome(start);
        data_publisher_->publishSessionCompleted();
        if (full) runRangeSummariesIfDue();
    }
    return true;
}

int BurstCollectorService::endAs11Nights(const AirSense11Pull::Result& r,
                                         std::chrono::system_clock::time_point now) {
    // Issue #214: only a Summary that came is a word on any night.
    if (!db_service_ || !r.asked || !r.error.empty()) return 0;
    const auto open = as11OpenNights(*db_service_, device_id_);
    if (open.empty()) return 0;

    As11SummaryWord word;
    word.pulled_at  = as11_open::epochOf(now);
    word.in_therapy = r.in_therapy;
    word.days.insert(r.used_days.begin(), r.used_days.end());

    const std::set<std::string> not_recovered(r.not_recovered.begin(), r.not_recovered.end());
    std::vector<As11OpenNight> ended;
    for (const auto& n : open) {
        const std::chrono::system_clock::time_point start{std::chrono::seconds(n.newest_start)};
        // Issue #212: a night whose stored pages were not read to the end is
        // not over: it stays partial, and the person can ask to recover it.
        if (not_recovered.count(n.date_folder)) {
            std::cout << "AirSense11: night " << n.date_folder
                      << " stays partial: its stored pages were not read to the end" << std::endl;
            continue;
        }
        if (as11NightEnded(n, strDayForSessionStart(start), word)) { ended.push_back(n); continue; }
        std::cout << "AirSense11: night " << n.date_folder << " still in progress ("
                  << (word.in_therapy ? "the machine is in therapy"
                                      : "the machine's Summary does not carry it yet")
                  << ")" << std::endl;
    }
    if (ended.empty()) return 0;

    // The STR once, before anything is published, as announceQuietNights does.
    announcing_ = true;
    processSessionSummary();
    announcing_ = false;

    int announced = 0;
    for (std::size_t i = 0; i < ended.size(); ++i) {
        const auto& n = ended[i];
        const std::chrono::system_clock::time_point start{std::chrono::seconds(n.newest_start)};
        closeAs11Night(*db_service_, device_id_, n.date_folder);
        // The night's row in the quiet ledger, announced at once: a later STR
        // that revises the night republishes it (SDD-046 D4), as for any night.
        noteNightGrowth(*db_service_, device_id_, n.date_folder, start, now);
        // The outcome once, for the newest night ended (ended is oldest first).
        if (!announceNight(n.date_folder, start, now, i + 1 == ended.size())) continue;
        ++announced;
        std::cout << "AirSense11: night " << n.date_folder
                  << " is over: the machine's Summary carries it, out of therapy" << std::endl;
    }
    return announced;
}

bool BurstCollectorService::publishStreamedSessionEnd(
    const std::chrono::system_clock::time_point& session_start) {
    if (!data_publisher_) return false;
    const auto live = liveState();
    if (!live || !live->streamSaidOff()) return false;
    // Said already for this session or a later one (a night of several
    // sessions lists them all on every burst).
    if (session_end_said_ && session_start <= *session_end_said_) return false;
    session_end_said_ = session_start;
    std::cout << "CPAP: session over (the stream saw the mask come off and its files have "
                 "stopped), publishing it completed"
              << std::endl;
    return data_publisher_->publishSessionCompleted();
}

void BurstCollectorService::republishRevisedNight() {
    if (!db_service_ || announcing_) return;
    const auto newest = newestAnnouncedNight(*db_service_, device_id_);
    if (newest.empty()) return;
    const std::chrono::system_clock::time_point start{std::chrono::seconds(newest[0].newest_start)};
    const STRDailyRecord* rec = strRecordForNight(start);
    if (!rec) return;
    const std::string sig = strSignature(*rec);
    if (sig == newest[0].str_sig) return;
    markNightAnnounced(*db_service_, device_id_, newest[0].date_folder,
                       std::chrono::system_clock::now(), sig);
    std::cout << "CPAP: the STR changed night " << newest[0].date_folder
              << ", publishing it again" << std::endl;
    if (data_publisher_) publishNightOutcome(start);
    // SDD-013 D-701-3: the night's data changed, so it is announced again
    // with the STR row that changed it.
    night_landed::announce(newest[0].date_folder, *rec);
}

bool BurstCollectorService::executeBmcBurst() {
    cpapdash::parser::WallClockLabels labels;   // SDD-074 D4
    const auto cycle_start = std::chrono::steady_clock::now();

    // SDD-060: behind an ez Share, bring the copy of the card up to date first.
    // A session only shows on the ez Share once the mask is off, so there is
    // nothing to gain from asking more often than the burst does.
    if (bmc_over_ezshare_) {
        if (!data_source_ || bmc_mirror_dir_.empty()) {
            std::cerr << "CPAP: BMC over "
                      << (data_source_ ? data_source_->sourceName() : std::string("the card"))
                      << " is not ready (no archive folder)" << std::endl;
            return false;
        }
        const auto m = mirrorBmcCard(*data_source_, bmc_mirror_dir_);
        if (!m.ok) {
            std::cerr << "CPAP: Luna card copy failed: " << m.error << std::endl;
            return false;
        }
    }

    // SDD-058 D3, D6: the computed apneas only with the gate open.
    auto read = bmc_ingestion_->readSessions(device_id_, device_name_, computed_events_open_);
    if (!read.ok) {
        std::cerr << "CPAP: " << read.error << std::endl;
        return false;
    }
    std::vector<CardSession> sessions;
    for (auto& s : read.sessions)
        sessions.push_back({std::move(s), -1, computed_events_open_, read.has_event_file});
    storeCardSessions(std::move(sessions), "BMC", cycle_start);
    return true;
}

bool BurstCollectorService::executePhilipsBurst() {
    cpapdash::parser::WallClockLabels labels;   // SDD-074 D4
    const auto cycle_start = std::chrono::steady_clock::now();

    if (philips_over_ezshare_) {
        if (!data_source_ || philips_mirror_dir_.empty()) {
            std::cerr << "CPAP: Philips over ez Share is not ready (no archive folder)" << std::endl;
            return false;
        }
        const auto m = mirrorPhilipsCard(*data_source_, philips_mirror_dir_);
        if (!m.ok) {
            std::cerr << "CPAP: Philips card copy failed: " << m.error << std::endl;
            return false;
        }
        if (m.encrypted) {
            // SDD-080: the copy holds the card as it is; the user's OSCAR reads it.
            if (!philips_encrypted_logged_)
                std::cout << "CPAP: the Philips card is encrypted; its sessions are read through "
                             "OSCAR (Settings > Source)" << std::endl;
            philips_encrypted_logged_ = true;
            oscarCardSeen(philips_mirror_dir_);
            return false;
        }
    }

    auto read = philips_ingestion_->readSessions(device_id_, device_name_);
    if (!read.ok) {
        // An encrypted card is a fact about the card, said once per stretch.
        if (!read.encrypted || !philips_encrypted_logged_) std::cerr << "CPAP: " << read.error << std::endl;
        philips_encrypted_logged_ = read.encrypted;
        // SDD-080: an encrypted card is read through the user's OSCAR.
        if (read.encrypted) oscarCardSeen(oscar::cardRootOf(read.card_dir));
        return false;
    }
    philips_encrypted_logged_ = false;
    std::vector<CardSession> sessions;
    for (auto& s : read.sessions) sessions.push_back({std::move(s.parsed), s.closed ? 1 : 0});
    storeCardSessions(std::move(sessions), "Philips", cycle_start);
    return true;
}

bool BurstCollectorService::executeResventBurst() {
    const auto cycle_start = std::chrono::steady_clock::now();
    auto read = resvent_ingestion_->readSessions(device_id_, device_name_);
    if (!read.ok) {
        if (read.error != resvent_error_logged_) std::cerr << "CPAP: " << read.error << std::endl;
        resvent_error_logged_ = read.error;
        return false;
    }
    resvent_error_logged_.clear();
    for (const auto& p : read.problems)
        std::cerr << "CPAP: Resvent file left out: " << p << std::endl;
    // Nothing on the card changed and nothing waits for the broker: a quiet burst.
    if (read.sessions.empty() && !card_pending_publish_) return true;
    std::vector<CardSession> sessions;
    // The machine writes a session only when it has ended (SDD-095 D3).
    for (auto& s : read.sessions) sessions.push_back({std::move(s), 1});
    storeCardSessions(std::move(sessions), "Resvent", cycle_start);
    return true;
}

void BurstCollectorService::storeCardSessions(std::vector<CardSession> sessions, const char* what,
                                              std::chrono::steady_clock::time_point cycle_start) {
    // D4: every session the database does not hold. A stored one is read again
    // once per process, every one of them (a Luna appends every session to the
    // same files, and a row saved by an older pass can carry a wrong end), then
    // whenever it changed.
    const auto now = std::chrono::steady_clock::now();
    bool live_grew = false;
    int imported = 0, grown = 0;
    // SDD-013 D-701-3: the starts of the sessions this pass stored closed, or
    // closed on their stored span below; their nights landed.
    std::vector<std::chrono::system_clock::time_point> landed;
    // Every session saved by this pass: the nights whose daily row follows.
    std::vector<std::chrono::system_clock::time_point> stored_starts;
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        auto& s = *sessions[i].session;
        const int closed = sessions[i].closed;
        const auto start = *s.session_start;
        if (isRemovedNight(removed_nights_, start)) continue;   // SDD-029

        const long long key =
            std::chrono::duration_cast<std::chrono::seconds>(start.time_since_epoch()).count();

        // A DreamStation 2's Bluetooth night stays the night (Ds2BluetoothNight.h):
        // hms-cpap cannot decrypt its card, so the night it decoded from the
        // machine's Bluetooth is never replaced by a card copy. The card's files
        // stay beside it in the archive, for OSCAR and the backups.
        if (std::strcmp(what, "Philips") == 0 &&
            bluetoothNightHolds(*db_service_, device_id_, start,
                                std::max(start, dataEndOf(s).value_or(start)))) {
            if (ds2_kept_beside_.insert(key).second)
                std::cout << "CPAP: Philips card session at " << wall::text(start)
                          << " kept beside the Bluetooth night, which stays the night" << std::endl;
            continue;
        }
        CardSeen seen_value{s.duration_seconds.value_or(0) * 2 + (closed == 1 ? 1 : 0),
                            s.events.size()};
        const bool is_newest = i + 1 == sessions.size();
        const bool stored = db_service_->sessionExists(device_id_, start);
        // SDD-058 D4, gate open: the set the index would be counted from if
        // the session is not being written now; still live inside the quiet
        // window, it keeps the computed set.
        const bool still_live = key == card_live_start_ && now - card_live_grew_at_ < card_mask_quiet_;
        const auto choose = [&](bool written) {
            return sessions[i].computed
                       ? chooseIndexEvents(sessions[i].card_has_event_file, written || still_live)
                       : IndexEvents::Machine;
        };
        // SDD-058 D2: the newest session started or grew since this process
        // last looked, so the machine is writing it now; never one the card
        // says has ended.
        bool written_now = is_newest && card_first_burst_done_ && !stored;
        if (stored) {
            const auto seen = card_seen_.find(key);
            const bool first_look = seen == card_seen_.end();
            const bool grew = !first_look && seen_value.growth != seen->second.growth;
            const bool changed = first_look || grew || seen_value.events != seen->second.events ||
                                 choose(false) != seen->second.index_from;
            if (!changed) {
                seen_value.index_from = seen->second.index_from;
                card_seen_[key] = seen_value;
                continue;
            }
            // Events alone (a Luna's .evt at the stop) are not the machine
            // writing the session.
            written_now = is_newest && grew;
        }
        if (closed == 1) written_now = false;

        // SDD-058 D4: with the gate open, the set the index is counted from.
        const IndexEvents index_from = choose(written_now);
        seen_value.index_from = index_from;
        if (index_from == IndexEvents::Computed) indexFromComputed(s);

        if (!db_service_->saveSession(s)) {
            std::cerr << "CPAP: " << what << " session could not be saved" << std::endl;
            continue;
        }
        if (sessions[i].computed &&
            !storeComputedEvents(*db_service_, device_id_, start, s.computed_events, index_from))
            std::cerr << "CPAP: " << what << " session's computed events could not be saved"
                      << std::endl;
        if (written_now) {
            // Open while it grows: the night reads live. Closed below, on its
            // own data end, once it stops growing.
            db_service_->reopenSession(device_id_, start);
            card_live_start_ = key;
            card_live_grew_at_ = now;
            live_grew = true;
        } else {
            closeWithDataEnd(*db_service_, device_id_, start, s);   // SDD-037 D2
            if (key == card_live_start_) card_live_start_ = 0;      // the card says it ended
            landed.push_back(start);                                // SDD-013 D-701-3
        }
        card_seen_[key] = seen_value;
        stored_starts.push_back(start);
        if (stored) ++grown; else ++imported;
        // The newest night is the one Home Assistant shows. SDD-077 D5: an
        // older session read again is saved and closed above, never published
        // as one in progress; only the newest may reopen (written_now) or be
        // published.
        if (!is_newest) continue;
        card_pending_publish_ = std::shared_ptr<const CPAPSession>(std::move(sessions[i].session));
        card_pending_is_new_ = !stored;
    }
    card_first_burst_done_ = true;

    // SDD-058 D2: every open session but the one still growing is closed on
    // its stored span: the live one once it has been quiet for the window, the
    // one before it when a new session began, and one an earlier process left
    // open.
    const bool live_quiet = card_live_start_ != 0 && !live_grew &&
                            now - card_live_grew_at_ >= card_mask_quiet_;
    for (const auto& open : openSessionsStartedBefore(
             *db_service_, device_id_,
             machine_clocks::nowWall(device_id_, std::chrono::system_clock::now()) + std::chrono::hours(48))) {
        const long long at =
            std::chrono::duration_cast<std::chrono::seconds>(open.start.time_since_epoch()).count();
        const bool is_live = card_live_start_ != 0 && std::llabs(at - card_live_start_) <= 5;
        if (is_live && !live_quiet) continue;
        if (open.duration_seconds <= 0) continue;   // nothing the data knows (SDD-037)
        if (db_service_->markSessionCompletedAt(device_id_, open.start,
                                                open.start + std::chrono::seconds(open.duration_seconds)))
            landed.push_back(open.start);
        if (is_live) {
            std::cout << "CPAP: the " << what << " session has not grown for "
                      << card_mask_quiet_.count() << " s; closed on its data" << std::endl;
        }
    }
    if (live_quiet) card_live_start_ = 0;

    // No STR on these cards: the daily summary comes from the sessions, for
    // the nights of the ones saved above.
    if (imported + grown > 0) processSessionSummary(stored_starts);
    night_landed::announceStarts(landed);

    if (card_pending_publish_ && data_publisher_ && mqtt_client_ && mqtt_client_->canPublish()) {
        const auto night = std::move(card_pending_publish_);
        // D2: no STR to name the family, so the session does. The parser
        // marks a session whose IPAP exceeds its EPAP as bi-level (mode 2).
        const bool bilevel = night->settings && night->settings->therapy_mode == 2;
        data_publisher_->setMachineFamily(bilevel ? MachineFamily::BiLevel
                                                  : MachineFamily::Unknown);
        data_publisher_->publishSession(*night);
        if (auto metrics = db_service_->getNightlyMetrics(device_id_, *night->session_start)) {
            data_publisher_->publishHistoricalState(*metrics);
            // A grown night is the same night again: no second summary.
            if (card_pending_is_new_ && llm_enabled_ && llm_client_)
                generateAndPublishSummary(*metrics, nullptr, nightOf(*night->session_start));
        }
        data_publisher_->publishSessionCompleted();
    }

    const auto cycle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - cycle_start).count();
    std::cout << "CPAP: " << what << " burst cycle completed in " << cycle_ms << " ms ("
              << sessions.size() << " on the card, " << imported << " imported, "
              << grown << " grown)" << std::endl;
}

void BurstCollectorService::runRequestedRepublish() {
    if (!republish_requested_.exchange(false)) return;
    try {
        republishNewestNight();
    } catch (const std::exception& e) {
        std::cerr << "CPAP: republish after backfill failed: " << e.what() << std::endl;
    }
}

void BurstCollectorService::republishNewestNight() {
    if (!db_service_ || !data_publisher_) return;

    // The STR first, as announceQuietNights does, and with the same guard: a
    // changed STR must not make republishRevisedNight publish the night (and
    // its LLM summary) on the way here.
    announcing_ = true;
    processSessionSummary();
    announcing_ = false;

    std::optional<std::chrono::system_clock::time_point> start;
    const auto newest = newestAnnouncedNight(*db_service_, device_id_);
    if (!newest.empty())
        start = std::chrono::system_clock::time_point{std::chrono::seconds(newest[0].newest_start)};
    else
        start = db_service_->getLastSessionStart(device_id_);
    if (!start) return;

    // SDD-049 D2: a BMC card has no STR to name the family; the stored night's
    // mode does (2, bi-level). An upload reaches Home Assistant this way only,
    // so it cannot wait for a burst to read the card.
    if (cpap_source_ == "bmc") {
        if (const auto night = db_service_->getNightlyMetrics(device_id_, *start))
            data_publisher_->setMachineFamily(night->therapy_mode.value_or(0) == 2
                                                  ? MachineFamily::BiLevel
                                                  : MachineFamily::Unknown);
    }

    std::cout << "CPAP: a backfill saved sessions, publishing the newest night again" << std::endl;
    publishNightOutcome(*start, /*with_summary=*/false);   // D1: no LLM call
}

const STRDailyRecord* BurstCollectorService::strRecordForNight(
    const std::chrono::system_clock::time_point& session_start) const {
    return strRecordOf(strDayForSessionStart(session_start));
}

std::optional<STRDailyRecord> BurstCollectorService::strRecordForDay(
    const std::string& yyyymmdd) const {
    const auto* rec = strRecordOf(yyyymmdd);
    if (!rec) return std::nullopt;
    return *rec;
}

const STRDailyRecord* BurstCollectorService::strRecordOf(const std::string& day) const {
    for (auto it = last_str_records_.rbegin(); it != last_str_records_.rend(); ++it) {
        const std::tm tm = wall::fieldsOf(wall::seconds(it->record_date));   // SDD-074 D4
        char buf[9];
        std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
        if (day == buf) return &*it;
    }
    return nullptr;
}

void BurstCollectorService::runRangeSummariesIfDue() {
    if (!llm_enabled_ || !llm_client_) return;
    // WEEKLY_SUMMARY_DAY: 0=Sun..6=Sat (default 0=Sunday)
    // MONTHLY_SUMMARY_DAY: day of month (default 1)
    auto now_t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm* tm = std::localtime(&now_t);
    int weekly_day = ConfigManager::getInt("WEEKLY_SUMMARY_DAY", 0);
    int monthly_day = ConfigManager::getInt("MONTHLY_SUMMARY_DAY", 1);
    if (tm->tm_wday == weekly_day) generateRangeSummary(SummaryPeriod::WEEKLY);
    if (tm->tm_mday == monthly_day) generateRangeSummary(SummaryPeriod::MONTHLY);
}

bool BurstCollectorService::parseAndStoreSession(
    const std::string& session_dir,
    const SessionFileSet& session,
    std::vector<CPAPSession>& parsed_sessions) {

    const auto session_start = session.session_start;
    std::cout << "📊 CPAP: Parsing session from " << session_dir << "..." << std::endl;

    // Pass filename timestamp to parser (DB lookup key). SDD-074 D4: labels.
    auto parsed = [&] {
        cpapdash::parser::WallClockLabels labels;
        return EDFParser::parseSession(session_dir, device_id_, device_name_, session_start);
    }();
    if (!parsed) {
        std::cerr << "⚠️  CPAP: Failed to parse session from " << session_dir << std::endl;
        return false;
    }

    // SDD-047: the directory holds the day's EVEs; keep this stretch's events.
    keepOwnEvents(*parsed, session);

    // Set file path references (pointing to permanent archive). Issue #126:
    // the folder the files are in, never the calendar date of the start. The
    // card's folders run noon to noon, so a night that starts after midnight
    // is in the folder of the day before, and a path built from its start
    // pointed at no file and was deleted by a reparse of the next date.
    std::string date_folder = session.date_folder;
    if (date_folder.empty()) {
        const std::tm start_tm = wall::fieldsOf(wall::seconds(session_start));
        std::ostringstream date_oss;
        date_oss << std::put_time(&start_tm, "%Y%m%d");
        date_folder = date_oss.str();
    }

    // Store RELATIVE paths in database (DATALOG/20250721/filename.edf)
    // This makes paths portable between different storage locations
    std::string relative_path_base = "DATALOG/" + date_folder + "/";

    // Set file paths (first file of each type) AND record the full set.
    // The columns hold one path per kind; cpap_session_files holds every
    // file the night is made of, which is what a merged session needs
    // and what the SleepHQ export reads. See SDD-014.
    const auto file_refs = recordSessionFiles(session_dir, relative_path_base, *parsed, kSourceCard);

    // One entry per session: a re-parse after the next file replaces the
    // earlier picture of the same night rather than sitting beside it.
    auto same_session = std::find_if(parsed_sessions.begin(), parsed_sessions.end(),
        [&](const CPAPSession& s) {
            return s.session_start.has_value() && *s.session_start == session_start;
        });
    if (same_session != parsed_sessions.end()) {
        *same_session = *parsed;
    } else {
        parsed_sessions.push_back(*parsed);  // Dereference unique_ptr and copy
    }
    std::cout << "✅ CPAP: Parsed session successfully" << std::endl;

    if (!db_service_->saveSession(*parsed)) {
        std::cerr << "⚠️  CPAP: Failed to save session to DB" << std::endl;
        return false;
    }
    db_service_->replaceSessionFiles(device_id_, session_start, file_refs);
    std::cout << "💾 CPAP: Saved session " << date_folder << " to database" << std::endl;

    // SDD-057 D5, SDD-077 D2: the card wins the stretch it carries. A copy
    // built from a Bluetooth stream of the same therapy (overlapping in time;
    // the machine may cut its card files where the stream had one) is
    // replaced by this row. The collector and a local folder both save here.
    // It re-derives the night of each row it removes.
    As11NightImport::replaceConstructedFiles(
        *db_service_, device_id_, session_start, dataEndOf(*parsed).value_or(session_start));
    // This session's night, and the night of each row removed just below.
    std::vector<std::chrono::system_clock::time_point> changed{session_start};

    // Issue #188: a row starting at one of this session's later checkpoint
    // files is the same data, stored when the folder grouped as two stretches.
    // This session holds those files now, so that row goes.
    for (const auto& at : SessionDiscoveryService::laterCheckpointStarts(session)) {
        if (!db_service_->sessionExists(device_id_, at)) continue;
        if (!As11NightImport::deleteSessionAt(*db_service_, device_id_, at)) continue;
        // Found within a few seconds of `at`, deleted at `at` exactly: a row
        // still there was not this one, and nothing was replaced.
        if (db_service_->sessionExists(device_id_, at)) continue;
        changed.push_back(at);
        std::cout << "CPAP: " << session.session_prefix
                  << " now holds a stretch stored as a session of its own: that row is removed" << std::endl;
    }

    // SDD-026: the night's row in cpap_daily_summary is ours wherever the
    // night has sessions, so every save re-derives it. Per session, so the
    // dashboard follows the sessions list as it fills (issue #16 was a full
    // session list behind a blank dashboard). Only this night changed, and
    // the night a replaced copy stood in when that was another one: never
    // every night of the history.
    db_service_->aggregateDailySummaryForNights(device_id_, changed);

    return true;
}

void BurstCollectorService::runLoop() {
    std::cout << "🔁 BurstCollectorService worker thread started" << std::endl;

    // SDD-032 D2 (ticket 127): once, before the first burst, repair the record
    // count of every ResMed signal file already in the archive the burst
    // writes, so a history pulled with stale headers reads whole in OSCAR
    // without downloading anything again. Never a card read in place (local
    // mode, a Löwenstein or Sefam folder): that is the user's, not ours.
    try {
        const bool reads_card_in_place = !local_source_dir_.empty() || prisma_ingestion_ ||
                                         bmc_ingestion_ || philips_ingestion_ ||
                                         resvent_ingestion_ ||
                                         (sefam_ingestion_ && !sefam_over_ezshare_);
        if (!reads_card_in_place) {
            const std::string archive = ConfigManager::get(
                "CPAP_ARCHIVE_DIR",
                (std::filesystem::path(hms_cpap::AppConfig::dataDir()) / "cpap_data").string());
            const auto r = sweepArchiveSignalEdfs(archive);
            if (r.checked > 0)
                std::cout << "CPAP: EDF record counts: " << r.checked
                          << " ResMed signal file(s) in " << archive << ", " << r.repaired
                          << " repaired (SDD-032)" << std::endl;
        }
    } catch (const std::exception& e) {
        std::cerr << "CPAP: EDF record-count sweep failed: " << e.what() << std::endl;
    }

    // Issue #126: before 7.3.1 a night that started after midnight was stored
    // under the next day's folder, a path where none of its files is. Put
    // right against the archive and a card read in place, before the first
    // burst. Paths only; a second run finds nothing to change.
    try {
        if (db_service_) {
            std::set<std::string> roots = {ConfigManager::get(
                "CPAP_ARCHIVE_DIR",
                (std::filesystem::path(hms_cpap::AppConfig::dataDir()) / "cpap_data").string())};
            if (!local_source_dir_.empty())
                roots.insert(std::filesystem::path(datalogDirFor(local_source_dir_))
                                 .parent_path()
                                 .string());
            for (const auto& root : roots) {
                const auto r = misfiled_paths::repair(*db_service_, device_id_, root);
                if (r.file_rows + r.session_paths > 0)
                    std::cout << "CPAP: " << r.file_rows << " file row(s) and " << r.session_paths
                              << " session path(s) put under the folder their files are in "
                                 "(issue #126)" << std::endl;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "CPAP: stored path repair failed: " << e.what() << std::endl;
    }

    // SDD-057 D9: the Bluetooth nights already on disk that the database does
    // not hold (a night streamed while hms-cpap was down, or before this
    // import existed), before the first burst.
    importAs11Nights();

    while (running_) {
        // Hot-reload config if changed via web UI
        reloadConfig();

        // Execute burst cycle. Never let an exception escape: this is a
        // std::thread body, so anything uncaught calls std::terminate and
        // takes the whole service down (incident 2026-07-17: an unreadable
        // DATALOG folder crash-looped the container this way). A failed
        // cycle logs and retries on the normal schedule.
        // SDD-005: consume any pending sync-now BEFORE the cycle, and bracket
        // the cycle with cycle_in_flight_. A request landing between these two
        // lines is the one race worth naming: it clears, then sees the flag set
        // and reports AlreadyRunning, so the caller is told a sync is happening
        // rather than being promised a second one.
        // SDD-054 D6: a Sync now is also a reason to list everything recent.
        // SDD-096 D2: the steps that landed first, so the cycle a step woke
        // finds their sessions stored and does not parse them a second time.
        // D3: and a mask-off, which asks for this cycle.
        takeBridgeEvents();
        const bool asked = sync_now_requested_.exchange(false);
        if (asked) sync_now_taken_ = true;
        // SDD-096: a Sleep Bridge's card is walked when something happened,
        // never because the clock came round. The first cycle after a start
        // always walks (walk_this_cycle_ starts true).
        if (cycles_run_ > 0) walk_this_cycle_ = asked;
        ++cycles_run_;
        // Settings, "Recompute every night's summary": here, between cycles,
        // on the one thread that writes nights.
        rederiveDailySummaryIfAsked();
        cycle_in_flight_.store(true);

        try {
            executeBurstCycle();
        } catch (const std::exception& e) {
            std::cerr << "CPAP: ❌ Burst cycle failed: " << e.what()
                      << " — will retry next cycle" << std::endl;
        } catch (...) {
            std::cerr << "CPAP: ❌ Burst cycle failed with unknown error"
                      << " — will retry next cycle" << std::endl;
        }
        cycle_in_flight_.store(false);

        // Issue #96: a page open on the dashboard learns a night went live
        // (or settled) from this burst, not from being reloaded.
        try {
            tellLiveNight();
        } catch (...) {}

        // SDD-084: a burst's end is when the newest night's state, and the
        // pairing of a machine read over this host's Bluetooth, are looked at.
        try {
            health::model().nightEvent();
            if (app_config_ && app_config_->airsense11_ble.enabled) {
                if (auto p = getAirSense11Pairing()) health::model().bluetoothPaired(p->paired());
            } else if (app_config_ && app_config_->ds2_ble.enabled) {
                if (auto d = getDs2Reader()) health::model().bluetoothPaired(d->paired());
            } else if (app_config_ && app_config_->prisma_ble.enabled) {   // SDD-085
                if (auto p = getPrismaReader()) health::model().bluetoothPaired(p->paired());
            }
        } catch (...) {}

        // The card's mask off (no growth for long enough), and the live
        // state's own settling after a start. On the burst, no timer.
        cardMaskTick(nowSeconds());

        // SleepHQ: nights we could NOT parse must still reach SleepHQ.
        //
        // markDirty() only fires on a newly-completed SESSION, so a date folder
        // whose EDFs are on disk but which our parser rejected was silently never
        // exported — even though SleepHQ parses independently and handles it fine.
        // hms-cpapdash-api hit exactly this (6bc1a2a) and fixed it with a storage
        // disk-walk for sessionless dates; this is the same idea against our
        // archive. Duplicate uploads are prevented by the exported_ snapshot guard
        // inside markDirty(), so a night that later parses is not shipped twice.
        if (app_config_ && app_config_->sleephq.auto_on_session)
            markUnparsedNightsForExport();

        // SleepHQ debounced export — after the cycle so the archive is settled.
        if (app_config_ && app_config_->sleephq.auto_on_session) {
            SleepHqExportService::getInstance().sweep();
        }

        // SDD-004: republish supply wear to Home Assistant. hms-cpap is self-hosted
        // and has no push infrastructure, so these HA entities ARE the reminder
        // mechanism. Reusing the burst cycle means no extra scheduler; wear only
        // changes on a day boundary, so once a cycle is far more often than needed.
        if (db_service_ && mqtt_client_) {
            SupplyPublisher publisher(
                [this](const std::string& topic, const std::string& payload, bool retain) {
                    return mqtt_client_->publish(topic, payload, 1, retain);
                },
                device_id_, haDeviceName());
            // A fresh publisher is built every cycle, so the crossing ledger MUST
            // be on disk — in-process state would make every cycle look like a
            // first sighting and re-fire the same "overdue" event forever.
            publisher.setLedger(
                SupplyPublisher::fileLedger(AppConfig::dataDir() + "/supply_events.json"));
            auto r = publisher.publishFromDatabase(
                *db_service_, static_cast<long long>(std::time(nullptr)));
            if (r.published && !r.all_ok)
                std::cerr << "SupplyPublisher: some MQTT messages were rejected" << std::endl;
        }

        // SDD-007: republish cleaning schedules alongside supplies. Same cycle,
        // same reasoning: no phone and no planner here, so HA entities ARE the
        // reminder. This publishes STATE only; when to nudge is an automation
        // the user owns, which is deliberately less than the cloud SDD does and
        // strictly more flexible for a household that already runs HA.
        //
        // No ledger, unlike supplies. Cleaning has no edge-triggered events to
        // de-duplicate across restarts: a task is due or it is not, and the
        // retained level state answers that on its own.
        if (db_service_ && mqtt_client_) {
            CleaningPublisher cleaner(
                [this](const std::string& topic, const std::string& payload, bool retain) {
                    return mqtt_client_->publish(topic, payload, 1, retain);
                },
                device_id_, haDeviceName());
            auto cr = cleaner.publishFromDatabase(
                *db_service_, static_cast<long long>(std::time(nullptr)));
            if (cr.published && !cr.all_ok)
                std::cerr << "CleaningPublisher: some MQTT messages were rejected" << std::endl;
        }

        // SDD-004: opt-in cloud mirror. sweep() is a no-op unless auto_sync is on
        // AND something was marked dirty, so a user who never enables it pays
        // nothing here and local remains the source of truth either way.
        if (cpapdash_sync_) {
            cpapdash_sync_->sweep();
        }

        // SDD-020: opt-in myAir pull. sweep() returns immediately unless myAir is
        // configured AND poll_minutes has elapsed, so a user who never enables it
        // pays nothing here, and an enabled one talks to ResMed once an hour
        // rather than once a burst.
        if (myair_) {
            myair_->sweep();
        }

        // Process any pending range summary requests (queued by MQTT callbacks).
        // Must run on the worker thread because pqxx is not thread-safe.
        if (int days = pending_weekly_days_.exchange(0); days > 0) {
            generateRangeSummary(SummaryPeriod::WEEKLY, days);
        }
        if (int days = pending_monthly_days_.exchange(0); days > 0) {
            generateRangeSummary(SummaryPeriod::MONTHLY, days);
        }

        // SDD-048: a backfill (another thread) asked for the newest night.
        runRequestedRepublish();

        // Wait for next cycle
        auto next_cycle = std::chrono::system_clock::now() + std::chrono::seconds(burst_interval_seconds_);
        std::time_t next_time = std::chrono::system_clock::to_time_t(next_cycle);

        // SDD-096: a Sleep Bridge's card has no next cycle to announce: it is
        // read when the bridge says something.
        if (!bridgeFed())
            std::cout << "⏰ CPAP: Next burst cycle at "
                      << std::put_time(std::localtime(&next_time), "%Y-%m-%d %H:%M:%S")
                      << std::endl;

        // Sleep in small intervals to allow clean shutdown
        auto sleep_start = std::chrono::system_clock::now();
        while (running_) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now() - sleep_start
            ).count();

            if (elapsed >= burst_interval_seconds_) {
                break;
            }

            // SDD-096 D2: a Sleep Bridge's step, stored within this second.
            // Before the sync-now check: the step asked for a cycle as well,
            // and this is what lets that cycle find the session already there.
            // D3: a mask-off asks for the cycle that closes the session.
            takeBridgeEvents();

            // SDD-005: the tray's "Sync Now" lands here. The existing 1s tick
            // is what makes this cheap — no condition variable needed, worst
            // case latency is one second.
            if (sync_now_requested_.load()) {
                std::cout << "⚡ CPAP: sync-now requested, cutting the wait short"
                          << std::endl;
                break;
            }

            // A Settings save applies within a second rather than at the next
            // burst: the AirSense 11 pairing (SDD-057) needs its client to
            // exist right after the switch is saved. Same thread, same
            // reloadConfig() the loop top runs; it does nothing when clean.
            reloadConfig();

            // SDD-057 D9: the night's files are complete: it is a session now,
            // in progress until a Summary says it is over (issue #214). Before
            // the Summary below, so that Summary is one taken after the night
            // last grew, which is the only kind that can end it.
            if (as11_import_due_.exchange(false)) importAs11Nights();
            // SDD-057: a night's Bluetooth stream ended; its Summary day now.
            // The same flag is a person's "Pull the summary now" (SDD-062).
            if (as11_summary_due_.exchange(false) && airsense11_pull_) {
                try {
                    applyAs11ReachBack();   // issue #212
                    const auto r = airsense11_pull_->pullNow();
                    afterAs11Pull(r);
                    std::cout << "AirSense11: a pull out of turn, " << r.written << " day(s) written"
                              << (r.error.empty() ? "" : " (" + r.error + ")") << std::endl;
                } catch (const std::exception& e) {
                    std::cerr << "AirSense11: after-night pull failed (non-fatal): " << e.what() << std::endl;
                }
            }
            // #108: "Pair a different machine", then the machine the pairing
            // belongs to, into the config. In that order: a pairing made
            // right after the forget is saved, not forgotten.
            if (as11_forget_machine_due_.exchange(false)) forgetAs11MachineNow();
            if (as11_machine_due_.exchange(false)) saveAs11Machine();

            // SDD-064: a night ended somewhere: the DreamStation 2 is read;
            // and the nights a read stored are imported.
            ds2OnNightEnded();
            ds2DailyCheck(std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::system_clock::now().time_since_epoch()).count());
            if (ds2_import_due_.exchange(false)) importDs2Nights();
            // SDD-085 D2: the same rule asks the prisma reader for its read.
            prismaOnNightEnded();
            if (prisma_import_due_.exchange(false)) importPrismaNights();
            prismaDailyCheck(std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch()).count());
            // SDD-080: OSCAR's read stored sessions; the newest is published.
            if (oscar_publish_due_.exchange(false)) publishOscarNight();

            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    std::cout << "🔁 BurstCollectorService worker thread stopped" << std::endl;
}

// ─── LLM Summary ────────────────────────────────────────────────────────────

// --- Range summaries (weekly / monthly) ---
//
// Flow:
//   1. Query DB for per-night metrics over the last N days
//   2. Format each night into a concise line + compute period averages
//   3. Build a period-specific LLM prompt
//   4. Call LLM and publish result to cpap/{device}/weekly|monthly/summary

void BurstCollectorService::generateRangeSummary(SummaryPeriod period, int days_override) {
    int days_back = days_override > 0 ? days_override
                  : (period == SummaryPeriod::WEEKLY) ? 7 : 30;
    std::string period_str = (period == SummaryPeriod::WEEKLY) ? "weekly" : "monthly";

    std::cout << "LLM: Generating " << period_str << " summary ("
              << days_back << " days)..." << std::endl;

    if (!db_service_) {
        std::cerr << "LLM: DB service not available for " << period_str << " summary" << std::endl;
        return;
    }

    std::cout << "LLM: Calling getMetricsForDateRange..." << std::endl;
    auto nights = db_service_->getMetricsForDateRange(device_id_, days_back);
    std::cout << "LLM: Got " << nights.size() << " nights from DB" << std::endl;

    // SDD-008 decision 5: a partial night's usage hours are SHORT, not unknown.
    // Averaging one in can report someone below the 4-hour threshold on a night
    // they actually met it, which for a product used to demonstrate compliance
    // is the worst error available. The night stays visible and badged in the
    // sessions list; it just does not get a vote in the aggregate.
    //
    // sleep_day here is date(session_start, '-12 hours'), which is the SAME noon
    // rule the ledger's str_day uses, so these keys compare directly.
    {
        std::set<std::string> partial_days;
        const auto hours = nightHourStates(*db_service_, device_id_);
        for (const auto& f : db_service_->listSyncFolders()) {
            if (nightState(f, nightHourPassed(hours, f.date_folder)) == NightState::Partial &&
                !f.str_day.empty())
                partial_days.insert(f.str_day);
        }
        if (!partial_days.empty()) {
            const size_t before = nights.size();
            nights.erase(std::remove_if(nights.begin(), nights.end(),
                [&](const SessionMetrics& m) {
                    std::string key = m.sleep_day;   // "YYYY-MM-DD" -> "YYYYMMDD"
                    key.erase(std::remove(key.begin(), key.end(), '-'), key.end());
                    return partial_days.count(key) > 0;
                }), nights.end());
            if (nights.size() != before) {
                std::cout << "LLM: excluded " << (before - nights.size())
                          << " partial night(s) from the " << period_str
                          << " aggregate" << std::endl;
            }
        }
    }

    // SDD-106 D4: the nights only the machine's STR holds count too.
    auto str_only = night_facts::strOnlyNights(*db_service_, device_id_,
                                               night_facts::sleepDayDaysAgo(days_back),
                                               night_facts::sleepDayDaysAgo(0));
    if (!str_only.empty())
        std::cout << "LLM: " << str_only.size() << " summary-only night(s) from the STR in the "
                  << period_str << " range" << std::endl;

    if (nights.empty() && str_only.empty()) {
        std::cerr << "LLM: No data for " << period_str << " summary" << std::endl;
        return;
    }

    std::string metrics_str = buildRangeMetricsString(nights, period, str_only);

    // Period-specific prompt — the LLM sees all the per-night data and averages.
    // SDD-072 D2: the assessment is asked for only where the data gives an
    // AHI (SDD-024); the rules ride in metrics_str.
    std::string prompt;
    if (period == SummaryPeriod::WEEKLY) {
        prompt =
            "You are a CPAP therapy analyst. Summarize this week of CPAP data "
            "using this exact markdown structure:\n\n"
            "**Overall Trends**\n"
            "* Average AHI, with an assessment (good/moderate/elevated) ONLY if "
            "the data gives an AHI\n"
            "* Average usage hours/night and total hours\n"
            "* Leak control assessment\n\n"
            "**Night-by-Night Highlights**\n"
            "* Best night: date and AHI\n"
            "* Worst night: date and AHI\n"
            "* Flag any concerning nights with reasons\n\n"
            "**Recommendations**\n"
            "* 1-2 actionable suggestions based on trends\n\n"
            "Use bullet points with * prefix. Keep it concise.\n\n"
            + metrics_str;
    } else {
        prompt =
            "You are a CPAP therapy analyst. Summarize this month of CPAP data "
            "using this exact markdown structure:\n\n"
            "**Overall Trends**\n"
            "* Average AHI, with an assessment (good/moderate/elevated) ONLY if "
            "the data gives an AHI\n"
            "* Average usage hours/night and total hours\n"
            "* Leak control assessment\n\n"
            "**First Half vs Second Half**\n"
            "* Compare AHI averages between first and second half of the month\n"
            "* Compare usage compliance between halves\n\n"
            "**Patterns and Recommendations**\n"
            "* Weekday vs weekend differences (if any)\n"
            "* Best and worst nights with dates and AHI values\n"
            "* 2-3 actionable recommendations\n\n"
            "Use bullet points with * prefix. Keep it concise.\n\n"
            + metrics_str;
    }

    auto summary = llm_client_->generate(prompt);
    if (!summary) {
        std::cerr << "LLM: " << period_str << " summary generation failed" << std::endl;
        return;
    }
    summary = groundSummary(*summary, prompt, *llm_client_, period_str);   // SDD-072 D3

    std::cout << "LLM: " << period_str << " summary generated ("
              << summary->size() << " chars)" << std::endl;

    if (data_publisher_) {
        data_publisher_->publishRangeSummary(period, summary.value());
    }

    // Save to DB for future UI
    if (db_service_ && (!nights.empty() || !str_only.empty())) {
        double total_ahi = 0, total_hours = 0;
        int compliant = 0;
        std::string first, last;
        const auto span = [&](const std::string& day) {
            if (day.empty()) return;
            if (first.empty() || day < first) first = day;
            if (last.empty() || day > last) last = day;
        };
        for (const auto& n : nights) {
            total_ahi += n.ahi;
            total_hours += n.usage_hours.value_or(0.0);
            if (n.usage_hours.value_or(0.0) >= 4.0) compliant++;
            span(n.sleep_day);
        }
        // SDD-106 D4, Q2: a night the machine's STR holds counts as a session
        // night does, its index the machine's own.
        for (const auto& n : str_only) {
            total_ahi += n.index;
            total_hours += n.usage_hours.value_or(0.0);
            if (n.usage_hours.value_or(0.0) >= 4.0) compliant++;
            span(n.sleep_day);
        }
        int count = static_cast<int>(nights.size() + str_only.size());
        db_service_->saveSummary(
            device_id_, period_str,
            first,
            last,
            count,
            total_ahi / count,
            total_hours / count,
            100.0 * compliant / count,
            summary.value());
        liveChanged("night", {{"device_id", device_id_}});   // SDD-092: a range summary
    }
}

std::string BurstCollectorService::buildRangeMetricsString(
    const std::vector<SessionMetrics>& nights, SummaryPeriod period,
    std::vector<NightFacts> str_only) const {

    // SDD-072 D1: the nights' facts, rendered once by the shared renderer.
    // SDD-106 D4: with the nights only the machine's STR holds, in date order.
    std::vector<NightFacts> facts;
    facts.reserve(nights.size() + str_only.size());
    for (const auto& n : nights) {
        facts.push_back(NightFacts::from(n));
        if (facts.back().sleep_day.empty()) facts.back().sleep_day = n.sleep_day;
    }
    for (auto& n : str_only) facts.push_back(std::move(n));
    std::stable_sort(facts.begin(), facts.end(),
                     [](const NightFacts& a, const NightFacts& b) { return a.sleep_day < b.sleep_day; });

    std::optional<RangeOximetryFacts> oxi;
    if (db_service_ && !facts.empty())
        oxi = night_facts::oximetryForRange(*db_service_, facts.front().sleep_day,
                                            facts.back().sleep_day);
    return night_facts::renderRange(
        facts, period == SummaryPeriod::WEEKLY ? "Weekly" : "Monthly", oxi);
}

// --- Daily summary (single night) ---

std::string BurstCollectorService::resolveSleepDay(
    const std::string& requested, std::chrono::system_clock::time_point now) {
    if (!requested.empty()) return requested;
    // [now] is the machine's clock now, a label (SDD-074 D7).
    const std::tm tm = wall::fieldsOf(wall::seconds(now - std::chrono::hours(12)));
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d");
    return oss.str();
}

void BurstCollectorService::generateAndPublishSummary(const SessionMetrics& metrics,
                                                       const STRDailyRecord* str_record,
                                                       const std::string& requested_sleep_day) {
    std::cout << "LLM: Generating session summary..." << std::endl;

    // The night this summary is FOR (see the saveSummary comment below); the
    // O2 Ring block in the metrics reads the same night, not today's.
    const std::string sleep_day = resolveSleepDay(
        requested_sleep_day, machine_clocks::nowWall(device_id_, std::chrono::system_clock::now()));

    std::string metrics_str = buildMetricsString(metrics, str_record, sleep_day);
    std::string prompt_source;
    const std::string prompt_template = summaryPromptTemplate(app_config_, &prompt_source);
    std::cout << "LLM: prompt: " << prompt_source << std::endl;
    std::string prompt = hms::LLMClient::substituteTemplate(
        prompt_template, {{"metrics", metrics_str}});

    auto summary = llm_client_->generate(prompt);
    if (!summary) {
        std::cerr << "LLM: Summary generation failed (non-fatal)" << std::endl;
        return;
    }
    summary = groundSummary(*summary, prompt, *llm_client_, "daily");   // SDD-072 D3

    std::cout << "LLM: Summary generated (" << summary->size() << " chars)" << std::endl;

    if (data_publisher_) {
        data_publisher_->publishSessionSummary(summary.value());
    }

    // Save to DB for future UI
    if (db_service_) {
        // The night this summary is FOR.
        //
        // When the caller named a date, that is the answer. Only fall back to
        // now()-12h for the automatic end-of-night path, where "the night that
        // just ended" IS today minus twelve hours. Without the parameter, asking
        // for 2026-08-12 on the 13th filed the result under the 13th, so a
        // historical summary overwrote today's row and could never be found
        // under its own date. Issue 24. (sleep_day is resolved above.)
        double hours = metrics.usage_hours.value_or(0.0);
        double compliance = (hours >= 4.0) ? 100.0 : 0.0;
        db_service_->saveSummary(
            device_id_, "daily", sleep_day, sleep_day,
            1, metrics.ahi, hours, compliance, summary.value());
        liveChanged("night", {{"device_id", device_id_}, {"date", sleep_day}});   // SDD-092
        // SDD-082 D-082-7: the full night replaces what its daily record gave.
        if (const int n = daily_only::dropSummaryOnly(*db_service_, device_id_, sleep_day); n > 0)
            std::cout << "LLM: " << sleep_day << "'s summary-only summary replaced by the full night's"
                      << std::endl;

        // Publish O2Ring session-level summary (avg_spo2, avg_hr) as retained MQTT topics
        if (data_publisher_) {
            // Convert sleep_day (YYYY-MM-DD) to YYYYMMDD for getOximetrySummary
            std::string date_compact = sleep_day.substr(0, 4)
                                     + sleep_day.substr(5, 2)
                                     + sleep_day.substr(8, 2);
            data_publisher_->publishOximetrySummary(date_compact);
        }
    }
}

std::string BurstCollectorService::buildMetricsString(const SessionMetrics& metrics,
                                                       const STRDailyRecord* str_record,
                                                       const std::string& sleep_day) const {
    // SDD-072 D1: the night's facts, rendered by the shared renderer. The O2
    // Ring block is the summary's own night (issue #78: a regenerated older
    // night read today's oximetry); empty = the night that just ended.
    // SDD-074 D7: "now" on the machine's clock.
    const std::string day = resolveSleepDay(
        sleep_day, machine_clocks::nowWall(device_id_, std::chrono::system_clock::now()));
    std::optional<NightOximetryFacts> oxi;
    if (db_service_) {
        oxi = night_facts::oximetryForNight(*db_service_, day);
        if (oxi)
            std::cout << "O2Ring LLM: oximetry included (avg_spo2=" << oxi->avg_spo2 << ")"
                      << std::endl;
    }
    NightFacts facts = NightFacts::from(metrics, str_record, oxi);
    if (facts.sleep_day.empty()) facts.sleep_day = day;
    return night_facts::renderNight(facts);
}

std::string BurstCollectorService::loadPromptFile(const std::string& filepath) {
    return hms::LLMClient::loadPromptFile(filepath);
}

// ── Hot-reload ──────────────────────────────────────────────────────────────


void BurstCollectorService::snapshotConfig(ConfigSnapshot& snap) {
    if (!app_config_) return;
    // SDD-031: what the collector builds, not the legacy `source`, which reads
    // "ezshare" for a ResMed card and for a Sefam card behind the same ez Share.
    snap.source = AppConfig::collectorSource(app_config_->transport, app_config_->format);
    snap.ezshare_url = app_config_->ezshare_url;
    snap.flashair_url = app_config_->flashair_url;
    snap.local_dir = app_config_->local_dir;
    snap.archive_dir = app_config_->archive_dir;
    snap.db_type = app_config_->database.type;
    snap.db_host = app_config_->database.host;
    snap.db_port = app_config_->database.port;
    snap.db_name = app_config_->database.name;
    snap.db_user = app_config_->database.user;
    snap.db_password = app_config_->database.password;
    snap.sqlite_path = app_config_->database.sqlite_path;
    snap.mqtt_enabled = app_config_->mqtt.enabled;
    snap.mqtt_broker = app_config_->mqtt.broker;
    snap.mqtt_port = app_config_->mqtt.port;
    snap.mqtt_user = app_config_->mqtt.username;
    snap.mqtt_password = app_config_->mqtt.password;
    snap.mqtt_client_id = app_config_->mqtt.client_id;
    snap.llm_enabled = app_config_->llm.enabled;
    snap.llm_provider = app_config_->llm.provider;
    snap.llm_endpoint = app_config_->llm.endpoint;
    snap.llm_model = app_config_->llm.model;
    snap.llm_api_key = app_config_->llm.api_key;
    snap.device_id = app_config_->device_id;
    snap.device_name = app_config_->device_name;
    snap.burst_interval = app_config_->burst_interval;
    snap.o2ring_source = app_config_->o2ring.source;
    snap.o2ring_enabled = app_config_->o2ring.enabled;
    snap.o2ring_mode = app_config_->o2ring.mode;
    snap.o2ring_mule_url = app_config_->o2ring.mule_url;
    snap.o2ring_set_clock = app_config_->o2ring.set_clock;
    snap.airsense11_enabled = app_config_->airsense11.enabled;
    snap.airsense11_mule_url = app_config_->airsense11.mule_url;
    snap.airsense11_pull_hours = app_config_->airsense11.pull_hours;
    snap.airsense11_ble_enabled = app_config_->airsense11_ble.enabled;
    snap.airsense11_ble_address = app_config_->airsense11_ble.address;
    snap.airsense11_ble_capture = app_config_->airsense11_ble.capture;
    snap.airsense11_strict_stream_gaps = app_config_->airsense11_ble.strict_stream_gaps;
    snap.airsense11_ble_live_stats = app_config_->airsense11_ble.live_stats;
    snap.ds2_ble_enabled = app_config_->ds2_ble.enabled;
    snap.ds2_ble_address = app_config_->ds2_ble.address;
    snap.prisma_ble_enabled = app_config_->prisma_ble.enabled;
    snap.prisma_ble_address = app_config_->prisma_ble.address;
}

void BurstCollectorService::saveAs11Machine() {
    if (!app_config_) return;
    std::string address, serial;
    {
        std::lock_guard<std::mutex> lk(as11_machine_mtx_);
        address = as11_machine_address_;
        serial = as11_machine_serial_;
    }
    if (!app_config_->rememberAs11Machine(address, serial)) return;
    const std::string path = config_path_.empty() ? AppConfig::dataDir() + "/config.json" : config_path_;
    if (!app_config_->save(path)) {
        std::cerr << "AirSense11: the paired machine could not be saved in " << path << std::endl;
        return;
    }
    // The client already connects only to it: a reload must not remake the
    // client (and cut a night) because the address it found reached the file.
    last_config_.airsense11_ble_address = app_config_->airsense11_ble.address;
    std::cout << "AirSense11: the paired machine is saved in the config (address "
              << app_config_->airsense11_ble.address << ", serial "
              << (app_config_->airsense11_ble.paired_serial.empty() ? "not known yet"
                                                                     : app_config_->airsense11_ble.paired_serial)
              << ")" << std::endl;
}

void BurstCollectorService::forgetAs11Machine() {
    as11_forget_machine_due_ = true;
}

void BurstCollectorService::forgetAs11MachineNow() {
    if (!app_config_ || !app_config_->forgetAs11Machine()) return;
    const std::string path = config_path_.empty() ? AppConfig::dataDir() + "/config.json" : config_path_;
    if (!app_config_->save(path)) {
        std::cerr << "AirSense11: the saved machine could not be removed from " << path << std::endl;
        return;
    }
    // The client has forgotten it already: no remake for the address that
    // left the file.
    last_config_.airsense11_ble_address.clear();
    std::cout << "AirSense11: the saved machine was removed from the config: the next pairing takes the "
                 "machine it reaches"
              << std::endl;
}

void BurstCollectorService::reloadConfig() {
    if (!app_config_ || !config_dirty_.exchange(false))
        return;

    ConfigSnapshot nc;
    snapshotConfig(nc);
    bool rebuild_publisher = false;

    // Burst interval
    if (nc.burst_interval != last_config_.burst_interval) {
        burst_interval_seconds_ = nc.burst_interval;
        std::cout << "Config reload: burst_interval -> " << burst_interval_seconds_ << "s" << std::endl;
    }

    // Device identity. SDD-042: the id is a KEY, not a label. The web layer,
    // MQTT discovery, backfill and ML all hold the id they read at startup, so
    // applying a new one here alone stored nights under an id no page asked for
    // (ticket 129: 63 nights in the database, an empty sessions list). It waits
    // for the restart, which gives every holder the new id at once. The name is
    // only a label and still applies live.
    if (nc.device_id != last_config_.device_id) {
        std::cout << "Config reload: device ID " << nc.device_id
                  << " takes effect after a restart; still collecting as "
                  << device_id_ << std::endl;
    }
    if (nc.device_name != last_config_.device_name) {
        device_name_ = nc.device_name;
        std::cout << "Config reload: device name -> " << device_name_ << std::endl;
    }

    // Source / discovery
    if (nc.source != last_config_.source || nc.ezshare_url != last_config_.ezshare_url ||
        nc.flashair_url != last_config_.flashair_url ||
        nc.local_dir != last_config_.local_dir ||
        ((nc.source == "sefam_ezshare" || nc.source == "bmc_ezshare" ||
          nc.source == "philips_ezshare" || nc.source == "sefam_flashair" ||
          nc.source == "bmc_flashair") &&
         nc.archive_dir != last_config_.archive_dir)) {
        sefam_over_ezshare_ = false;
        bmc_over_ezshare_ = false;
        bmc_ingestion_.reset();   // SDD-049: only the bmc branches below build one
        philips_over_ezshare_ = false;
        philips_ingestion_.reset();   // only the philips branches below build one
        resvent_ingestion_.reset();   // SDD-095: only the resvent branch below builds one
        const bool over_flashair = nc.source == "sefam_flashair" || nc.source == "bmc_flashair";
        if (nc.source == "sefam_ezshare" || nc.source == "bmc_ezshare" || over_flashair) {
            // SDD-060: the card (or a Mule and Miner) the URL names.
            const char* key = over_flashair ? "FLASHAIR_BASE_URL" : "EZSHARE_BASE_URL";
            const std::string& url = over_flashair ? nc.flashair_url : nc.ezshare_url;
#ifdef _WIN32
            _putenv_s(key, url.c_str());
#else
            setenv(key, url.c_str(), 1);
#endif
            if (nc.source == "sefam_ezshare" || nc.source == "sefam_flashair")
                startSefamOverCard(nc.archive_dir, over_flashair);
            else
                startBmcOverCard(nc.archive_dir, over_flashair);
        } else if (nc.source == "philips_ezshare") {
            // The card (or a Mule & Miner in proxy mode) the URL names.
#ifdef _WIN32
            _putenv_s("EZSHARE_BASE_URL", nc.ezshare_url.c_str());
#else
            setenv("EZSHARE_BASE_URL", nc.ezshare_url.c_str(), 1);
#endif
            startPhilipsOverEzShare(nc.archive_dir);
        } else if (nc.source == "philips") {
            local_source_dir_.clear();
            data_source_.reset();
            discovery_service_.reset();
            prisma_ingestion_.reset();
            sefam_ingestion_.reset();
            philips_ingestion_ = std::make_unique<PhilipsCardIngestion>(nc.local_dir);
        } else if (nc.source == "resvent") {
            local_source_dir_.clear();
            data_source_.reset();
            discovery_service_.reset();
            prisma_ingestion_.reset();
            sefam_ingestion_.reset();
            resvent_ingestion_ = std::make_unique<ResventIngestion>(nc.local_dir);
        } else if (nc.source == "lowenstein") {
            local_source_dir_.clear();
            data_source_.reset();
            discovery_service_.reset();
            sefam_ingestion_.reset();
            prisma_ingestion_ = std::make_unique<PrismaIngestion>(nc.local_dir);
        } else if (nc.source == "sefam") {
            local_source_dir_.clear();
            data_source_.reset();
            discovery_service_.reset();
            prisma_ingestion_.reset();
            sefam_ingestion_ = std::make_unique<SefamIngestion>(nc.local_dir);
        } else if (nc.source == "bmc") {
            local_source_dir_.clear();
            data_source_.reset();
            discovery_service_.reset();
            prisma_ingestion_.reset();
            sefam_ingestion_.reset();
            bmc_ingestion_ = std::make_unique<BmcIngestion>(nc.local_dir);
        } else if (nc.source == "local") {
            local_source_dir_ = nc.local_dir;
            // SDD-010: re-classify on reload so a folder corrected in Settings
            // clears the banner on the next burst instead of needing a restart.
            local_layout_ = classifyLocalDir(local_source_dir_);
            // SDD-040: a local source now HAS a data source, and the cycle asks
            // it for the card's folders. This used to clear both and the old
            // local branch read the filesystem directly; leaving them cleared
            // crashed the next burst on a null discovery service, which is what
            // switching the source in Settings does (caught in the Docker leg:
            // the container died with SIGSEGV one cycle after the switch).
            data_source_ = std::make_unique<LocalDataSource>(local_source_dir_);
            discovery_service_ = std::make_unique<SessionDiscoveryService>(*data_source_);
            prisma_ingestion_.reset();
            sefam_ingestion_.reset();
        } else if (nc.source == "flashair") {
            local_source_dir_.clear();
            prisma_ingestion_.reset();
            sefam_ingestion_.reset();
#ifdef _WIN32
            _putenv_s("FLASHAIR_BASE_URL", nc.flashair_url.c_str());
#else
            setenv("FLASHAIR_BASE_URL", nc.flashair_url.c_str(), 1);
#endif
            data_source_ = std::make_unique<FlashAirClient>();
            discovery_service_ = std::make_unique<SessionDiscoveryService>(*data_source_);
        } else {
            local_source_dir_.clear();
            prisma_ingestion_.reset();
            sefam_ingestion_.reset();
#ifdef _WIN32
            _putenv_s("EZSHARE_BASE_URL", nc.ezshare_url.c_str());
#else
            setenv("EZSHARE_BASE_URL", nc.ezshare_url.c_str(), 1);
#endif
            auto ez = std::make_unique<EzShareClient>();
            if (app_config_ && !app_config_->ezshare_range) {
                ez->setSupportsRange(false);
            }
            data_source_ = std::move(ez);
            discovery_service_ = std::make_unique<SessionDiscoveryService>(*data_source_);
        }
        cpap_source_ = downstreamSource(nc.source);
        std::cout << "Config reload: source -> " << nc.source << std::endl;
    }

    // Database: deliberately NOT hot-reloaded. See SDD-012.
    //
    // This block used to swap db_service_ in place. It was the only handle that
    // moved. main.cpp builds a separate connection per subsystem through
    // makeDatabaseFromConfig() (`db`, `web_db`, `ml_db`, `rpt_db`, `bf_db`),
    // each reading DB_* out of ConfigManager once at startup, and the web layer
    // additionally hands its copy to controllers through static setDatabase()
    // calls. Nothing rebuilt any of those.
    //
    // So changing the database in Settings put the collector on the NEW database
    // while every reader stayed on the OLD one: nights were written where the
    // dashboard could not see them, which presents to the user as data loss
    // rather than as a configuration error. A partial swap is worse than none.
    //
    // Switching all five safely means re-invoking those static setters while
    // requests may be in flight, which is a bigger change than this one and is
    // not attempted here. Until then the honest behaviour is to keep every
    // consumer on the same database until the process restarts, which is what
    // the Settings page now tells the user.
    if (nc.db_type != last_config_.db_type || nc.db_host != last_config_.db_host ||
        nc.db_port != last_config_.db_port || nc.db_name != last_config_.db_name ||
        nc.db_user != last_config_.db_user || nc.db_password != last_config_.db_password ||
        nc.sqlite_path != last_config_.sqlite_path) {
        std::cout << "Config reload: database change saved, applies on restart "
                     "(all consumers switch together)" << std::endl;
    }

    // MQTT
    //
    // client_id belongs in this comparison: it is copied into the rebuilt client
    // below, so leaving it out meant changing ONLY the client ID rebuilt nothing
    // and the broker kept seeing the old one until some other MQTT field also
    // changed. A field that is applied must also be detected.
    if (nc.mqtt_enabled != last_config_.mqtt_enabled || nc.mqtt_broker != last_config_.mqtt_broker ||
        nc.mqtt_port != last_config_.mqtt_port || nc.mqtt_user != last_config_.mqtt_user ||
        nc.mqtt_password != last_config_.mqtt_password ||
        nc.mqtt_client_id != last_config_.mqtt_client_id) {
        if (mqtt_client_) mqtt_client_->disconnect();
        if (nc.mqtt_enabled) {
            hms::MqttConfig mc;
            mc.broker = nc.mqtt_broker;
            mc.port = nc.mqtt_port;
            mc.username = nc.mqtt_user;
            mc.password = nc.mqtt_password;
            mc.client_id = nc.mqtt_client_id;
            mqtt_client_ = std::make_shared<hms::MqttClient>(mc);
            mqtt_client_->connect();
            std::cout << "Config reload: MQTT -> " << nc.mqtt_broker << ":" << nc.mqtt_port << std::endl;
        } else {
            hms::MqttConfig offline;   // SDD-090: see initMqtt()
            offline.broker = "";
            mqtt_client_ = std::make_shared<hms::MqttClient>(offline);
            std::cout << "Config reload: MQTT -> disabled" << std::endl;
        }
        rebuild_publisher = true;
    }

    // Rebuild DataPublisherService if DB or MQTT changed
    if (rebuild_publisher) {
        data_publisher_ = std::make_unique<DataPublisherService>(mqtt_client_, db_service_);
        data_publisher_->setOnHomeAssistantOnline([this] { as11LiveStatsHomeAssistantOnline(); });
        data_publisher_->initialize();
        setupMqttSubscriptions();
    }
    // SDD-050: a new publisher knows no machine yet, and a new local folder
    // may be a different card. An unchanged identity is a no-op.
    refreshCardIdentity();

    // LLM
    if (nc.llm_enabled != last_config_.llm_enabled || nc.llm_provider != last_config_.llm_provider ||
        nc.llm_endpoint != last_config_.llm_endpoint || nc.llm_model != last_config_.llm_model ||
        nc.llm_api_key != last_config_.llm_api_key) {
        llm_enabled_ = nc.llm_enabled;
        if (llm_enabled_) {
            hms::LLMConfig lc;
            lc.enabled = true;
            lc.provider = hms::LLMClient::parseProvider(nc.llm_provider);
            lc.endpoint = nc.llm_endpoint;
            lc.model = nc.llm_model;
            lc.api_key = nc.llm_api_key;
            llm_client_ = std::make_unique<hms::LLMClient>(lc);
            std::cout << "Config reload: LLM -> " << nc.llm_provider << "/" << nc.llm_model << std::endl;
        } else {
            llm_client_.reset();
            std::cout << "Config reload: LLM -> disabled" << std::endl;
        }
    }

    // O2 Ring
    if (nc.o2ring_source != last_config_.o2ring_source ||
        nc.o2ring_enabled != last_config_.o2ring_enabled ||
        nc.o2ring_mule_url != last_config_.o2ring_mule_url ||
        nc.o2ring_mode != last_config_.o2ring_mode ||
        nc.o2ring_set_clock != last_config_.o2ring_set_clock) {
        // SDD-107: the same resolution as at start; the source it gives is
        // logged when it is built.
        std::cout << "Config reload: O2Ring settings changed (source=" << nc.o2ring_source
                  << ", enabled=" << (nc.o2ring_enabled ? "on" : "off")
                  << ", mode=" << nc.o2ring_mode << ")" << std::endl;
        applyO2Ring(O2Settings{nc.o2ring_source, nc.o2ring_enabled, nc.o2ring_mode,
                               nc.o2ring_mule_url, nc.o2ring_set_clock},
                    true);
    }

    // AirSense 11 over Bluetooth: rebuilt on any change (the bridge URL may be
    // the ring's), and the first pull of a fresh client is immediate.
    if (nc.airsense11_enabled != last_config_.airsense11_enabled ||
        nc.airsense11_mule_url != last_config_.airsense11_mule_url ||
        nc.airsense11_pull_hours != last_config_.airsense11_pull_hours ||
        nc.airsense11_ble_enabled != last_config_.airsense11_ble_enabled ||
        nc.airsense11_ble_address != last_config_.airsense11_ble_address ||
        nc.o2ring_mule_url != last_config_.o2ring_mule_url) {
        airsense11_pull_.reset();
        if (nc.airsense11_enabled || nc.airsense11_ble_enabled) {
            initAirSense11();
            if (!airsense11_pull_)
                std::cout << "Config reload: AirSense11 enabled but no client could be made" << std::endl;
        } else {
            {
                std::lock_guard<std::mutex> lk(airsense11_mtx_);
                airsense11_pairing_.reset();
            }
            std::cout << "Config reload: AirSense11 -> disabled" << std::endl;
        }
    } else if (nc.airsense11_ble_capture != last_config_.airsense11_ble_capture) {
        // SDD-071: "Record each night for support" is the client's own flag,
        // so it is set on the client that is there, not by remaking it (a
        // night streaming now is not cut). It applies from the next stream
        // (AirSense11BleClient::streamOnce reads it before StartStream).
        applyAirSense11Capture(nc.airsense11_ble_capture);
    }
    if (nc.airsense11_ble_live_stats != last_config_.airsense11_ble_live_stats)
        applyAs11LiveStats(nc.airsense11_ble_live_stats);

    // PR #106: the gap policy is the shared writer's own, set on the writer
    // that is there (every stream source keeps feeding it): from the next
    // block on. A writer made later takes it from the config.
    if (nc.airsense11_strict_stream_gaps != last_config_.airsense11_strict_stream_gaps) {
        std::shared_ptr<As11NightWriter> writer;
        {
            std::lock_guard<std::mutex> lk(airsense11_mtx_);
            writer = as11_night_writer_;
        }
        if (writer) writer->setPreserveGaps(nc.airsense11_strict_stream_gaps);
        std::cout << "Config reload: AirSense11 stream gaps -> "
                  << (nc.airsense11_strict_stream_gaps ? "split at every gap" : "short gaps joined")
                  << ", from the next block" << std::endl;
    }

    // SDD-064: the DreamStation 2 reader is remade when it is switched or its
    // address changes. read_at is read on every tick, so it needs nothing.
    if (nc.ds2_ble_enabled != last_config_.ds2_ble_enabled ||
        nc.ds2_ble_address != last_config_.ds2_ble_address) {
        initDs2Ble();
    }

    // SDD-085: the same for the prisma reader (its link is let go first).
    if (nc.prisma_ble_enabled != last_config_.prisma_ble_enabled ||
        nc.prisma_ble_address != last_config_.prisma_ble_address) {
        initPrismaBle();
    }

    last_config_ = nc;
}

void BurstCollectorService::setupMqttSubscriptions() {
    if (!mqtt_client_ || !mqtt_client_->isConnected()) return;

    // LLM summary commands
    if (llm_enabled_) {
        std::string cmd_topic = "cpap/" + device_id_ + "/command/regenerate_summary";
        mqtt_client_->subscribe(cmd_topic,
            [this](const std::string&, const std::string&) {
                auto last_start = db_service_->getLastSessionStart(device_id_);
                if (!last_start) return;
                auto metrics = db_service_->getNightlyMetrics(device_id_, last_start.value());
                if (metrics)
                    generateAndPublishSummary(metrics.value(), nullptr, nightOf(last_start.value()));
            }, 1);

        for (auto [cmd, period] : std::vector<std::pair<std::string, SummaryPeriod>>{
                 {"generate_weekly_summary",  SummaryPeriod::WEEKLY},
                 {"generate_monthly_summary", SummaryPeriod::MONTHLY}}) {
            mqtt_client_->subscribe("cpap/" + device_id_ + "/command/" + cmd,
                [this, period](const std::string&, const std::string& payload) {
                    int days = (period == SummaryPeriod::WEEKLY) ? 7 : 30;
                    if (!payload.empty()) {
                        try {
                            Json::Value json;
                            Json::CharReaderBuilder rb;
                            std::istringstream ss(payload);
                            if (Json::parseFromStream(rb, ss, &json, nullptr)
                                && json.isMember("days") && json["days"].isInt())
                                days = json["days"].asInt();
                        } catch (...) {}
                    }
                    if (period == SummaryPeriod::WEEKLY) pending_weekly_days_.store(days);
                    else pending_monthly_days_.store(days);
                }, 1);
        }
    }

    // Insights regeneration
    mqtt_client_->subscribe("cpap/" + device_id_ + "/command/regenerate_insights",
        [this](const std::string&, const std::string&) {
            if (last_str_records_.empty()) processSessionSummary();
            if (last_str_records_.empty()) return;
            auto insights = InsightsEngine::analyze(last_str_records_);
            if (data_publisher_) data_publisher_->publishInsights(insights);
        }, 1);

    // Force complete
    mqtt_client_->subscribe("cpap/" + device_id_ + "/command/force_complete",
        [this](const std::string&, const std::string&) {
            forceCompleteLastSession();
        }, 1);

    // Session completed subscription (for ML training trigger)
    mqtt_client_->subscribe("cpap/" + device_id_ + "/session/completed",
        [](const std::string&, const std::string&) {}, 1);
}

// ── SDD-005: sync now ────────────────────────────────────────────────────
//
// The ordering that makes this correct lives in runLoop(): the pending flag is
// consumed at the TOP of a cycle, and cycle_in_flight_ brackets the cycle
// itself. So a request arriving mid-cycle reports AlreadyRunning and is
// deliberately dropped rather than queued: the caller asked for a sync, and a
// sync is happening right now. Queueing it would run a second, pointless cycle
// against an unchanged card the moment the first one finished.
BurstCollectorService::SyncNowOutcome
BurstCollectorService::decideSyncNow(bool service_running,
                                     bool cycle_in_flight,
                                     bool request_pending) {
    if (!service_running)  return SyncNowOutcome::NotRunning;
    if (cycle_in_flight)   return SyncNowOutcome::AlreadyRunning;
    if (request_pending)   return SyncNowOutcome::AlreadyRequested;
    return SyncNowOutcome::Requested;
}

BurstCollectorService::SyncNowOutcome BurstCollectorService::requestSyncNow() {
    const auto outcome = decideSyncNow(running_.load(),
                                       cycle_in_flight_.load(),
                                       sync_now_requested_.load());
    if (outcome == SyncNowOutcome::Requested) sync_now_requested_.store(true);
    return outcome;
}

bool BurstCollectorService::requestDailySummaryRederive() {
    if (!running_.load()) return false;
    rederive_daily_summary_due_.store(true);
    // The wait between cycles is cut short the way a Sync now cuts it.
    if (!cycle_in_flight_.load()) sync_now_requested_.store(true);
    return true;
}

bool BurstCollectorService::rederiveDailySummaryIfAsked() {
    if (!rederive_daily_summary_due_.exchange(false)) return false;
    if (!db_service_ || device_id_.empty()) return false;
    std::cout << "CPAP: recomputing every night's daily summary (asked from Settings)" << std::endl;
    const auto t0 = std::chrono::steady_clock::now();
    bool ok = false;
    try {
        ok = db_service_->aggregateDailySummaryFromSessions(device_id_);
    } catch (const std::exception& e) {
        std::cerr << "CPAP: every night's daily summary was not recomputed: " << e.what() << std::endl;
    }
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "CPAP: every night's daily summary " << (ok ? "recomputed" : "NOT recomputed") << " in " << s
              << " s" << std::endl;
    return ok;
}

const char* BurstCollectorService::syncNowOutcomeString(SyncNowOutcome outcome) {
    switch (outcome) {
    case SyncNowOutcome::Requested:        return "requested";
    case SyncNowOutcome::AlreadyRunning:   return "already_running";
    case SyncNowOutcome::AlreadyRequested: return "already_requested";
    case SyncNowOutcome::NotRunning:       return "not_running";
    }
    return "unknown";
}


void BurstCollectorService::markUnparsedNightsForExport() {
    namespace fs = std::filesystem;
    if (!db_service_) return;

    const std::string archive_base = ConfigManager::get("CPAP_ARCHIVE_DIR", "");
    if (archive_base.empty()) return;

    const fs::path datalog = fs::path(archive_base) / "DATALOG";
    std::error_code ec;
    if (!fs::exists(datalog, ec)) return;

    // Today's folder is still being written; leave it to the normal session path
    // so we never ship a half-flushed night.
    // SDD-074 D7: "today" on the machine's clock, the clock its folders are named on.
    const std::tm today_tm = wall::fieldsOf(machine_clocks::nowWall(device_id_, std::time(nullptr)));
    char today[16] = {0};
    std::strftime(today, sizeof(today), "%Y%m%d", &today_tm);

    // SDD-029: a removed night has no checkpoint rows either, and would read
    // as "files but nothing parsed" below.
    const auto removed = removedNightSet(*db_service_, device_id_);

    for (const auto& entry : fs::directory_iterator(datalog, ec)) {
        if (ec) break;
        if (!entry.is_directory()) continue;
        const std::string folder = entry.path().filename().string();
        if (folder.size() != 8 || folder == today) continue;
        if (removed.count(folder)) continue;

        // Empty folders are the machine reserving a date before flushing EDFs —
        // nothing to export yet.
        bool has_files = false;
        std::error_code fec;
        for (const auto& f : fs::directory_iterator(entry.path(), fec)) {
            if (f.is_regular_file()) { has_files = true; break; }
        }
        if (!has_files) continue;

        // Checkpoint rows exist only for folders we actually ingested. Empty means
        // our parser produced nothing for this night — exactly the case that used
        // to be dropped. markDirty()'s exported_ guard makes this idempotent.
        if (!db_service_->getCheckpointFilesByFolder(device_id_, folder).empty()) continue;

        std::cout << "[sleephq] " << folder
                  << " has files but no parsed session - queueing for export"
                  << std::endl;
        SleepHqExportService::getInstance().markDirtyIfNotExported(folder);
    }
}

} // namespace hms_cpap
