#pragma once

#include <filesystem>
#include <string>

namespace hms_cpap {

/// The folder Drogon keeps large request bodies in (a card zip, an oximetry
/// CSV: anything over 64 KB goes to <it>/tmp/XX/ while it arrives). Drogon's
/// default is "./uploads" in the working directory, which is "/" for a macOS
/// app opened from Finder (read-only), the home folder under the Linux unit
/// and the install folder on Windows. This is <data_dir>/uploads, made and
/// checked writable; when it is not, a folder in the OS temp directory.
/// Always absolute: Drogon reads a relative path against its document root.
std::filesystem::path webUploadDir(const std::string& data_dir);

}  // namespace hms_cpap
