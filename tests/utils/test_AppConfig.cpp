/**
 * HMS-CPAP AppConfig Unit Tests
 *
 * Tests config.json loading, env var fallback, and precedence rules.
 */

#include <gtest/gtest.h>
#include "PosixCompat.h"
#include "utils/AppConfig.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace hms_cpap;

class AppConfigTest : public ::testing::Test {
protected:
    std::string tmp_dir_;
    std::string config_path_;
    std::vector<std::pair<std::string, std::string>> saved_env_;

    void SetUp() override {
        tmp_dir_ = "/tmp/hms_cpap_test_" + std::to_string(getpid());
        std::filesystem::create_directories(tmp_dir_);
        config_path_ = tmp_dir_ + "/config.json";
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_, ec);
        // Restore saved env vars
        for (const auto& [name, val] : saved_env_) {
            if (val.empty())
                unsetenv(name.c_str());
            else
                setenv(name.c_str(), val.c_str(), 1);
        }
    }

    void saveAndSetEnv(const std::string& name, const std::string& value) {
        const char* old = std::getenv(name.c_str());
        saved_env_.push_back({name, old ? old : ""});
        setenv(name.c_str(), value.c_str(), 1);
    }

    void saveAndUnsetEnv(const std::string& name) {
        const char* old = std::getenv(name.c_str());
        saved_env_.push_back({name, old ? old : ""});
        unsetenv(name.c_str());
    }

    void writeConfig(const std::string& json) {
        std::ofstream f(config_path_);
        f << json;
    }
};

// --- Default values ---

TEST_F(AppConfigTest, DefaultBurstInterval) {
    AppConfig config;
    EXPECT_EQ(config.burst_interval, 65);
}

// SDD-001: the desaturation threshold set in Settings.
TEST_F(AppConfigTest, DesatThresholdDefaultsToThreeAndRoundTrips) {
    AppConfig fresh;
    EXPECT_DOUBLE_EQ(fresh.desat_drop_pct, 3.0);

    AppConfig original;
    original.desat_drop_pct = 4.0;
    original.save(config_path_);
    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_DOUBLE_EQ(loaded.desat_drop_pct, 4.0);
    EXPECT_DOUBLE_EQ(loaded.toJson()["desat_drop_pct"].get<double>(), 4.0)
        << "the Settings page reads it from the API";
}

TEST_F(AppConfigTest, ADesatThresholdOutOfRangeIsNotTaken) {
    writeConfig(R"({"desat_drop_pct": 40})");
    AppConfig config;
    AppConfig::load(config_path_, config);
    EXPECT_DOUBLE_EQ(config.desat_drop_pct, 3.0);
}

// Item 8: the usage target the dashboard and the night summary share.
TEST_F(AppConfigTest, UsageTargetDefaultsToFourRoundTripsAndIsBounded) {
    AppConfig fresh;
    EXPECT_EQ(fresh.usage_target_hours, 4);

    AppConfig original;
    original.usage_target_hours = 6;
    original.save(config_path_);
    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_EQ(loaded.usage_target_hours, 6);
    EXPECT_EQ(loaded.toJson()["usage_target_hours"].get<int>(), 6) << "the Settings page reads it from the API";

    writeConfig(R"({"usage_target_hours": 30})");
    AppConfig high;
    AppConfig::load(config_path_, high);
    EXPECT_EQ(high.usage_target_hours, 12);
    writeConfig(R"({"usage_target_hours": 0})");
    AppConfig low;
    AppConfig::load(config_path_, low);
    EXPECT_EQ(low.usage_target_hours, 1);
}

// SDD-082 D-082-2: the last compliance rule is remembered like a setting.
TEST_F(AppConfigTest, TheComplianceRuleIsRememberedAndStartsFromTheUsageTarget) {
    AppConfig fresh;
    fresh.usage_target_hours = 5;
    EXPECT_EQ(fresh.compliance_rule_hours, 0) << "never set";
    EXPECT_DOUBLE_EQ(fresh.complianceRuleHoursOrTarget(), 5.0) << "the usage target until one is set";
    EXPECT_EQ(fresh.compliance_rule_share, 70);
    EXPECT_DOUBLE_EQ(fresh.toJson()["compliance_rule_hours"].get<double>(), 5.0);
    fresh.save(config_path_);
    {
        std::ifstream in(config_path_);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(text.find("compliance_rule_hours"), std::string::npos) << "no key nobody set";
    }

    AppConfig original;
    original.compliance_rule_hours = 6.5;
    original.compliance_rule_share = 90;
    original.save(config_path_);
    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_DOUBLE_EQ(loaded.compliance_rule_hours, 6.5);
    EXPECT_EQ(loaded.compliance_rule_share, 90);
    EXPECT_DOUBLE_EQ(loaded.complianceRuleHoursOrTarget(), 6.5);
    EXPECT_EQ(loaded.toJson()["compliance_rule_share"].get<int>(), 90) << "the Reports page reads it";

    writeConfig(R"({"compliance_rule_hours": 30, "compliance_rule_share": 0})");
    AppConfig bad;
    AppConfig::load(config_path_, bad);
    EXPECT_EQ(bad.compliance_rule_hours, 0) << "out of bounds reads as not set";
    EXPECT_EQ(bad.compliance_rule_share, 70);
}

TEST_F(AppConfigTest, DefaultDbType) {
    AppConfig config;
    EXPECT_EQ(config.database.type, "sqlite");
}

TEST_F(AppConfigTest, DefaultMqttDisabled) {
    AppConfig config;
    EXPECT_FALSE(config.mqtt.enabled);
}

TEST_F(AppConfigTest, DefaultLlmDisabled) {
    AppConfig config;
    EXPECT_FALSE(config.llm.enabled);
}

