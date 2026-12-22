#pragma once
#include <string>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace hms_cpap {

struct AppConfig {
    // Device. SDD-050: the defaults name no machine. The id was a real
    // AirSense serial and the name "ResMed AirSense 10", so every install that
    // never set them announced itself to Home Assistant as that one machine.
    // Only a NEW install gets these: the first run writes both into
    // config.json, and an id is a key (SDD-042), so an existing one, whatever
    // it is, is never rewritten.
    static constexpr const char* kDefaultDeviceId = "cpapdash";
    static constexpr const char* kDefaultDeviceName = "CPAP";
    /// What a config.json that omits the keys has always meant. Kept for those
    /// files only (see loadFile); never given to a new install.
    static constexpr const char* kLegacyDeviceId = "cpap_resmed_23243570851";
    static constexpr const char* kLegacyDeviceName = "ResMed AirSense 10";
    std::string device_id = kDefaultDeviceId;
    std::string device_name = kDefaultDeviceName;
    /// SDD-051: an id someone chose. Never moved to a generated one, even when
    /// it is one of the old fixed defaults. The HA add-on sets it when its
    /// device_id option is filled in.
    bool device_id_pinned = false;
    /// SDD-051: set while an install's nights move off an old default id, and
    /// cleared once they and its Home Assistant topics have. A start that finds
    /// it finishes the move instead of minting a second id.
    std::string device_id_previous;
    /// #94 follow-up: whether this install ever published under
    /// device_id_previous, so its retained Home Assistant topics are its own to
    /// clear. A move starts it false; nights found under the old id make it
    /// true. A move an older build began has no key and keeps that build's
    /// meaning: true. Written only while a move is under way.
    bool device_id_previous_published = true;

    // ── Data source: TWO questions, not one (SDD-022) ───────────────────────
    //
    // `transport` is WHERE files come from. `format` is WHAT they are. These
    // used to be one field, `source`, whose five values answered both at once:
    // local, lowenstein and sefam were never three sources, they were one
    // source -- a folder on disk -- read by three different parsers, all three
    // reading CPAP_LOCAL_DIR.
    //
    // Splitting them is what lets a question about transport be answered by
    // asking about transport. PreflightService::sourceNeedsArchive used to mean
    // "did this arrive over a network, so must we write it down first?" and
    // answered it by enumerating vendor names, which was correct for sefam only
    // because nobody had updated it yet.
    //
    // `source` is still READ for migration and still WRITTEN for one release,
    // so an upgrade that gets rolled back does not strand the user. See
    // migrateSource() below, which is the ONLY place the mapping lives.
    std::string transport = "ezshare";  // ezshare | flashair | local
    std::string format    = "resmed";   // resmed | lowenstein | sefam | bmc | philips | resvent

    /// LEGACY. Kept so a config written by an older build still loads, and so
    /// this build keeps writing something an older build can read. Do not branch
    /// on it in new code -- branch on transport and format.
    std::string source = "ezshare";  // "ezshare" (HTTP), "local"

    /// Derive transport+format from the legacy `source`. THE ONLY PLACE THIS
    /// MAPPING EXISTS -- if you find yourself writing `== "lowenstein"` anywhere
    /// else, that is the bug this SDD was written to prevent.
    ///
    /// Idempotent by construction: it reads `source` and writes the pair, so
    /// running it twice produces the same answer. An unknown value falls back to
    /// today's default rather than throwing; a config naming a source this build
    /// does not have is a user who downgraded, not a crash.
    void migrateSource() {
        transport = transportForSource(source);
        format    = formatForSource(source);
    }

    /// The mapping itself, callable without an AppConfig.
    ///
    /// BurstCollectorService reads CPAP_SOURCE straight from ConfigManager
    /// rather than through an AppConfig, and it must not carry its own copy of
    /// this table -- a second copy is exactly the defect SDD-022 exists to
    /// remove. These are that table; migrateSource() above is a thin caller.
    static std::string transportForSource(const std::string& src) {
        if (src == "lowenstein" || src == "sefam" || src == "bmc" || src == "philips" ||
            src == "resvent" || src == "local")
            return "local";
        if (src == "fysetc") return supportedTransport(src);   // removed: says so
        if (src == "flashair") return "flashair";               // SDD-056
        return "ezshare";   // ezshare, and anything unknown
    }
    static std::string formatForSource(const std::string& src) {
        if (src == "lowenstein") return "lowenstein";
        if (src == "sefam")      return "sefam";
        if (src == "bmc")        return "bmc";      // SDD-049: BMC / React Health Luna
        if (src == "philips")    return "philips";
        if (src == "resvent")    return "resvent";  // SDD-095: Resvent iBreeze
        return "resmed";    // local, ezshare, and anything unknown
    }

    /// The Fysetc raw-sector source was removed. A config or environment that
    /// still names it reads as the default, ez Share, the way any transport
    /// this build does not have does, and says so where it is read, so the
    /// service starts instead of failing on a source that is gone.
    static std::string supportedTransport(const std::string& t) {
        if (t != "fysetc") return t;
        std::cerr << "Config: the Fysetc source has been removed; using ez Share instead. "
                     "Choose the source in Settings." << std::endl;
        return "ezshare";
    }

    /// The reverse, for the compatibility write (migration rule 3) and for
    /// anything still asking the old question. One release from now the write
    /// goes away and this becomes read-only history.
    std::string legacySource() const {
        if (transport == "local") {
            if (format == "lowenstein") return "lowenstein";
            if (format == "sefam")      return "sefam";
            if (format == "bmc")        return "bmc";
            if (format == "philips")    return "philips";
            if (format == "resvent")    return "resvent";
            return "local";
        }
        return transport;   // ezshare
    }

    /// What the collector builds for a transport/format pair, the same answer
    /// at start and on a Settings reload. "local" for a ResMed folder, the
    /// format for any other folder, "sefam_ezshare" for a Sefam card behind an
    /// ez Share (SDD-031), "bmc_ezshare" for a Luna card behind one (SDD-060),
    /// "sefam_flashair" and "bmc_flashair" for the same cards behind a
    /// FlashAir, read the same way, else the transport. A Löwenstein behind an
    /// ez Share is not a pair: the Prisma answers the ez Share with error 601.
    /// Nor is a Resvent behind one (SDD-095 D2): no WiFi SD card has been
    /// tried in an iBreeze, so that pair reads as the transport alone.
    static std::string collectorSource(const std::string& transport,
                                       const std::string& format) {
        if (transport == "local") return format == "resmed" ? "local" : format;
        if (transport == "ezshare" && format == "sefam") return "sefam_ezshare";
        if (transport == "ezshare" && format == "bmc") return "bmc_ezshare";
        if (transport == "ezshare" && format == "philips") return "philips_ezshare";
        if (transport == "flashair" && format == "sefam") return "sefam_flashair";
        if (transport == "flashair" && format == "bmc") return "bmc_flashair";
        return transport;
    }

    /// Did these files arrive over a NETWORK, and therefore need writing down
    /// before anything can read them?
    ///
    /// A transport question, answered by asking about transport. It used to
    /// enumerate vendor names, which meant every new machine was a chance to get
    /// it wrong -- and it was already only accidentally right for Sefam.
    bool needsArchive() const {
        return transport == "ezshare" || transport == "flashair";
    }
    std::string ezshare_url = "http://192.168.4.1";
    bool ezshare_range = true;
    /// SDD-074 (decision 2): the clock times are shown on: "machine"
    /// (the default: what the machine's own screen shows, as stored) or
    /// "host" (this computer's clock).
    std::string display_clock = "machine";
    /// The nightly usage target, in hours: the dashboard's "Xh+ target met".
    /// 4 h by default, the usual insurance compliance rule; 1 to 12. The local
    /// narrator's fact block keeps "% of 8h target" (what it was trained on).
    int usage_target_hours = kDefaultUsageTargetHours;
    static constexpr int kDefaultUsageTargetHours = 4;
    static constexpr int kMinUsageTargetHours = 1;
    static constexpr int kMaxUsageTargetHours = 12;
    static int usageTargetHoursOf(long long v) {
        if (v < kMinUsageTargetHours) return kMinUsageTargetHours;
        if (v > kMaxUsageTargetHours) return kMaxUsageTargetHours;
        return static_cast<int>(v);
    }
    /// SDD-082 D-082-2: the last compliance rule a report was generated with,
    /// remembered so the Reports page opens on it (CpapDash keeps it on the
    /// account). 0 hours: never set, and the rule starts from the usage
    /// target above and 70 %.
    double compliance_rule_hours = 0;
    int compliance_rule_share = kDefaultComplianceRuleShare;
    static constexpr int kDefaultComplianceRuleShare = 70;
    /// A stored rule's hours as read back: 0.5 to 24, else 0 (not set).
    static double complianceRuleHoursOf(double v) {
        return (v >= 0.5 && v <= 24.0) ? v : 0.0;
    }
    /// A stored rule's percent as read back: 1 to 100, else 70.
    static int complianceRuleShareOf(long long v) {
        return (v >= 1 && v <= 100) ? static_cast<int>(v) : kDefaultComplianceRuleShare;
    }
    /// The rule a report starts from: the remembered one, else the usage
    /// target's hours at 70 %.
    double complianceRuleHoursOrTarget() const {
        return compliance_rule_hours > 0 ? compliance_rule_hours : static_cast<double>(usage_target_hours);
    }
    /// SDD-056: a FlashAir on the home WiFi (APPMODE=5) answers by mDNS.
    std::string flashair_url = "http://flashair.local";
    /// SDD-041 D1: apply a newer release without asking, once the collector is
    /// idle. Off by default: a therapy data collector should not change under
    /// its owner unasked. The check itself always runs.
    bool auto_update = false;
    /// SDD-010: the SD card ROOT when source=="local", the folder holding BOTH
    /// STR.edf and DATALOG, never DATALOG itself. Sessions are read from
    /// <local_dir>/DATALOG/<YYYYMMDD>/ and STR.edf is resolved at <local_dir>
    /// and nowhere else. Validated by classifyLocalDir() (utils/CardLayout.h);
    /// a path pointed one level too deep is refused rather than repaired.
    ///
    /// For source=="lowenstein" this is a Prisma tree instead (a SERIAL folder,
    /// no DATALOG), so the card classifier deliberately does not apply.
    std::string local_dir;
    /// Where reconstructed card files are archived.
    ///
    /// SDD-006 section 4: choosing the Mule and Miner REQUIRES this, because the
    /// bridge hands over raw files that have to land somewhere before they can be
    /// parsed. It was previously reachable only as the CPAP_ARCHIVE_DIR env var,
    /// which the wizard cannot write, so a first-run user had no way to set the
    /// one thing their chosen source needs.
    std::string archive_dir;
    int burst_interval = 65;
    /// SDD-001: how far SpO2 must fall below its rolling baseline, in percent,
    /// to count as a desaturation (events, count and ODI). 3 is the parser's
    /// DesatParams default (the AASM rule); 4 is the CMS rule. 1 to 10 accepted.
    /// Applies to nights saved after it changes. Exported as DESAT_DROP_PCT.
    double desat_drop_pct = 3.0;

