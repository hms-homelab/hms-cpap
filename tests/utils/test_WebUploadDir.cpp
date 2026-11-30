// Drogon's upload folder is the user's, never the working directory's.
//
// Drogon keeps a request body over 64 KB (a card zip, an oximetry CSV) in a
// file under <upload path>/tmp/XX/, and makes those 256 folders at start. Its
// default upload path is "./uploads", relative to the working directory: "/"
// for a macOS app opened from Finder (read-only: an "Error 30 creating path
// ./uploads/tmp/00/" for every folder at start, then no large upload works),
// the home folder under the Linux unit, the install folder for Windows. So
// main() sets it to a folder in the data directory, with the OS temp folder
// when that cannot be written.
#include <gtest/gtest.h>

#include "utils/WebUploadDir.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

fs::path scratch(const std::string& name) {
#ifdef _WIN32
    const std::string pid = std::to_string(::_getpid());
#else
    const std::string pid = std::to_string(::getpid());
#endif
    const fs::path p = fs::temp_directory_path() / ("hms_webupload_" + name + "_" + pid);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

bool writable(const fs::path& dir) {
    const fs::path probe = dir / "probe.tmp";
    { std::ofstream(probe) << "x"; }
    std::error_code ec;
    const bool ok = fs::exists(probe, ec);
    fs::remove(probe, ec);
    return ok;
}

}  // namespace

TEST(WebUploadDir, IsInTheDataDirectory) {
    const fs::path data = scratch("data");
    const fs::path got = hms_cpap::webUploadDir(data.string());
    EXPECT_EQ(got, data / "uploads");
    EXPECT_TRUE(got.is_absolute());
    EXPECT_TRUE(fs::is_directory(got));
    EXPECT_TRUE(writable(got));
    std::error_code ec;
    fs::remove_all(data, ec);
}

TEST(WebUploadDir, ARelativeDataDirectoryIsMadeAbsolute) {
    // Drogon reads a relative upload path against its document root, so the
    // answer is always absolute.
    const fs::path data = scratch("rel");
    const fs::path before = fs::current_path();
    fs::current_path(data);
    const fs::path got = hms_cpap::webUploadDir("sub");
    fs::current_path(before);
    EXPECT_TRUE(got.is_absolute()) << got;
    EXPECT_TRUE(fs::equivalent(got, data / "sub" / "uploads")) << got;
    std::error_code ec;
    fs::remove_all(data, ec);
}

#ifndef _WIN32
TEST(WebUploadDir, AnUnwritableDataDirectoryFallsBackToTheTempFolder) {
    if (::geteuid() == 0) GTEST_SKIP() << "root writes through a read-only mode";
    const fs::path data = scratch("ro");
    fs::permissions(data, fs::perms::owner_read | fs::perms::owner_exec);
    const fs::path got = hms_cpap::webUploadDir(data.string());
    fs::permissions(data, fs::perms::owner_all);
    EXPECT_TRUE(fs::equivalent(got.parent_path(), fs::temp_directory_path())) << got;
    EXPECT_EQ(got.filename(), "hms-cpap-uploads") << got;
    EXPECT_TRUE(got.is_absolute());
    EXPECT_TRUE(writable(got));
    std::error_code ec;
    fs::remove_all(data, ec);
}
#endif

TEST(WebUploadDir, MainSetsItBeforeTheServerStarts) {
    // main() is not linked into the test binary: read it.
    std::ifstream in(fs::path(HMS_CPAP_SOURCE_DIR) / "src" / "main.cpp");
    ASSERT_TRUE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string src = ss.str();
    const auto set = src.find(".setUploadPath(hms_cpap::webUploadDir(");
    const auto run = src.find("drogon::app().run()");
    ASSERT_NE(set, std::string::npos) << "main() must set Drogon's upload path";
    ASSERT_NE(run, std::string::npos);
    EXPECT_LT(set, run);
}
