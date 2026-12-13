#pragma once
//
// hms-cpap SDD-100 R6: Noise_IK_25519_ChaChaPoly_SHA256 on OpenSSL 3.
//
// The paired phone is the initiator (it knows this install's static key from
// pairing); hms-cpap is the responder and learns the phone's static key from
// message 1, then answers only if that key is paired. The cacophony vector for
// this exact protocol is a unit test (tests/remote/test_RemoteNoise.cpp).
//
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace hms_cpap::remote {

using Bytes = std::vector<uint8_t>;

constexpr size_t kKeyLen = 32;
constexpr size_t kTagLen = 16;
/// The largest Noise message (the spec's limit).
constexpr size_t kMaxNoiseMessage = 65535;
/// SDD-080 D4: the prologue names the protocol version.
constexpr const char* kPrologue = "hms-relay/1";

struct NoiseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct KeyPair {
    Bytes priv;
    Bytes pub;
};

KeyPair keyPairFrom(const Bytes& priv);
KeyPair generateKeyPair();
Bytes sha256(const Bytes& in);

std::string toHex(const Bytes& b);
/// Empty when [hex] is not an even run of hex digits.
Bytes fromHex(const std::string& hex);
Bytes bytesOf(const std::string& s);
std::string stringOf(const Bytes& b);

class CipherState {
public:
    void initializeKey(const Bytes& k) { k_ = k; n_ = 0; }
    bool hasKey() const { return !k_.empty(); }
    Bytes encrypt(const Bytes& ad, const Bytes& pt);
    /// Throws NoiseError on a bad tag.
    Bytes decrypt(const Bytes& ad, const Bytes& ct);

private:
    void crypt(bool enc, const Bytes& ad, const uint8_t* in, size_t len, uint8_t* out, uint8_t* tag);
    Bytes    k_;
    uint64_t n_ = 0;
};

/// IK:  <- s  ...  -> e, es, s, ss   <- e, ee, se
class HandshakeIK {
public:
    static constexpr const char* kName = "Noise_IK_25519_ChaChaPoly_SHA256";

    /// Initiator: [rs] is the responder's static public key (from pairing).
    /// Responder: [rs] is empty; message 1 carries the initiator's.
    HandshakeIK(bool initiator, const Bytes& prologue, KeyPair s, KeyPair e, Bytes rs = {});

    Bytes writeMessage1(const Bytes& payload);   // initiator
    /// Responder. After it, remoteStatic() is the phone's key.
    Bytes readMessage1(const Bytes& msg);
    Bytes writeMessage2(const Bytes& payload);   // responder
    Bytes readMessage2(const Bytes& msg);        // initiator

    /// Transport, once the handshake is done.
    Bytes send(const Bytes& pt) { return send_.encrypt({}, pt); }
    Bytes receive(const Bytes& ct) { return recv_.decrypt({}, ct); }

    const Bytes& remoteStatic() const { return rs_; }
    const Bytes& handshakeHash() const { return h_; }

private:
    void mixHash(const Bytes& d);
    void mixKey(const Bytes& ikm);
    Bytes encryptAndHash(const Bytes& pt);
    Bytes decryptAndHash(const Bytes& ct);
    void split();

    bool        initiator_;
    Bytes       ck_, h_;
    CipherState cs_;
    KeyPair     s_, e_;
    Bytes       rs_, re_;
    CipherState send_, recv_;
};

}  // namespace hms_cpap::remote