// --- Config file takes precedence ---

TEST_F(AppConfigTest, ConfigFileTakesPrecedenceOverEnvVars) {
    writeConfig(R"({
        "burst_interval": 90,
        "database": {"type": "postgresql", "host": "10.0.0.1", "port": 5432, "name": "mydb", "user": "myuser", "password": "mypass"}
    })");

    saveAndSetEnv("BURST_INTERVAL", "120");
    saveAndSetEnv("DB_HOST", "10.0.0.2");
    saveAndSetEnv("DB_NAME", "otherdb");

    AppConfig config;
    AppConfig::load(config_path_, config);
    config.applyEnvFallbacks();

    EXPECT_EQ(config.burst_interval, 90);
    EXPECT_EQ(config.database.host, "10.0.0.1");
    EXPECT_EQ(config.database.name, "mydb");
    EXPECT_EQ(config.database.type, "postgresql");
}

// --- Env var fallback ---

TEST_F(AppConfigTest, EnvVarFallbackForEmptyDbFields) {
    // Config has sqlite defaults (empty host/name)
    writeConfig(R"({"database": {"type": "sqlite", "host": "", "name": "", "user": "", "password": ""}})");

    saveAndSetEnv("DB_HOST", "127.0.0.1");
    saveAndSetEnv("DB_PORT", "5432");
    saveAndSetEnv("DB_NAME", "cpap_monitoring");
    saveAndSetEnv("DB_USER", "maestro");
    saveAndSetEnv("DB_PASSWORD", "secret");

    AppConfig config;
    AppConfig::load(config_path_, config);
    config.applyEnvFallbacks();

    EXPECT_EQ(config.database.type, "postgresql");  // auto-switched
    EXPECT_EQ(config.database.host, "127.0.0.1");
    EXPECT_EQ(config.database.port, 5432);
    EXPECT_EQ(config.database.name, "cpap_monitoring");
    EXPECT_EQ(config.database.user, "maestro");
    EXPECT_EQ(config.database.password, "secret");
}

TEST_F(AppConfigTest, EnvVarFallbackForMqtt) {
    saveAndSetEnv("MQTT_BROKER", "127.0.0.1");
    saveAndSetEnv("MQTT_PORT", "1883");
    saveAndSetEnv("MQTT_USER", "hms");
    saveAndSetEnv("MQTT_PASSWORD", "pass");
    saveAndSetEnv("MQTT_CLIENT_ID", "hms_cpap_pi");

    AppConfig config;
    config.applyEnvFallbacks();

    EXPECT_TRUE(config.mqtt.enabled);  // auto-enabled
    EXPECT_EQ(config.mqtt.broker, "127.0.0.1");
    EXPECT_EQ(config.mqtt.username, "hms");
    EXPECT_EQ(config.mqtt.client_id, "hms_cpap_pi");
}

TEST_F(AppConfigTest, EnvVarFallbackForLlm) {
    saveAndSetEnv("LLM_ENABLED", "true");
    saveAndSetEnv("LLM_PROVIDER", "gemini");
    saveAndSetEnv("LLM_ENDPOINT", "https://api.example.com");
    saveAndSetEnv("LLM_MODEL", "gemini-pro");
    saveAndSetEnv("LLM_API_KEY", "key123");
    saveAndSetEnv("LLM_MAX_TOKENS", "4096");

    AppConfig config;
    config.applyEnvFallbacks();

    EXPECT_TRUE(config.llm.enabled);
    EXPECT_EQ(config.llm.provider, "gemini");
    EXPECT_EQ(config.llm.endpoint, "https://api.example.com");
    EXPECT_EQ(config.llm.model, "gemini-pro");
    EXPECT_EQ(config.llm.api_key, "key123");
    EXPECT_EQ(config.llm.max_tokens, 4096);
}

TEST_F(AppConfigTest, EnvVarFallbackForBurstInterval) {
    saveAndSetEnv("BURST_INTERVAL", "45");

    AppConfig config;  // default 65
    config.applyEnvFallbacks();

    EXPECT_EQ(config.burst_interval, 45);
}

TEST_F(AppConfigTest, ConfigBurstIntervalNotOverriddenByEnv) {
    writeConfig(R"({"burst_interval": 90})");

    saveAndSetEnv("BURST_INTERVAL", "45");

    AppConfig config;
    AppConfig::load(config_path_, config);
    config.applyEnvFallbacks();

    // Config had non-default value 90, env should not override
    EXPECT_EQ(config.burst_interval, 90);
}

// --- No env vars = pure defaults ---

TEST_F(AppConfigTest, NoEnvVarsUsesDefaults) {
    saveAndUnsetEnv("DB_HOST");
    saveAndUnsetEnv("DB_NAME");
    saveAndUnsetEnv("MQTT_BROKER");
    saveAndUnsetEnv("LLM_ENABLED");
    saveAndUnsetEnv("BURST_INTERVAL");

    AppConfig config;
    config.applyEnvFallbacks();

    EXPECT_EQ(config.burst_interval, 65);
    EXPECT_EQ(config.database.type, "sqlite");
    EXPECT_FALSE(config.mqtt.enabled);
    EXPECT_FALSE(config.llm.enabled);
}

// --- Auto-detect postgresql from env vars ---

TEST_F(AppConfigTest, AutoDetectPostgresqlFromEnv) {
    saveAndSetEnv("DB_HOST", "dbserver");
    saveAndSetEnv("DB_NAME", "mydb");

    AppConfig config;
    EXPECT_EQ(config.database.type, "sqlite");  // default

    config.applyEnvFallbacks();
    EXPECT_EQ(config.database.type, "postgresql");  // auto-switched
}

