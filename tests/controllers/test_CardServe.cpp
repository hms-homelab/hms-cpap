// hms-cpap SDD-104, T4 and T2. The routes run on a live Drogon listener in this
// process, with the same SPA fallback main.cpp installs, so the shell's
// pre-routing advice is tested as it runs. T2 reads the served tree back with
// hms-cpap's own EzShareClient.

#include <gtest/gtest.h>

#include "../services/CardTreeFixture.h"
#include "TestSocketCompat.h"
#include "clients/EzShareClient.h"
#include "controllers/CardServeRoutes.h"
#include "remote/Channel.h"
#include "services/CardTree.h"
#include "utils/AppConfig.h"
#include "utils/TimeCompat.h"
#include "web/SpaShell.h"

#include <drogon/drogon.h>
#include <curl/curl.h>
#include <json/json.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace hms_cpap;
using cardtree_test::TempDir;
using cardtree_test::buildCard;
using cardtree_test::patternBytes;
using cardtree_test::readFile;
using cardtree_test::writeFile;
namespace fs = std::filesystem;

namespace {

// What the served routes read, per request. Set by each test.
std::string g_root;
bool g_enabled = true;
std::string g_serial;
uint16_t g_port = 0;
std::thread g_server;

uint16_t freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    const uint16_t port = ntohs(addr.sin_port);
    closeSocket(fd);
    return port;
}

bool canConnect(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    const bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    closeSocket(fd);
    return ok;
}

std::string lowerTrim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    std::size_t start = 0;
    while (start < s.size() && s[start] == ' ') ++start;
    s = s.substr(start);
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct Reply {
    long status = 0;
    std::map<std::string, std::string> headers;   // lower-case names
    std::string body;

    std::string header(const std::string& name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
};

size_t onHeader(char* buf, size_t size, size_t n, void* user) {
    const std::string line(buf, size * n);
    const auto colon = line.find(':');
    if (colon != std::string::npos) {
        auto* out = static_cast<Reply*>(user);
        const std::string value = line.substr(colon + 1);
        std::string v = value;
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n')) v.pop_back();
        std::size_t start = 0;
        while (start < v.size() && v[start] == ' ') ++start;
        out->headers[lowerTrim(line.substr(0, colon))] = v.substr(start);
    }
    return size * n;
}

size_t onBody(char* p, size_t size, size_t n, void* user) {
    static_cast<std::string*>(user)->append(p, size * n);
    return size * n;
}

/// One GET to the served listener. `headers` are sent as written.
Reply get(const std::string& target, const std::vector<std::string>& headers = {}) {
    Reply r;
    CURL* c = curl_easy_init();
    const std::string url = "http://127.0.0.1:" + std::to_string(g_port) + target;
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &r);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_slist* list = nullptr;
    for (const auto& h : headers) list = curl_slist_append(list, h.c_str());
    if (list) curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    const CURLcode rc = curl_easy_perform(c);
    EXPECT_EQ(rc, CURLE_OK) << target;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
    curl_slist_free_all(list);
    curl_easy_cleanup(c);
    return r;
}

/// The bytes of the BRP the tree holds, and its card path.
const char* kBrpPath = "DATALOG%5C20261216%5C20261216_010203_BRP.edf";

}  // namespace

// T1: the golden capture of a real card. Not available yet.
TEST(CardServeGoldenCapture, T1WaitsForAlbinsBenchEzShareCapture) {
    GTEST_SKIP() << "SDD-104 T1 waits for Albin's bench ez Share capture (curl -sv of the root, DATALOG, a "
                    "date folder, an empty and a missing folder, and the whole, bytes=a-, bytes=a-b, "
                    "missing-file and past-the-end replies). The stand-in answers in the tests below stand "
                    "until then.";
}

class CardServeHttp : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        g_port = freePort();
        auto& app = drogon::app();
        app.setThreadNum(2);
        app.addListener("127.0.0.1", g_port);
        // The shell, answered for every page path, as the web UI does.
        spa::installShellFallback(
            [](const drogon::HttpRequestPtr&) { return spa::shellResponse("<html>SHELL</html>"); }, g_port);
        app.setCustomErrorHandler([](drogon::HttpStatusCode code) -> drogon::HttpResponsePtr {
            return spa::errorResponse(code);
        });
        CardServe s;
        s.enabled = [] { return g_enabled; };
        s.root = [] { return g_root; };
        s.serial = [] { return g_serial; };
        s.version = "9.1.0-test";
        installCardServeRoutes(s);

        g_server = std::thread([] { drogon::app().run(); });
        for (int i = 0; i < 500 && !canConnect(g_port); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    static void TearDownTestSuite() {
        drogon::app().quit();
        if (g_server.joinable()) g_server.join();
    }

    void SetUp() override {
        tmp_ = std::make_unique<TempDir>();
        buildCard(tmp_->path());
        g_root = tmp_->path().string();
        g_enabled = true;
        g_serial = "CPD-TEST-1";
    }

    void TearDown() override {
        g_root.clear();
        tmp_.reset();
    }

    std::unique_ptr<TempDir> tmp_;
};

