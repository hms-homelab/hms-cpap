// One heavy job at a time, across processes (utils/RunLock.h).
#include <gtest/gtest.h>

#include "utils/RunLock.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#define getpid _getpid
#endif

using hms_cpap::RunLock;
namespace fs = std::filesystem;

namespace {

std::string lockPath(const char* name) {
    return (fs::temp_directory_path() /
            ("hms_cpap_runlock_" + std::to_string(::getpid()) + "_" + name + ".lock")).string();
}

}  // namespace

TEST(RunLock, ASecondTakerIsTurnedAwayUntilTheFirstLetsGo) {
    const auto path = lockPath("try");
    auto first = RunLock::tryTake(path);
    ASSERT_TRUE(first);
    EXPECT_TRUE(first->held());
    EXPECT_FALSE(RunLock::tryTake(path)) << "held by another holder in this same process";

    first.reset();
    auto again = RunLock::tryTake(path);
    EXPECT_TRUE(again) << "let go, it is free";
    again.reset();
    fs::remove(path);
}

TEST(RunLock, AWaiterGetsItsTurnWhenTheHolderLetsGo) {
    const auto path = lockPath("wait");
    auto holder = RunLock::tryTake(path);
    ASSERT_TRUE(holder);

    std::atomic<bool> got{false};
    std::thread waiter([&] {
        auto turn = RunLock::wait(path);
        got = turn && turn->held();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_FALSE(got.load()) << "it waits while the lock is held";

    holder.reset();
    waiter.join();
    EXPECT_TRUE(got.load());
    fs::remove(path);
}

// A folder that cannot hold the file must not stop the work the lock guards.
TEST(RunLock, ALockThatCannotBeMadeGatesNothing) {
    const std::string path = (fs::temp_directory_path() / "hms_cpap_no_such_folder_for_a_lock" / "x.lock").string();
    auto waited = RunLock::wait(path);
    ASSERT_TRUE(waited);
    EXPECT_FALSE(waited->held());
    EXPECT_TRUE(RunLock::tryTake(path)) << "taken, as far as the caller is concerned";
}

TEST(RunLock, TheSummaryLockIsInTheDataFolder) {
    EXPECT_EQ(hms_cpap::summaryRunLockPath("/data"), "/data/local-model.lock");
}
