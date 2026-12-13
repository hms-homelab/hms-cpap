#include "remote/RemoteRelay.h"

#include <iostream>
#include <random>
#include <sstream>

namespace hms_cpap::remote {

namespace {

constexpr const char* kTag = "Remote: ";

Json::Value parseJson(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream in(s);
    if (!Json::parseFromStream(b, in, &v, &errs)) return Json::Value();
    return v;
}

// The relay's refusals carry {"error","message"} (relay SDD-001 D3).
std::string messageOf(const std::string& body) {
    const Json::Value v = parseJson(body);
    if (v.isObject() && v["message"].isString()) return v["message"].asString();
    return {};
}

std::string errorOf(const std::string& body) {
    const Json::Value v = parseJson(body);
    if (v.isObject() && v["error"].isString()) return v["error"].asString();
    return {};
}

bool isTunnelId(const std::string& s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

}  // namespace

RemoteRelay::RemoteRelay(LinkFactory factory, std::string install_id, std::string version,
                         std::function<ChannelDeps()> channel_deps)
    : factory_(std::move(factory)),
      install_id_(std::move(install_id)),
      version_(std::move(version)),
      channel_deps_(std::move(channel_deps)) {}

RemoteRelay::~RemoteRelay() { stop(); }

void RemoteRelay::setEndpoint(bool tls, std::string host, uint16_t port) {
    std::lock_guard<std::mutex> lk(mu_);
    tls_  = tls;
    host_ = std::move(host);
    port_ = port;
}

void RemoteRelay::setTiming(const Timing& t) {
    std::lock_guard<std::mutex> lk(mu_);
    timing_ = t;
}

CpapDashEndpoint RemoteRelay::endpoint(const std::string& path) const {
    CpapDashEndpoint ep;
    ep.tls          = tls_;
    ep.host         = host_;
    ep.port         = port_;
    ep.path         = path;
    ep.ping_every_s = timing_.ping_every_s;
    return ep;
}

void RemoteRelay::apply(const Settings& s) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (s.enabled == settings_.enabled && s.token == settings_.token) return;
        settings_ = s;
        ++gen_;
    }
    cv_.notify_all();
}

void RemoteRelay::start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (thread_.joinable()) return;
    stop_   = false;
    thread_ = std::thread([this] { run(); });
}

void RemoteRelay::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        ++gen_;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    closeAllTunnels();
    reapTunnels(true);
}

bool RemoteRelay::changed(uint64_t gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    return stop_ || gen_ != gen;
}

bool RemoteRelay::waitOrChange(uint64_t gen, std::chrono::milliseconds d) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, d, [&] { return stop_ || gen_ != gen; });
}

void RemoteRelay::setState(const std::string& state, const std::string& message) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (state_ != state || message_ != message) {
            std::cout << kTag << "relay " << state << (message.empty() ? "" : ": " + message) << std::endl;
            changed = true;
        }
        state_   = state;
        message_ = message;
    }
    if (changed && listener_) listener_();
}

Json::Value RemoteRelay::status() const {
    Json::Value v(Json::objectValue);
    {
        std::lock_guard<std::mutex> lk(mu_);
        v["enabled"] = settings_.enabled;
        v["state"]   = state_;
        v["message"] = message_;
        v["name"]    = name_;
        v["address"] = address_;
    }
    v["channels"] = static_cast<Json::UInt64>(openChannels());
    return v;
}

size_t RemoteRelay::openChannels() const {
    std::lock_guard<std::mutex> lk(tun_mu_);
    size_t n = 0;
    for (const auto& t : tunnels_)
        if (!t->done.load() && t->channel && t->channel->paired()) ++n;
    return n;
}

void RemoteRelay::closePhone(const std::string& id) {
    std::lock_guard<std::mutex> lk(tun_mu_);
    for (auto& t : tunnels_)
        if (t->channel && t->channel->phoneId() == id) t->channel->close();
}

void RemoteRelay::closeAllTunnels() {
    std::lock_guard<std::mutex> lk(tun_mu_);
    for (auto& t : tunnels_)
        if (t->channel) t->channel->close();
}

void RemoteRelay::reapTunnels(bool all) {
    std::list<std::unique_ptr<Tunnel>> gone;
    {
        std::lock_guard<std::mutex> lk(tun_mu_);
        for (auto it = tunnels_.begin(); it != tunnels_.end();) {
            if (all || (*it)->done.load()) {
                gone.push_back(std::move(*it));
                it = tunnels_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& t : gone)
        if (t->thread.joinable()) t->thread.join();
}

void RemoteRelay::openTunnel(const std::string& id, const std::string& token) {
    reapTunnels(false);
    auto t = std::make_unique<Tunnel>();
    Tunnel* tp = t.get();
    CpapDashEndpoint ep;
    Timing timing;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ep     = endpoint("/v1/install/tunnel");
        timing = timing_;
    }
    ep.headers.emplace_back("X-Hms-Tunnel", id);
    {
        std::lock_guard<std::mutex> lk(tun_mu_);
        tunnels_.push_back(std::move(t));
    }
    tp->thread = std::thread([this, tp, ep, timing, token] {
        auto link = factory_ ? factory_(ep) : nullptr;
        if (!link) {
            tp->done.store(true);
            return;
        }
        const auto c = link->connect(token, install_id_, "hms-cpap/" + version_, timing.tunnel_timeout);
        if (!c.ok) {
            std::cout << kTag << "a dial's tunnel did not open: " << c.error
                      << (c.http_status ? " (" + std::to_string(c.http_status) + ")" : "") << std::endl;
            tp->done.store(true);
            return;
        }
        ChannelDeps deps = channel_deps_ ? channel_deps_() : ChannelDeps{};
        // The card's channel count follows a phone's channel opening.
        deps.used = [used = deps.used, this](const Bytes& k) {
            if (used) used(k);
            if (listener_) listener_();
        };
        auto ch = std::make_shared<Channel>(std::move(link), std::move(deps));
        {
            std::lock_guard<std::mutex> lk(tun_mu_);
            tp->channel = ch;
        }
        // Switched off between the dial and here: close it at once.
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_ || !settings_.enabled) ch->close();
        }
        ch->run(timing.handshake_wait);
        tp->done.store(true);
        if (ch->paired() && listener_) listener_();
    });
}

