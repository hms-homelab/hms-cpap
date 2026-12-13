#include "remote/Pairing.h"

#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

namespace hms_cpap::remote {

namespace {

constexpr const char* kTag = "Remote: ";

void ownerOnly(const fs::path& p) {
    std::error_code ec;
    fs::permissions(p, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
}

// Written beside, then renamed over: a crash never leaves half a file.
bool writeFile(const fs::path& p, const std::string& body) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << body;
        if (!f.good()) return false;
    }
    ownerOnly(tmp);
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

std::string randomHex(size_t n) {
    Bytes b(n);
    if (RAND_bytes(b.data(), static_cast<int>(n)) != 1) throw NoiseError("rand");
    return toHex(b);
}

}  // namespace

std::string isoNow() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

KeyPair loadOrCreateInstallKey(const std::string& data_dir) {
    const fs::path p = fs::path(data_dir) / "remote_key";
    std::string hex = readFile(p);
    hex.erase(std::remove_if(hex.begin(), hex.end(), [](char c) { return std::isspace(static_cast<unsigned char>(c)); }),
              hex.end());
    const Bytes priv = fromHex(hex);
    if (priv.size() == kKeyLen) return keyPairFrom(priv);
    if (!hex.empty()) std::cerr << kTag << "remote_key unreadable, making a new one (paired phones must pair again)"
                                << std::endl;
    KeyPair kp = generateKeyPair();
    if (!writeFile(p, toHex(kp.priv) + "\n"))
        std::cerr << kTag << "could not write " << p.string() << std::endl;
    return kp;
}

std::string keyId(const Bytes& phone_key) {
    const Bytes h = sha256(phone_key);
    return toHex(Bytes(h.begin(), h.begin() + 8));
}

std::string pairingCode(const Bytes& install_key, const Bytes& phone_key) {
    Bytes in = bytesOf("hms-pair/1");
    in.insert(in.end(), install_key.begin(), install_key.end());
    in.insert(in.end(), phone_key.begin(), phone_key.end());
    const Bytes h = sha256(in);
    const uint32_t v = static_cast<uint32_t>(h[0]) << 24 | static_cast<uint32_t>(h[1]) << 16 |
                       static_cast<uint32_t>(h[2]) << 8 | static_cast<uint32_t>(h[3]);
    char buf[8];
    std::snprintf(buf, sizeof buf, "%06u", static_cast<unsigned>(v % 1000000u));
    return buf;
}

// ---- Phone / PhoneStore ----------------------------------------------------

std::string Phone::id() const { return keyId(fromHex(key_hex)); }

Json::Value Phone::toJson() const {
    Json::Value v(Json::objectValue);
    v["id"]        = id();
    v["name"]      = name;
    v["paired_at"] = paired_at;
    v["last_used"] = last_used.empty() ? Json::Value() : Json::Value(last_used);
    return v;
}

PhoneStore::PhoneStore(std::string path) : path_(std::move(path)) { load(); }

void PhoneStore::load() {
    const std::string body = readFile(path_);
    if (body.empty()) return;
    Json::Value root;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream in(body);
    if (!Json::parseFromStream(b, in, &root, &errs) || !root.isMember("phones") || !root["phones"].isArray()) {
        std::cerr << kTag << path_ << " unreadable: " << errs << std::endl;
        return;
    }
    for (const auto& p : root["phones"]) {
        Phone ph;
        ph.key_hex   = p.get("key", "").asString();
        ph.name      = p.get("name", "").asString();
        ph.paired_at = p.get("paired_at", "").asString();
        ph.last_used = p.get("last_used", "").asString();
        if (fromHex(ph.key_hex).size() == kKeyLen) phones_.push_back(std::move(ph));
    }
}

void PhoneStore::save() const {
    Json::Value root(Json::objectValue);
    root["phones"] = Json::Value(Json::arrayValue);
    for (const auto& p : phones_) {
        Json::Value v(Json::objectValue);
        v["key"]       = p.key_hex;
        v["name"]      = p.name;
        v["paired_at"] = p.paired_at;
        v["last_used"] = p.last_used;
        root["phones"].append(v);
    }
    Json::StreamWriterBuilder w;
    w["indentation"] = "  ";
    if (!writeFile(path_, Json::writeString(w, root) + "\n"))
        std::cerr << kTag << "could not write " << path_ << std::endl;
}

std::vector<Phone> PhoneStore::list() const {
    std::lock_guard<std::mutex> lk(mu_);
    return phones_;
}

bool PhoneStore::has(const Bytes& phone_key) const {
    const std::string hex = toHex(phone_key);
    std::lock_guard<std::mutex> lk(mu_);
    return std::any_of(phones_.begin(), phones_.end(), [&](const Phone& p) { return p.key_hex == hex; });
}

void PhoneStore::add(const Bytes& phone_key, const std::string& name, const std::string& now) {
    const std::string hex = toHex(phone_key);
    std::lock_guard<std::mutex> lk(mu_);
    auto it = std::find_if(phones_.begin(), phones_.end(), [&](const Phone& p) { return p.key_hex == hex; });
    if (it != phones_.end()) {
        it->name = name;
    } else {
        Phone p;
        p.key_hex   = hex;
        p.name      = name;
        p.paired_at = now;
        phones_.push_back(std::move(p));
    }
    save();
}

bool PhoneStore::remove(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto before = phones_.size();
    phones_.erase(std::remove_if(phones_.begin(), phones_.end(), [&](const Phone& p) { return p.id() == id; }),
                  phones_.end());
    if (phones_.size() == before) return false;
    save();
    return true;
}

void PhoneStore::touch(const Bytes& phone_key, const std::string& now) {
    const std::string hex = toHex(phone_key);
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& p : phones_)
        if (p.key_hex == hex) {
            p.last_used = now;
            save();
            return;
        }
}