    // Web server
    int web_port = 8893;
    /// Address the web listener binds to. "0.0.0.0" (the default) is the
    /// historical IPv4-only bind. "::" binds dual-stack, so the server also
    /// answers on the container's IPv6 address — what an IPv6-only Docker
    /// network needs. HMS_CPAP_WEB_BIND_ADDRESS applies while this is left at
    /// the default (the HEALTH_CHECK_PORT convention).
    std::string web_bind_address = "0.0.0.0";
    std::string static_dir = "./static/browser";

    // Database
    struct Database {
        std::string type = "sqlite";  // "sqlite", "mysql", "postgresql"
        std::string sqlite_path;      // defaults to ~/.hms-cpap/cpap.db
        std::string host;
        int port = 0;
        std::string name;
        std::string user;
        std::string password;
    } database;

    // MQTT (optional)
    struct Mqtt {
        bool enabled = false;
        std::string broker;
        int port = 1883;
        std::string username;
        std::string password;
        std::string client_id = "hms_cpap";
    } mqtt;

    // LLM (optional)
    struct Llm {
        bool enabled = false;
        std::string provider = "ollama";
        std::string endpoint;
        std::string model;
        std::string api_key;
        int max_tokens = 1024;
        std::string prompt_file;
    } llm;

    // Agent (optional, requires LLM + PostgreSQL)
    struct Agent {
        bool enabled = false;
        std::string embed_model = "nomic-embed-text";
        double temperature = 0.3;
        int max_iterations = 5;
    } agent;

    // ML Training (optional)
    struct MlTraining {
        bool enabled = false;
        std::string schedule = "weekly";  // "daily", "weekly", "monthly"
        std::string model_dir;            // default: empty (uses dataDir()/models)
        int min_days = 30;                // minimum therapy days before training
        int max_training_days = 0;        // 0 = use all data, >0 = limit lookback
    } ml_training;

    // O2 Ring Oximetry (optional)
    struct O2Ring {
        bool enabled = false;
        std::string mode = "http";      // "http" or "ble"
        std::string mule_url;           // e.g. "http://cpapdash.local"
        /// Set an O2Ring-S whose clock has drifted to the time now, when it
        /// is not measuring. Direct Bluetooth only.
        bool set_clock = true;
    } o2ring;

    // An AirSense 11 read over its own Bluetooth, through the bridge
    // (optional). For a machine whose SD slot cannot power a WiFi card: the
    // bridge pairs with the machine once (the code on its screen, entered on
    // the bridge's own page) and answers the machine's daily summary at
    // GET <mule_url>/airsense11/summary. The nights it yields are the
    // machine's own figures, as STR.edf carries them; no waveforms.
    struct AirSense11 {
        bool enabled = false;
        std::string mule_url;           // empty: the O2 ring's mule_url
        int pull_hours = 6;             // how often the summary is asked for
    } airsense11;

    // An AirSense 11 read over its own Bluetooth by this host directly, no
    // bridge (SDD-057). Needs a build with BUILD_WITH_BLE and a Bluetooth
    // adapter. The pairing is made once from the Devices page and kept in
    // <data_dir>/as11.json, never here. The summary is pulled every
    // airsense11.pull_hours. With this on, the bridge client is not used: the
    // machine holds one pairing at a time.
    struct AirSense11Ble {
        bool enabled = false;
        // Issue #108: the machine this install is paired with. Set by hand,
        // or filled in by hms-cpap after the pairing (or, on an install paired
        // before 7.1.1, by the first machine that opens a session with the
        // pairing's keys). From then on only that machine is connected to.
        // Empty, before either: the first AirSense 11 the scan finds. An
        // address set by hand is never replaced.
        std::string address;
        // Issue #108: that machine's serial, from its first session. Lets
        // the scan pass over other ResMed machines by their advert name
        // ("ResMed <serial tail>") even without an address.
        std::string paired_serial;
        // SDD-071: record every message of each night's stream, as the machine
        // sent it, to <data_dir>/as11/<serial>/capture/. Off: nothing changes.
        // Applies live from the next stream, no restart.
        bool capture = false;
        // Issue #103 / PR #106: how the night writer every AirSense 11 stream
        // feeds (this host's Bluetooth and a bridge's) treats a gap between
        // received blocks. Off: a gap under 60 s is joined, its samples zero.
        // On: the waveform is split at every gap, nothing missing is drawn.
        // HMS_CPAP_STRICT_STREAM_GAPS=1 switches it on (applyEnvFallbacks).
        // Applies live from the next block; written files are not changed.
        bool strict_stream_gaps = false;
        // The machine's live figures (leak, pressure, respiratory
        // rate...) while it streams therapy, as Home Assistant sensors.
        // Off by default. Applies live, no restart.
        bool live_stats = false;
    } airsense11_ble;

    /// Issue #108: the machine the pairing belongs to, as the Bluetooth
    /// client found it. The address is taken only when none is set (one set
    /// by hand wins); the serial whenever it is known and differs. True when
    /// anything changed, so the caller saves.
    bool rememberAs11Machine(const std::string& address, const std::string& serial) {
        bool changed = false;
        if (airsense11_ble.address.empty() && !address.empty()) {
            airsense11_ble.address = address;
            changed = true;
        }
        if (!serial.empty() && airsense11_ble.paired_serial != serial) {
            airsense11_ble.paired_serial = serial;
            changed = true;
        }
        return changed;
    }
    /// Issue #108: "Forget / pair a different machine": the saved machine
    /// goes with the pairing, so the next pairing may find another one. True
    /// when anything changed.
    bool forgetAs11Machine() {
        const bool had = !airsense11_ble.address.empty() || !airsense11_ble.paired_serial.empty();
        airsense11_ble.address.clear();
        airsense11_ble.paired_serial.clear();
        return had;
    }

    // A Philips DreamStation 2 read over its own Bluetooth by this host,
    // after the night (SDD-064). Needs a Bluetooth build. The pairing is the
    // OS's own (the six-digit code on the machine, confirmed on the Devices
    // page) and the per-stream bookmarks live in <data_dir>/ds2.json, never
    // here. SDD-064 D5a: the machine says nothing about therapy over
    // Bluetooth, so its owner chooses: read once a day at read_at (local), or
    // only when asked ("Read now"). Another source saying the night ended
    // reads it in both; nothing reads while a mask is on.
    struct Ds2Ble {
        bool enabled = false;
        std::string address;            // empty: the first DreamStation 2 the scan finds
        std::string read_mode = "daily";   // "daily" | "manual"
        std::string read_at = "11:00";     // HH:MM, local, with "daily"
        // SDD-065 D8: what a read through a Mule & Miner asks for besides the
        // records: "both" (records and the card's own files), "sealed" (the
        // card files only, no nights here) or "plain" (records only).
        std::string card = "both";
    } ds2_ble;

    // A Löwenstein prisma read over its own Bluetooth by this host
    // (SDD-085). Needs a Bluetooth build. Pairing is on the Devices page (the
    // four-digit code on the machine's screen); the reader's own key and the
    // bond's identity live in <data_dir>/prisma/prisma.json, never here.
    // Live values while the blower runs; the after-night read follows the
    // DreamStation 2's rule (SDD-064 D5a): daily at read_at or only when
    // asked, plus another source's night end, never while therapy runs.
    struct PrismaBle {
        bool enabled = false;
        std::string address;               // empty: the first prisma the scan finds
        std::string read_mode = "daily";   // "daily" | "manual"
        std::string read_at = "11:00";     // HH:MM, local, with "daily"
    } prisma_ble;

