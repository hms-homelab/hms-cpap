// hms-cpap SDD-104 T6: the TXT records of the _cpapdash._tcp advertisement. card=1
// only while this install serves its card; no mode key, ever.

#include <gtest/gtest.h>

#include "services/OscarHelperDiscovery.h"

#include <string>
#include <utility>
#include <vector>

using namespace hms_cpap::oscar::helper;

namespace {

bool has(const std::vector<std::pair<std::string, std::string>>& txt, const std::string& key) {
    for (const auto& [k, v] : txt)
        if (k == key) return true;
    return false;
}

std::string valueOf(const std::vector<std::pair<std::string, std::string>>& txt, const std::string& key) {
    for (const auto& [k, v] : txt)
        if (k == key) return v;
    return "<absent>";
}

}  // namespace

TEST(CardAdvertisement, TheCardKeyIsPresentOnlyWhileServing) {
    EXPECT_EQ(valueOf(txtRecords("install-1", "9.1.0", "hms-cpap", true), "card"), "1");
    EXPECT_FALSE(has(txtRecords("install-1", "9.1.0", "hms-cpap", false), "card"));
}

TEST(CardAdvertisement, NoModeKeyIsEverAdvertised) {
    for (const bool card : {true, false}) {
        const auto txt = txtRecords("install-1", "9.1.0", "hms-cpap", card);
        EXPECT_FALSE(has(txt, "mode")) << "card=" << card;
        EXPECT_EQ(valueOf(txt, "kind"), "hms-cpap");
        EXPECT_EQ(valueOf(txt, "install_id"), "install-1");
        EXPECT_EQ(valueOf(txt, "version"), "9.1.0");
    }
}

TEST(CardAdvertisement, KindIsOmittedWhenNotSet) {
    EXPECT_FALSE(has(txtRecords("install-1", "9.1.0", "", false), "kind"));
}