TEST_F(AppConfigTest, NoAutoSwitchWhenConfigExplicitlySqlite) {
    // Config explicitly sets sqlite with host filled (edge case)
    writeConfig(R"({"database": {"type": "sqlite", "host": "somehost", "name": "somedb"}})");

    AppConfig config;
    AppConfig::load(config_path_, config);
    // host is already filled from config, type is sqlite
    // applyEnvFallbacks should still switch since host+name are present
    config.applyEnvFallbacks();
    EXPECT_EQ(config.database.type, "postgresql");
}

// --- Save and reload round-trip ---

TEST_F(AppConfigTest, SaveAndReloadPreservesValues) {
    AppConfig original;
    original.burst_interval = 65;
    original.database.type = "postgresql";
    original.database.host = "127.0.0.1";
    original.database.port = 5432;
    original.database.name = "cpap_monitoring";
    original.mqtt.enabled = true;
    original.mqtt.broker = "127.0.0.1";
    original.save(config_path_);

    AppConfig loaded;
    EXPECT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_EQ(loaded.burst_interval, 65);
    EXPECT_EQ(loaded.database.type, "postgresql");
    EXPECT_EQ(loaded.database.host, "127.0.0.1");
    EXPECT_EQ(loaded.database.port, 5432);
    EXPECT_TRUE(loaded.mqtt.enabled);
    EXPECT_EQ(loaded.mqtt.broker, "127.0.0.1");
}

// --- First run scenario (no config file) ---

TEST_F(AppConfigTest, FirstRunWithEnvVarsCreatesCorrectConfig) {
    saveAndSetEnv("DB_HOST", "127.0.0.1");
    saveAndSetEnv("DB_PORT", "5432");
    saveAndSetEnv("DB_NAME", "cpap_monitoring");
    saveAndSetEnv("DB_USER", "maestro");
    saveAndSetEnv("DB_PASSWORD", "secret");
    saveAndSetEnv("MQTT_BROKER", "127.0.0.1");
    saveAndSetEnv("MQTT_USER", "hms");
    saveAndSetEnv("MQTT_PASSWORD", "pass");
    saveAndSetEnv("BURST_INTERVAL", "65");

    // No config file exists
    AppConfig config;
    bool existed = AppConfig::load(config_path_, config);
    EXPECT_FALSE(existed);

    config.applyEnvFallbacks();

    EXPECT_EQ(config.burst_interval, 65);
    EXPECT_EQ(config.database.type, "postgresql");
    EXPECT_EQ(config.database.host, "127.0.0.1");
    EXPECT_TRUE(config.mqtt.enabled);
    EXPECT_EQ(config.mqtt.broker, "127.0.0.1");

    // Save and verify it persists
    config.save(config_path_);

    AppConfig reloaded;
    EXPECT_TRUE(AppConfig::load(config_path_, reloaded));
    EXPECT_EQ(reloaded.database.type, "postgresql");
    EXPECT_TRUE(reloaded.mqtt.enabled);
}

// --- Secret-redaction boundary -------------------------------------------------
//
// save() persists to disk; toJson() answers the API. Redaction belongs only in
// the latter. save() used to emit the cpapdash block twice, the second time with
// the token masked, so the mask overwrote the real value on disk and the next
// load() read "********" back as the token. Enabling cloud sync and then saving
// anything at all from the UI silently destroyed the credential.

TEST_F(AppConfigTest, SaveWritesCpapdashTokenVerbatim) {
    AppConfig original;
    original.cpapdash.enabled = true;
    original.cpapdash.token = "tok_live_abc123";
    original.cpapdash.auto_sync = true;
    original.save(config_path_);

    // Assert against the file itself, not just a reload, so a symmetric
    // save/load bug cannot hide the mask.
    std::ifstream f(config_path_);
    nlohmann::json j;
    f >> j;
    EXPECT_EQ(j["cpapdash"]["token"], "tok_live_abc123");

    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_EQ(loaded.cpapdash.token, "tok_live_abc123");
    EXPECT_TRUE(loaded.cpapdash.enabled);
    EXPECT_TRUE(loaded.cpapdash.auto_sync);
}

TEST_F(AppConfigTest, SaveLoadSaveDoesNotDegradeSecrets) {
    // The original failure needed two cycles to show: save, load, save again.
    AppConfig a;
    a.cpapdash.enabled = true;
    a.cpapdash.token = "tok_live_abc123";
    a.sleephq.enabled = true;
    a.sleephq.client_secret = "shq_secret_xyz";
    a.database.password = "pgpass";
    a.mqtt.password = "mqttpass";
    a.llm.api_key = "llm_key";
    a.save(config_path_);

    AppConfig b;
    ASSERT_TRUE(AppConfig::load(config_path_, b));
    b.save(config_path_);

    AppConfig c;
    ASSERT_TRUE(AppConfig::load(config_path_, c));
    EXPECT_EQ(c.cpapdash.token, "tok_live_abc123");
    EXPECT_EQ(c.sleephq.client_secret, "shq_secret_xyz");
    EXPECT_EQ(c.database.password, "pgpass");
    EXPECT_EQ(c.mqtt.password, "mqttpass");
    EXPECT_EQ(c.llm.api_key, "llm_key");
}