    // SDD-090: machines the CpapDash Home Assistant integration owns. An
    // owned machine is sent to Home Assistant only through the integration
    // (/api/ha/watch), never over MQTT. Changed only by an explicit claim or
    // release (ha/HaWatch.h), never by a timer.
    struct HaIntegration {
        struct Owner {
            std::string device_id;
            std::string ha_id;
            std::string name;
            int64_t since = 0;
        };
        std::vector<Owner> owners;
    } ha_integration;

    // The Sleep Bridge local stream (docs/SLEEP_BRIDGE_LOCAL_STREAM.md): a
    // bridge on the local network streams its card's sector writes to
    // ws://<this host>:<port>/sleepbridge/v1/device, and the card files are
    // rebuilt under <data_dir>/sleepbridge/<bridge>/. In a build without the
    // Sleep Bridge component the port still listens and refuses bridges.
    struct SleepBridge {
        bool enabled = true;
        int port = 8894;
        // The public Sleep Bridge release feed, read on a bridge's hello and
        // when the Devices page loads, so the page can offer the release.
        // Empty: no check (an install with no internet). It answers 403
        // until it is published; the page then offers a file upload.
        std::string release_feed = "https://fw.cpapdash.com/public/tapper/latest.json";
    } sleep_bridge;

    // SDD-104 (D3): "Let devices on the home network read the card". Off by
    // default. On, /dir, /download and /api/status answer with this install's
    // one machine's card to anyone on the network, with no credential, the way
    // an ez Share card does. Refused through the remote relay.
    struct ServeCards {
        bool enabled = false;
    } serve_cards;

    // Sleep Stage Inference (optional)
    struct SleepStage {
        bool enabled = false;
        bool live_inference = true;
        std::string model_dir;          // default: empty (uses dataDir()/models)
        std::string model_version = "shhs-rf-v1";
    } sleep_stage;

    // Support log. A copy of everything the process prints, kept on disk so a
    // user can send it. On by default: a log that has to be switched on is
    // never on when the thing you needed it for happened.
    struct Logging {
        bool enabled = true;
        std::string file;        // empty = FileLogger::defaultPath()
        int max_mb = 5;          // rotate past this size
        int keep = 3;            // rotated files retained
    } logging;

    // SleepHQ export (optional) — push completed sessions' raw SD files to SleepHQ.
    struct SleepHQ {
        bool enabled = false;
        std::string client_id;
        std::string client_secret;
        bool auto_on_session = true;   // export when a live session completes
        bool auto_on_backfill = true;  // export when a local-mode / backfill folder ingests
        int quiet_minutes = 15;        // archive must be quiet this long before export (SDD-003)
    } sleephq;

    /// SDD-020 optional read-only pull of the patient's own nights from ResMed's
    /// myAir, so their score and its four sub-scores can sit next to ours.
    ///
    /// THE PASSWORD IS NOT KEPT. It is used once, to sign in, and is erased from
    /// this structure and from the file the moment a refresh token comes back.
    /// ResMed's Okta application grants `offline_access`, so one sign-in yields a
    /// token that can be exchanged for access tokens from then on; there is no
    /// reason to hold the account password as well, and holding it would be the
    /// worst credential in this file by some distance since it is reusable on
    /// ResMed's own website.
    ///
    /// The refresh token is still a bearer credential: whoever holds it can read
    /// this account's myAir data. It is a strictly smaller blast radius, it can
    /// be revoked from the myAir account without a password change, and it is
    /// useless for signing in as the user anywhere.
    ///
    /// Nothing downstream may depend on this. The API is undocumented and ResMed
    /// can change it without notice, so a failure here degrades to "myAir
    /// unavailable" and never blocks a sweep, a parse or a report.
    struct MyAir {
        bool enabled = false;
        std::string region = "NA";   // "NA" or "EU"; anything else falls back to NA
        std::string username;
        /// Write-once. Supply it to sign in the first time; it is erased as soon
        /// as a refresh token replaces it and is never written back to the file.
        std::string password;
        /// What is actually kept, and what every subsequent sign-in uses.
        std::string refresh_token;
        /// Okta's remembered-device cookie, written back after a successful
        /// sign-in. Without it a region with an email factor asks for a code on
        /// every start, which a headless service cannot answer.
        std::string device_token;
        int poll_minutes = 60;       // myAir updates once a day; hourly is generous
    } myair;

    /// SDD-004 optional cloud mirror of equipment/supplies to hms-cpapdash-api.
    /// Local is always the source of truth; with enabled=false the whole equipment
    /// feature works untouched. Auth is a pasted long-lived TOKEN rather than an
    /// account password, so no cloud password is ever at rest here and it can be
    /// revoked without changing the account.
    struct {
        bool enabled = false;
        std::string api_url = "https://api.cpapdash.com";
        std::string token;
        bool auto_sync = false;        // also sync on the burst sweep after local edits
        /// platform SDD-059 D10: "Send my nights to CpapDash". Its own switch,
        /// off by default, on the same token. On, every card file hms-cpap
        /// holds goes to wss://api.cpapdash.com/socket/v1/hms; off or on again,
        /// the record of what was sent is cleared.
        bool stream = false;
        /// "Let CpapDash support read this install's logs". The owner's own
        /// switch, off by default: on, the support log's tail is answered to
        /// CpapDash support over the same socket and followed while they
        /// watch, every line with its secrets masked. Off, a request is
        /// refused and nothing leaves. Nothing but this install can set it.
        bool support_logs = false;
        /// hms-cpap SDD-100 R1: "Let my paired phones reach this install from
        /// anywhere". Off by default, on the same token. On, hms-cpap holds
        /// wss://hms.cpapdash.com/v1/install; off, it says so and closes every
        /// phone's channel. Capture, the stream and the dashboard are untouched.
        bool remote = false;
    } cpapdash;

    /// SDD-078: the night's SpO2 from Garmin Connect, as an oximetry source.
    /// Every credential is a setting, kept and masked the way the CpapDash
    /// token is (D1): the account's email and password, and Garmin's own
    /// session tokens beside them, so a refresh or a new sign-in needs nobody
    /// at the keyboard unless Garmin asks for an MFA code. Garmin's API is
    /// unofficial; a change there shows on the Devices page's Garmin card.
    struct Garmin {
        bool enabled = false;
        std::string email;
        std::string password;
        /// Garmin's bearer token, its refresh token and the client they were
        /// issued to (the DI OAuth2 exchange).
        std::string access_token;
        std::string refresh_token;
        std::string client_id;
        /// Garmin's displayName for the account (the sleep URL needs it) and
        /// the watch it last synced from ("Garmin Fenix 7X").
        std::string display_name;
        std::string device_name;
    } garmin;

    /// SDD-098: an Apple Watch's night, pushed from the iPhone to
    /// POST /api/health/apple. The token is made on the Apple Watch card;
    /// empty means not set up, and the route then answers 404.
    struct AppleHealth {
        std::string token;
    } apple_health;

    /// SDD-080 D7: a DreamStation 2 card is read through the user's own OSCAR.
    /// The program (found where each OS's installer puts it when left empty),
    /// OSCAR's data folder, and hms-cpap's own profile in it, beside the
    /// user's. Saved through PUT /api/oscar, which checks all three.
    struct Oscar {
        std::string program;
        std::string data_dir;
        std::string profile = "hms-cpap";
    } oscar;

    /// SDD-013: the local sleep model that writes each closed night's summary
    /// from the database, with no network. PUT /api/config changes neither
    /// field. D-701-2 (7.0.1): on by default. While `set_by_user` is false,
    /// LocalModelService decides `enabled` at start-up: on when a verified
    /// model is in place (the bundled one, or one installed), off when there
    /// is none. Only the Settings switch (POST /api/local-model/enable and
    /// disable) and "load model from file" set `set_by_user`, and from then
    /// on `enabled` is the user's choice, kept as saved.
    struct LocalModel {
        bool enabled = true;
        bool set_by_user = false;
        std::string model_dir;          // default: empty (uses dataDir()/models)
    } local_model;

    bool setup_complete = false;