void RemoteRelay::run() {
    std::mt19937 rng{std::random_device{}()};
    std::chrono::milliseconds backoff{0};
    uint64_t refused_gen = UINT64_MAX;   // a refusal waits for the settings to change

    for (;;) {
        Settings s;
        uint64_t gen;
        Timing   timing;
        CpapDashEndpoint ep;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) return;
            s      = settings_;
            gen    = gen_;
            timing = timing_;
            ep     = endpoint("/v1/install");
            if (backoff.count() == 0) backoff = timing.backoff_min;
        }
        if (!s.enabled) {
            setState("off");
            {
                std::lock_guard<std::mutex> lk(mu_);
                name_.clear();
                address_.clear();
            }
            closeAllTunnels();
            waitOrChange(gen, std::chrono::hours(24));
            continue;
        }
        if (s.token.empty()) {
            setState("no_token");
            waitOrChange(gen, std::chrono::hours(24));
            continue;
        }
        if (refused_gen == gen) {
            waitOrChange(gen, std::chrono::hours(24));
            continue;
        }

        auto link = factory_ ? factory_(ep) : nullptr;
        if (!link) {
            setState("connecting", "this build cannot open the relay socket");
            waitOrChange(gen, std::chrono::hours(24));
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (state_ != "connected" && state_ != "replaced") state_ = "connecting";
        }
        const auto c = link->connect(s.token, install_id_, "hms-cpap/" + version_, timing.connect_timeout);
        if (!c.ok) {
            const std::string msg = messageOf(c.http_body);
            if (c.http_status == 401) {
                setState("token_refused", msg);
                refused_gen = gen;
            } else if (c.http_status == 409 && errorOf(c.http_body) == "install_limit") {
                // identity SDD-004 D10: the account has its 3 installs. Asked
                // again slowly: removing one in the app frees the slot.
                setState("install_limit", msg);
                waitOrChange(gen, timing.no_plan_wait);
            } else if (c.http_status == 409) {
                setState("other_account", msg);
                refused_gen = gen;
            } else if (c.http_status == 402) {
                // The account has no Remote access: the relay's words, and a
                // slow retry (the plan may start, or Remote open, any time).
                // platform SDD-080 D10: while Remote is dark the relay says
                // not_available, "This feature is not available yet".
                setState(errorOf(c.http_body) == "not_available" ? "not_available" : "no_plan", msg);
                waitOrChange(gen, timing.no_plan_wait);
            } else {
                setState("connecting", msg.empty() ? c.error : msg);
                std::uniform_int_distribution<int> jitter(0, static_cast<int>(backoff.count() / 4) + 1);
                waitOrChange(gen, backoff + std::chrono::milliseconds(jitter(rng)));
                backoff = std::min(backoff * 2, timing.backoff_max);
            }
            continue;
        }

        setState("connected");
        const auto connected_at = std::chrono::steady_clock::now();
        std::chrono::milliseconds wait_after{0};
        for (;;) {
            if (changed(gen)) {
                Settings now;
                bool stopping;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    now      = settings_;
                    stopping = stop_;
                }
                if (!now.enabled || stopping) {
                    // R1: say off, so the relay tells a phone "off", not "offline".
                    if (!now.enabled) link->sendText("{\"type\":\"off\"}");
                    closeAllTunnels();
                }
                link->close();
                break;
            }
            auto f = link->next(std::chrono::milliseconds(250));
            reapTunnels(false);
            if (!f) continue;
            if (f->kind == CpapDashLink::Frame::Kind::Text) {
                const Json::Value m = parseJson(f->text);
                const std::string type = m.isObject() ? m.get("type", "").asString() : "";
                if (type == "hello") {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        name_    = m.get("name", "").asString();
                        address_ = m.get("address", "").asString();
                    }
                    if (listener_) listener_();
                } else if (type == "dial") {
                    const std::string id = m.get("tunnel", "").asString();
                    if (isTunnelId(id)) openTunnel(id, s.token);
                }
                // Anything else is ignored (relay SDD-001 D4).
                continue;
            }
            if (f->kind == CpapDashLink::Frame::Kind::Closed) {
                link->close();
                if (f->close_code == 1008) {
                    setState("token_refused", f->close_reason);
                    refused_gen = gen;
                } else if (f->close_code == 4005) {
                    setState("replaced", "another copy of this install connected");
                    wait_after = timing.replaced_wait;
                } else {
                    // A deploy or a lost network (relay D10). A socket that
                    // lasted is tried again at once; one that keeps dropping
                    // waits longer each time.
                    setState("connecting", f->close_reason);
                    if (std::chrono::steady_clock::now() - connected_at > std::chrono::seconds(30))
                        backoff = timing.backoff_min;
                    wait_after = backoff;
                    backoff    = std::min(backoff * 2, timing.backoff_max);
                }
                break;
            }
        }
        if (wait_after.count() > 0) {
            std::uniform_int_distribution<int> jitter(0, static_cast<int>(wait_after.count() / 4) + 1);
            waitOrChange(gen, wait_after + std::chrono::milliseconds(jitter(rng)));
        }
    }
}

}  // namespace hms_cpap::remote