// SDD-012: the five keys the Settings page gained. Each was previously
// unreachable through PUT /api/config, so a value typed into Settings had to
// survive save + load to be worth exposing at all. archive_dir is the one that
// matters most: it is required by the Mule and Miner path and was settable only
// in the first-run wizard, which left onboarded users editing config.json.
TEST_F(AppConfigTest, NewlySettableKeysSurviveSaveAndLoad) {
    AppConfig a;
    a.archive_dir = "/tmp/CPAPData";
    a.static_dir = "/opt/hms-cpap/static/browser";
    a.llm.max_tokens = 4096;
    a.llm.prompt_file = "/tmp/prompt.txt";
    a.mqtt.client_id = "hms_cpap_kitchen";
    a.save(config_path_);

    AppConfig b;
    ASSERT_TRUE(AppConfig::load(config_path_, b));
    EXPECT_EQ(b.archive_dir, "/tmp/CPAPData");
    EXPECT_EQ(b.static_dir, "/opt/hms-cpap/static/browser");
    EXPECT_EQ(b.llm.max_tokens, 4096);
    EXPECT_EQ(b.llm.prompt_file, "/tmp/prompt.txt");
    EXPECT_EQ(b.mqtt.client_id, "hms_cpap_kitchen");

    // And they are readable back out, since the Settings page renders from
    // toJson() and a key missing there is a field that silently shows empty.
    auto j = b.toJson();
    EXPECT_EQ(j["archive_dir"], "/tmp/CPAPData");
    EXPECT_EQ(j["static_dir"], "/opt/hms-cpap/static/browser");
    EXPECT_EQ(j["llm"]["max_tokens"], 4096);
    EXPECT_EQ(j["llm"]["prompt_file"], "/tmp/prompt.txt");
    EXPECT_EQ(j["mqtt"]["client_id"], "hms_cpap_kitchen");
}

TEST_F(AppConfigTest, ToJsonMasksSecretsButNeverEmptiesThem) {
    AppConfig cfg;
    cfg.cpapdash.token = "tok_live_abc123";
    cfg.database.password = "pgpass";
    cfg.mqtt.password = "mqttpass";
    cfg.llm.api_key = "llm_key";
    cfg.sleephq.client_secret = "shq_secret_xyz";

    auto j = cfg.toJson();
    EXPECT_EQ(j["cpapdash"]["token"], "********");
    EXPECT_EQ(j["database"]["password"], "********");
    EXPECT_EQ(j["mqtt"]["password"], "********");
    EXPECT_EQ(j["llm"]["api_key"], "********");
    EXPECT_EQ(j["sleephq"]["client_secret"], "********");

    // An unset secret stays empty rather than masking into a fake value, which is
    // what lets the UI tell "no token" from "token withheld".
    AppConfig empty;
    auto je = empty.toJson();
    EXPECT_EQ(je["cpapdash"]["token"], "");
    EXPECT_EQ(je["database"]["password"], "");
}

// --- The removed Fysetc source -----------------------------------------------
//
// A config.json written while the Fysetc source existed names it as the
// transport and carries a "fysetc" block. It must still load, read as the
// default transport (ez Share), and not bring the block back on the next save.

TEST_F(AppConfigTest, AConfigNamingTheRemovedFysetcSourceLoadsAsEzShare) {
    {
        std::ofstream f(config_path_);
        f << R"({"transport": "fysetc", "format": "resmed", "source": "fysetc",
                 "fysetc": {"enabled": true, "listen_port": 9100}})";
    }
    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_EQ(loaded.transport, "ezshare");
    EXPECT_EQ(loaded.source, "ezshare");
    EXPECT_EQ(AppConfig::collectorSource(loaded.transport, loaded.format), "ezshare");

    loaded.save(config_path_);
    std::ifstream f(config_path_);
    nlohmann::json saved;
    f >> saved;
    EXPECT_FALSE(saved.contains("fysetc")) << "the removed block came back on save";
    EXPECT_EQ(saved["transport"], "ezshare");
}

TEST_F(AppConfigTest, AnEnvironmentNamingTheRemovedFysetcSourceUsesEzShare) {
    ::setenv("CPAP_TRANSPORT", "fysetc", 1);
    AppConfig c;
    c.applyEnvFallbacks();
    ::unsetenv("CPAP_TRANSPORT");
    EXPECT_EQ(c.transport, "ezshare");
}

// ---------------------------------------------------------------------------
// SDD-006 phase 3: archive_dir
//
// Choosing the Mule and Miner REQUIRES an archive folder, because the bridge
// hands over raw files that have to land somewhere before they can be parsed.
// Until now it existed only as the CPAP_ARCHIVE_DIR env var, which the wizard
// cannot write, so a first-run user had no way to set the one thing their
// chosen source needs.
// ---------------------------------------------------------------------------

TEST_F(AppConfigTest, SavePreservesArchiveDir) {
    // The 4.6.3 drift shape: load() reads a key that save() never writes, so the
    // value silently disappears the next time anything touches the config.
    AppConfig original;
    original.archive_dir = "/data/cpap-archive";
    original.save(config_path_);

    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_EQ(loaded.archive_dir, "/data/cpap-archive");
}

TEST_F(AppConfigTest, ArchiveDirFallsBackToTheExistingEnvVar) {
    // Anyone already exporting CPAP_ARCHIVE_DIR keeps working, which is the
    // whole reason the field bridges to that name rather than inventing one.
    ::setenv("CPAP_ARCHIVE_DIR", "/env/archive", 1);
    AppConfig c;
    c.applyEnvFallbacks();
    EXPECT_EQ(c.archive_dir, "/env/archive");
    ::unsetenv("CPAP_ARCHIVE_DIR");
}

TEST_F(AppConfigTest, AConfiguredArchiveDirBeatsTheEnvVar) {
    // File values take precedence over env everywhere else in this config
    // (see AppConfig.h), and this field must not be the exception.
    ::setenv("CPAP_ARCHIVE_DIR", "/env/archive", 1);
    AppConfig c;
    c.archive_dir = "/from/config";
    c.applyEnvFallbacks();
    EXPECT_EQ(c.archive_dir, "/from/config");
    ::unsetenv("CPAP_ARCHIVE_DIR");
}