// ── T4: the routes ──────────────────────────────────────────────────────────

TEST_F(CardServeHttp, WithTheSwitchOffEveryCardRouteIsA404) {
    g_enabled = false;
    for (const char* target : {"/dir?dir=A:", "/dir?dir=A:DATALOG", "/download?file=STR.edf", "/api/status"}) {
        const Reply r = get(target);
        EXPECT_EQ(r.status, 404) << target;
        EXPECT_EQ(r.body.find("SHELL"), std::string::npos) << target;
    }
    g_enabled = true;
    EXPECT_EQ(get("/api/status").status, 200);   // it takes effect without a restart
}

TEST_F(CardServeHttp, TheShellDoesNotAnswerTheCardRoutesButStillAnswersPages) {
    const Reply dir = get("/dir?dir=A:DATALOG");
    EXPECT_EQ(dir.status, 200);
    EXPECT_EQ(dir.body.find("SHELL"), std::string::npos);
    EXPECT_NE(dir.body.find("<pre>"), std::string::npos);

    const Reply file = get("/download?file=STR.edf");
    EXPECT_EQ(file.status, 200);
    EXPECT_EQ(file.body.find("SHELL"), std::string::npos);

    const Reply page = get("/some/page");
    EXPECT_EQ(page.status, 200);
    EXPECT_EQ(page.body, "<html>SHELL</html>");
}

TEST_F(CardServeHttp, AListingIsHtmlWithTheCardsRows) {
    const Reply r = get("/dir?dir=A:DATALOG%5C20261216");
    ASSERT_EQ(r.status, 200);
    EXPECT_NE(r.header("content-type").find("text/html"), std::string::npos);
    EXPECT_NE(r.body.find("20261216_010203_BRP.edf</a>"), std::string::npos);
    EXPECT_NE(r.body.find("3KB   <a href="), std::string::npos);   // 3000 bytes, rounded up
    EXPECT_NE(r.body.find("> .</a>"), std::string::npos);
    EXPECT_NE(r.body.find("> ..</a>"), std::string::npos);
}

TEST_F(CardServeHttp, AForwardSlashIsA404) {
    EXPECT_EQ(get("/dir?dir=A:DATALOG/20261216").status, 404);
    EXPECT_EQ(get("/download?file=DATALOG/20261216/20261216_010203_BRP.edf").status, 404);
}

TEST_F(CardServeHttp, APathThatLeavesTheRootIsA404) {
    EXPECT_EQ(get("/dir?dir=A:..%5C..%5Cetc").status, 404);
    EXPECT_EQ(get("/download?file=..%5C..%5Cetc%5Chosts").status, 404);
    EXPECT_EQ(get("/download?file=%2Fetc%2Fhosts").status, 404);
    EXPECT_EQ(get("/dir?dir=C:DATALOG").status, 404);
    EXPECT_EQ(get("/download?file=C:%5CSTR.edf").status, 404);
}

TEST_F(CardServeHttp, NamesMatchCaseInsensitively) {
    const Reply file = get("/download?file=str.EDF");
    ASSERT_EQ(file.status, 200);
    EXPECT_EQ(file.body, patternBytes(2048, 3));
    EXPECT_EQ(get("/dir?dir=a:datalog%5c20261216").status, 200);
}

TEST_F(CardServeHttp, HiddenFilesAreNeverListedAndAre404) {
    const Reply root = get("/dir?dir=A:");
    ASSERT_EQ(root.status, 200);
    for (const char* hidden : {"batches", "cursor.json", "tree.json", "top.cys", "stream", "bmc"})
        EXPECT_EQ(root.body.find(hidden), std::string::npos) << hidden;
    EXPECT_NE(root.body.find("STR.edf</a>"), std::string::npos);

    EXPECT_EQ(get("/dir?dir=A:batches").status, 404);
    EXPECT_EQ(get("/download?file=cursor.json").status, 404);
    EXPECT_EQ(get("/download?file=tree.json").status, 404);
    EXPECT_EQ(get("/download?file=stream%5C2026-12-16%5Cs.cds1s").status, 404);
}

