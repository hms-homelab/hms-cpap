// The ring's clock read and set through a Mule & Miner, against a loopback
// server that answers by path and keeps what it was sent.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "TestSocketCompat.h"
#ifndef _WIN32
#include <sys/select.h>
#endif
#include "clients/O2RingClient.h"
#include "clients/OxyIIProtocol.h"

using namespace hms_cpap;

namespace {

class FakeMule {
public:
    FakeMule() {
        listen_fd_ = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        EXPECT_EQ(::listen(listen_fd_, 4), 0);
        socklen_t len = sizeof(addr);
        EXPECT_EQ(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len), 0);
        port_   = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeMule() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        closeSocket(listen_fd_);
    }

    std::string baseUrl() const { return "http://127.0.0.1:" + std::to_string(port_); }

    /// The answer to "METHOD /path"; anything else is a 404.
    void answer(const std::string& request, const std::string& body) {
        std::lock_guard<std::mutex> lk(m_);
        answers_[request] = body;
    }
    std::vector<std::string> requests() const {
        std::lock_guard<std::mutex> lk(m_);
        return requests_;
    }
    std::string lastBody() const {
        std::lock_guard<std::mutex> lk(m_);
        return last_body_;
    }

private:
    void serve() {
        while (!stop_) {
            // Waited for in short steps: closing the socket does not end a
            // blocked accept() everywhere.
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(listen_fd_, &ready);
            timeval step{0, 20000};
            if (::select(listen_fd_ + 1, &ready, nullptr, nullptr, &step) <= 0) continue;
            const int conn = static_cast<int>(::accept(listen_fd_, nullptr, nullptr));
            if (conn < 0) return;
            std::string in;
            char buf[2048];
            size_t need = std::string::npos;
            while (in.size() < need) {
                const auto n = ::recv(conn, buf, sizeof(buf), 0);
                if (n <= 0) break;
                in.append(buf, static_cast<size_t>(n));
                const auto end = in.find("\r\n\r\n");
                if (end == std::string::npos) continue;
                size_t body = 0;
                const auto cl = in.find("Content-Length: ");
                if (cl != std::string::npos && cl < end) body = std::stoul(in.substr(cl + 16));
                need = end + 4 + body;
            }
            const std::string request = in.substr(0, in.find(" HTTP/"));
            std::string out = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            {
                std::lock_guard<std::mutex> lk(m_);
                requests_.push_back(request);
                const auto end = in.find("\r\n\r\n");
                last_body_ = end == std::string::npos ? "" : in.substr(end + 4);
                const auto it = answers_.find(request);
                if (it != answers_.end())
                    out = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                          std::to_string(it->second.size()) + "\r\nConnection: close\r\n\r\n" +
                          it->second;
            }
            ::send(conn, out.data(), static_cast<int>(out.size()), 0);
            closeSocket(conn);
        }
    }

    mutable std::mutex m_;
    std::map<std::string, std::string> answers_;
    std::vector<std::string> requests_;
    std::string last_body_;
    std::atomic<bool> stop_{false};
    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::thread thread_;
};

constexpr long long kZone = -5 * 3600;   // the Ring clock's zone in these tests

long long now() { return static_cast<long long>(std::time(nullptr)); }

std::string wallText(long long wall) {
    const auto t = oxyii::dateTimeOf(wall);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d", int(t.year), int(t.month),
                  int(t.day), int(t.hour), int(t.minute), int(t.second));
    return buf;
}

/// A clock as the mule reports it, `ahead` seconds ahead of the Ring clock.
nlohmann::json clockAhead(long long ahead, bool recording = false) {
    return {{"local", wallText(now() + kZone + ahead)}, {"set", true}, {"recording", recording},
            {"read_at", wallText(now()) + "Z"}, {"model", "O2Ring-S"}, {"firmware", "2D010002"}};
}

std::string listWith(const nlohmann::json& clock) {
    return nlohmann::json{{"files", nlohmann::json::array()}, {"battery", 80}, {"clock", clock}}.dump();
}

const char* const kList = "GET /o2ring/files";
const char* const kSet  = "POST /o2ring/clock";

struct O2RingClock : ::testing::Test {
    FakeMule mule;
    O2RingClient client{mule.baseUrl()};
    bool zone_chosen = true;

    void use(bool correct = true) {
        client.setClockSource([] { return now() + kZone; }, [this] { return zone_chosen; }, correct);
    }
    void list(const nlohmann::json& clock) {
        mule.answer(kList, listWith(clock));
        client.listFiles();
    }
};

}  // namespace

TEST_F(O2RingClock, AMuleThatReportsNoClockIsNeverSentTheOrder) {
    use();
    mule.answer(kList, R"({"files":["a.vld"],"battery":80})");
    EXPECT_EQ(client.listFiles().size(), 1u);
    EXPECT_FALSE(client.clockCorrectionOwed());
    client.checkClock();
    EXPECT_EQ(mule.requests(), std::vector<std::string>{kList});
    EXPECT_EQ(client.clockFacts().read_at, 0);
}

