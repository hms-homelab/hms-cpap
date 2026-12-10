#pragma once

#include <string>
#include <drogon/HttpResponse.h>

namespace hms_cpap::spa {

/// The page shell and the answer to a missing file. The shell is never
/// stored, so a page from an older build cannot ask for scripts the next
/// build renamed; a missing file is a real 404, not a 200 the browser takes
/// as the script.

inline constexpr const char* kShellCacheControl = "no-store";

/// The shell, from index.html's text (already rewritten for Ingress).
drogon::HttpResponsePtr shellResponse(std::string html);

/// {"error": <code>}, under that status.
drogon::HttpResponsePtr errorResponse(drogon::HttpStatusCode code);

} // namespace hms_cpap::spa
