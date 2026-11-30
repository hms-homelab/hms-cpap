#include "utils/WebUploadDir.h"

#include <fstream>
#include <system_error>

namespace hms_cpap {

namespace fs = std::filesystem;

namespace {

// Made, and a file can be created in its tmp/ (where Drogon writes).
bool usable(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir / "tmp", ec);
    if (!fs::is_directory(dir / "tmp", ec)) return false;
    const fs::path probe = dir / "tmp" / ".write-check";
    bool ok = false;
    {
        std::ofstream out(probe, std::ios::binary | std::ios::trunc);
        ok = out.good() && static_cast<bool>(out << 'x');
    }
    fs::remove(probe, ec);
    return ok;
}

fs::path absoluteOf(const fs::path& p) {
    std::error_code ec;
    fs::path a = fs::absolute(p, ec);
    return (ec ? p : a).lexically_normal();
}

}  // namespace

fs::path webUploadDir(const std::string& data_dir) {
    const fs::path in_data = absoluteOf(fs::path(data_dir) / "uploads");
    if (usable(in_data)) return in_data;

    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path(ec);
    if (!ec) {
        const fs::path in_tmp = absoluteOf(tmp / "hms-cpap-uploads");
        if (usable(in_tmp)) return in_tmp;
    }
    // Neither: the data folder, whose failure is the one worth seeing.
    return in_data;
}

}  // namespace hms_cpap