    /// Fill empty config fields from environment variables (fallback).
    /// Call AFTER loading config.json so file values take precedence.
    void applyEnvFallbacks() {
        auto env = [](const char* name) -> std::string {
            const char* v = std::getenv(name);
            return v ? v : "";
        };
        auto envInt = [&](const char* name, int def) -> int {
            auto s = env(name);
            return s.empty() ? def : std::stoi(s);
        };

        // Device / source
        if (device_id.empty())   device_id   = env("CPAP_DEVICE_ID");
        if (device_name.empty()) device_name = env("CPAP_DEVICE_NAME");
        if (source.empty())      source      = env("CPAP_SOURCE");

        // SDD-022. CPAP_SOURCE keeps working: docs/REFERENCE.md, quickstart.sh,
        // every Docker invocation in the changelog and the HA add-on all pass
        // it. The new pair takes precedence when explicitly set.
        {
            const auto t = env("CPAP_TRANSPORT");
            const auto f = env("CPAP_FORMAT");
            if (!t.empty()) transport = supportedTransport(t);
            if (!f.empty()) format    = f;
        }
        if (ezshare_url.empty()) ezshare_url = env("EZSHARE_BASE_URL");
        if (flashair_url.empty()) flashair_url = env("FLASHAIR_BASE_URL");
        {
            auto v = env("EZSHARE_SUPPORTS_RANGE");
            if (v == "false" || v == "0") ezshare_range = false;
        }
        if (local_dir.empty())   local_dir   = env("CPAP_LOCAL_DIR");
        if (archive_dir.empty()) archive_dir = env("CPAP_ARCHIVE_DIR");
        if (burst_interval == 65) {
            int v = envInt("BURST_INTERVAL", 0);
            if (v > 0) burst_interval = v;
        }
        if (web_port == 8893) {
            int v = envInt("HEALTH_CHECK_PORT", 0);
            if (v > 0) web_port = v;
        }
        if (web_bind_address == "0.0.0.0") {
            auto v = env("HMS_CPAP_WEB_BIND_ADDRESS");
            if (!v.empty()) web_bind_address = v;
        }

        // Database — env vars imply postgresql
        if (database.host.empty()) database.host = env("DB_HOST");
        if (database.name.empty()) database.name = env("DB_NAME");
        if (database.user.empty()) database.user = env("DB_USER");
        if (database.password.empty()) database.password = env("DB_PASSWORD");
        if (database.port == 0) {
            int v = envInt("DB_PORT", 0);
            if (v > 0) database.port = v;
        }
        // If DB credentials came from env, switch type to postgresql
        if (database.type == "sqlite" && !database.host.empty() && !database.name.empty())
            database.type = "postgresql";

        // MQTT — env vars imply enabled
        if (mqtt.broker.empty())    mqtt.broker    = env("MQTT_BROKER");
        if (mqtt.username.empty())  mqtt.username  = env("MQTT_USER");
        if (mqtt.password.empty())  mqtt.password  = env("MQTT_PASSWORD");
        if (mqtt.client_id == "hms_cpap") {
            auto v = env("MQTT_CLIENT_ID");
            if (!v.empty()) mqtt.client_id = v;
        }
        if (mqtt.port == 1883) {
            int v = envInt("MQTT_PORT", 0);
            if (v > 0) mqtt.port = v;
        }
        if (!mqtt.enabled && !mqtt.broker.empty())
            mqtt.enabled = true;

        // LLM
        if (llm.endpoint.empty()) llm.endpoint = env("LLM_ENDPOINT");
        if (llm.model.empty())    llm.model    = env("LLM_MODEL");
        if (llm.api_key.empty())  llm.api_key  = env("LLM_API_KEY");
        if (llm.provider == "ollama") {
            auto v = env("LLM_PROVIDER");
            if (!v.empty()) llm.provider = v;
        }
        if (llm.prompt_file.empty()) llm.prompt_file = env("LLM_PROMPT_FILE");
        if (llm.max_tokens == 1024) {
            int v = envInt("LLM_MAX_TOKENS", 0);
            if (v > 0) llm.max_tokens = v;
        }
        if (!llm.enabled && env("LLM_ENABLED") == "true")
            llm.enabled = true;

        // Agent
        if (!agent.enabled && env("AGENT_ENABLED") == "true")
            agent.enabled = true;
        if (agent.embed_model == "nomic-embed-text") {
            auto v = env("AGENT_EMBED_MODEL");
            if (!v.empty()) agent.embed_model = v;
        }

        // SleepHQ export
        if (!sleephq.enabled && env("SLEEPHQ_ENABLED") == "true")
            sleephq.enabled = true;
        if (sleephq.client_id.empty())     sleephq.client_id = env("SLEEPHQ_CLIENT_ID");
        if (sleephq.client_secret.empty()) sleephq.client_secret = env("SLEEPHQ_CLIENT_SECRET");
        if (sleephq.quiet_minutes == 15) {
            auto v = env("SLEEPHQ_QUIET_MINUTES");
            if (!v.empty()) sleephq.quiet_minutes = std::stoi(v);
        }

        // myAir (SDD-020). The env path exists mainly so a container can be
        // handed credentials without them being written into config.json.
        if (!myair.enabled && env("MYAIR_ENABLED") == "true")
            myair.enabled = true;
        if (myair.username.empty()) myair.username = env("MYAIR_USERNAME");
        if (myair.password.empty()) myair.password = env("MYAIR_PASSWORD");
        if (myair.region == "NA") {
            auto v = env("MYAIR_REGION");
            if (!v.empty()) myair.region = v;
        }
        if (myair.poll_minutes == 60) {
            auto v = env("MYAIR_POLL_MINUTES");
            if (!v.empty()) myair.poll_minutes = std::stoi(v);
        }

        // ML Training
        if (!ml_training.enabled && env("ML_ENABLED") == "true")
            ml_training.enabled = true;
        if (ml_training.schedule == "weekly") {
            auto v = env("ML_SCHEDULE");
            if (!v.empty()) ml_training.schedule = v;
        }
        if (ml_training.model_dir.empty()) ml_training.model_dir = env("ML_MODEL_DIR");
        if (ml_training.max_training_days == 0) {
            int v = envInt("ML_MAX_TRAINING_DAYS", 0);
            if (v > 0) ml_training.max_training_days = v;
        }
        if (ml_training.min_days == 30) {
            int v = envInt("ML_MIN_DAYS", 0);
            if (v > 0) ml_training.min_days = v;
        }

        // PR #106: the strict AirSense 11 gap policy. Like the other switches
        // here, the variable only switches it on; the Settings page sets it
        // for an install without one.
        if (!airsense11_ble.strict_stream_gaps) {
            const auto v = env("HMS_CPAP_STRICT_STREAM_GAPS");
            if (v == "1" || v == "true") airsense11_ble.strict_stream_gaps = true;
        }

        // Sleep Stage
        if (!sleep_stage.enabled && env("SLEEP_STAGE_ENABLED") == "true")
            sleep_stage.enabled = true;
        {
            auto v = env("SLEEP_STAGE_LIVE");
            if (v == "false" || v == "0") sleep_stage.live_inference = false;
        }
        if (sleep_stage.model_dir.empty()) sleep_stage.model_dir = env("SLEEP_STAGE_MODEL_DIR");
        if (sleep_stage.model_version == "shhs-rf-v1") {
            auto v = env("SLEEP_STAGE_MODEL_VERSION");
            if (!v.empty()) sleep_stage.model_version = v;
        }
    }

    // Get default data directory (~/.hms-cpap/)
    /// The user's home directory, resolved exactly as dataDir() does so the two
    /// can never disagree about which user's machine this is.
    static std::string homeDir() {
        #ifdef _WIN32
        const char* h = std::getenv("USERPROFILE");
        return h ? std::string(h) : std::string("C:\\");
        #else
        const char* h = std::getenv("HOME");
        return h ? std::string(h) : std::string("/tmp");
        #endif
    }

    /// Where config.json, the SQLite DB and reports live.
    ///
    /// HMS_CPAP_DATA_DIR wins when set. This exists for containers: the default
    /// resolves under $HOME, which in an image is the container's WRITABLE LAYER,
    /// so `docker compose down` silently destroys config.json and the next boot
    /// comes back up demanding the setup wizard again (issue #16). The Dockerfile
    /// points this at /config and declares it a volume; nothing else can be
    /// mounted to cover the default without also capturing the home directory.
    static std::string dataDir() {
        if (const char* override_dir = std::getenv("HMS_CPAP_DATA_DIR")) {
            if (override_dir[0] != '\0') return std::string(override_dir);
        }
        std::string home;
        #ifdef _WIN32
        home = std::getenv("USERPROFILE") ? std::getenv("USERPROFILE") : "C:\\";
        return home + "\\.hms-cpap";
        #else
        home = std::getenv("HOME") ? std::getenv("HOME") : "/tmp";
        return home + "/.hms-cpap";
        #endif
    }

    /// #77: the one place the AI summary prompt lives. llm.prompt_file (which
    /// load() fills from LLM_PROMPT_FILE when the config leaves it empty), then
    /// LLM_PROMPT_FILE for a caller with no config, then llm_prompt.txt in the
    /// data folder. The Settings editor writes here and the summary generator
    /// reads here; before, the generator read only LLM_PROMPT_FILE, so a path
    /// set in Settings, or a prompt saved by the editor, was never used.
    static std::string llmPromptPath(const AppConfig* cfg) {
        if (cfg && !cfg->llm.prompt_file.empty()) return cfg->llm.prompt_file;
        if (const char* e = std::getenv("LLM_PROMPT_FILE"); e && *e) return e;
        return (std::filesystem::path(dataDir()) / "llm_prompt.txt").string();
    }

    /// Where the ML training service keeps its models: ml_training.model_dir, else
    /// "models" in the data folder. It was $HOME/.hms-cpap/models whatever the data
    /// folder, so in the Docker image (HMS_CPAP_DATA_DIR=/config, $HOME in the
    /// container's own layer) trained models were lost on every recreate or update.
    static std::string mlModelDir(const AppConfig* cfg) {
        if (cfg && !cfg->ml_training.model_dir.empty()) return cfg->ml_training.model_dir;
        return (std::filesystem::path(dataDir()) / "models").string();
    }

