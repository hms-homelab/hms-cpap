// A DreamStation card uploaded on the upload page. One whose files are
// encrypted (a DreamStation 2) is refused, saying that the machine is read over
// Bluetooth (SDD-108); one whose files are plain is read as a plain card in a
// folder is (SDD-083 D10).
//
// Only the made-up cards of tests/fixtures/philips (bytes of nothing, never a
// real card). Nothing is decrypted.

#include "database/SQLiteDatabase.h"
#include "services/CardUpload.h"

#include <gtest/gtest.h>
#include <json/json.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

fs::path fixtures() { return fs::path(__FILE__).parent_path().parent_path() / "fixtures/philips"; }

void cardFile(const fs::path& root, const std::string& rel, const std::string& bytes = "made-up bytes") {
    fs::create_directories((root / rel).parent_path());
    std::ofstream(root / rel, std::ios::binary) << bytes;
}

class PhilipsUploadTest : public ::testing::Test {
protected:
    fs::path dir_, staging_, store_;

    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("philips_upload_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        staging_ = dir_ / "cpap_stage_1";
        store_ = dir_ / "uploads" / "philips";
        fs::create_directories(staging_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    /// The encrypted fixture, extracted as a zip would be, under [wrapper].
    void encryptedZip(const std::string& wrapper = "") {
        const fs::path to = wrapper.empty() ? staging_ : staging_ / wrapper;
        fs::create_directories(to);
        fs::copy(fixtures() / "ds2_encrypted", to, fs::copy_options::recursive);
        cardFile(to, "P-SERIES/PXENC001/P0/00000041.B01", "made-up closing bytes");
    }
};

}  // namespace

TEST_F(PhilipsUploadTest, AnEncryptedDreamStationCardIsFoundEvenInsideAWrapperFolder) {
    if (!fs::exists(fixtures() / "ds2_encrypted")) GTEST_SKIP() << "fixture not found";
    encryptedZip("cpap files");
    const auto card = encryptedPhilipsCardIn(staging_.string());
    ASSERT_TRUE(card.has_value());
    EXPECT_EQ(fs::path(*card).filename().string(), "PXENC001");
}

TEST_F(PhilipsUploadTest, APlainDreamStationCardOrAResmedCardIsNotAnEncryptedOne) {
    if (!fs::exists(fixtures() / "ds2_live")) GTEST_SKIP() << "fixture not found";
    fs::copy(fixtures() / "ds2_live", staging_, fs::copy_options::recursive);
    EXPECT_FALSE(encryptedPhilipsCardIn(staging_.string()).has_value());

    const fs::path resmed = dir_ / "resmed";
    cardFile(resmed, "DATALOG/20300101/20300101_000000_BRP.edf");
    cardFile(resmed, "STR.edf");
    EXPECT_FALSE(encryptedPhilipsCardIn(resmed.string()).has_value());
}

TEST_F(PhilipsUploadTest, AnEncryptedCardIsNeverTakenForAPlainOne) {
    if (!fs::exists(fixtures() / "ds2_encrypted")) GTEST_SKIP() << "fixture not found";
    encryptedZip();
    EXPECT_FALSE(plainPhilipsCardIn(staging_.string()).has_value());
    EXPECT_TRUE(encryptedPhilipsCardIn(staging_.string()).has_value());
}

TEST(PhilipsUploadRefusal, SaysTheMachineIsReadOverBluetoothAndOffersNoOtherProgram) {
    const Json::Value r = philipsUploadRefusal();
    EXPECT_EQ(r["format"].asString(), "philips");
    EXPECT_TRUE(r["encrypted"].asBool());
    const std::string error = r["error"].asString();
    EXPECT_NE(error.find("over Bluetooth"), std::string::npos) << error;
    EXPECT_NE(error.find("Mule & Miner"), std::string::npos) << error;
    EXPECT_NE(error.find("Nothing was kept"), std::string::npos) << error;
    EXPECT_EQ(error.find("OSCAR"), std::string::npos) << error;
    EXPECT_FALSE(r.isMember("oscar"));
}

TEST_F(PhilipsUploadTest, TheCardIsKeptAsACardWhicheverWayItWasZipped) {
    // A zip of the card: P-SERIES comes whole, LAST.TXT with it.
    cardFile(staging_, "P-SERIES/LAST.TXT", "AAAA0000");
    cardFile(staging_, "P-SERIES/AAAA0000/PROP.BIN");
    cardFile(staging_, "P-SERIES/AAAA0000/P0/00000001.B01");
    std::string err;
    ASSERT_TRUE(keepPhilipsUpload((staging_ / "P-SERIES/AAAA0000").string(), store_.string(), err)) << err;
    EXPECT_TRUE(fs::exists(store_ / "P-SERIES/LAST.TXT"));
    EXPECT_TRUE(fs::exists(store_ / "P-SERIES/AAAA0000/P0/00000001.B01"));

    // A zip of the machine folder alone keeps its name.
    const fs::path m = dir_ / "z2" / "BBBB0000";
    cardFile(m, "PROP.BIN");
    cardFile(m, "P0/00000002.B01");
    ASSERT_TRUE(keepPhilipsUpload(m.string(), store_.string(), err)) << err;
    EXPECT_TRUE(fs::exists(store_ / "P-SERIES/BBBB0000/P0/00000002.B01"));

    // Its contents at the zip's root have no name of their own.
    const fs::path c = dir_ / "cpap_stage_9";
    cardFile(c, "PROP.BIN");
    cardFile(c, "P0/00000003.B01");
    ASSERT_TRUE(keepPhilipsUpload(c.string(), store_.string(), err)) << err;
    EXPECT_TRUE(fs::exists(store_ / "P-SERIES/UPLOAD/P0/00000003.B01"));

    // A later upload merges; the earlier files stay.
    EXPECT_TRUE(fs::exists(store_ / "P-SERIES/AAAA0000/P0/00000001.B01"));
}

TEST_F(PhilipsUploadTest, APlainDreamStationCardIsReadAsAPlainCardInAFolderIs) {
    if (!fs::exists(fixtures() / "ds2_live")) GTEST_SKIP() << "fixture not found";
    const std::string device = "ds_upload_test";
    auto db = std::make_shared<SQLiteDatabase>((dir_ / "hms.db").string());
    ASSERT_TRUE(db->connect());
    fs::create_directories(staging_ / "wrapped");
    fs::copy(fixtures() / "ds2_live", staging_ / "wrapped", fs::copy_options::recursive);
    const auto card = plainPhilipsCardIn(staging_.string());
    ASSERT_TRUE(card.has_value());
    EXPECT_EQ(fs::path(*card).filename().string(), "PXLIVE01");
    EXPECT_EQ(classifyUploadedCard(staging_.string()), UploadedCard::Unknown)
        << "the installer's card read is not changed by this";
    EXPECT_STREQ(uploadedCardName(UploadedCard::Philips), "philips");

    const auto nights = cardNights(UploadedCard::Philips, *card);
    ASSERT_FALSE(nights.empty());
    std::string err;
    ASSERT_TRUE(keepPhilipsUpload(*card, store_.string(), err)) << err;
    auto c = importCardSessions(*db, UploadedCard::Philips, store_.string(), device, "DreamStation");
    EXPECT_GT(c.found, 0);
    EXPECT_EQ(c.imported, c.found);
    EXPECT_EQ(c.nights, nights);
    c = importCardSessions(*db, UploadedCard::Philips, store_.string(), device, "DreamStation");
    EXPECT_EQ(c.imported, 0);
    EXPECT_EQ(c.already_stored, c.found) << "uploaded again: nothing new";
    db->disconnect();
}