// ---- Pairings --------------------------------------------------------------

const char* Pairings::name(State s) {
    switch (s) {
        case State::Waiting:  return "waiting";
        case State::Paired:   return "paired";
        case State::Declined: return "declined";
        case State::Expired:  return "expired";
        case State::Unknown:  return "unknown";
    }
    return "unknown";
}

void Pairings::expire(std::chrono::steady_clock::time_point now) {
    for (auto& r : reqs_)
        if (r.state == State::Waiting && now - r.at >= kLifetime) r.state = State::Expired;
    // Answered or expired requests are kept a while for the phone's last ask.
    reqs_.erase(std::remove_if(reqs_.begin(), reqs_.end(),
                               [&](const Request& r) { return now - r.at >= kLifetime * 2; }),
                reqs_.end());
}

Pairings::Request Pairings::start(const Bytes& phone_key, const std::string& name, const Bytes& install_key,
                                  std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(mu_);
    expire(now);
    size_t waiting = 0;
    for (const auto& r : reqs_) waiting += r.state == State::Waiting;
    if (waiting >= kMaxWaiting)
        for (auto& r : reqs_)
            if (r.state == State::Waiting) {
                r.state = State::Expired;
                break;
            }
    Request r;
    r.id            = randomHex(16);
    r.name          = name;
    r.phone_key_hex = toHex(phone_key);
    r.code          = pairingCode(install_key, phone_key);
    r.at            = now;
    reqs_.push_back(r);
    return r;
}

Pairings::State Pairings::state(const std::string& id, std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(mu_);
    expire(now);
    for (const auto& r : reqs_)
        if (r.id == id) return r.state;
    return State::Unknown;
}

std::optional<Pairings::Request> Pairings::answer(const std::string& id, bool confirm,
                                                  std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(mu_);
    expire(now);
    for (auto& r : reqs_)
        if (r.id == id && r.state == State::Waiting) {
            r.state = confirm ? State::Paired : State::Declined;
            return r;
        }
    return std::nullopt;
}

std::vector<Pairings::Request> Pairings::waiting(std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(mu_);
    expire(now);
    std::vector<Request> out;
    for (const auto& r : reqs_)
        if (r.state == State::Waiting) out.push_back(r);
    return out;
}

}  // namespace hms_cpap::remote
