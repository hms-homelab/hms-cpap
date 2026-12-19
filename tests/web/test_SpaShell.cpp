// The page shell is never stored, and a missing file is a real 404.

#include <gtest/gtest.h>

#include "web/SpaShell.h"

using namespace hms_cpap::spa;

TEST(SpaShell, TheShellIsNeverStored) {
    const auto resp = shellResponse("<html></html>");
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(resp->getHeader("Cache-Control"), "no-store");
    EXPECT_EQ(resp->contentType(), drogon::CT_TEXT_HTML);
    EXPECT_EQ(std::string(resp->body()), "<html></html>");
}

TEST(SpaShell, AMissingFileIsA404NotA200) {
    const auto resp = errorResponse(drogon::k404NotFound);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    ASSERT_TRUE(resp->getJsonObject());
    EXPECT_EQ((*resp->getJsonObject())["error"].asInt(), 404);
}

TEST(SpaShell, AnErrorKeepsItsOwnStatus) {
    EXPECT_EQ(errorResponse(drogon::k405MethodNotAllowed)->getStatusCode(), drogon::k405MethodNotAllowed);
    EXPECT_EQ(errorResponse(drogon::k500InternalServerError)->getStatusCode(),
              drogon::k500InternalServerError);
}

// SDD-104 D7: the card routes are server paths, so the shell never answers them.
TEST(SpaShell, TheCardRoutesAndTheApiAreServerPaths) {
    for (const char* p : {"/dir", "/download", "/api/status", "/api/config", "/health", "/health/details"})
        EXPECT_TRUE(isServerPath(p)) << p;
    for (const char* p : {"/", "/dirs", "/downloads", "/dir/x", "/settings", "/api"})
        EXPECT_FALSE(isServerPath(p)) << p;
}