TEST_F(AppConfigTest, EverySectionLoadReadsIsAlsoWrittenBySave) {
    // Structural guard: anything load() understands must survive save(), or a UI
    // write silently drops it. Adding a section to load() without adding it to
    // save() now fails here.
    AppConfig cfg;
    cfg.save(config_path_);

    std::ifstream f(config_path_);
    nlohmann::json saved;
    f >> saved;

    for (const char* section : {"database", "mqtt", "llm", "agent", "ml_training",
                                "o2ring", "airsense11", "airsense11_ble", "sleep_stage",
                                "sleephq", "cpapdash"}) {
        EXPECT_TRUE(saved.contains(section))
            << "save() drops the '" << section << "' section that load() reads";
    }
}

TEST_F(AppConfigTest, ToJsonExposesEverySectionTheUiEdits) {
    AppConfig cfg;
    auto j = cfg.toJson();
    for (const char* section : {"database", "mqtt", "llm", "agent", "ml_training",
                                "o2ring", "airsense11", "airsense11_ble", "sleep_stage",
                                "sleephq", "cpapdash"}) {
        EXPECT_TRUE(j.contains(section))
            << "GET /api/config hides the '" << section << "' section";
    }
}

TEST_F(AppConfigTest, AirSense11BluetoothSettingsSurviveSaveAndLoad) {
    // SDD-057: the direct Bluetooth switch and the machine's address. The
    // pairing itself never lands in config.json.
    AppConfig a;
    a.airsense11_ble.enabled = true;
    a.airsense11_ble.address = "AA:BB:CC:DD:EE:FF";
    a.airsense11.pull_hours = 4;
    a.save(config_path_);

    AppConfig b;
    ASSERT_TRUE(AppConfig::load(config_path_, b));
    EXPECT_TRUE(b.airsense11_ble.enabled);
    EXPECT_EQ(b.airsense11_ble.address, "AA:BB:CC:DD:EE:FF");
    EXPECT_EQ(b.airsense11.pull_hours, 4);

    auto j = b.toJson();
    EXPECT_EQ(j["airsense11_ble"]["enabled"], true);
    EXPECT_EQ(j["airsense11_ble"]["address"], "AA:BB:CC:DD:EE:FF");
    EXPECT_EQ(j["airsense11"]["pull_hours"], 4);

    std::ifstream f(config_path_);
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    EXPECT_EQ(text.find("masterPairKey"), std::string::npos);
    EXPECT_EQ(text.find("clientId"), std::string::npos);

    AppConfig defaults;
    EXPECT_FALSE(defaults.airsense11_ble.enabled);
    EXPECT_TRUE(defaults.airsense11_ble.address.empty());
}

// Setting a drifted O2Ring-S is a Settings option, on by default.
TEST_F(AppConfigTest, TheRingClockSettingIsOnByDefaultAndSurvivesSaveAndLoad) {
    AppConfig defaults;
    EXPECT_TRUE(defaults.o2ring.set_clock);
    EXPECT_EQ(defaults.toJson()["o2ring"]["set_clock"], true);

    AppConfig a;
    a.o2ring.set_clock = false;
    a.save(config_path_);
    AppConfig b;
    ASSERT_TRUE(AppConfig::load(config_path_, b));
    EXPECT_FALSE(b.o2ring.set_clock);
    EXPECT_EQ(b.toJson()["o2ring"]["set_clock"], false);

    // A config.json written before the setting existed reads as on.
    writeConfig(R"({"o2ring": {"enabled": true, "mode": "ble"}})");
    AppConfig old;
    ASSERT_TRUE(AppConfig::load(config_path_, old));
    EXPECT_TRUE(old.o2ring.set_clock);
}

// PR #106: the strict stream gap switch is a Settings option, off by default,
// kept in config.json and read back by the page.
TEST_F(AppConfigTest, TheStrictStreamGapSettingIsOffByDefaultAndSurvivesSaveAndLoad) {
    saveAndUnsetEnv("HMS_CPAP_STRICT_STREAM_GAPS");
    AppConfig defaults;
    EXPECT_FALSE(defaults.airsense11_ble.strict_stream_gaps);
    defaults.applyEnvFallbacks();
    EXPECT_FALSE(defaults.airsense11_ble.strict_stream_gaps) << "no variable: the default holds";
    EXPECT_EQ(defaults.toJson()["airsense11_ble"]["strict_stream_gaps"], false);

    AppConfig a;
    a.airsense11_ble.strict_stream_gaps = true;
    a.save(config_path_);
    AppConfig b;
    ASSERT_TRUE(AppConfig::load(config_path_, b));
    EXPECT_TRUE(b.airsense11_ble.strict_stream_gaps);
    EXPECT_EQ(b.toJson()["airsense11_ble"]["strict_stream_gaps"], true);

    // A config.json written before the setting existed reads as off.
    writeConfig(R"({"airsense11_ble": {"enabled": true, "capture": false}})");
    AppConfig old;
    ASSERT_TRUE(AppConfig::load(config_path_, old));
    EXPECT_FALSE(old.airsense11_ble.strict_stream_gaps);
}

