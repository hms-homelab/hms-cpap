//
// test_CpapDashSyncService.cpp — SDD-004 phase 6, optional cloud sync.
//
// Backed by a REAL SQLiteDatabase (the reconcile is mostly about what the DB layer
// does with tombstones and sentinels, so a mock database would test nothing) and a
// FAKE transport, so the whole suite runs with no network and no cloud account.
//
// The properties that matter, and why:
//   * a row with no client_uuid gets one before the first push — without it a
//     retried sync inserts a second copy of everything in the cloud,
//   * last-write-wins in BOTH directions, with local winning ties: the cloud is a
//     mirror, so it must never overwrite an edit the user made more recently,
//   * tombstones travel both ways,
//   * the cursor advances so the next sync is incremental,
//   * a transport failure leaves the local database byte-for-byte as it was —
//     "cloud is down" must degrade to local-only, never to data loss.
//
#include <gtest/gtest.h>

#include "database/SQLiteDatabase.h"
#include "services/CpapDashSyncService.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace hms_cpap;
using json = nlohmann::json;

namespace {

class CpapDashSync : public ::testing::Test {
protected:
    std::shared_ptr<SQLiteDatabase> db_;
    std::string db_path_;
    std::string state_path_;
    CpapDashSyncService svc_;

    // Fake cloud: records every request and replays a scripted response.
    std::vector<json> requests_;            // equipment exchanges
    std::vector<json> cleaning_requests_;   // SDD-007 cleaning exchanges
    json cleaning_response_ = json{{"tasks", json::array()},
                                   {"server_time", "2026-07-30T00:00:00Z"}};
    json              next_response_ = json::object();
    bool              transport_ok_  = true;

    void SetUp() override {
        const std::string tag = std::to_string(::getpid()) + "_" +
                                std::to_string(reinterpret_cast<uintptr_t>(this));
        db_path_    = (std::filesystem::temp_directory_path() / ("hms_sync_" + tag + ".db")).string();
        state_path_ = (std::filesystem::temp_directory_path() / ("hms_sync_" + tag + ".json")).string();
        std::filesystem::remove(db_path_);
        std::filesystem::remove(state_path_);

        db_ = std::make_shared<SQLiteDatabase>(db_path_);
        ASSERT_TRUE(db_->connect());

        CpapDashSyncService::Settings s;
        s.enabled  = true;
        s.api_url  = "https://api.example.test";
        s.token    = "test-token";
        s.auto_sync = false;
        svc_.setDatabase(db_);
        svc_.setSettings(s);
        svc_.setStatePath(state_path_);
        // Split by endpoint. SDD-007 added a second feed (/v1/cleaning/sync) that
        // runs on every syncNow, and folding both into one list would silently
        // renumber every requests_.at(N) assertion below: those are all about the
        // EQUIPMENT exchange and must keep meaning that.
        svc_.setTransport([this](const std::string& url, const std::string& body,
                                 std::string& out) {
            json req = json::parse(body, nullptr, false);
            if (req.is_discarded()) req = json::object();

            if (url.find("/equipment/v1/hms/cleaning/sync") != std::string::npos) {
                cleaning_requests_.push_back(req);
                if (!transport_ok_) return false;
                out = cleaning_response_.dump();
                return true;
            }

            requests_.push_back(req);
            if (!transport_ok_) return false;
            out = next_response_.dump();
            return true;
        });

        next_response_ = emptyResponse();
    }

    void TearDown() override {
        // The service holds the database too, and svc_ outlives TearDown, so
        // without this the SQLite file is still open when it is removed. POSIX
        // allows that; Windows refuses ("in use by another process").
        svc_.setDatabase(nullptr);
        db_.reset();
        std::filesystem::remove(db_path_);
        std::filesystem::remove(state_path_);
    }

    static json emptyResponse(const std::string& server_time = "2026-07-19T12:00:00Z") {
        json r;
        r["profiles"]           = json::array();
        r["items"]              = json::array();
        r["default_profile_id"] = 1;
        r["server_time"]        = server_time;
        return r;
    }

    // The DB layer owns updated_at (it stamps now() on every write), so tests that
    // need a specific age set it directly. SQLite-only, which is fine: this suite
    // is about the reconcile, and the backend parity suite covers the engines.
    void setUpdatedAt(const char* table, int id, const std::string& ts) {
        db_->executeQuery(std::string("UPDATE ") + table + " SET updated_at = ? WHERE id = ?",
                          {ts, std::to_string(id)});
    }

    // SDD-007 cleaning tests need a profile that exists and an item in it; the
    // default profile is created by the schema, so this just guarantees content.
    int seedProfileAndItem() {
        const int pid = db_->ensureDefaultEquipmentProfile();
        addMask(pid);
        return pid;
    }

    int addMask(int profile_id, const std::string& brand = "ResMed",
                const std::string& uuid = "") {
        IDatabase::EquipmentItem it;
        it.profile_id  = profile_id;
        it.client_uuid = uuid;
        it.type_key    = "mask";
        it.brand       = brand;
        it.model       = "AirFit P10";
        return db_->upsertEquipmentItem(it, "");
    }

    const json& lastRequest() const { return requests_.back(); }

    // Find a pushed row by client_uuid in the last request's array.
    static const json* findByUuid(const json& arr, const std::string& uuid) {
        if (!arr.is_array()) return nullptr;
        for (const auto& e : arr)
            if (e.value("client_uuid", std::string{}) == uuid) return &e;
        return nullptr;
    }

    std::string uuidOfItem(int id) {
        auto it = db_->getEquipmentItem(id);
        return it ? it->client_uuid : std::string{};
    }

    // The persisted sync state (client_uuid -> server id bindings), read the
    // way the next run reads it: from the file.
    json savedState() const {
        std::ifstream f(state_path_);
        std::stringstream ss;
        ss << f.rdbuf();
        json j = json::parse(ss.str(), nullptr, false);
        return j.is_discarded() ? json::object() : j;
    }
};

// ── uuid backfill ────────────────────────────────────────────────────────────

TEST_F(CpapDashSync, BackfillsClientUuidsBeforeTheFirstPush) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid);
    ASSERT_GT(iid, 0);
    ASSERT_EQ(uuidOfItem(iid), "") << "precondition: the row starts with no uuid";

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_GE(r.uuids_backfilled, 2) << "both the profile and the item needed one";

    const std::string item_uuid = uuidOfItem(iid);
    EXPECT_EQ(item_uuid.size(), 36u);
    EXPECT_EQ(db_->listEquipmentProfiles(false).at(0).client_uuid.size(), 36u);

    // And the uuid is what actually went over the wire — that is the whole point.
    ASSERT_FALSE(requests_.empty());
    EXPECT_NE(findByUuid(lastRequest()["items"], item_uuid), nullptr);
}

