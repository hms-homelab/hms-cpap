#include "services/SupportLogs.h"

#include <algorithm>
#include <cctype>

#include "utils/LogTail.h"

namespace hms_cpap::support_logs {
namespace {

char lowerOf(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

/// Where `word` starts in `s` at or after `from`, letters compared without case.
std::size_t findNoCase(const std::string& s, const std::string& word, std::size_t from) {
    if (word.empty() || s.size() < word.size()) return std::string::npos;
    for (std::size_t i = from; i + word.size() <= s.size(); ++i) {
        std::size_t k = 0;
        while (k < word.size() && lowerOf(s[i + k]) == word[k]) ++k;
        if (k == word.size()) return i;
    }
    return std::string::npos;
}

bool endsValue(char c) {
    return c == ' ' || c == '\t' || c == '&' || c == '"' || c == '\'' || c == ',' || c == ';' ||
           c == '}' || c == ')' || c == ']' || c == '\r' || c == '\n';
}

/// Replace s[from, to) with the mask; returns where to go on from.
std::size_t mask(std::string& s, std::size_t from, std::size_t to) {
    if (to <= from) return to;
    s.replace(from, to - from, kMasked);
    return from + std::char_traits<char>::length(kMasked);
}

void maskExact(std::string& s, const std::string& secret) {
    if (secret.size() < 6) return;
    for (std::size_t at = s.find(secret); at != std::string::npos; at = s.find(secret, at))
        at = mask(s, at, at + secret.size());
}

void maskBearer(std::string& s) {
    static const std::string word = "bearer ";
    for (std::size_t at = findNoCase(s, word, 0); at != std::string::npos;
         at = findNoCase(s, word, at)) {
        std::size_t v = at + word.size();
        while (v < s.size() && s[v] == ' ') ++v;
        std::size_t e = v;
        while (e < s.size() && !endsValue(s[e])) ++e;
        at = mask(s, v, e);
    }
}

void maskPair(std::string& s, const std::string& key) {
    for (std::size_t at = findNoCase(s, key, 0); at != std::string::npos;
         at = findNoCase(s, key, at)) {
        std::size_t p = at + key.size();
        // The key's own closing quote ("token": ...), then = or :.
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) ++p;
        while (p < s.size() && s[p] == ' ') ++p;
        if (p >= s.size() || (s[p] != '=' && s[p] != ':')) { at = p; continue; }
        ++p;
        while (p < s.size() && s[p] == ' ') ++p;
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) ++p;
        std::size_t e = p;
        // An Authorization value is a scheme and a credential ("Bearer x",
        // "Basic y"): all of it goes, to the end of the line.
        if (key == "authorization") e = s.size();
        else while (e < s.size() && !endsValue(s[e])) ++e;
        at = mask(s, p, e);
    }
}

/// scheme://user:password@host -> scheme://user:***@host
void maskUrlPassword(std::string& s) {
    for (std::size_t at = s.find("://"); at != std::string::npos; at = s.find("://", at)) {
        const std::size_t user = at + 3;
        std::size_t e = user;
        while (e < s.size() && !endsValue(s[e]) && s[e] != '/' && s[e] != '@') ++e;
        if (e < s.size() && s[e] == '@') {
            const std::size_t colon = s.find(':', user);
            if (colon != std::string::npos && colon < e) {
                at = mask(s, colon + 1, e);
                continue;
            }
        }
        at = user;
    }
}

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    wb["emitUTF8"] = true;
    return Json::writeString(wb, v);
}

std::string endFrame(Json::UInt64 req_id, const char* reason) {
    Json::Value v;
    v["t"]      = "logs_end";
    v["req_id"] = req_id;
    v["reason"] = reason;
    return compact(v);
}

/// The chunk as frames of at most kFrameLines lines, masked. A chunk with no
/// lines is one frame, so a first answer always says where the log stands.
std::vector<std::string> framesOf(Json::UInt64 req_id, const logtail::Chunk& c,
                                  const std::vector<std::string>& secrets, bool always) {
    std::vector<std::string> out;
    if (c.lines.empty() && !always) return out;
    std::size_t i = 0;
    do {
        Json::Value v;
        v["t"]       = "logs";
        v["req_id"]  = req_id;
        v["file_id"] = c.file_id;
        v["start"]   = static_cast<Json::UInt64>(c.start);
        v["end"]     = static_cast<Json::UInt64>(c.end);
        if (c.rotated) v["rotated"] = true;
        Json::Value lines(Json::arrayValue);
        for (std::size_t n = 0; n < kFrameLines && i < c.lines.size(); ++n, ++i) {
            std::string line = maskSecrets(c.lines[i], secrets);
            if (line.size() > kLineMax) line.resize(kLineMax);
            lines.append(line);
        }
        v["lines"] = lines;
        out.push_back(compact(v));
    } while (i < c.lines.size());
    return out;
}

} // namespace

std::string maskSecrets(const std::string& line, const std::vector<std::string>& secrets) {
    std::string s = line;
    for (const auto& secret : secrets) maskExact(s, secret);
    maskBearer(s);
    for (const char* key : {"token", "password", "passwd", "pwd", "secret", "api_key", "apikey",
                            "authorization"})
        maskPair(s, key);
    maskUrlPassword(s);
    return s;
}