TEST_F(O2RingClock, AClockWithinAMinuteIsLeftAlone) {
    use();
    list(clockAhead(-40));
    EXPECT_FALSE(client.clockCorrectionOwed());
    const auto f = client.clockFacts();
    EXPECT_TRUE(f.set);
    EXPECT_EQ(f.model, "O2Ring-S");
    EXPECT_EQ(f.firmware, "2D010002");
    ASSERT_TRUE(f.ahead_s);
    EXPECT_NEAR(*f.ahead_s, -40, 2);
}

TEST_F(O2RingClock, AWrongClockIsSetOnceAndTheFactsSaySo) {
    use();
    list(clockAhead(300));
    ASSERT_TRUE(client.clockCorrectionOwed());

    auto after = clockAhead(0);
    after["before"] = wallText(now() + kZone + 300);
    mule.answer(kSet, nlohmann::json{{"o2_clock", after}}.dump());
    client.checkClock();

    const auto sent = nlohmann::json::parse(mule.lastBody());
    EXPECT_NEAR(static_cast<double>(sent["utc"].get<long long>()), static_cast<double>(now()), 2);
    EXPECT_EQ(sent["offset_min"].get<int>(), -300);

    const auto f = client.clockFacts();
    EXPECT_NEAR(*f.ahead_s, 0, 2);
    EXPECT_GT(f.last_set_at, 0);
    EXPECT_EQ(f.last_set_before, after["before"].get<std::string>());
    EXPECT_EQ(f.last_set_after, after["local"].get<std::string>());
    EXPECT_EQ(f.last_refused_at, 0);

    client.checkClock();   // nothing owed any more
    EXPECT_EQ(mule.requests(), (std::vector<std::string>{kList, kSet}));

    // The handle goes back to plain GETs after the POST.
    list(clockAhead(0));
    EXPECT_EQ(mule.requests().back(), kList);
    EXPECT_FALSE(client.clockCorrectionOwed());
}

TEST_F(O2RingClock, ARecordingRingOrOneThatDoesNotSayIsNotSet) {
    use();
    list(clockAhead(300, true));
    EXPECT_FALSE(client.clockCorrectionOwed());

    auto silent = clockAhead(300);
    silent.erase("recording");
    list(silent);
    EXPECT_FALSE(client.clockCorrectionOwed());
}

TEST_F(O2RingClock, ARingThatWasNeverSetIsSetWhateverTheZone) {
    use();
    zone_chosen = false;
    list({{"local", "0000-00-00T00:00:00"}, {"set", false}, {"recording", false}});
    EXPECT_TRUE(client.clockCorrectionOwed());
    const auto f = client.clockFacts();
    EXPECT_FALSE(f.set);
    EXPECT_TRUE(f.time.empty());
    EXPECT_FALSE(f.ahead_s);
    EXPECT_GT(f.read_at, 0) << "a mule with no time of its own read it just now";
}

TEST_F(O2RingClock, WithoutANamedZoneAnHoursDifferenceIsReportedNotSet) {
    use();
    zone_chosen = false;
    list(clockAhead(3600));
    EXPECT_FALSE(client.clockCorrectionOwed());
    EXPECT_NEAR(static_cast<double>(client.clockOffUncorrected()), -3600, 2) << "negative: ahead";

    list(clockAhead(-600));
    EXPECT_TRUE(client.clockCorrectionOwed()) << "ten minutes is no zone";
    EXPECT_EQ(client.clockOffUncorrected(), 0);

    zone_chosen = true;
    list(clockAhead(3600));
    EXPECT_TRUE(client.clockCorrectionOwed());
}

TEST_F(O2RingClock, SwitchedOffInSettingsItIsShownAndNotSet) {
    use(false);
    list(clockAhead(300));
    EXPECT_FALSE(client.clockCorrectionOwed());
    EXPECT_NEAR(*client.clockFacts().ahead_s, 300, 2);
    zone_chosen = false;
    list(clockAhead(3600));
    EXPECT_EQ(client.clockOffUncorrected(), 0) << "choosing a zone would not have it set";
}

TEST_F(O2RingClock, ARefusalIsKeptWithItsReasonAndTriedOnTheNextList) {
    use();
    list(clockAhead(300));
    mule.answer(kSet, R"({"o2_clock":{"error":"recording"}})");
    client.checkClock();
    auto f = client.clockFacts();
    EXPECT_EQ(f.last_refused, "recording");
    EXPECT_GT(f.last_refused_at, 0);
    EXPECT_EQ(f.last_set_at, 0);
    EXPECT_NEAR(*f.ahead_s, 300, 2) << "still what the list said";
    EXPECT_FALSE(client.clockCorrectionOwed()) << "not again until the next list";

    list(clockAhead(300));
    EXPECT_TRUE(client.clockCorrectionOwed());
    mule.answer(kSet, "{}");
    client.checkClock();
    EXPECT_EQ(client.clockFacts().last_refused, "no reply");
}

// The mule may have listed the ring some minutes ago: the ring is held against
// the time it was read, not against now.
TEST_F(O2RingClock, AnOlderReadingIsComparedWithItsOwnTime) {
    use();
    auto c = clockAhead(-600);
    c["read_at"] = wallText(now() - 600) + "Z";
    list(c);
    EXPECT_NEAR(*client.clockFacts().ahead_s, 0, 2);
    EXPECT_FALSE(client.clockCorrectionOwed());
}