    /// The pre-HMS_CPAP_DATA_DIR location, kept only so an existing install that
    /// bind-mounted the home directory as a workaround is migrated instead of
    /// silently reset to a fresh config. See migrateLegacyDataDir().
    static std::string legacyDataDir() {
        std::string home;
        #ifdef _WIN32
        home = std::getenv("USERPROFILE") ? std::getenv("USERPROFILE") : "C:\\";
        return home + "\\.hms-cpap";
        #else
        home = std::getenv("HOME") ? std::getenv("HOME") : "/tmp";
        return home + "/.hms-cpap";
        #endif
    }

    /// Copy a pre-existing config.json from the legacy location into the
    /// configured data dir, once, when the latter has none. Returns true if a
    /// config was migrated. Only copies config.json — the DB is addressed by an
    /// absolute path inside it, so moving it is neither needed nor safe.
    static bool migrateLegacyDataDir(const std::string& data_dir) {
        std::string legacy = legacyDataDir();
        if (legacy == data_dir) return false;
        std::error_code ec;
        auto target = std::filesystem::path(data_dir) / "config.json";
        auto source = std::filesystem::path(legacy) / "config.json";
        if (std::filesystem::exists(target, ec)) return false;
        if (!std::filesystem::exists(source, ec)) return false;
        std::filesystem::create_directories(data_dir, ec);
        std::filesystem::copy_file(source, target, ec);
        return !ec;
    }

    /// Why a load did not produce a config.
    ///
    /// These two used to be one `false`. They call for opposite responses: a
    /// missing file is first run and should be written, an unreadable one is a
    /// typo in a file the user owns and must never be written over. Collapsing
    /// them meant a single stray brace silently replaced a working config with
    /// defaults, losing device_id and everything else the wizard had set.
    enum class LoadStatus {
        Ok,       ///< parsed; `config` is populated
        Missing,  ///< no file at `path`; first run
        Invalid   ///< a file exists but could not be parsed; `config` is untrustworthy
    };

