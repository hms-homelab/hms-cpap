// test_SettingsSaveKeys.cpp: every switch the Settings page saves must be read
// by PUT /api/config (CpapController::updateConfig).
//
// The Settings page saves through updateConfig, the setup wizard through
// setupApply. A switch read only by setupApply looks saved on the Settings page
// and is silently dropped. SDD-104's serve_cards switch shipped that way in
// 9.1.0. This guard reads the controller source and checks updateConfig names
// each switch the Settings page sends.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

fs::path sourceDir() { return fs::path(__FILE__).parent_path().parent_path().parent_path(); }

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

/// The body of CpapController::<name>, from its signature to the next member.
std::string memberBody(const std::string& src, const std::string& name) {
    const std::string sig = "void CpapController::" + name + "(";
    const auto start = src.find(sig);
    if (start == std::string::npos) return {};
    const auto next = src.find("void CpapController::", start + sig.size());
    return src.substr(start, next == std::string::npos ? std::string::npos : next - start);
}

}  // namespace

TEST(SettingsSaveKeys, UpdateConfigReadsEverySettingsSwitch) {
    const std::string src = readFile(sourceDir() / "src/controllers/CpapController.cpp");
    ASSERT_FALSE(src.empty());
    const std::string body = memberBody(src, "updateConfig");
    ASSERT_FALSE(body.empty()) << "CpapController::updateConfig not found";

    // Switches the Settings page saves through PUT /api/config.
    for (const char* key : {"\"serve_cards\"", "\"download_oximetry\"", "\"cpapdash\"", "\"sleephq\""}) {
        EXPECT_NE(body.find(key), std::string::npos)
            << "updateConfig never reads " << key << ": the Settings page would show it saved and drop it";
    }
}
