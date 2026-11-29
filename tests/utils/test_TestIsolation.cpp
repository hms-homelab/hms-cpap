// No test may talk to a real MQTT broker.
//
// The live-broker tests publish RETAINED Home Assistant discovery and state, and
// a local broker on a dev box is usually a real one: on the hub it is the house
// broker Home Assistant and every device use. Found 2026-11-28: the agent tests
// still named it directly and had left about 64 cpap/test_agent_e2e_* topics
// retained there. Every broker a test connects to comes from testMqttConfig() in
// TestBroker.h (HMS_TEST_MQTT, or a port that refuses).

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

TEST(TestIsolation, NoTestNamesALocalBrokerOutsideTestBroker) {
    namespace fs = std::filesystem;
    const fs::path tests = fs::path(HMS_CPAP_SOURCE_DIR) / "tests";
    ASSERT_TRUE(fs::is_directory(tests)) << tests;

    const std::regex local_broker(R"re(broker\s*=\s*"localhost"|tcp://(localhost|127\.0\.0\.1):1883)re");
    std::vector<std::string> found;
    for (const auto& entry : fs::recursive_directory_iterator(tests)) {
        const auto ext = entry.path().extension();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".h")) continue;
        if (entry.path().filename() == "TestBroker.h") continue;
        std::ifstream in(entry.path());
        std::string line;
        for (int n = 1; std::getline(in, line); ++n)
            if ((line.find("localhost") != std::string::npos ||
                 line.find("127.0.0.1") != std::string::npos) &&  // std::regex is slow: filter first
                std::regex_search(line, local_broker))
                found.push_back(fs::relative(entry.path(), tests).string() + ":" + std::to_string(n));
    }

    std::string list;
    for (const auto& f : found) list += "\n  " + f;
    EXPECT_TRUE(found.empty()) << "connect through testMqttConfig() from TestBroker.h, not a local broker:"
                               << list;
}