// HMS_CPAP_STRICT_STREAM_GAPS switches it on for an install with no Settings
// page in reach (Docker, the HA add-on), as the other *_ENABLED variables do:
// it only switches on.
TEST_F(AppConfigTest, TheStrictStreamGapVariableSwitchesTheSettingOn) {
    saveAndUnsetEnv("HMS_CPAP_STRICT_STREAM_GAPS");   // restored once, in TearDown
    for (const char* on : {"1", "true"}) {
        setenv("HMS_CPAP_STRICT_STREAM_GAPS", on, 1);
        AppConfig c;
        c.applyEnvFallbacks();
        EXPECT_TRUE(c.airsense11_ble.strict_stream_gaps) << on;
    }
    for (const char* off : {"0", "false", "", "yes"}) {
        setenv("HMS_CPAP_STRICT_STREAM_GAPS", off, 1);
        AppConfig c;
        c.applyEnvFallbacks();
        EXPECT_FALSE(c.airsense11_ble.strict_stream_gaps) << off;
    }
    // On in config.json and 0 in the environment: on (the file wins, as for
    // every other setting here).
    setenv("HMS_CPAP_STRICT_STREAM_GAPS", "0", 1);
    writeConfig(R"({"airsense11_ble": {"strict_stream_gaps": true}})");
    AppConfig c;
    ASSERT_TRUE(AppConfig::load(config_path_, c));
    c.applyEnvFallbacks();
    EXPECT_TRUE(c.airsense11_ble.strict_stream_gaps);
}

TEST_F(AppConfigTest, AirSense11LiveStatsIsOffByDefaultAndSurvivesSaveAndLoad) {
    // The live figures are an option, off until it is turned on.
    AppConfig defaults;
    EXPECT_FALSE(defaults.airsense11_ble.live_stats);
    EXPECT_EQ(defaults.toJson()["airsense11_ble"]["live_stats"], false);

    AppConfig a;
    a.airsense11_ble.live_stats = true;
    a.save(config_path_);

    AppConfig b;
    ASSERT_TRUE(AppConfig::load(config_path_, b));
    EXPECT_TRUE(b.airsense11_ble.live_stats);
    EXPECT_EQ(b.toJson()["airsense11_ble"]["live_stats"], true);
}

// ── HMS_CPAP_DATA_DIR override (issue #16) ──────────────────────────────
// In a container $HOME is the writable layer, so config.json written there is
// destroyed by `docker compose down` and the next boot demands the setup wizard
// again. The image points HMS_CPAP_DATA_DIR at a declared volume instead.
TEST(AppConfigDataDirTest, HmsCpapDataDirOverridesHome) {
    setenv("HMS_CPAP_DATA_DIR", "/config", 1);
    EXPECT_EQ(hms_cpap::AppConfig::dataDir(), "/config");
    unsetenv("HMS_CPAP_DATA_DIR");
}

TEST(AppConfigDataDirTest, EmptyOverrideFallsBackToHome) {
    // An unset-but-present env var (compose writes these) must not resolve the
    // data dir to "", which would put config.json at the filesystem root.
    setenv("HMS_CPAP_DATA_DIR", "", 1);
    auto dir = hms_cpap::AppConfig::dataDir();
    EXPECT_FALSE(dir.empty());
    EXPECT_NE(dir.find(".hms-cpap"), std::string::npos);
    unsetenv("HMS_CPAP_DATA_DIR");
}

// The ML models follow the data folder. They were kept under $HOME whatever
// HMS_CPAP_DATA_DIR said, so the Docker image trained into its own writable layer
// and lost every model on a recreate.
TEST(AppConfigDataDirTest, MlModelsLiveInTheDataFolder) {
    setenv("HMS_CPAP_DATA_DIR", "/config", 1);
    const std::string want = (std::filesystem::path("/config") / "models").string();
    EXPECT_EQ(hms_cpap::AppConfig::mlModelDir(nullptr), want);
    hms_cpap::AppConfig cfg;
    EXPECT_EQ(hms_cpap::AppConfig::mlModelDir(&cfg), want);
    unsetenv("HMS_CPAP_DATA_DIR");
}

TEST(AppConfigDataDirTest, MlModelDirSettingWins) {
    setenv("HMS_CPAP_DATA_DIR", "/config", 1);
    hms_cpap::AppConfig cfg;
    cfg.ml_training.model_dir = "/srv/models";
    EXPECT_EQ(hms_cpap::AppConfig::mlModelDir(&cfg), "/srv/models");
    unsetenv("HMS_CPAP_DATA_DIR");
}

TEST(AppConfigDataDirTest, UnsetOverrideUsesLegacyHomeLocation) {
    unsetenv("HMS_CPAP_DATA_DIR");
    EXPECT_EQ(hms_cpap::AppConfig::dataDir(), hms_cpap::AppConfig::legacyDataDir());
}

// A pre-existing config at the legacy path is migrated, once, rather than the
// user silently getting a fresh one — this is what an install that bind-mounted
// the home directory as a workaround relies on.
TEST(AppConfigDataDirTest, LegacyConfigIsMigratedWhenTargetHasNone) {
    auto root = std::filesystem::temp_directory_path() / "hms_cpap_migrate_test";
    std::filesystem::remove_all(root);
    auto fake_home = root / "home";
    auto target = root / "config";
    std::filesystem::create_directories(fake_home / ".hms-cpap");
    std::filesystem::create_directories(target);

    {
        std::ofstream f(fake_home / ".hms-cpap" / "config.json");
        f << R"({"device_id":"migrated","setup_complete":true})";
    }

    // legacyDataDir() reads the platform's home variable: USERPROFILE on Windows.
#ifdef _WIN32
    const char* home_var = "USERPROFILE";
#else
    const char* home_var = "HOME";
#endif
    const char* prev_home = std::getenv(home_var);
    std::string saved_home = prev_home ? prev_home : "";
    setenv(home_var, fake_home.string().c_str(), 1);

    EXPECT_TRUE(hms_cpap::AppConfig::migrateLegacyDataDir(target.string()));
    EXPECT_TRUE(std::filesystem::exists(target / "config.json"));

    // Idempotent: a second call must not re-copy over a config the user has
    // since edited in the new location.
    EXPECT_FALSE(hms_cpap::AppConfig::migrateLegacyDataDir(target.string()));

    if (!saved_home.empty()) setenv(home_var, saved_home.c_str(), 1);
    std::filesystem::remove_all(root);
}