    /// Load from JSON file, distinguishing "absent" from "unreadable".
    ///
    /// On Invalid, `error` (when non-null) receives the parser's message, which
    /// carries the byte offset of the offending character. `config` is left in
    /// whatever state partial assignment reached and must not be used or saved.
    static LoadStatus loadFile(const std::string& path, AppConfig& config,
                               std::string* error = nullptr) {
        if (!std::filesystem::exists(path)) return LoadStatus::Missing;
        try {
            std::ifstream f(path);
            // json::parse, NOT `f >> j`. operator>> reads one value and leaves
            // the rest of the stream alone, so anything written past the root
            // object's closing brace was accepted and silently discarded. That
            // is not a theoretical case: a user told to add a key "inside the
            // outer { }" put it one line too low, the file parsed, the setting
            // vanished, and nothing anywhere said so. parse() requires the whole
            // file to be the object and reports the offending line.
            nlohmann::json j = nlohmann::json::parse(f);

            // SDD-050: a file that omits them has always meant the values that
            // were the defaults when it was written, and its nights are stored
            // under that id. The new defaults are for a first run only.
            config.device_id = j.contains("device_id") ? j["device_id"].get<std::string>()
                                                       : kLegacyDeviceId;
            config.device_name = j.contains("device_name") ? j["device_name"].get<std::string>()
                                                           : kLegacyDeviceName;
            if (j.contains("device_id_pinned") && j["device_id_pinned"].is_boolean())
                config.device_id_pinned = j["device_id_pinned"].get<bool>();
            if (j.contains("device_id_previous") && j["device_id_previous"].is_string())
                config.device_id_previous = j["device_id_previous"].get<std::string>();
            if (j.contains("device_id_previous_published") && j["device_id_previous_published"].is_boolean())
                config.device_id_previous_published = j["device_id_previous_published"].get<bool>();
            if (j.contains("source"))       config.source = j["source"];
            // SDD-022. Read the new pair when present; migrate from `source`
            // when not. Rule 2: a config carrying BOTH -- written by an older
            // build after a newer one has run -- resolves to the new fields
            // rather than silently reverting to the legacy one.
            if (j.contains("transport"))
                config.transport = supportedTransport(j["transport"].get<std::string>());
            if (j.contains("format"))       config.format    = j["format"];
            if (!j.contains("transport")) {
                config.migrateSource();
            } else {
                // The reverse. A config written with the new pair and no legacy
                // key left `source` at its DEFAULT, so anything still reading it
                // -- the preflight report, the collector's env bridge -- saw
                // "ezshare" for a machine configured as a local Sefam card. Kept
                // derived rather than stored so the two can never disagree.
                config.source = config.legacySource();
            }
            if (j.contains("ezshare_url"))    config.ezshare_url = j["ezshare_url"];
            if (j.contains("ezshare_range")) config.ezshare_range = j["ezshare_range"];
            if (j.contains("display_clock") && j["display_clock"].is_string())
                config.display_clock = j["display_clock"] == "host" ? "host" : "machine";
            if (j.contains("usage_target_hours") && j["usage_target_hours"].is_number())
                config.usage_target_hours = usageTargetHoursOf(j["usage_target_hours"].get<long long>());
            if (j.contains("compliance_rule_hours") && j["compliance_rule_hours"].is_number())
                config.compliance_rule_hours = complianceRuleHoursOf(j["compliance_rule_hours"].get<double>());
            if (j.contains("compliance_rule_share") && j["compliance_rule_share"].is_number())
                config.compliance_rule_share = complianceRuleShareOf(j["compliance_rule_share"].get<long long>());
            if (j.contains("flashair_url"))  config.flashair_url = j["flashair_url"];
            if (j.contains("auto_update"))   config.auto_update = j["auto_update"];
            if (j.contains("local_dir"))     config.local_dir = j["local_dir"];
            if (j.contains("archive_dir"))   config.archive_dir = j["archive_dir"];
            if (j.contains("burst_interval")) config.burst_interval = j["burst_interval"];
            if (j.contains("desat_drop_pct") && j["desat_drop_pct"].is_number()) {   // SDD-001
                const double pct = j["desat_drop_pct"];
                if (pct >= 1.0 && pct <= 10.0) config.desat_drop_pct = pct;
            }
            if (j.contains("web_port"))     config.web_port = j["web_port"];
            if (j.contains("web_bind_address") && j["web_bind_address"].is_string() &&
                !j["web_bind_address"].get<std::string>().empty())
                config.web_bind_address = j["web_bind_address"];
            if (j.contains("static_dir"))   config.static_dir = j["static_dir"];
            if (j.contains("setup_complete")) config.setup_complete = j["setup_complete"];

            if (j.contains("database")) {
                auto& d = j["database"];
                if (d.contains("type"))        config.database.type = d["type"];
                if (d.contains("sqlite_path")) config.database.sqlite_path = d["sqlite_path"];
                if (d.contains("host"))        config.database.host = d["host"];
                if (d.contains("port"))        config.database.port = d["port"];
                if (d.contains("name"))        config.database.name = d["name"];
                if (d.contains("user"))        config.database.user = d["user"];
                if (d.contains("password"))    config.database.password = d["password"];
            }

            if (j.contains("mqtt")) {
                auto& m = j["mqtt"];
                if (m.contains("enabled"))   config.mqtt.enabled = m["enabled"];
                if (m.contains("broker"))    config.mqtt.broker = m["broker"];
                if (m.contains("port"))      config.mqtt.port = m["port"];
                if (m.contains("username"))  config.mqtt.username = m["username"];
                if (m.contains("password"))  config.mqtt.password = m["password"];
                if (m.contains("client_id")) config.mqtt.client_id = m["client_id"];
            }

            if (j.contains("llm")) {
                auto& l = j["llm"];
                if (l.contains("enabled"))     config.llm.enabled = l["enabled"];
                if (l.contains("provider"))    config.llm.provider = l["provider"];
                if (l.contains("endpoint"))    config.llm.endpoint = l["endpoint"];
                if (l.contains("model"))       config.llm.model = l["model"];
                if (l.contains("api_key"))     config.llm.api_key = l["api_key"];
                if (l.contains("max_tokens"))  config.llm.max_tokens = l["max_tokens"];
                if (l.contains("prompt_file")) config.llm.prompt_file = l["prompt_file"];
            }

            if (j.contains("agent")) {
                auto& a = j["agent"];
                if (a.contains("enabled"))        config.agent.enabled = a["enabled"];
                if (a.contains("embed_model"))    config.agent.embed_model = a["embed_model"];
                if (a.contains("temperature"))    config.agent.temperature = a["temperature"];
                if (a.contains("max_iterations")) config.agent.max_iterations = a["max_iterations"];
            }

            if (j.contains("ml_training")) {
                auto& ml = j["ml_training"];
                if (ml.contains("enabled"))   config.ml_training.enabled = ml["enabled"];
                if (ml.contains("schedule"))  config.ml_training.schedule = ml["schedule"];
                if (ml.contains("model_dir")) config.ml_training.model_dir = ml["model_dir"];
                if (ml.contains("min_days"))  config.ml_training.min_days = ml["min_days"];
                if (ml.contains("max_training_days")) config.ml_training.max_training_days = ml["max_training_days"];
            }

            if (j.contains("logging")) {
                auto& l = j["logging"];
                if (l.contains("enabled")) config.logging.enabled = l["enabled"];
                if (l.contains("file"))    config.logging.file    = l["file"];
                if (l.contains("max_mb"))  config.logging.max_mb  = l["max_mb"];
                if (l.contains("keep"))    config.logging.keep    = l["keep"];
            }

            if (j.contains("o2ring")) {
                auto& o = j["o2ring"];
                if (o.contains("enabled"))              config.o2ring.enabled = o["enabled"];
                if (o.contains("mode"))                 config.o2ring.mode = o["mode"];
                if (o.contains("mule_url"))             config.o2ring.mule_url = o["mule_url"];
                if (o.contains("set_clock"))            config.o2ring.set_clock = o["set_clock"];
            }

            if (j.contains("airsense11")) {
                auto& a = j["airsense11"];
                if (a.contains("enabled"))              config.airsense11.enabled = a["enabled"];
                if (a.contains("mule_url"))             config.airsense11.mule_url = a["mule_url"];
                if (a.contains("pull_hours"))           config.airsense11.pull_hours = a["pull_hours"];
            }

            if (j.contains("airsense11_ble")) {
                auto& b = j["airsense11_ble"];
                if (b.contains("enabled"))              config.airsense11_ble.enabled = b["enabled"];
                if (b.contains("address"))              config.airsense11_ble.address = b["address"];
                if (b.contains("paired_serial"))        config.airsense11_ble.paired_serial = b["paired_serial"];
                if (b.contains("capture"))              config.airsense11_ble.capture = b["capture"];
                if (b.contains("strict_stream_gaps"))   config.airsense11_ble.strict_stream_gaps = b["strict_stream_gaps"];
                if (b.contains("live_stats"))           config.airsense11_ble.live_stats = b["live_stats"];
            }

            if (j.contains("ds2_ble")) {
                auto& b = j["ds2_ble"];
                if (b.contains("enabled"))              config.ds2_ble.enabled = b["enabled"];
                if (b.contains("address"))              config.ds2_ble.address = b["address"];
                if (b.contains("read_mode"))            config.ds2_ble.read_mode = b["read_mode"];
                if (b.contains("read_at"))              config.ds2_ble.read_at = b["read_at"];
                if (b.contains("card"))                 config.ds2_ble.card = b["card"];
            }

            if (j.contains("prisma_ble")) {   // SDD-085
                auto& b = j["prisma_ble"];
                if (b.contains("enabled"))              config.prisma_ble.enabled = b["enabled"];
                if (b.contains("address"))              config.prisma_ble.address = b["address"];
                if (b.contains("read_mode"))            config.prisma_ble.read_mode = b["read_mode"];
                if (b.contains("read_at"))              config.prisma_ble.read_at = b["read_at"];
            }

            if (j.contains("ha_integration") && j["ha_integration"].contains("owners")
                && j["ha_integration"]["owners"].is_array()) {   // SDD-090
                for (const auto& o : j["ha_integration"]["owners"]) {
                    AppConfig::HaIntegration::Owner owner;
                    owner.device_id = o.value("device_id", std::string());
                    owner.ha_id = o.value("ha_id", std::string());
                    owner.name = o.value("name", std::string());
                    owner.since = o.value("since", static_cast<int64_t>(0));
                    if (!owner.device_id.empty() && !owner.ha_id.empty())
                        config.ha_integration.owners.push_back(owner);
                }
            }

            if (j.contains("sleep_bridge")) {
                auto& sb = j["sleep_bridge"];
                if (sb.contains("enabled")) config.sleep_bridge.enabled = sb["enabled"];
                if (sb.contains("port"))    config.sleep_bridge.port = sb["port"];
                if (sb.contains("release_feed") && sb["release_feed"].is_string())
                    config.sleep_bridge.release_feed = sb["release_feed"];
            }

            if (j.contains("serve_cards") && j["serve_cards"].contains("enabled"))
                config.serve_cards.enabled = j["serve_cards"]["enabled"];

            if (j.contains("sleep_stage")) {
                auto& ss = j["sleep_stage"];
                if (ss.contains("enabled"))        config.sleep_stage.enabled = ss["enabled"];
                if (ss.contains("live_inference"))  config.sleep_stage.live_inference = ss["live_inference"];
                if (ss.contains("model_dir"))      config.sleep_stage.model_dir = ss["model_dir"];
                if (ss.contains("model_version"))  config.sleep_stage.model_version = ss["model_version"];
            }

            if (j.contains("cpapdash")) {
                auto& cd = j["cpapdash"];
                if (cd.contains("enabled"))   config.cpapdash.enabled = cd["enabled"];
                if (cd.contains("api_url"))   config.cpapdash.api_url = cd["api_url"];
                if (cd.contains("token"))     config.cpapdash.token = cd["token"];
                if (cd.contains("auto_sync")) config.cpapdash.auto_sync = cd["auto_sync"];
                if (cd.contains("stream"))    config.cpapdash.stream = cd["stream"];
                if (cd.contains("support_logs")) config.cpapdash.support_logs = cd["support_logs"];
                if (cd.contains("remote"))    config.cpapdash.remote = cd["remote"];
            }

            if (j.contains("garmin")) {
                auto& g = j["garmin"];
                if (g.contains("enabled"))       config.garmin.enabled = g["enabled"];
                if (g.contains("email"))         config.garmin.email = g["email"];
                if (g.contains("password"))      config.garmin.password = g["password"];
                if (g.contains("access_token"))  config.garmin.access_token = g["access_token"];
                if (g.contains("refresh_token")) config.garmin.refresh_token = g["refresh_token"];
                if (g.contains("client_id"))     config.garmin.client_id = g["client_id"];
                if (g.contains("display_name"))  config.garmin.display_name = g["display_name"];
                if (g.contains("device_name"))   config.garmin.device_name = g["device_name"];
            }
            if (j.contains("apple_health")) {
                auto& a = j["apple_health"];
                if (a.contains("token") && a["token"].is_string()) config.apple_health.token = a["token"];
            }

            if (j.contains("oscar")) {   // SDD-080
                auto& o = j["oscar"];
                if (o.contains("program") && o["program"].is_string())   config.oscar.program = o["program"];
                if (o.contains("data_dir") && o["data_dir"].is_string()) config.oscar.data_dir = o["data_dir"];
                if (o.contains("profile") && o["profile"].is_string())   config.oscar.profile = o["profile"];
            }

            if (j.contains("local_model")) {
                auto& lm = j["local_model"];
                if (lm.contains("enabled"))   config.local_model.enabled = lm["enabled"];
                if (lm.contains("set_by_user") && lm["set_by_user"].is_boolean())
                    config.local_model.set_by_user = lm["set_by_user"];
                if (lm.contains("model_dir")) config.local_model.model_dir = lm["model_dir"];
            }

            if (j.contains("sleephq")) {
                auto& sh = j["sleephq"];
                if (sh.contains("enabled"))           config.sleephq.enabled = sh["enabled"];
                if (sh.contains("client_id"))         config.sleephq.client_id = sh["client_id"];
                if (sh.contains("client_secret"))     config.sleephq.client_secret = sh["client_secret"];
                if (sh.contains("auto_on_session"))   config.sleephq.auto_on_session = sh["auto_on_session"];
                if (sh.contains("auto_on_backfill"))  config.sleephq.auto_on_backfill = sh["auto_on_backfill"];
                if (sh.contains("quiet_minutes"))     config.sleephq.quiet_minutes = sh["quiet_minutes"];
            }

            if (j.contains("myair")) {
                auto& ma = j["myair"];
                if (ma.contains("enabled"))      config.myair.enabled = ma["enabled"];
                if (ma.contains("region"))       config.myair.region = ma["region"];
                if (ma.contains("username"))     config.myair.username = ma["username"];
                if (ma.contains("password"))     config.myair.password = ma["password"];
                if (ma.contains("refresh_token")) config.myair.refresh_token = ma["refresh_token"];
                if (ma.contains("device_token")) config.myair.device_token = ma["device_token"];
                if (ma.contains("poll_minutes")) config.myair.poll_minutes = ma["poll_minutes"];
            }

            return LoadStatus::Ok;
        } catch (const std::exception& e) {
            if (error) *error = e.what();
            std::cerr << "Config load error: " << e.what() << std::endl;
            return LoadStatus::Invalid;
        }
    }

    /// Load from JSON file. Returns false if the file is absent OR unreadable.
    ///
    /// Retained for callers that only ask "did I get a config". Anything that
    /// decides whether to WRITE the file must use loadFile() instead, because
    /// the two false cases need opposite handling.
    static bool load(const std::string& path, AppConfig& config) {
        return loadFile(path, config) == LoadStatus::Ok;
    }

