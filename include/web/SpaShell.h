#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

namespace hms_cpap::spa {

/// A path the shell never answers, whatever its extension: the API, the
/// health routes, and the card routes of SDD-104 (/dir, /download, /api/status),
/// which answer with a card's own bytes or a 404, never with the page.
bool isServerPath(const std::string& path);

/// The pre-routing advice on the web port: a path with no file extension that
/// is not a server path gets the shell, so Angular routes it. `serve_index`
/// returns null when there is no shell to serve (the carry-on case).
void installShellFallback(std::function<drogon::HttpResponsePtr(const drogon::HttpRequestPtr&)> serve_index,
                          int web_port);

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