// --- Absent vs unreadable -----------------------------------------------------
//
// These were one `false` for most of the project's life, and the collapse had
// teeth: main.cpp treated "load failed" as "first run" and wrote defaults over
// the file, so one stray brace cost a user their device_id and their whole
// wizard result. A real config.json from a user who pasted archive_dir past the
// closing brace is the fixture below.

TEST_F(AppConfigTest, MissingFileReportsMissing) {
    AppConfig config;
    EXPECT_EQ(AppConfig::loadFile(config_path_, config),
              AppConfig::LoadStatus::Missing);
}

TEST_F(AppConfigTest, ValidFileReportsOk) {
    {
        std::ofstream out(config_path_);
        out << R"({"device_id":"cpap_resmed_1","web_port":8893})";
    }
    AppConfig config;
    EXPECT_EQ(AppConfig::loadFile(config_path_, config),
              AppConfig::LoadStatus::Ok);
    EXPECT_EQ(config.device_id, "cpap_resmed_1");
}

TEST_F(AppConfigTest, KeyWrittenPastTheClosingBraceIsRejectedNotIgnored) {
    // Verbatim shape of the field report: the key sits AFTER the root object's
    // closing brace, followed by a second brace. Under `f >> j` this parsed
    // cleanly and archive_dir simply did not exist, which is the worst of both
    // outcomes: the user's edit is gone and the program reports success.
    {
        std::ofstream out(config_path_);
        out << "{\n"
               "  \"device_id\": \"cpap_resmed_23243570851\",\n"
               "  \"web_port\": 8893\n"
               "},\n"
               "  \"archive_dir\": \"C:/Users/kendn/CPAPData\",\n"
               "\n"
               "}\n";
    }
    AppConfig config;
    std::string error;
    EXPECT_EQ(AppConfig::loadFile(config_path_, config, &error),
              AppConfig::LoadStatus::Invalid);
    EXPECT_FALSE(error.empty()) << "the parser's message is what tells the user where to look";
}

TEST_F(AppConfigTest, MalformedFileIsNeverMistakenForFirstRun) {
    // The precise regression: Invalid must not read as Missing, because that is
    // the branch that overwrites the user's file.
    {
        std::ofstream out(config_path_);
        out << "{ \"device_id\": \"cpap_resmed_1\" ";  // never closed
    }
    AppConfig config;
    const auto status = AppConfig::loadFile(config_path_, config);
    EXPECT_EQ(status, AppConfig::LoadStatus::Invalid);
    EXPECT_NE(status, AppConfig::LoadStatus::Missing);

    // And the file on disk is still the user's, byte for byte.
    std::ifstream check(config_path_);
    std::string contents((std::istreambuf_iterator<char>(check)),
                         std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, "{ \"device_id\": \"cpap_resmed_1\" ");
}

TEST_F(AppConfigTest, LoadWrapperStillReportsFalseForBothFailures) {
    AppConfig config;
    EXPECT_FALSE(AppConfig::load(config_path_, config));  // missing

    {
        std::ofstream out(config_path_);
        out << "{ not json";
    }
    EXPECT_FALSE(AppConfig::load(config_path_, config));  // invalid
}

// ── SDD-022: transport and format are two questions ─────────────────────────
//
// `source` answered two at once. local, lowenstein and sefam were never three
// sources; they were one source -- a folder on disk -- read by three parsers,
// all three reading CPAP_LOCAL_DIR. These pin the migration, because every
// existing install on disk has only `source` and must keep working untouched.

TEST(TransportFormatMigration, EveryLegacySourceMapsToAPair) {
    struct Case { const char* source; const char* transport; const char* format; };
    const Case cases[] = {
        {"ezshare",    "ezshare", "resmed"},
        {"fysetc",     "ezshare", "resmed"},   // removed: read as the default
        {"local",      "local",   "resmed"},
        {"lowenstein", "local",   "lowenstein"},
        {"sefam",      "local",   "sefam"},
        {"bmc",        "local",   "bmc"},     // SDD-049
        {"philips",    "local",   "philips"},
    };
    for (const auto& c : cases) {
        AppConfig cfg;
        cfg.source = c.source;
        cfg.migrateSource();
        EXPECT_EQ(cfg.transport, c.transport) << "source=" << c.source;
        EXPECT_EQ(cfg.format,    c.format)    << "source=" << c.source;
    }
}

// A value this build does not know is a user who downgraded, not a crash. It
// lands on today's default rather than throwing or leaving the pair empty.
TEST(TransportFormatMigration, AnUnknownSourceFallsBackToTheDefault) {
    AppConfig cfg;
    cfg.source = "nosuchsource";
    cfg.migrateSource();
    EXPECT_EQ(cfg.transport, "ezshare");
    EXPECT_EQ(cfg.format,    "resmed");
}

// Runs on every load, so running it twice must not drift.
TEST(TransportFormatMigration, MigrationIsIdempotent) {
    AppConfig cfg;
    cfg.source = "sefam";
    cfg.migrateSource();
    const auto t = cfg.transport, f = cfg.format;
    cfg.migrateSource();
    cfg.migrateSource();
    EXPECT_EQ(cfg.transport, t);
    EXPECT_EQ(cfg.format,    f);
}