    // Save to JSON file
    bool save(const std::string& path) const {
        try {
            std::filesystem::create_directories(std::filesystem::path(path).parent_path());
            nlohmann::json j;
            j["device_id"] = device_id;
            j["device_name"] = device_name;
            // SDD-051. Written only when set, so a config that never had them
            // does not grow keys nobody asked for.
            if (device_id_pinned) j["device_id_pinned"] = true;
            if (!device_id_previous.empty()) {
                j["device_id_previous"] = device_id_previous;
                j["device_id_previous_published"] = device_id_previous_published;
            }
            j["transport"] = transport;
            j["format"]    = format;
            // SDD-022 migration rule 3: keep writing `source` for ONE release,
            // so a user who upgrades, dislikes it and rolls back does not find a
            // config the old build cannot read. Derived, never stale.
            j["source"] = legacySource();
            j["ezshare_url"] = ezshare_url;
            j["ezshare_range"] = ezshare_range;
            j["display_clock"] = display_clock;
            j["usage_target_hours"] = usage_target_hours;
            // D-082-2: written only once a compliance report set it.
            if (compliance_rule_hours > 0) {
                j["compliance_rule_hours"] = compliance_rule_hours;
                j["compliance_rule_share"] = compliance_rule_share;
            }
            j["flashair_url"] = flashair_url;
            j["auto_update"] = auto_update;
            j["local_dir"] = local_dir;
            j["archive_dir"] = archive_dir;
            j["burst_interval"] = burst_interval;
            j["desat_drop_pct"] = desat_drop_pct;   // SDD-001
            j["web_port"] = web_port;
            j["web_bind_address"] = web_bind_address;
            j["static_dir"] = static_dir;
            j["setup_complete"] = setup_complete;

            j["database"]["type"] = database.type;
            j["database"]["sqlite_path"] = database.sqlite_path;
            j["database"]["host"] = database.host;
            j["database"]["port"] = database.port;
            j["database"]["name"] = database.name;
            j["database"]["user"] = database.user;
            j["database"]["password"] = database.password;

            j["mqtt"]["enabled"] = mqtt.enabled;
            j["mqtt"]["broker"] = mqtt.broker;
            j["mqtt"]["port"] = mqtt.port;
            j["mqtt"]["username"] = mqtt.username;
            j["mqtt"]["password"] = mqtt.password;
            j["mqtt"]["client_id"] = mqtt.client_id;

            j["llm"]["enabled"] = llm.enabled;
            j["llm"]["provider"] = llm.provider;
            j["llm"]["endpoint"] = llm.endpoint;
            j["llm"]["model"] = llm.model;
            j["llm"]["api_key"] = llm.api_key;
            j["llm"]["max_tokens"] = llm.max_tokens;
            j["llm"]["prompt_file"] = llm.prompt_file;

            j["agent"]["enabled"] = agent.enabled;
            j["agent"]["embed_model"] = agent.embed_model;
            j["agent"]["temperature"] = agent.temperature;
            j["agent"]["max_iterations"] = agent.max_iterations;

            j["ml_training"]["enabled"] = ml_training.enabled;
            j["ml_training"]["schedule"] = ml_training.schedule;
            j["ml_training"]["model_dir"] = ml_training.model_dir;
            j["ml_training"]["min_days"] = ml_training.min_days;
            j["ml_training"]["max_training_days"] = ml_training.max_training_days;

            j["o2ring"]["enabled"] = o2ring.enabled;
            j["o2ring"]["mode"] = o2ring.mode;
            j["o2ring"]["mule_url"] = o2ring.mule_url;
            j["o2ring"]["set_clock"] = o2ring.set_clock;

            j["airsense11"]["enabled"] = airsense11.enabled;
            j["airsense11"]["mule_url"] = airsense11.mule_url;
            j["airsense11"]["pull_hours"] = airsense11.pull_hours;

            j["airsense11_ble"]["enabled"] = airsense11_ble.enabled;
            j["airsense11_ble"]["address"] = airsense11_ble.address;
            j["airsense11_ble"]["paired_serial"] = airsense11_ble.paired_serial;
            j["airsense11_ble"]["capture"] = airsense11_ble.capture;
            j["airsense11_ble"]["strict_stream_gaps"] = airsense11_ble.strict_stream_gaps;
            j["airsense11_ble"]["live_stats"] = airsense11_ble.live_stats;

            j["ds2_ble"]["enabled"] = ds2_ble.enabled;
            j["ds2_ble"]["address"] = ds2_ble.address;
            j["ds2_ble"]["read_mode"] = ds2_ble.read_mode;
            j["ds2_ble"]["read_at"] = ds2_ble.read_at;
            j["ds2_ble"]["card"] = ds2_ble.card;

            j["prisma_ble"]["enabled"] = prisma_ble.enabled;
            j["prisma_ble"]["address"] = prisma_ble.address;
            j["prisma_ble"]["read_mode"] = prisma_ble.read_mode;
            j["prisma_ble"]["read_at"] = prisma_ble.read_at;

            j["ha_integration"]["owners"] = nlohmann::json::array();   // SDD-090
            for (const auto& o : ha_integration.owners)
                j["ha_integration"]["owners"].push_back(
                    {{"device_id", o.device_id}, {"ha_id", o.ha_id}, {"name", o.name}, {"since", o.since}});

            j["sleep_bridge"]["enabled"] = sleep_bridge.enabled;
            j["sleep_bridge"]["port"] = sleep_bridge.port;
            j["sleep_bridge"]["release_feed"] = sleep_bridge.release_feed;

            j["serve_cards"]["enabled"] = serve_cards.enabled;

            j["sleep_stage"]["enabled"] = sleep_stage.enabled;
            j["sleep_stage"]["live_inference"] = sleep_stage.live_inference;
            j["sleep_stage"]["model_dir"] = sleep_stage.model_dir;
            j["sleep_stage"]["model_version"] = sleep_stage.model_version;

            // Secrets are written verbatim here. save() persists to disk, so
            // redaction belongs only in toJson(), which answers the API. A
            // masked value written here comes back as the literal token on the
            // next load().
            j["cpapdash"]["enabled"] = cpapdash.enabled;
            j["cpapdash"]["api_url"] = cpapdash.api_url;
            j["cpapdash"]["token"] = cpapdash.token;
            j["cpapdash"]["auto_sync"] = cpapdash.auto_sync;
            j["cpapdash"]["stream"] = cpapdash.stream;
            j["cpapdash"]["support_logs"] = cpapdash.support_logs;
            j["cpapdash"]["remote"] = cpapdash.remote;

            // SDD-078: verbatim, as the token above.
            j["garmin"]["enabled"]       = garmin.enabled;
            j["garmin"]["email"]         = garmin.email;
            j["garmin"]["password"]      = garmin.password;
            j["garmin"]["access_token"]  = garmin.access_token;
            j["garmin"]["refresh_token"] = garmin.refresh_token;
            j["garmin"]["client_id"]     = garmin.client_id;
            j["garmin"]["display_name"]  = garmin.display_name;
            j["garmin"]["device_name"]   = garmin.device_name;
            j["apple_health"]["token"]   = apple_health.token;

            j["oscar"]["program"]  = oscar.program;    // SDD-080
            j["oscar"]["data_dir"] = oscar.data_dir;
            j["oscar"]["profile"]  = oscar.profile;

            j["local_model"]["enabled"]     = local_model.enabled;     // SDD-013
            j["local_model"]["set_by_user"] = local_model.set_by_user; // D-701-2
            j["local_model"]["model_dir"]   = local_model.model_dir;

            j["logging"]["enabled"] = logging.enabled;
            j["logging"]["file"]    = logging.file;
            j["logging"]["max_mb"]  = logging.max_mb;
            j["logging"]["keep"]    = logging.keep;

            j["sleephq"]["enabled"] = sleephq.enabled;
            j["sleephq"]["client_id"] = sleephq.client_id;
            j["sleephq"]["client_secret"] = sleephq.client_secret;
            j["sleephq"]["auto_on_session"] = sleephq.auto_on_session;
            j["sleephq"]["auto_on_backfill"] = sleephq.auto_on_backfill;
            j["sleephq"]["quiet_minutes"] = sleephq.quiet_minutes;

            j["myair"]["enabled"] = myair.enabled;
            j["myair"]["region"] = myair.region;
            j["myair"]["username"] = myair.username;
            // The password is written back ONLY while there is no refresh token
            // to replace it, i.e. between the user typing it and the first
            // successful sign-in. After that it is gone from the file for good.
            j["myair"]["password"] = myair.refresh_token.empty() ? myair.password : "";
            j["myair"]["refresh_token"] = myair.refresh_token;
            j["myair"]["device_token"] = myair.device_token;
            j["myair"]["poll_minutes"] = myair.poll_minutes;

            std::ofstream f(path);
            f << j.dump(2);
            f.close();

            // This file holds every secret the service has: database password,
            // SleepHQ client secret, the cloud token, and now a myAir refresh
            // token. It was being written world-readable (644), which on a
            // multi-user box means every one of those is readable by anyone with
            // an account. Owner-only costs nothing.
            //
            // Best effort: a container bind-mount or an exotic filesystem may
            // refuse, and failing to save the configuration over a permission
            // bit would be a far worse outcome than the permission itself.
            std::error_code perm_ec;
            std::filesystem::permissions(
                path,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                std::filesystem::perm_options::replace, perm_ec);

            return true;
        } catch (const std::exception& e) {
            std::cerr << "Config save error: " << e.what() << std::endl;
            return false;
        }
    }

