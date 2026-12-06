#pragma once
// SDD-092: the web UI hears changes on /api/live.
//
// One hub for every open UI tab. Whatever stores or changes something the UI
// shows calls notify(kind, ids); the hub writes one Server-Sent Events frame
// to every open stream:
//
//   event: changed
//   data: {"kind":"night","device_id":"..."}
//
// A frame is a hint: it names what changed, never the data. The tab reloads
// that part through the REST endpoint it already uses. Frames come from
// events only; the 25 s keep-alive comment is the hub's one timer and carries
// no news (D4).
//
// No Drogon here: a stream is a pair of functions, so the database engines
// and the tests use the hub without a web server.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hms_cpap {

class LiveHub {
public:
    /// Writes text to one stream. False: the stream is gone.
    using Write = std::function<bool(const std::string&)>;
    /// Ends one stream (the hub calls it when it drops the stream).
    using Close = std::function<void()>;

    /// The most streams open at once; one more closes the oldest (D7).
    static constexpr size_t kMaxStreams = 8;

    static LiveHub& instance();

    /// Opens a stream. Returns the stream's id.
    uint64_t subscribe(Write write, Close close);
    void unsubscribe(uint64_t id);

    /// One frame of [kind] to every open stream. [ids] are the ids the UI
    /// needs to decide whether it cares (device_id, date, job, ...).
    void notify(const std::string& kind,
                const std::map<std::string, std::string>& ids = {});

    /// The keep-alive comment to every stream (D4). Drops dead streams.
    void keepAlive();

    size_t size() const;

    /// The SSE text of one frame (exposed for tests).
    static std::string frame(const std::string& kind,
                             const std::map<std::string, std::string>& ids);
    static const std::string& keepAliveText();

    /// Tests: drop every stream without closing it.
    void resetForTest();

private:
    struct Stream {
        uint64_t id;
        Write write;
        Close close;
    };
    // Writes [text] to every stream; returns the ones whose write failed,
    // already removed from the list, so they are closed outside the lock.
    std::vector<Stream> writeAll(const std::string& text);

    mutable std::mutex mu_;
    std::vector<Stream> streams_;   // oldest first
    uint64_t next_id_ = 1;
};

/// Shorthand for LiveHub::instance().notify(...).
void liveChanged(const std::string& kind,
                 const std::map<std::string, std::string>& ids = {});

}  // namespace hms_cpap