std::string maskText(const std::string& text, const std::vector<std::string>& secrets) {
    std::string out;
    out.reserve(text.size());
    std::size_t from = 0;
    while (from <= text.size()) {
        const std::size_t nl = text.find('\n', from);
        const std::size_t to = nl == std::string::npos ? text.size() : nl;
        // A CR before the LF stays outside the line the rules see.
        const bool cr = to > from && text[to - 1] == '\r';
        out += maskSecrets(text.substr(from, to - from - (cr ? 1 : 0)), secrets);
        if (cr) out.push_back('\r');
        if (nl == std::string::npos) break;
        out.push_back('\n');
        from = nl + 1;
    }
    return out;
}

std::string base64(const std::string& bytes) {
    static const char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out.push_back(kAlphabet[(v >> 6) & 63]);
        out.push_back(kAlphabet[v & 63]);
    }
    if (i + 1 == bytes.size()) {
        const unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out += "==";
    } else if (i + 2 == bytes.size()) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8);
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out.push_back(kAlphabet[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

std::vector<std::string> diagnosticsFrames(Json::UInt64 req_id, bool allowed, const DiagAnswer& answer) {
    const auto none = [req_id](const std::string& reason) {
        Json::Value v;
        v["t"]      = "diagnostics_end";
        v["req_id"] = req_id;
        v["ok"]     = false;
        v["reason"] = reason;
        return std::vector<std::string>{compact(v)};
    };
    if (!allowed) return none("refused");
    if (!answer.ok) return none(answer.reason.empty() ? "failed" : answer.reason);
    if (answer.bytes.size() > kDiagMaxBytes) return none("too_large");

    std::vector<std::string> out;
    const std::size_t size = answer.bytes.size();
    Json::UInt64 seq = 0;
    std::size_t at = 0;
    do {
        const std::size_t n = std::min(kDiagPartBytes, size - at);
        Json::Value v;
        v["t"]      = "diagnostics_part";
        v["req_id"] = req_id;
        v["seq"]    = seq++;
        v["last"]   = at + n >= size;
        v["name"]   = answer.name;
        v["size"]   = static_cast<Json::UInt64>(size);
        v["data"]   = base64(answer.bytes.substr(at, n));
        out.push_back(compact(v));
        at += n;
    } while (at < size);
    return out;
}

std::vector<std::string> Stream::end(const char* reason) {
    std::vector<std::string> out;
    if (following_) out.push_back(endFrame(req_id_, reason));
    reset();
    return out;
}

void Stream::reset() {
    following_ = false;
    req_id_    = 0;
    file_id_.clear();
    cursor_ = 0;
}

std::vector<std::string> Stream::onRequest(const Json::Value& request, bool allowed,
                                           const std::string& path,
                                           const std::vector<std::string>& secrets,
                                           Clock::time_point now) {
    const Json::UInt64 req_id = request.get("req_id", 0).asUInt64();
    // A new request takes the place of the one running.
    std::vector<std::string> out;
    if (following_ && req_id_ != req_id) out = end("replaced");
    else reset();

    if (!allowed) {
        out.push_back(endFrame(req_id, "refused"));
        return out;
    }
    if (path.empty()) {
        out.push_back(endFrame(req_id, "no_log"));
        return out;
    }
    std::size_t want = kDefaultLines;
    if (request.isMember("lines") && request["lines"].isIntegral()) {
        const Json::Int64 n = request["lines"].asInt64();
        want = static_cast<std::size_t>(std::max<Json::Int64>(0, std::min<Json::Int64>(n, kMaxLines)));
    }
    const logtail::Chunk c = logtail::tail(path, want);
    if (!c.readable) {
        out.push_back(endFrame(req_id, "no_log"));
        return out;
    }
    for (auto& f : framesOf(req_id, c, secrets, /*always=*/true)) out.push_back(std::move(f));

    if (request.get("follow", false).asBool()) {
        following_ = true;
        req_id_    = req_id;
        file_id_   = c.file_id;
        cursor_    = c.end;
        until_     = now + kFollowFor;
        next_      = now + kFollowEvery;
    } else {
        out.push_back(endFrame(req_id, "stopped"));
    }
    return out;
}

std::vector<std::string> Stream::onStop(const Json::Value& request) {
    if (!following_) return {};
    if (request.isMember("req_id") && request["req_id"].asUInt64() != req_id_) return {};
    return end("stopped");
}

std::vector<std::string> Stream::tick(bool allowed, const std::string& path,
                                      const std::vector<std::string>& secrets,
                                      Clock::time_point now) {
    if (!following_) return {};
    if (!allowed) return end("off");
    if (now >= until_) return end("expired");
    if (now < next_) return {};
    next_ = now + kFollowEvery;
    if (path.empty()) return end("no_log");

    const logtail::Chunk c = logtail::after(path, cursor_, file_id_, kFrameLines);
    if (!c.readable) return {};            // rotating right now: the next tick reads it
    file_id_ = c.file_id;
    cursor_  = c.end;
    if (c.more) next_ = now;               // more is waiting: no pause before it
    return framesOf(req_id_, c, secrets, /*always=*/false);
}

} // namespace hms_cpap::support_logs