TEST_F(CpapDashSync, ExistingUuidsAreNeverRewritten) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid, "ResMed", "fixed-uuid-1234");
    ASSERT_GT(iid, 0);

    ASSERT_TRUE(svc_.syncNow().ok);
    EXPECT_EQ(uuidOfItem(iid), "fixed-uuid-1234")
        << "a stable uuid is the identity the cloud matches on";
}

// ── idempotency ──────────────────────────────────────────────────────────────

TEST_F(CpapDashSync, ResyncIsIdempotentAndCreatesNoDuplicates) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    ASSERT_GT(addMask(pid), 0);
    ASSERT_TRUE(svc_.syncNow().ok);

    const std::string puuid = db_->listEquipmentProfiles(false).at(0).client_uuid;
    const std::string iuuid = db_->listEquipmentItems(false).at(0).client_uuid;

    // The cloud echoes the rows back with its own ids, as it does on a real sync.
    json resp = emptyResponse("2026-07-19T12:05:00Z");
    json p; p["id"] = 41; p["client_uuid"] = puuid; p["name"] = "My CPAP";
    p["active"] = true; p["deleted"] = false; p["updated_at"] = "2020-01-01T00:00:00Z";
    resp["profiles"].push_back(p);
    json i; i["id"] = 91; i["client_uuid"] = iuuid; i["profile_id"] = 41;
    i["type_key"] = "mask"; i["brand"] = "ResMed"; i["active"] = true;
    i["deleted"] = false; i["updated_at"] = "2020-01-01T00:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    ASSERT_TRUE(svc_.syncNow().ok);
    ASSERT_TRUE(svc_.syncNow().ok);

    EXPECT_EQ(db_->listEquipmentProfiles(false).size(), 1u);
    EXPECT_EQ(db_->listEquipmentItems(false).size(), 1u);
    EXPECT_EQ(db_->listEquipmentItems(false).at(0).client_uuid, iuuid);
}

// ── last-write-wins, both directions ─────────────────────────────────────────

TEST_F(CpapDashSync, RemoteWinsWhenItIsNewer) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid, "OldBrand");
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string iuuid = uuidOfItem(iid);
    setUpdatedAt("cpap_equipment_items", iid, "2020-01-01 00:00:00");

    json resp = emptyResponse("2026-07-19T13:00:00Z");
    json i; i["id"] = 91; i["client_uuid"] = iuuid; i["type_key"] = "mask";
    i["brand"] = "NewBrand"; i["model"] = "F30i"; i["active"] = true;
    i["deleted"] = false; i["updated_at"] = "2030-01-01T00:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.applied_items, 1);
    EXPECT_EQ(db_->getEquipmentItem(iid)->brand, "NewBrand");
}

TEST_F(CpapDashSync, LocalWinsWhenItIsNewer) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid, "LocalBrand");
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string iuuid = uuidOfItem(iid);
    setUpdatedAt("cpap_equipment_items", iid, "2030-01-01 00:00:00");

    json resp = emptyResponse("2026-07-19T13:00:00Z");
    json i; i["id"] = 91; i["client_uuid"] = iuuid; i["type_key"] = "mask";
    i["brand"] = "StaleCloudBrand"; i["active"] = true; i["deleted"] = false;
    i["updated_at"] = "2020-01-01T00:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.applied_items, 0);
    EXPECT_GE(r.kept_local, 1);
    EXPECT_EQ(db_->getEquipmentItem(iid)->brand, "LocalBrand")
        << "the cloud is a mirror; it must not overwrite a newer local edit";
}

// A same-second timestamp is common (SQLite stamps to the second). A tie must not
// hand the row to the cloud.
TEST_F(CpapDashSync, TieGoesToLocal) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid, "LocalBrand");
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string iuuid = uuidOfItem(iid);
    setUpdatedAt("cpap_equipment_items", iid, "2026-05-28 04:00:00");

    json resp = emptyResponse();
    json i; i["id"] = 91; i["client_uuid"] = iuuid; i["type_key"] = "mask";
    i["brand"] = "CloudBrand"; i["active"] = true; i["deleted"] = false;
    i["updated_at"] = "2026-05-28T04:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    ASSERT_TRUE(svc_.syncNow().ok);
    EXPECT_EQ(db_->getEquipmentItem(iid)->brand, "LocalBrand");
}

// The two sides write different timestamp shapes. A string compare would call
// "2026-07-19T10:00:00+02" newer than "2026-07-19T09:30:00Z" — it is not.
TEST_F(CpapDashSync, TimestampsAreComparedAsInstantsNotStrings) {
    EXPECT_EQ(CpapDashSyncService::parseTimestampEpoch("2026-07-19T10:00:00+02:00"),
              CpapDashSyncService::parseTimestampEpoch("2026-07-19T08:00:00Z"));
    EXPECT_EQ(CpapDashSyncService::parseTimestampEpoch("2026-07-19 08:00:00"),
              CpapDashSyncService::parseTimestampEpoch("2026-07-19T08:00:00Z"));
    EXPECT_LT(CpapDashSyncService::parseTimestampEpoch("2026-07-19T10:00:00+02"),
              CpapDashSyncService::parseTimestampEpoch("2026-07-19T09:30:00Z"));
    EXPECT_EQ(CpapDashSyncService::parseTimestampEpoch("not a timestamp"), -1);
}

// ── tombstones ───────────────────────────────────────────────────────────────

TEST_F(CpapDashSync, RemoteTombstoneDeletesLocally) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid);
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string iuuid = uuidOfItem(iid);
    setUpdatedAt("cpap_equipment_items", iid, "2020-01-01 00:00:00");

    json resp = emptyResponse("2026-07-19T14:00:00Z");
    json i; i["id"] = 91; i["client_uuid"] = iuuid; i["type_key"] = "mask";
    i["active"] = false; i["deleted"] = true; i["updated_at"] = "2030-01-01T00:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.deleted_locally, 1);
    EXPECT_FALSE(db_->getEquipmentItem(iid).has_value()) << "a tombstone reads as absent";
}