TEST_F(CardServeHttp, AFullDownloadIsTheWholeFileWithLengthAndAcceptRanges) {
    const Reply r = get(std::string("/download?file=") + kBrpPath);
    ASSERT_EQ(r.status, 200);
    EXPECT_EQ(r.body, patternBytes(3000, 1));
    EXPECT_EQ(r.header("content-type"), "application/octet-stream");
    EXPECT_EQ(r.header("content-length"), "3000");
    EXPECT_EQ(r.header("accept-ranges"), "bytes");
}

TEST_F(CardServeHttp, AnOpenRangeFromAnOffsetIsA206ForItsBytes) {
    const Reply r = get(std::string("/download?file=") + kBrpPath, {"Range: bytes=10-"});
    ASSERT_EQ(r.status, 206);
    EXPECT_EQ(r.header("content-range"), "bytes 10-2999/3000");
    EXPECT_EQ(r.body, patternBytes(3000, 1).substr(10));
}

TEST_F(CardServeHttp, AClosedRangeIsA206ForItsBytes) {
    const Reply r = get(std::string("/download?file=") + kBrpPath, {"Range: bytes=100-199"});
    ASSERT_EQ(r.status, 206);
    EXPECT_EQ(r.header("content-range"), "bytes 100-199/3000");
    EXPECT_EQ(r.body, patternBytes(3000, 1).substr(100, 100));
}

TEST_F(CardServeHttp, ARangeFromByteZeroIsA206NotA200) {
    const Reply r = get(std::string("/download?file=") + kBrpPath, {"Range: bytes=0-"});
    ASSERT_EQ(r.status, 206);
    EXPECT_EQ(r.header("content-range"), "bytes 0-2999/3000");
    EXPECT_EQ(r.body, patternBytes(3000, 1));
}

TEST_F(CardServeHttp, ARangeAtOrPastTheEndIsA416) {
    const Reply at = get(std::string("/download?file=") + kBrpPath, {"Range: bytes=3000-"});
    EXPECT_EQ(at.status, 416);
    EXPECT_EQ(at.header("content-range"), "bytes */3000");
    EXPECT_EQ(get(std::string("/download?file=") + kBrpPath, {"Range: bytes=5000-6000"}).status, 416);
}

TEST_F(CardServeHttp, AnEndPastTheFileIsCutToIt) {
    const Reply r = get(std::string("/download?file=") + kBrpPath, {"Range: bytes=2990-5000"});
    ASSERT_EQ(r.status, 206);
    EXPECT_EQ(r.header("content-range"), "bytes 2990-2999/3000");
    EXPECT_EQ(r.body.size(), 10u);
}

TEST_F(CardServeHttp, AMissingFileIsA404AndAMissingFolderIsTheEmptyPage) {
    EXPECT_EQ(get("/download?file=nope.edf").status, 404);
    const Reply folder = get("/dir?dir=A:DATALOG%5Cnope");
    EXPECT_EQ(folder.status, 200);
    EXPECT_NE(folder.body.find("<pre>\n</pre>"), std::string::npos);
    EXPECT_EQ(folder.body.find("<a href"), std::string::npos);
}

TEST_F(CardServeHttp, TheRelayIsRefusedWith404) {
    const std::string secret = "X-Hms-Remote: " + remote::requestSecret();
    EXPECT_EQ(get("/dir?dir=A:", {secret}).status, 404);
    EXPECT_EQ(get(std::string("/download?file=") + kBrpPath, {secret}).status, 404);
    EXPECT_EQ(get("/api/status", {secret}).status, 404);
    // A home-network request that sends the header with any other value is local.
    EXPECT_EQ(get("/api/status", {"X-Hms-Remote: not-the-secret"}).status, 200);
}

TEST_F(CardServeHttp, StatusNamesTheMachineAndTheVersion) {
    const Reply r = get("/api/status");
    ASSERT_EQ(r.status, 200);
    EXPECT_NE(r.header("content-type").find("json"), std::string::npos);
    Json::Value v;
    Json::CharReaderBuilder builder;
    std::string errs;
    std::istringstream in(r.body);
    ASSERT_TRUE(Json::parseFromStream(builder, in, &v, &errs)) << errs;
    EXPECT_EQ(v["serial"].asString(), "CPD-TEST-1");
    EXPECT_EQ(v["fw"].asString(), "9.1.0-test");
    EXPECT_EQ(v["mode"].asString(), "hms-cpap");
    EXPECT_EQ(v.getMemberNames().size(), 3u) << "D2: only these three fields";
}

TEST_F(CardServeHttp, NoCardYetListsAsAnEmptyFolder) {
    g_root.clear();
    const Reply r = get("/dir?dir=A:");
    EXPECT_EQ(r.status, 200);
    EXPECT_NE(r.body.find("<pre>\n</pre>"), std::string::npos) << "body was: [" << r.body << "]";
}