    // Convert to JSON for API (passwords redacted)
    nlohmann::json toJson() const {
        nlohmann::json j;
        j["device_id"] = device_id;
        j["device_name"] = device_name;
        j["transport"] = transport;
        j["format"]    = format;
        j["source"] = legacySource();   // SDD-022 rule 3, one release only
        j["ezshare_url"] = ezshare_url;
        j["ezshare_range"] = ezshare_range;
        j["display_clock"] = display_clock;
        j["usage_target_hours"] = usage_target_hours;
        // D-082-2: the rule the Reports page opens on (hours from the usage
        // target until a compliance report set one).
        j["compliance_rule_hours"] = complianceRuleHoursOrTarget();
        j["compliance_rule_share"] = compliance_rule_share;
        j["flashair_url"] = flashair_url;
        j["auto_update"] = auto_update;
        j["local_dir"] = local_dir;
        j["archive_dir"] = archive_dir;
        j["burst_interval"] = burst_interval;
        j["desat_drop_pct"] = desat_drop_pct;   // SDD-001
        j["web_port"] = web_port;
        j["web_bind_address"] = web_bind_address;
        // SDD-012: save() has always written static_dir, mqtt.client_id and
        // llm.prompt_file, but toJson() did not emit them. That was harmless
        // while nothing rendered them. Once the Settings page does, an omitted
        // key reads back as empty, and saving the form writes that empty value
        // over a real one. Every persisted key belongs in both serialisers.
        j["static_dir"] = static_dir;
        j["setup_complete"] = setup_complete;

        j["database"]["type"] = database.type;
        j["database"]["sqlite_path"] = database.sqlite_path;
        j["database"]["host"] = database.host;
        j["database"]["port"] = database.port;
        j["database"]["name"] = database.name;
        j["database"]["user"] = database.user;
        j["database"]["password"] = database.password.empty() ? "" : "********";

        j["mqtt"]["enabled"] = mqtt.enabled;
        j["mqtt"]["broker"] = mqtt.broker;
        j["mqtt"]["port"] = mqtt.port;
        j["mqtt"]["username"] = mqtt.username;
        j["mqtt"]["client_id"] = mqtt.client_id;
        j["mqtt"]["password"] = mqtt.password.empty() ? "" : "********";

        j["llm"]["enabled"] = llm.enabled;
        j["llm"]["provider"] = llm.provider;
        j["llm"]["endpoint"] = llm.endpoint;
        j["llm"]["model"] = llm.model;
        j["llm"]["api_key"] = llm.api_key.empty() ? "" : "********";
        j["llm"]["max_tokens"] = llm.max_tokens;
        j["llm"]["prompt_file"] = llm.prompt_file;

        j["agent"]["enabled"] = agent.enabled;
        j["agent"]["embed_model"] = agent.embed_model;
        j["agent"]["temperature"] = agent.temperature;
        j["agent"]["max_iterations"] = agent.max_iterations;

        j["ml_training"]["enabled"] = ml_training.enabled;
        j["ml_training"]["schedule"] = ml_training.schedule;
        j["ml_training"]["model_dir"] = ml_training.model_dir;
        j["ml_training"]["min_days"] = ml_training.min_days;
        j["ml_training"]["max_training_days"] = ml_training.max_training_days;

        j["o2ring"]["enabled"] = o2ring.enabled;
        j["o2ring"]["mode"] = o2ring.mode;
        j["o2ring"]["mule_url"] = o2ring.mule_url;
        j["o2ring"]["set_clock"] = o2ring.set_clock;

        // airsense11 was missing here although save() persists it; every
        // persisted key belongs in both serialisers.
        j["airsense11"]["enabled"] = airsense11.enabled;
        j["airsense11"]["mule_url"] = airsense11.mule_url;
        j["airsense11"]["pull_hours"] = airsense11.pull_hours;

        j["airsense11_ble"]["enabled"] = airsense11_ble.enabled;
        j["airsense11_ble"]["address"] = airsense11_ble.address;
        j["airsense11_ble"]["paired_serial"] = airsense11_ble.paired_serial;
        j["airsense11_ble"]["capture"] = airsense11_ble.capture;
        j["airsense11_ble"]["strict_stream_gaps"] = airsense11_ble.strict_stream_gaps;
        j["airsense11_ble"]["live_stats"] = airsense11_ble.live_stats;

        j["ds2_ble"]["enabled"] = ds2_ble.enabled;
        j["ds2_ble"]["address"] = ds2_ble.address;
        j["ds2_ble"]["read_mode"] = ds2_ble.read_mode;
        j["ds2_ble"]["read_at"] = ds2_ble.read_at;
        j["ds2_ble"]["card"] = ds2_ble.card;

        j["prisma_ble"]["enabled"] = prisma_ble.enabled;
        j["prisma_ble"]["address"] = prisma_ble.address;
        j["prisma_ble"]["read_mode"] = prisma_ble.read_mode;
        j["prisma_ble"]["read_at"] = prisma_ble.read_at;

        // sleep_bridge was missing here although save() persists it.
        j["sleep_bridge"]["enabled"] = sleep_bridge.enabled;
        j["sleep_bridge"]["port"] = sleep_bridge.port;
        j["sleep_bridge"]["release_feed"] = sleep_bridge.release_feed;

        j["serve_cards"]["enabled"] = serve_cards.enabled;

        j["sleep_stage"]["enabled"] = sleep_stage.enabled;
        j["sleep_stage"]["live_inference"] = sleep_stage.live_inference;
        j["sleep_stage"]["model_dir"] = sleep_stage.model_dir;
        j["sleep_stage"]["model_version"] = sleep_stage.model_version;

        j["sleephq"]["enabled"] = sleephq.enabled;
        j["sleephq"]["client_id"] = sleephq.client_id;
        j["sleephq"]["client_secret"] = sleephq.client_secret.empty() ? "" : "********";
        j["sleephq"]["auto_on_session"] = sleephq.auto_on_session;
        j["sleephq"]["auto_on_backfill"] = sleephq.auto_on_backfill;
        j["sleephq"]["quiet_minutes"] = sleephq.quiet_minutes;

        j["myair"]["enabled"] = myair.enabled;
        j["myair"]["region"] = myair.region;
        j["myair"]["username"] = myair.username;
        // Masked like every other secret here. This one is the user's actual
        // ResMed account password, so it must never leave the box in a config
        // read, and the device_token is a live session credential in its own
        // right rather than a setting.
        j["myair"]["password"] = myair.password.empty() ? "" : "********";
        j["myair"]["refresh_token"] = myair.refresh_token.empty() ? "" : "********";
        j["myair"]["device_token"] = myair.device_token.empty() ? "" : "********";
        // So the settings page can say "connected" without ever seeing either.
        j["myair"]["connected"] = !myair.refresh_token.empty();
        j["myair"]["poll_minutes"] = myair.poll_minutes;

        j["cpapdash"]["enabled"] = cpapdash.enabled;
        j["cpapdash"]["api_url"] = cpapdash.api_url;
        j["cpapdash"]["token"] = cpapdash.token.empty() ? "" : "********";
        j["cpapdash"]["auto_sync"] = cpapdash.auto_sync;
        j["cpapdash"]["stream"] = cpapdash.stream;
        j["cpapdash"]["support_logs"] = cpapdash.support_logs;
        j["cpapdash"]["remote"] = cpapdash.remote;

        // SDD-078: masked as the token is. Garmin's session tokens are read
        // back masked and never taken from the page (PUT /api/config).
        j["garmin"]["enabled"]       = garmin.enabled;
        j["garmin"]["email"]         = garmin.email;
        j["garmin"]["password"]      = garmin.password.empty() ? "" : "********";
        j["garmin"]["access_token"]  = garmin.access_token.empty() ? "" : "********";
        j["garmin"]["refresh_token"] = garmin.refresh_token.empty() ? "" : "********";
        j["garmin"]["client_id"]     = garmin.client_id;
        j["garmin"]["display_name"]  = garmin.display_name;
        j["garmin"]["device_name"]   = garmin.device_name;
        j["garmin"]["signed_in"]     = !garmin.refresh_token.empty() || !garmin.access_token.empty();
        // SDD-098: the token itself is shown only by the card's own route.
        j["apple_health"]["token"]   = apple_health.token.empty() ? "" : "********";
        j["apple_health"]["set_up"]  = !apple_health.token.empty();

        j["oscar"]["program"]  = oscar.program;    // SDD-080
        j["oscar"]["data_dir"] = oscar.data_dir;
        j["oscar"]["profile"]  = oscar.profile;

        j["local_model"]["enabled"]     = local_model.enabled;     // SDD-013
        j["local_model"]["set_by_user"] = local_model.set_by_user; // D-701-2
        j["local_model"]["model_dir"]   = local_model.model_dir;

        j["logging"]["enabled"] = logging.enabled;
        j["logging"]["file"]    = logging.file;
        j["logging"]["max_mb"]  = logging.max_mb;
        j["logging"]["keep"]    = logging.keep;

        return j;
    }
};

} // namespace hms_cpap
