#include "services/LiveHub.h"

#include <json/json.h>

namespace hms_cpap {

LiveHub& LiveHub::instance() {
    static LiveHub hub;
    return hub;
}

uint64_t LiveHub::subscribe(Write write, Close close) {
    Stream oldest{};
    bool drop = false;
    uint64_t id;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (streams_.size() >= kMaxStreams) {
            oldest = std::move(streams_.front());
            streams_.erase(streams_.begin());
            drop = true;
        }
        id = next_id_++;
        streams_.push_back({id, std::move(write), std::move(close)});
    }
    if (drop && oldest.close) oldest.close();
    return id;
}

void LiveHub::unsubscribe(uint64_t id) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
        if (it->id == id) {
            streams_.erase(it);
            return;
        }
    }
}

std::vector<LiveHub::Stream> LiveHub::writeAll(const std::string& text) {
    std::vector<Stream> dead;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = streams_.begin(); it != streams_.end();) {
        if (it->write && it->write(text)) {
            ++it;
        } else {
            dead.push_back(std::move(*it));
            it = streams_.erase(it);
        }
    }
    return dead;
}

void LiveHub::notify(const std::string& kind, const std::map<std::string, std::string>& ids) {
    const auto dead = writeAll(frame(kind, ids));
    for (const auto& s : dead) {
        if (s.close) s.close();   // a stream whose write failed is closed (D7)
    }
}

void LiveHub::keepAlive() {
    const auto dead = writeAll(keepAliveText());
    for (const auto& s : dead) {
        if (s.close) s.close();
    }
}

size_t LiveHub::size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return streams_.size();
}

std::string LiveHub::frame(const std::string& kind,
                           const std::map<std::string, std::string>& ids) {
    Json::Value data(Json::objectValue);
    data["kind"] = kind;
    for (const auto& [k, v] : ids) {
        if (k != "kind" && !v.empty()) data[k] = v;
    }
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    // One line of JSON, so the frame is one `data:` line.
    return "event: changed\ndata: " + Json::writeString(w, data) + "\n\n";
}

const std::string& LiveHub::keepAliveText() {
    static const std::string text = ": keep-alive\n\n";
    return text;
}

void LiveHub::resetForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    streams_.clear();
}

void liveChanged(const std::string& kind, const std::map<std::string, std::string>& ids) {
    LiveHub::instance().notify(kind, ids);
}

}  // namespace hms_cpap