TEST_F(CpapDashSync, RemoteTombstoneIsRefusedWhenLocalIsNewer) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid);
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string iuuid = uuidOfItem(iid);
    setUpdatedAt("cpap_equipment_items", iid, "2030-01-01 00:00:00");

    json resp = emptyResponse();
    json i; i["id"] = 91; i["client_uuid"] = iuuid; i["type_key"] = "mask";
    i["deleted"] = true; i["updated_at"] = "2020-01-01T00:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.deleted_locally, 0);
    EXPECT_TRUE(db_->getEquipmentItem(iid).has_value())
        << "a stale cloud delete must not destroy a row the user just edited";
}

TEST_F(CpapDashSync, LocalTombstoneIsPushedToTheCloud) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid);
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string iuuid = uuidOfItem(iid);

    ASSERT_TRUE(db_->tombstoneEquipmentItem(iid, ""));
    // Force it past the push watermark (SQLite stamps whole seconds).
    setUpdatedAt("cpap_equipment_items", iid, "2030-01-01 00:00:00");

    ASSERT_TRUE(svc_.syncNow().ok);
    const json* pushed = findByUuid(lastRequest()["items"], iuuid);
    ASSERT_NE(pushed, nullptr)
        << "listEquipmentItems() hides tombstones, so a local delete would never "
           "reach the cloud without the raw read";
    EXPECT_TRUE(pushed->value("deleted", false));
    EXPECT_EQ(pushed->value("type_key", std::string{}), "mask")
        << "the cloud drops items with no type_key";
}

TEST_F(CpapDashSync, RemoteProfileTombstoneRemovesTheProfileAndItsItems) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    ASSERT_GT(addMask(pid), 0);
    ASSERT_TRUE(svc_.syncNow().ok);
    const std::string puuid = db_->listEquipmentProfiles(false).at(0).client_uuid;
    setUpdatedAt("cpap_equipment_profiles", pid, "2020-01-01 00:00:00");

    json resp = emptyResponse();
    json p; p["id"] = 41; p["client_uuid"] = puuid; p["name"] = "My CPAP";
    p["deleted"] = true; p["updated_at"] = "2030-01-01T00:00:00Z";
    resp["profiles"].push_back(p);
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.deleted_locally, 1);
    EXPECT_TRUE(db_->listEquipmentProfiles(false).empty());
}

// ── new remote rows ──────────────────────────────────────────────────────────

TEST_F(CpapDashSync, UnknownRemoteRowsAreInsertedLocally) {
    json resp = emptyResponse();
    json p; p["id"] = 41; p["client_uuid"] = "cloud-profile-uuid"; p["name"] = "Travel setup";
    p["active"] = true; p["deleted"] = false; p["updated_at"] = "2026-07-19T11:00:00Z";
    resp["profiles"].push_back(p);
    json i; i["id"] = 91; i["client_uuid"] = "cloud-item-uuid"; i["profile_id"] = 41;
    i["type_key"] = "tubing"; i["brand"] = "ResMed"; i["active"] = true;
    i["deleted"] = false; i["updated_at"] = "2026-07-19T11:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.applied_profiles, 1);
    EXPECT_EQ(r.applied_items, 1);

    const auto profiles = db_->listEquipmentProfiles(false);
    ASSERT_EQ(profiles.size(), 1u);
    EXPECT_EQ(profiles.at(0).name, "Travel setup");

    const auto items = db_->listEquipmentItems(false);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.at(0).type_key, "tubing");
    EXPECT_EQ(items.at(0).profile_id, profiles.at(0).id)
        << "the item must land in the profile the server id maps to";
    EXPECT_EQ(items.at(0).category, "accessory")
        << "category is resolved from the type, not trusted from the wire";
}

// A remote tombstone for a row we never had is not a resurrection.
TEST_F(CpapDashSync, UnknownRemoteTombstoneInsertsNothing) {
    json resp = emptyResponse();
    json i; i["id"] = 91; i["client_uuid"] = "never-seen"; i["type_key"] = "mask";
    i["deleted"] = true; i["updated_at"] = "2026-07-19T11:00:00Z";
    resp["items"].push_back(i);
    next_response_ = resp;

    ASSERT_TRUE(svc_.syncNow().ok);
    EXPECT_TRUE(db_->listEquipmentItems(true).empty());
}

// ── cursor ───────────────────────────────────────────────────────────────────

TEST_F(CpapDashSync, CursorAdvancesAndIsSentOnTheNextSync) {
    db_->ensureDefaultEquipmentProfile();
    EXPECT_EQ(svc_.cursor(), "") << "never synced";

    next_response_ = emptyResponse("2026-07-19T12:00:00Z");
    ASSERT_TRUE(svc_.syncNow().ok);
    EXPECT_EQ(requests_.at(0).value("since", std::string{}), "");
    EXPECT_EQ(svc_.cursor(), "2026-07-19T12:00:00Z");

    next_response_ = emptyResponse("2026-07-19T12:30:00Z");
    ASSERT_TRUE(svc_.syncNow().ok);
    EXPECT_EQ(requests_.at(1).value("since", std::string{}), "2026-07-19T12:00:00Z")
        << "the second sync must be incremental from the stored cursor";
    EXPECT_EQ(svc_.cursor(), "2026-07-19T12:30:00Z");
}

TEST_F(CpapDashSync, CursorSurvivesAcrossServiceInstances) {
    db_->ensureDefaultEquipmentProfile();
    next_response_ = emptyResponse("2026-07-19T12:00:00Z");
    ASSERT_TRUE(svc_.syncNow().ok);

    CpapDashSyncService fresh;
    fresh.setStatePath(state_path_);
    EXPECT_EQ(fresh.cursor(), "2026-07-19T12:00:00Z");
}

// ── failure degrades to local-only ───────────────────────────────────────────