TEST_F(CardServeHttp, AZeroByteFileIsAnEmptyBody) {
    writeFile(tmp_->path() / "EMPTY.edf", "");
    const Reply r = get("/download?file=EMPTY.edf");
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.body.empty());
    EXPECT_EQ(r.header("content-length"), "0");
}

// ── T2: hms-cpap's own client reads what hms-cpap serves ────────────────────

TEST_F(CardServeHttp, EzShareClientListsAndDownloadsTheServedCardByteForByte) {
    fs::create_directories(tmp_->path() / "DATALOG" / "20261214");   // an empty folder

    EzShareClient client;
    client.setBaseURL("http://127.0.0.1:" + std::to_string(g_port));

    const auto dates = client.listDateFolders();
    EXPECT_EQ(dates, (std::vector<std::string>{"20261214", "20261215", "20261216"}));

    const auto files = client.listFiles("20261216");
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].name, "20261216_010203_BRP.edf");
    EXPECT_EQ(files[0].size_kb, static_cast<int>(cardtree::sizeKb(3000)));

    // The stamp is the file's modification time in local time.
    const auto mtime = std::chrono::system_clock::to_time_t(
        std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            fs::last_write_time(tmp_->path() / "DATALOG" / "20261216" / "20261216_010203_BRP.edf") -
            fs::file_time_type::clock::now() + std::chrono::system_clock::now()));
    std::tm local{};
    localtime_r(&mtime, &local);
    EXPECT_EQ(files[0].year, local.tm_year + 1900);
    EXPECT_EQ(files[0].month, local.tm_mon + 1);
    EXPECT_EQ(files[0].day, local.tm_mday);
    EXPECT_EQ(files[0].hour, local.tm_hour);
    EXPECT_EQ(files[0].minute, local.tm_min);
    EXPECT_EQ(files[0].second, local.tm_sec);

    EXPECT_TRUE(client.listFiles("20261214").empty());   // an empty folder is a listing

    const auto root = client.listDir("");
    std::map<std::string, bool> names;
    for (const auto& e : root) names[e.name] = e.is_dir;
    EXPECT_EQ(names.count("DATALOG"), 1u);
    EXPECT_TRUE(names["DATALOG"]);
    EXPECT_TRUE(names["SETTINGS"]);
    EXPECT_FALSE(names["STR.edf"]);
    EXPECT_EQ(names.count("batches"), 0u);
    EXPECT_EQ(names.count("cursor.json"), 0u);

    const auto settings = client.listDir("SETTINGS");
    ASSERT_EQ(settings.size(), 1u);
    EXPECT_EQ(settings[0].name, "AGL.tgt");

    const std::string whole = patternBytes(3000, 1);
    TempDir download_dir;   // outside the served tree
    const fs::path out = download_dir.path();

    ASSERT_TRUE(client.downloadByPath("DATALOG\\20261216\\20261216_010203_BRP.edf", (out / "a.edf").string()));
    EXPECT_EQ(readFile(out / "a.edf"), whole);

    ASSERT_TRUE(client.downloadRootFile("STR.edf", (out / "str.edf").string()));
    EXPECT_EQ(readFile(out / "str.edf"), patternBytes(2048, 3));

    size_t got = 0;
    ASSERT_TRUE(client.downloadFileRange("20261216", "20261216_010203_BRP.edf", (out / "r0.edf").string(), 0, got));
    EXPECT_EQ(readFile(out / "r0.edf"), whole);

    // From the middle: the first 1234 bytes are already there, the rest comes by range.
    writeFile(out / "rmid.edf", whole.substr(0, 1234));
    ASSERT_TRUE(client.downloadFileRange("20261216", "20261216_010203_BRP.edf", (out / "rmid.edf").string(),
                                         1234, got));
    EXPECT_EQ(readFile(out / "rmid.edf"), whole);
}

// The switch as the Settings page and the wizard send it.
TEST(CardServeSetting, ASavedSwitchIsTakenBothWays) {
    AppConfig config;
    Json::Value body;
    body["serve_cards"]["enabled"] = true;
    applyCardServeSetting(body, config);
    EXPECT_TRUE(config.serve_cards.enabled);

    body["serve_cards"]["enabled"] = false;
    applyCardServeSetting(body, config);
    EXPECT_FALSE(config.serve_cards.enabled);
}

TEST(CardServeSetting, ABodyWithoutTheSwitchLeavesItAsItWas) {
    AppConfig config;
    config.serve_cards.enabled = true;
    Json::Value body(Json::objectValue);
    applyCardServeSetting(body, config);
    EXPECT_TRUE(config.serve_cards.enabled);

    body["serve_cards"] = Json::Value(Json::objectValue);
    applyCardServeSetting(body, config);
    EXPECT_TRUE(config.serve_cards.enabled);
}