// The compatibility write (rule 3): one release of writing `source` back, so an
// upgrade that gets rolled back does not strand the user with a config the old
// build cannot read. Derived from the pair, so it can never go stale.
TEST(TransportFormatMigration, TheLegacyValueRoundTrips) {
    for (const char* s : {"ezshare", "local", "lowenstein", "sefam", "bmc", "philips"}) {
        AppConfig cfg;
        cfg.source = s;
        cfg.migrateSource();
        EXPECT_EQ(cfg.legacySource(), s) << "round trip broke for " << s;
    }
}

// The whole point of the split: a transport question answered by asking about
// transport. Every FORMAT on a local folder is exempt, whatever the vendor,
// including one that does not exist yet.
TEST(TransportFormatMigration, ArchiveIsNeededByTransportNotByVendor) {
    AppConfig cfg;
    cfg.transport = "ezshare"; EXPECT_TRUE(cfg.needsArchive());

    cfg.transport = "local";
    for (const char* f : {"resmed", "lowenstein", "sefam", "philips", "notyetinvented"}) {
        cfg.format = f;
        EXPECT_FALSE(cfg.needsArchive())
            << "a folder on disk never needs an archive, whatever the format: " << f;
    }
}

// Rule 2. A config carrying BOTH -- written by an older build after a newer one
// has run -- must resolve to the new fields rather than silently reverting.
TEST_F(AppConfigTest, ExplicitTransportWinsOverALegacySource) {
    {
        std::ofstream out(config_path_);
        out << R"({"source":"ezshare","transport":"local","format":"sefam"})";
    }
    AppConfig config;
    ASSERT_TRUE(AppConfig::load(config_path_, config));
    EXPECT_EQ(config.transport, "local");
    EXPECT_EQ(config.format,    "sefam");
}

// The upgrade path every existing install takes: only `source` on disk.
TEST_F(AppConfigTest, ALegacyOnlyConfigMigratesOnLoad) {
    {
        std::ofstream out(config_path_);
        out << R"({"source":"lowenstein","local_dir":"/mnt/prisma"})";
    }
    AppConfig config;
    ASSERT_TRUE(AppConfig::load(config_path_, config));
    EXPECT_EQ(config.transport, "local");
    EXPECT_EQ(config.format,    "lowenstein");
    EXPECT_EQ(config.local_dir, "/mnt/prisma") << "migration must not disturb the rest";
}

// SDD-104 D3: the card switch is off by default and is saved and read back.
TEST_F(AppConfigTest, ServeCardsIsOffByDefaultAndRoundTrips) {
    AppConfig fresh;
    EXPECT_FALSE(fresh.serve_cards.enabled);

    AppConfig original;
    original.serve_cards.enabled = true;
    original.save(config_path_);
    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_TRUE(loaded.serve_cards.enabled);
    EXPECT_TRUE(loaded.toJson()["serve_cards"]["enabled"].get<bool>())
        << "the Settings page reads it from the API";
}

// --- web_bind_address (configurable web listener bind) ---

TEST_F(AppConfigTest, WebBindAddressDefaultsToIPv4Any) {
    AppConfig config;
    ASSERT_EQ(AppConfig::loadFile(config_path_, config), AppConfig::LoadStatus::Ok);
    EXPECT_EQ(config.web_bind_address, "0.0.0.0");
}

TEST_F(AppConfigTest, WebBindAddressReadsFromFile) {
    writeConfig(R"({"web_bind_address":"::"})");
    AppConfig config;
    ASSERT_EQ(AppConfig::loadFile(config_path_, config), AppConfig::LoadStatus::Ok);
    EXPECT_EQ(config.web_bind_address, "::");
}

TEST_F(AppConfigTest, WebBindAddressEmptyStringFromFileIsIgnored) {
    writeConfig(R"({"web_bind_address":""})");
    AppConfig config;
    ASSERT_EQ(AppConfig::loadFile(config_path_, config), AppConfig::LoadStatus::Ok);
    EXPECT_EQ(config.web_bind_address, "0.0.0.0");
}

TEST_F(AppConfigTest, WebBindAddressNonStringFromFileIsIgnored) {
    writeConfig(R"({"web_bind_address":8893})");
    AppConfig config;
    ASSERT_EQ(AppConfig::loadFile(config_path_, config), AppConfig::LoadStatus::Ok);
    EXPECT_EQ(config.web_bind_address, "0.0.0.0");
}

TEST_F(AppConfigTest, WebBindAddressEnvFallbackAppliesAtDefault) {
    saveAndSetEnv("HMS_CPAP_WEB_BIND_ADDRESS", "::");
    writeConfig(R"({"web_port":8893})");
    AppConfig config;
    ASSERT_EQ(AppConfig::loadFile(config_path_, config), AppConfig::LoadStatus::Ok);
    config.applyEnvFallbacks();
    EXPECT_EQ(config.web_bind_address, "::");
}

TEST_F(AppConfigTest, WebBindAddressConfigValueWinsOverEnv) {
    saveAndSetEnv("HMS_CPAP_WEB_BIND_ADDRESS", "::");
    writeConfig(R"({"web_bind_address":"192.0.2.7"})");
    AppConfig config;
    ASSERT_EQ(AppConfig::loadFile(config_path_, config), AppConfig::LoadStatus::Ok);
    config.applyEnvFallbacks();
    EXPECT_EQ(config.web_bind_address, "192.0.2.7");
}

TEST_F(AppConfigTest, WebBindAddressRoundTripsThroughSave) {
    AppConfig config;
    config.web_bind_address = "::";
    config.save(config_path_);
    AppConfig loaded;
    ASSERT_TRUE(AppConfig::load(config_path_, loaded));
    EXPECT_EQ(loaded.web_bind_address, "::");
    EXPECT_EQ(loaded.toJson()["web_bind_address"].get<std::string>(), "::")
        << "the Settings page reads it from the API";
}