TEST_F(CpapDashSync, TransportFailureLeavesLocalDataIntact) {
    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid, "ResMed");
    ASSERT_GT(iid, 0);

    transport_ok_ = false;
    const auto r = svc_.syncNow();
    EXPECT_FALSE(r.ok);
    EXPECT_FALSE(r.error.empty());

    // Everything the user owns is still exactly there, and nothing was deleted.
    EXPECT_EQ(db_->listEquipmentProfiles(false).size(), 1u);
    ASSERT_EQ(db_->listEquipmentItems(false).size(), 1u);
    EXPECT_EQ(db_->getEquipmentItem(iid)->brand, "ResMed");
    EXPECT_EQ(svc_.cursor(), "") << "a failed sync must not advance the cursor";

    // The uuid backfill is deliberately kept: it is what makes the retry idempotent.
    EXPECT_EQ(uuidOfItem(iid).size(), 36u);

    // ...and the retry succeeds against the same rows, still without duplicating.
    transport_ok_ = true;
    ASSERT_TRUE(svc_.syncNow().ok);
    EXPECT_EQ(db_->listEquipmentItems(false).size(), 1u);
}

TEST_F(CpapDashSync, MalformedResponseIsTreatedAsFailure) {
    db_->ensureDefaultEquipmentProfile();
    svc_.setTransport([](const std::string&, const std::string&, std::string& out) {
        out = "<html>502 Bad Gateway</html>";
        return true;
    });

    const auto r = svc_.syncNow();
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(svc_.cursor(), "");
}

// ── opt-in: everything must work with sync off ───────────────────────────────

TEST_F(CpapDashSync, DisabledSyncTouchesNothing) {
    CpapDashSyncService::Settings s = svc_.settings();
    s.enabled = false;
    svc_.setSettings(s);

    const int pid = db_->ensureDefaultEquipmentProfile();
    const int iid = addMask(pid);

    const auto r = svc_.syncNow();
    EXPECT_FALSE(r.ok);
    EXPECT_TRUE(requests_.empty()) << "disabled sync must not reach the network";
    EXPECT_EQ(uuidOfItem(iid), "") << "and must not write to the local database";
    EXPECT_FALSE(std::filesystem::exists(state_path_));
}

TEST_F(CpapDashSync, AnEmptyTokenCountsAsDisabled) {
    CpapDashSyncService::Settings s = svc_.settings();
    s.token.clear();
    svc_.setSettings(s);
    db_->ensureDefaultEquipmentProfile();

    EXPECT_FALSE(svc_.enabled());
    EXPECT_FALSE(svc_.syncNow().ok);
    EXPECT_TRUE(requests_.empty());
}

// ── burst-loop debounce (the SleepHQ pattern) ────────────────────────────────

TEST_F(CpapDashSync, SweepOnlyRunsWhenAutoSyncIsOnAndSomethingChanged) {
    db_->ensureDefaultEquipmentProfile();

    svc_.markDirty();
    EXPECT_FALSE(svc_.isDirtyForTest()) << "auto_sync is off";
    svc_.sweep();
    EXPECT_TRUE(requests_.empty());

    CpapDashSyncService::Settings s = svc_.settings();
    s.auto_sync = true;
    svc_.setSettings(s);

    svc_.sweep();
    EXPECT_TRUE(requests_.empty()) << "nothing changed, nothing to do";

    svc_.markDirty();
    EXPECT_TRUE(svc_.isDirtyForTest());
    svc_.sweep();
    EXPECT_EQ(requests_.size(), 1u);
    EXPECT_FALSE(svc_.isDirtyForTest());
}

TEST_F(CpapDashSync, SweepStaysDirtyWhenTheCloudIsDown) {
    db_->ensureDefaultEquipmentProfile();
    CpapDashSyncService::Settings s = svc_.settings();
    s.auto_sync = true;
    svc_.setSettings(s);

    transport_ok_ = false;
    svc_.markDirty();
    svc_.sweep();
    EXPECT_TRUE(svc_.isDirtyForTest()) << "a failed sweep must retry on the next burst";
    EXPECT_EQ(db_->listEquipmentProfiles(false).size(), 1u);
}

// ── uuid shape ───────────────────────────────────────────────────────────────

TEST(CpapDashSyncUuid, LooksLikeAV4UuidAndDoesNotRepeat) {
    const std::string a = CpapDashSyncService::makeUuid();
    const std::string b = CpapDashSyncService::makeUuid();
    ASSERT_EQ(a.size(), 36u);
    EXPECT_EQ(a[8], '-');
    EXPECT_EQ(a[13], '-');
    EXPECT_EQ(a[14], '4');
    EXPECT_EQ(a[18], '-');
    EXPECT_EQ(a[23], '-');
    EXPECT_NE(a, b);
}

} // namespace

// -- Mirroring must not restamp the row ---------------------------------------
//
// Applying a remote row locally used to write updated_at = now(), which is the
// time we MIRRORED it, not the time the user CHANGED it. Two consequences, and
// the second one loses data:
//
//   1. The freshly-applied row looks locally-modified, so the next sync pushes it
//      straight back. With any clock skew it re-qualifies every sweep.
//   2. A mirror outranks the original. Device A edits at T1; device B mirrors it
//      at T2 > T1; A then makes a REAL edit at T3 with T1 < T3 < T2. B's untouched
//      copy now beats A's genuine edit under last-write-wins, and the edit is
//      silently discarded.
//
// The remote row's own updated_at must therefore survive the write. The server
// already works this way (COALESCE(NULLIF($7,''), NOW())), so this makes the two
// sides symmetric.

TEST_F(CpapDashSync, ApplyingARemoteRowPreservesItsUpdatedAt) {
    IDatabase::EquipmentProfile p;
    p.name        = "Home";
    p.client_uuid = "uuid-home";
    int pid = db_->upsertEquipmentProfile(p, "");
    ASSERT_GT(pid, 0);
    setUpdatedAt("cpap_equipment_profiles", pid, "2026-07-19T10:00:00Z");

    // Cloud has a newer name for the same row.
    json resp = emptyResponse("2026-07-19T12:00:00Z");
    resp["profiles"].push_back({{"id", 7},
                                {"client_uuid", "uuid-home"},
                                {"name", "Home Renamed"},
                                {"active", true},
                                {"deleted", false},
                                {"updated_at", "2026-07-19T11:00:00Z"}});
    next_response_ = resp;

    auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    ASSERT_EQ(r.applied_profiles, 1);

    auto stored = db_->getEquipmentProfile(pid);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->name, "Home Renamed");
    EXPECT_EQ(stored->updated_at.substr(0, 10), "2026-07-19");
    EXPECT_NE(stored->updated_at.find("11:00:00"), std::string::npos)
        << "mirroring restamped the row to now(); it must keep the remote's "
           "updated_at, or a mirror outranks the original under last-write-wins. "
           "got: " << stored->updated_at;
}

