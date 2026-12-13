#pragma once
//
// hms-cpap SDD-100 R4 and R5: this install's key, the paired phones, and
// pairing at home.
//
// The key is <data_dir>/remote_key (the 32-byte X25519 private key as hex),
// the phones <data_dir>/remote_phones.json; both 0600, beside the install id,
// never in the database and never sent to CpapDash.
//
#include "remote/Noise.h"

#include <json/json.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace hms_cpap::remote {

/// The install's static key, made on first use.
KeyPair loadOrCreateInstallKey(const std::string& data_dir);

/// A phone's short id: the first 8 bytes of SHA-256(its key), as hex.
std::string keyId(const Bytes& phone_key);

/// R5: the code both sides show. SHA-256("hms-pair/1" || install key ||
/// phone key), its first 4 bytes as a big-endian number, mod 1,000,000,
/// six digits with leading zeros.
std::string pairingCode(const Bytes& install_key, const Bytes& phone_key);

struct Phone {
    std::string key_hex;
    std::string name;
    std::string paired_at;    ///< ISO 8601 UTC
    std::string last_used;    ///< ISO 8601 UTC, empty when never
    std::string id() const;   ///< keyId of key_hex
    Json::Value toJson() const;   ///< the card's row: id, name, paired_at, last_used (no key)
};

/// The paired phones, read from and written to their file on every change.
class PhoneStore {
public:
    explicit PhoneStore(std::string path);
    std::vector<Phone> list() const;
    bool has(const Bytes& phone_key) const;
    /// Adds or renames; written at once.
    void add(const Bytes& phone_key, const std::string& name, const std::string& now);
    /// False when no phone has [id].
    bool remove(const std::string& id);
    void touch(const Bytes& phone_key, const std::string& now);

private:
    void load();
    void save() const;
    std::string        path_;
    mutable std::mutex mu_;
    std::vector<Phone> phones_;
};

/// R5: pairings waiting for Confirm on the card. In memory only: a restart
/// drops them and the phone starts again.
class Pairings {
public:
    enum class State { Waiting, Paired, Declined, Expired, Unknown };
    struct Request {
        std::string id;
        std::string name;
        std::string phone_key_hex;
        std::string code;
        std::chrono::steady_clock::time_point at;
        State state = State::Waiting;
    };

    static constexpr auto kLifetime = std::chrono::minutes(5);
    static constexpr size_t kMaxWaiting = 4;

    /// A new waiting request; the oldest waiting one goes past kMaxWaiting.
    Request start(const Bytes& phone_key, const std::string& name, const Bytes& install_key,
                  std::chrono::steady_clock::time_point now);
    State state(const std::string& id, std::chrono::steady_clock::time_point now);
    /// The waiting request, which becomes Paired or Declined; nullopt when it
    /// is not waiting (unknown, expired, already answered).
    std::optional<Request> answer(const std::string& id, bool confirm, std::chrono::steady_clock::time_point now);
    std::vector<Request> waiting(std::chrono::steady_clock::time_point now);

    static const char* name(State s);

private:
    void expire(std::chrono::steady_clock::time_point now);
    std::mutex           mu_;
    std::vector<Request> reqs_;
};

/// ISO 8601 UTC of the system clock now, to the second.
std::string isoNow();

}  // namespace hms_cpap::remote
