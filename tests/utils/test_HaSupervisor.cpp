// Issue #225: the host port the add-on's web port is published on, read from
// the Supervisor's /addons/self/info.
#include "utils/HaSupervisor.h"

#include <gtest/gtest.h>

using hms_cpap::ha_supervisor::publishedPortIn;

TEST(HaSupervisor, PublishedPortIsRead) {
    const std::string body =
        R"({"result":"ok","data":{"slug":"x","network":{"8893/tcp":18893,"8894/tcp":8894}}})";
    EXPECT_EQ(publishedPortIn(body, "8893/tcp"), 18893);
    EXPECT_EQ(publishedPortIn(body, "8894/tcp"), 8894);
}

TEST(HaSupervisor, UnpublishedPortIsEmpty) {
    // The add-on's default: 8893 null, Ingress only.
    const std::string body =
        R"({"result":"ok","data":{"network":{"8893/tcp":null,"8894/tcp":8894}}})";
    EXPECT_FALSE(publishedPortIn(body, "8893/tcp").has_value());
}

TEST(HaSupervisor, AbsentPortOrNetworkIsEmpty) {
    EXPECT_FALSE(publishedPortIn(R"({"result":"ok","data":{"network":{}}})", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn(R"({"result":"ok","data":{"network":null}})", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn(R"({"result":"ok","data":{}})", "8893/tcp"));
}

TEST(HaSupervisor, NotTheAnswerIsEmpty) {
    EXPECT_FALSE(publishedPortIn("", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn("not json", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn(R"({"result":"error","message":"forbidden"})", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn(R"({"data":{"network":{"8893/tcp":"8893"}}})", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn(R"({"data":{"network":{"8893/tcp":0}}})", "8893/tcp"));
    EXPECT_FALSE(publishedPortIn(R"({"data":{"network":{"8893/tcp":70000}}})", "8893/tcp"));
}