TEST_F(CpapDashSync, SyncQuiescesInsteadOfRePushingWhatItJustPulled) {
    IDatabase::EquipmentProfile p;
    p.name        = "Home";
    p.client_uuid = "uuid-home";
    int pid = db_->upsertEquipmentProfile(p, "");
    setUpdatedAt("cpap_equipment_profiles", pid, "2026-07-19T10:00:00Z");

    json resp = emptyResponse("2026-07-19T12:00:00Z");
    resp["profiles"].push_back({{"id", 7},
                                {"client_uuid", "uuid-home"},
                                {"name", "Home Renamed"},
                                {"active", true},
                                {"deleted", false},
                                {"updated_at", "2026-07-19T11:00:00Z"}});
    next_response_ = resp;
    ASSERT_TRUE(svc_.syncNow().ok);

    // Nothing changed locally since. A second sync must have nothing to say.
    requests_.clear();
    next_response_ = emptyResponse("2026-07-19T13:00:00Z");
    auto second = svc_.syncNow();

    ASSERT_TRUE(second.ok) << second.error;
    EXPECT_EQ(second.pushed_profiles, 0)
        << "the row we just pulled was pushed straight back — sync never settles";
    ASSERT_FALSE(requests_.empty());
    EXPECT_TRUE(requests_.back()["profiles"].empty())
        << "second sync still carried a profile payload";
}

TEST_F(CpapDashSync, AMirroredRowDoesNotOutrankALaterGenuineEdit) {
    IDatabase::EquipmentProfile p;
    p.name        = "Home";
    p.client_uuid = "uuid-home";
    int pid = db_->upsertEquipmentProfile(p, "");
    setUpdatedAt("cpap_equipment_profiles", pid, "2026-07-19T10:00:00Z");

    // Mirror a remote edit stamped 11:00.
    json resp = emptyResponse("2026-07-19T12:00:00Z");
    resp["profiles"].push_back({{"id", 7},
                                {"client_uuid", "uuid-home"},
                                {"name", "From Device A"},
                                {"active", true},
                                {"deleted", false},
                                {"updated_at", "2026-07-19T11:00:00Z"}});
    next_response_ = resp;
    ASSERT_TRUE(svc_.syncNow().ok);

    // Device A now makes a genuine edit at 11:30 — later than the original 11:00,
    // but earlier than the wall clock at which we mirrored it.
    json second = emptyResponse("2026-07-19T14:00:00Z");
    second["profiles"].push_back({{"id", 7},
                                  {"client_uuid", "uuid-home"},
                                  {"name", "Genuinely Edited"},
                                  {"active", true},
                                  {"deleted", false},
                                  {"updated_at", "2026-07-19T11:30:00Z"}});
    next_response_ = second;
    ASSERT_TRUE(svc_.syncNow().ok);

    auto stored = db_->getEquipmentProfile(pid);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->name, "Genuinely Edited")
        << "a real edit was discarded because our own mirror carried a newer "
           "timestamp than the row it copied";
}

TEST_F(CpapDashSync, ApplyingARemoteTombstonePreservesItsUpdatedAt) {
    IDatabase::EquipmentProfile p;
    p.name        = "Doomed";
    p.client_uuid = "uuid-doomed";
    int pid = db_->upsertEquipmentProfile(p, "");
    setUpdatedAt("cpap_equipment_profiles", pid, "2026-07-19T10:00:00Z");

    json resp = emptyResponse("2026-07-19T12:00:00Z");
    resp["profiles"].push_back({{"id", 7},
                                {"client_uuid", "uuid-doomed"},
                                {"name", "Doomed"},
                                {"active", false},
                                {"deleted", true},
                                {"updated_at", "2026-07-19T11:00:00Z"}});
    next_response_ = resp;

    auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.deleted_locally, 1);

    requests_.clear();
    next_response_ = emptyResponse("2026-07-19T13:00:00Z");
    auto second = svc_.syncNow();
    ASSERT_TRUE(second.ok);
    EXPECT_EQ(second.pushed_profiles, 0)
        << "an applied tombstone re-pushes itself every sweep";
}

// ─────────────────────────────────────────────────────────────────────────────
// SDD-007: the cleaning feed
//
// A second exchange with its own cursor. The properties that matter are the
// ones a naive implementation gets wrong: a task must never be pushed with a
// profile reference the server cannot resolve, and the two feeds must not share
// a cursor.
// ─────────────────────────────────────────────────────────────────────────────

TEST_F(CpapDashSync, CleaningIsASeparateExchangeFromEquipment) {
    seedProfileAndItem();
    ASSERT_TRUE(svc_.syncNow().ok);

    EXPECT_FALSE(requests_.empty())          << "equipment feed did not run";
    EXPECT_EQ(cleaning_requests_.size(), 1u) << "cleaning feed did not run exactly once";
}

TEST_F(CpapDashSync, CleaningTaskCarriesItsProfileUuidNotItsLocalId) {
    seedProfileAndItem();
    // First sync so the profile gets a uuid backfilled.
    ASSERT_TRUE(svc_.syncNow().ok);

    auto profiles = db_->listEquipmentProfiles(false);
    ASSERT_FALSE(profiles.empty());
    const std::string puuid = profiles.front().client_uuid;
    ASSERT_FALSE(puuid.empty());

    IDatabase::CleaningTask t;
    t.profile_id    = profiles.front().id;
    t.task_key      = "mask_wash";
    t.label         = "Wash the mask";
    t.interval_days = 7;
    t.start_date    = "2026-07-30";
    t.client_uuid   = CpapDashSyncService::makeUuid();
    ASSERT_GT(db_->upsertCleaningTask(t, ""), 0);

    cleaning_requests_.clear();
    ASSERT_TRUE(svc_.syncNow().ok);

    ASSERT_EQ(cleaning_requests_.size(), 1u);
    const auto& tasks = cleaning_requests_.at(0)["tasks"];
    ASSERT_TRUE(tasks.is_array());
    ASSERT_EQ(tasks.size(), 1u);
    // Local ids are not cloud ids, so the join has to be the uuid.
    EXPECT_EQ(tasks[0].value("profile_client_uuid", std::string{}), puuid);
    EXPECT_EQ(tasks[0].value("task_key", std::string{}), "mask_wash");
}

