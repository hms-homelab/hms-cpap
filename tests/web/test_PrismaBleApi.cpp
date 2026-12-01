// SDD-085: the Devices page's prisma endpoints, as answers, without a web
// server: the D3 tick, the code, Read now, and the status's shape.

#include "../clients/PrismaTestMachine.h"
#include "web/PrismaBleApi.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <thread>

using namespace hms_cpap;
namespace fs = std::filesystem;

namespace {

class PrismaApi : public ::testing::Test {
protected:
    fs::path dir_;
    std::shared_ptr<prismatest::Transport> t_ = std::make_shared<prismatest::Transport>();
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("prisma_api_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    std::unique_ptr<PrismaBleReader> reader() {
        PrismaTimeouts to;
        to.scan_ms = 50;
        to.machine_ms = 1000;
        to.code_ms = 3000;
        to.answer_ms = 1000;
        to.reconnect_ms = 50;
        to.not_found_ms = 50;
        return std::make_unique<PrismaBleReader>(dir_.string(), "", t_, to);
    }
    static bool waitFor(const std::function<bool()>& ok, int ms = 4000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            if (ok()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return ok();
    }
};

Json::Value understood(bool yes) {
    Json::Value b(Json::objectValue);
    b["understood"] = yes;
    return b;
}

Json::Value code(const std::string& c) {
    Json::Value b(Json::objectValue);
    b["code"] = c;
    return b;
}

}  // namespace

TEST_F(PrismaApi, StatusWithoutAReaderSaysSo) {
    const auto r = prismaapi::status(nullptr, true, false, {});
    EXPECT_EQ(r.status, 200);
    EXPECT_FALSE(r.body["paired"].asBool());
    EXPECT_FALSE(r.body["enabled"].asBool());
    EXPECT_EQ(r.body["pairing"]["state"].asString(), "idle");
    EXPECT_EQ(r.body["link"]["state"].asString(), "off");
    EXPECT_TRUE(r.body["nights"].isArray());
    EXPECT_TRUE(r.body["machine"].isNull());
}

TEST_F(PrismaApi, PairingNeedsTheTick) {
    auto rd = reader();
    EXPECT_EQ(prismaapi::pairStart(rd.get(), true, true, Json::Value()).status, 400);
    const auto no = prismaapi::pairStart(rd.get(), true, true, understood(false));
    EXPECT_EQ(no.status, 400);
    EXPECT_EQ(no.body["result"].asString(), "needs_understood");
    EXPECT_FALSE(rd->pairing());
    // Off in Settings, or a build without Bluetooth.
    EXPECT_EQ(prismaapi::pairStart(rd.get(), true, false, understood(true)).body["result"].asString(), "disabled");
    EXPECT_EQ(prismaapi::pairStart(rd.get(), false, true, understood(true)).body["result"].asString(),
              "not_compiled");
}

TEST_F(PrismaApi, ThePairingRunsThroughTheCodeToPaired) {
    auto rd = reader();
    const auto s = prismaapi::pairStart(rd.get(), true, true, understood(true));
    EXPECT_EQ(s.status, 200);
    EXPECT_TRUE(s.body["ok"].asBool());
    EXPECT_EQ(prismaapi::pairStart(rd.get(), true, true, understood(true)).status, 409);   // one at a time
    ASSERT_TRUE(waitFor([&] {
        return prismaapi::status(rd.get(), true, true, {}).body["pairing"]["state"].asString() == "need_code";
    }));
    EXPECT_GT(prismaapi::status(rd.get(), true, true, {}).body["pairing"]["seconds_left"].asInt(), 0);
    EXPECT_EQ(prismaapi::pairCode(rd.get(), code("12x4")).status, 400);
    EXPECT_EQ(prismaapi::pairCode(rd.get(), Json::Value()).status, 400);
    const auto c = prismaapi::pairCode(rd.get(), code(t_->machine->code));
    EXPECT_EQ(c.status, 200);
    ASSERT_TRUE(waitFor([&] {
        return prismaapi::status(rd.get(), true, true, {}).body["pairing"]["state"].asString() == "paired";
    }));
    const auto st = prismaapi::status(rd.get(), true, true, {}).body;
    EXPECT_TRUE(st["paired"].asBool());
    EXPECT_EQ(st["machine"]["serial"].asString(), "00000001");
    EXPECT_EQ(st["machine"]["firmware"].asString(), "9.99.0001");
    // Its model and article number, from the types its identity answer names.
    EXPECT_EQ(st["machine"]["device_type"].asString(), "146");
    EXPECT_EQ(st["machine"]["extended_type"].asString(), "3");
    EXPECT_EQ(st["machine"]["model_name"].asString(), "prisma SMART max");
    EXPECT_EQ(st["machine"]["product_code"].asString(), "WM090TD");
    // The key never leaves the store.
    EXPECT_FALSE(st["machine"].isMember("key_pem"));
    EXPECT_EQ(Json::writeString(Json::StreamWriterBuilder(), st).find("PRIVATE KEY"), std::string::npos);
    // No code is asked for now.
    EXPECT_EQ(prismaapi::pairCode(rd.get(), code("1234")).status, 409);
}

TEST_F(PrismaApi, ReadNowNeedsAPairing) {
    auto rd = reader();
    const auto r = prismaapi::read(rd.get(), true, true);
    EXPECT_EQ(r.status, 409);
    EXPECT_EQ(r.body["result"].asString(), "not_paired");
    EXPECT_EQ(prismaapi::read(rd.get(), true, false).body["result"].asString(), "disabled");
}

TEST_F(PrismaApi, CancelAndForgetAlwaysAnswer) {
    EXPECT_TRUE(prismaapi::pairCancel(nullptr).body["ok"].asBool());
    const auto f = prismaapi::forget(nullptr);
    EXPECT_TRUE(f.body["ok"].asBool());
    EXPECT_FALSE(f.body["unpaired_os"].asBool());
    const auto live = prismaapi::live(nullptr, true);
    EXPECT_FALSE(live["streaming"].asBool());
}