TEST_F(CpapDashSync, ATaskWhoseProfileHasNoUuidIsHeldBackNotPushed) {
    // A profile that has never synced has no uuid, so the server could not place
    // its tasks. Pushing anyway would create a dangling reference; the task must
    // wait for the profile instead.
    IDatabase::EquipmentProfile p;
    p.name = "Not yet mirrored";
    const int pid = db_->upsertEquipmentProfile(p, "");
    ASSERT_GT(pid, 0);

    IDatabase::CleaningTask t;
    t.profile_id    = pid;
    t.task_key      = "tubing_wash";
    t.label         = "Wash the tubing";
    t.interval_days = 7;
    t.start_date    = "2026-07-30";
    ASSERT_GT(db_->upsertCleaningTask(t, ""), 0);

    // Strip the uuid the backfill would add, to model the pre-sync state.
    db_->executeQuery("UPDATE cpap_equipment_profiles SET client_uuid = NULL WHERE id = ?",
                      {std::to_string(pid)});

    cleaning_requests_.clear();
    const auto r = svc_.syncNow();

    // The sync as a whole still succeeds: holding a row back is normal, not an error.
    EXPECT_TRUE(r.ok);
    if (!cleaning_requests_.empty()) {
        const auto& tasks = cleaning_requests_.at(0)["tasks"];
        for (const auto& tj : tasks) {
            EXPECT_FALSE(tj.value("profile_client_uuid", std::string{}).empty())
                << "a task was pushed with an unresolvable profile reference";
        }
    }
}

TEST_F(CpapDashSync, CleaningCursorIsSeparateFromTheEquipmentCursor) {
    seedProfileAndItem();
    cleaning_response_ = json{{"tasks", json::array()},
                              {"server_time", "2026-08-01T09:00:00Z"}};
    ASSERT_TRUE(svc_.syncNow().ok);

    cleaning_requests_.clear();
    ASSERT_TRUE(svc_.syncNow().ok);
    ASSERT_EQ(cleaning_requests_.size(), 1u);

    // The second cleaning exchange resumes from the CLEANING server_time, not
    // from the equipment one. Sharing a cursor would re-send every task whenever
    // an equipment row moved, and drop cleaning changes when it did not.
    EXPECT_EQ(cleaning_requests_.at(0).value("since", std::string{}),
              "2026-08-01T09:00:00Z");
}

TEST_F(CpapDashSync, ARemoteCleaningTaskIsCreatedLocally) {
    seedProfileAndItem();
    ASSERT_TRUE(svc_.syncNow().ok);
    auto profiles = db_->listEquipmentProfiles(false);
    ASSERT_FALSE(profiles.empty());
    const std::string puuid = profiles.front().client_uuid;

    const std::string uuid = CpapDashSyncService::makeUuid();
    cleaning_response_ = json{
        {"server_time", "2026-08-02T09:00:00Z"},
        {"tasks", json::array({json{
            {"id", 77},
            {"client_uuid", uuid},
            {"profile_client_uuid", puuid},
            {"task_key", "humidifier_wash"},
            {"label", "Wash the water tub"},
            {"interval_days", 7},
            {"time_minutes", 510},
            {"start_date", "2026-08-01"},
            {"enabled", true},
            {"deleted", false},
            {"updated_at", "2026-08-02T08:00:00Z"}}})}};

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok);
    EXPECT_GE(r.applied_tasks, 1);

    bool found = false;
    for (const auto& t : db_->listCleaningTasks(0)) {
        if (t.client_uuid == uuid) {
            found = true;
            EXPECT_EQ(t.task_key, "humidifier_wash");
            EXPECT_EQ(t.interval_days, 7);
            EXPECT_TRUE(t.enabled);
        }
    }
    EXPECT_TRUE(found) << "a remote-only cleaning task never landed locally";
}

TEST_F(CpapDashSync, AStaleRemoteCleaningEditLosesToTheLocalRow) {
    seedProfileAndItem();
    ASSERT_TRUE(svc_.syncNow().ok);
    auto profiles = db_->listEquipmentProfiles(false);
    const std::string puuid = profiles.front().client_uuid;

    const std::string uuid = CpapDashSyncService::makeUuid();
    IDatabase::CleaningTask t;
    t.profile_id    = profiles.front().id;
    t.task_key      = "mask_wipe";
    t.label         = "Local wins";
    t.interval_days = 1;
    t.start_date    = "2026-07-30";
    t.client_uuid   = uuid;
    ASSERT_GT(db_->upsertCleaningTask(t, "2026-08-05T10:00:00Z"), 0);

    // Remote claims an older stamp, so it must not overwrite.
    cleaning_response_ = json{
        {"server_time", "2026-08-06T00:00:00Z"},
        {"tasks", json::array({json{
            {"id", 91},
            {"client_uuid", uuid},
            {"profile_client_uuid", puuid},
            {"task_key", "mask_wipe"},
            {"label", "Remote should lose"},
            {"interval_days", 99},
            {"time_minutes", 510},
            {"start_date", "2026-08-01"},
            {"enabled", false},
            {"deleted", false},
            {"updated_at", "2026-08-01T10:00:00Z"}}})}};

    ASSERT_TRUE(svc_.syncNow().ok);

    for (const auto& got : db_->listCleaningTasks(0)) {
        if (got.client_uuid == uuid) {
            EXPECT_EQ(got.label, "Local wins")
                << "an older cloud row overwrote a newer local edit";
            EXPECT_EQ(got.interval_days, 1);
        }
    }
}

TEST_F(CpapDashSync, CleaningTasksGetAUuidBackfilledBeforeTheFirstPush) {
    // Found by an end-to-end run against the real API, not by this suite.
    // backfillUuids() covered profiles and items and silently skipped cleaning
    // tasks, so a task was pushed with client_uuid "", came back with "", and the
    // apply loop had nothing to match it to and dropped it. Push looked healthy
    // and pull did nothing at all, which is the worst way for this to fail
    // because the visible half works.
    const int pid = db_->ensureDefaultEquipmentProfile();

    IDatabase::CleaningTask t;
    t.profile_id    = pid;
    t.task_key      = "mask_wipe";
    t.label         = "Wipe the mask cushion";
    t.interval_days = 1;
    t.start_date    = "2026-07-30";
    const int id = db_->upsertCleaningTask(t, "");
    ASSERT_GT(id, 0);
    ASSERT_TRUE(db_->getCleaningTask(id)->client_uuid.empty())
        << "precondition: the task starts with no uuid";

    cleaning_requests_.clear();
    ASSERT_TRUE(svc_.syncNow().ok);

    // Persisted locally...
    const auto after = db_->getCleaningTask(id);
    ASSERT_TRUE(after.has_value());
    EXPECT_FALSE(after->client_uuid.empty())
        << "no uuid was backfilled, so the cloud can never write this row back";

    // ...and actually sent, which is the part that was broken.
    ASSERT_EQ(cleaning_requests_.size(), 1u);
    const auto& tasks = cleaning_requests_.at(0)["tasks"];
    ASSERT_TRUE(tasks.is_array());
    ASSERT_EQ(tasks.size(), 1u);
    EXPECT_FALSE(tasks[0].value("client_uuid", std::string{}).empty())
        << "the task was pushed with an empty uuid";
}

TEST_F(CpapDashSync, TheUuidBackfillDoesNotRestampUpdatedAt) {
    // A backfill is bookkeeping, not a user edit. Restamping updated_at would
    // make every local task look newer than the cloud's copy and win a
    // last-write-wins race it has no business winning, silently reverting
    // whatever was changed on the other device.
    const int pid = db_->ensureDefaultEquipmentProfile();

    IDatabase::CleaningTask t;
    t.profile_id    = pid;
    t.task_key      = "tubing_wash";
    t.label         = "Wash the tubing";
    t.interval_days = 7;
    t.start_date    = "2026-07-30";
    const int id = db_->upsertCleaningTask(t, "2026-07-01T10:00:00Z");
    ASSERT_GT(id, 0);
    const std::string before = db_->getCleaningTask(id)->updated_at;

    ASSERT_TRUE(svc_.syncNow().ok);

    const auto after = db_->getCleaningTask(id);
    ASSERT_TRUE(after.has_value());
    EXPECT_FALSE(after->client_uuid.empty());
    EXPECT_EQ(after->updated_at, before)
        << "the backfill restamped updated_at and would now beat a newer cloud edit";
}

// ── ticket 189: a server row without a client_uuid ───────────────────────────
//
// Items made on the CpapDash web came down with an empty client_uuid and the
// pull skipped them, so they never reached this install. They are matched on
// the server id instead, and never dropped.

namespace {
json webProfile(int id, const std::string& uuid, const std::string& name) {
    json p; p["id"] = id; p["client_uuid"] = uuid; p["name"] = name; p["active"] = true;
    p["deleted"] = false; p["updated_at"] = "2026-11-29T10:00:00Z";
    return p;
}
json webItem(int id, const std::string& uuid, const std::string& type, const std::string& brand,
             int profile_id = 41, const std::string& updated = "2026-11-29T10:44:00Z") {
    json i; i["id"] = id; i["client_uuid"] = uuid; i["profile_id"] = profile_id;
    i["type_key"] = type; i["brand"] = brand; i["active"] = true; i["deleted"] = false;
    i["updated_at"] = updated;
    return i;
}
}  // namespace

TEST_F(CpapDashSync, AServerItemWithNoUuidIsKeptUnderAMintedOneBoundToItsId) {
    json resp = emptyResponse();
    resp["profiles"].push_back(webProfile(41, "", "Web setup"));
    resp["items"].push_back(webItem(215, "", "mask", "Dreamwear"));
    resp["items"].push_back(webItem(217, "", "humidifier", "MEDICOLOR"));
    resp["items"].push_back(webItem(218, "", "tubing", "ResMed"));
    next_response_ = resp;

    const auto r = svc_.syncNow();
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.applied_profiles, 1);
    EXPECT_EQ(r.applied_items, 3);

    const auto profiles = db_->listEquipmentProfiles(false);
    ASSERT_EQ(profiles.size(), 1u);
    EXPECT_EQ(profiles.at(0).name, "Web setup");
    EXPECT_FALSE(profiles.at(0).client_uuid.empty());

    const auto items = db_->listEquipmentItems(false);
    ASSERT_EQ(items.size(), 3u);
    const json st = savedState();
    for (const auto& it : items) {
        ASSERT_FALSE(it.client_uuid.empty());
        EXPECT_EQ(it.profile_id, profiles.at(0).id) << "lands in the profile its server id maps to";
        EXPECT_TRUE(st["item_ids"].contains(it.client_uuid))
            << "the minted uuid is bound to the server id";
    }
    EXPECT_EQ(st["profile_ids"].value(profiles.at(0).client_uuid, 0), 41);
}

TEST_F(CpapDashSync, PulledAgainWithoutAUuidItUpdatesTheSameRow) {
    json first = emptyResponse();
    first["items"].push_back(webItem(217, "", "humidifier", "First"));
    next_response_ = first;
    ASSERT_TRUE(svc_.syncNow().ok);
    const auto before = db_->listEquipmentItems(false);
    ASSERT_EQ(before.size(), 1u);

    json second = emptyResponse("2026-11-30T12:00:00Z");
    second["items"].push_back(webItem(217, "", "humidifier", "Second", 41, "2026-11-30T11:00:00Z"));
    next_response_ = second;
    ASSERT_TRUE(svc_.syncNow().ok);

    const auto after = db_->listEquipmentItems(false);
    ASSERT_EQ(after.size(), 1u) << "a second pull of the same server row made a copy";
    EXPECT_EQ(after.at(0).id, before.at(0).id);
    EXPECT_EQ(after.at(0).client_uuid, before.at(0).client_uuid);
    EXPECT_EQ(after.at(0).brand, "Second");
}

TEST_F(CpapDashSync, TheNextPushCarriesTheServerIdWithTheMintedUuid) {
    json first = emptyResponse();
    first["items"].push_back(webItem(215, "", "mask", "Dreamwear"));
    next_response_ = first;
    ASSERT_TRUE(svc_.syncNow().ok);
    auto it = db_->listEquipmentItems(false).at(0);

    it.brand = "Edited here";
    ASSERT_GT(db_->upsertEquipmentItem(it, ""), 0);   // a local edit, stamped now
    next_response_ = emptyResponse("2026-12-01T00:00:00Z");
    ASSERT_TRUE(svc_.syncNow().ok);

    const json* pushed = findByUuid(lastRequest()["items"], it.client_uuid);
    ASSERT_NE(pushed, nullptr);
    EXPECT_EQ(pushed->value("id", 0), 215)
        << "without the id the server would insert a second copy";
}

TEST_F(CpapDashSync, TheServersUuidIsAdoptedOnTheRowBoundToItsId) {
    json first = emptyResponse();
    first["profiles"].push_back(webProfile(41, "", "Web setup"));
    first["items"].push_back(webItem(217, "", "humidifier", "MEDICOLOR"));
    next_response_ = first;
    ASSERT_TRUE(svc_.syncNow().ok);
    const auto item0 = db_->listEquipmentItems(false).at(0);
    const auto prof0 = db_->listEquipmentProfiles(false).at(0);

    // The cloud has since given both rows their own uuids. The stamps are
    // older than local, so the fields stay; the uuids still move.
    const std::string pu = "7d0f4a62-1c3b-4e8a-9f21-5b6c7d8e9f01";
    const std::string iu = "0b7c3f1e-1d2a-4c55-9a77-2f1f0e9d8c6b";
    json second = emptyResponse("2026-11-30T12:00:00Z");
    json p = webProfile(41, pu, "Web setup"); p["updated_at"] = "2020-01-01T00:00:00Z";
    second["profiles"].push_back(p);
    second["items"].push_back(webItem(217, iu, "humidifier", "Old", 41, "2020-01-01T00:00:00Z"));
    next_response_ = second;
    ASSERT_TRUE(svc_.syncNow().ok);

    const auto items = db_->listEquipmentItems(false);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.at(0).id, item0.id);
    EXPECT_EQ(items.at(0).client_uuid, iu);
    EXPECT_EQ(items.at(0).brand, "MEDICOLOR") << "local was newer: only the uuid moves";
    EXPECT_EQ(items.at(0).updated_at, item0.updated_at) << "adopting a uuid is not an edit";
    const auto profiles = db_->listEquipmentProfiles(false);
    ASSERT_EQ(profiles.size(), 1u);
    EXPECT_EQ(profiles.at(0).id, prof0.id);
    EXPECT_EQ(profiles.at(0).client_uuid, pu);

    const json st = savedState();
    EXPECT_EQ(st["item_ids"].value(iu, 0), 217);
    EXPECT_FALSE(st["item_ids"].contains(item0.client_uuid)) << "the old binding was left behind";
    EXPECT_EQ(st["profile_ids"].value(pu, 0), 41);
}

TEST_F(CpapDashSync, AWebCleaningTaskWithNoUuidInAWebProfileComesDownOnce) {
    // The profile and the task were both made on the web: neither has a uuid,
    // so the task names no profile_client_uuid, only the profile's server id.
    json resp = emptyResponse();
    resp["profiles"].push_back(webProfile(41, "", "Web setup"));
    next_response_ = resp;
    auto task = [](const std::string& uuid, const std::string& label, const std::string& at) {
        return json{{"id", 77}, {"client_uuid", uuid}, {"profile_id", 41},
                    {"profile_client_uuid", ""}, {"task_key", "humidifier_wash"},
                    {"label", label}, {"interval_days", 7}, {"time_minutes", 510},
                    {"start_date", "2026-11-29"}, {"enabled", true}, {"deleted", false},
                    {"updated_at", at}};
    };
    cleaning_response_ = json{{"server_time", "2026-11-30T09:00:00Z"},
                              {"tasks", json::array({task("", "Wash the tub", "2026-11-29T08:00:00Z")})}};
    ASSERT_TRUE(svc_.syncNow().ok);

    const auto profiles = db_->listEquipmentProfiles(false);
    ASSERT_EQ(profiles.size(), 1u);
    auto tasks = db_->listCleaningTasks(0);
    ASSERT_EQ(tasks.size(), 1u) << "the web task was dropped";
    EXPECT_EQ(tasks.at(0).profile_id, profiles.at(0).id);
    EXPECT_FALSE(tasks.at(0).client_uuid.empty());
    const std::string minted = tasks.at(0).client_uuid;
    EXPECT_EQ(savedState()["task_ids"].value(minted, 0), 77);

    // Pulled again, now with the server's own uuid and a newer edit: the same
    // row takes both, and no second row appears.
    const std::string su = "5a1e2b3c-4d5e-4f60-8a71-92b3c4d5e6f7";
    next_response_ = emptyResponse("2026-11-30T10:00:00Z");
    cleaning_response_ = json{{"server_time", "2026-11-30T10:00:00Z"},
                              {"tasks", json::array({task(su, "Wash it", "2030-01-01T00:00:00Z")})}};
    ASSERT_TRUE(svc_.syncNow().ok);
    tasks = db_->listCleaningTasks(0);
    ASSERT_EQ(tasks.size(), 1u);
    EXPECT_EQ(tasks.at(0).client_uuid, su);
    EXPECT_EQ(tasks.at(0).label, "Wash it");
    EXPECT_EQ(savedState()["task_ids"].value(su, 0), 77);
    EXPECT_FALSE(savedState()["task_ids"].contains(minted));
}

TEST_F(CpapDashSync, OnlyARowWithNeitherAUuidNorAnIdIsLeftOut) {
    json resp = emptyResponse();
    json orphan = webItem(0, "", "mask", "Nobody");
    orphan.erase("id");
    resp["items"].push_back(orphan);
    resp["items"].push_back(webItem(218, "", "tubing", "ResMed"));
    next_response_ = resp;
    ASSERT_TRUE(svc_.syncNow().ok);
    const auto items = db_->listEquipmentItems(false);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.at(0).type_key, "tubing");
}

