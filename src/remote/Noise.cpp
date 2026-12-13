#include "remote/Noise.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <utility>

namespace hms_cpap::remote {

namespace {

void check(bool ok, const char* what) {
    if (!ok) throw NoiseError(what);
}

Bytes cat(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

Bytes hmac(const Bytes& key, const Bytes& data) {
    Bytes out(32);
    unsigned n = 0;
    check(HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data.data(), data.size(), out.data(), &n) !=
              nullptr,
          "hmac");
    return out;
}

// Noise's HKDF with two outputs.
std::pair<Bytes, Bytes> hkdf2(const Bytes& ck, const Bytes& ikm) {
    const Bytes temp = hmac(ck, ikm);
    Bytes o1 = hmac(temp, Bytes{0x01});
    Bytes o2 = hmac(temp, cat(o1, Bytes{0x02}));
    return {std::move(o1), std::move(o2)};
}

Bytes dh(const KeyPair& kp, const Bytes& pub) {
    check(pub.size() == kKeyLen, "dh: bad public key");
    EVP_PKEY* a = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, kp.priv.data(), kp.priv.size());
    EVP_PKEY* b = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, pub.data(), pub.size());
    EVP_PKEY_CTX* c = (a && b) ? EVP_PKEY_CTX_new(a, nullptr) : nullptr;
    Bytes out(kKeyLen);
    size_t n = out.size();
    const bool ok = c && EVP_PKEY_derive_init(c) == 1 && EVP_PKEY_derive_set_peer(c, b) == 1 &&
                    EVP_PKEY_derive(c, out.data(), &n) == 1 && n == kKeyLen;
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(a);
    EVP_PKEY_free(b);
    check(ok, "dh");
    return out;
}

}  // namespace

KeyPair keyPairFrom(const Bytes& priv) {
    check(priv.size() == kKeyLen, "x25519: bad private key");
    EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, priv.data(), priv.size());
    check(k != nullptr, "x25519 private key");
    Bytes pub(kKeyLen);
    size_t n = pub.size();
    const bool ok = EVP_PKEY_get_raw_public_key(k, pub.data(), &n) == 1 && n == kKeyLen;
    EVP_PKEY_free(k);
    check(ok, "x25519 public key");
    return {priv, pub};
}

KeyPair generateKeyPair() {
    Bytes priv(kKeyLen);
    check(RAND_bytes(priv.data(), static_cast<int>(priv.size())) == 1, "rand");
    return keyPairFrom(priv);
}

Bytes sha256(const Bytes& in) {
    Bytes out(32);
    unsigned n = 0;
    check(EVP_Digest(in.data(), in.size(), out.data(), &n, EVP_sha256(), nullptr) == 1, "sha256");
    return out;
}

std::string toHex(const Bytes& b) {
    static const char* d = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (uint8_t c : b) {
        s += d[c >> 4];
        s += d[c & 15];
    }
    return s;
}

Bytes fromHex(const std::string& h) {
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (h.size() % 2) return {};
    Bytes b;
    b.reserve(h.size() / 2);
    for (size_t i = 0; i < h.size(); i += 2) {
        const int hi = nib(h[i]), lo = nib(h[i + 1]);
        if (hi < 0 || lo < 0) return {};
        b.push_back(static_cast<uint8_t>(hi << 4 | lo));
    }
    return b;
}

Bytes bytesOf(const std::string& s) { return Bytes(s.begin(), s.end()); }
std::string stringOf(const Bytes& b) { return std::string(b.begin(), b.end()); }

// ---- CipherState -----------------------------------------------------------

Bytes CipherState::encrypt(const Bytes& ad, const Bytes& pt) {
    if (!hasKey()) return pt;
    Bytes out(pt.size() + kTagLen);
    crypt(true, ad, pt.data(), pt.size(), out.data(), out.data() + pt.size());
    ++n_;
    return out;
}

Bytes CipherState::decrypt(const Bytes& ad, const Bytes& ct) {
    if (!hasKey()) return ct;
    check(ct.size() >= kTagLen, "short ciphertext");
    const size_t len = ct.size() - kTagLen;
    Bytes out(len);
    Bytes tag(ct.end() - kTagLen, ct.end());
    crypt(false, ad, ct.data(), len, out.data(), tag.data());
    ++n_;
    return out;
}

void CipherState::crypt(bool enc, const Bytes& ad, const uint8_t* in, size_t len, uint8_t* out, uint8_t* tag) {
    check(n_ != UINT64_MAX, "nonce exhausted");
    uint8_t nonce[12] = {0};
    for (int i = 0; i < 8; ++i) nonce[4 + i] = static_cast<uint8_t>(n_ >> (8 * i));   // 32 zero bits, 64-bit LE
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    int l = 0;
    bool ok = c && EVP_CipherInit_ex(c, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr, enc) == 1 &&
              EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1 &&
              EVP_CipherInit_ex(c, nullptr, nullptr, k_.data(), nonce, enc) == 1 &&
              (ad.empty() || EVP_CipherUpdate(c, nullptr, &l, ad.data(), static_cast<int>(ad.size())) == 1) &&
              (len == 0 || EVP_CipherUpdate(c, out, &l, in, static_cast<int>(len)) == 1);
    if (ok && !enc) ok = EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, static_cast<int>(kTagLen), tag) == 1;
    if (ok) ok = EVP_CipherFinal_ex(c, out + len, &l) == 1;
    if (ok && enc) ok = EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_GET_TAG, static_cast<int>(kTagLen), tag) == 1;
    EVP_CIPHER_CTX_free(c);
    check(ok, enc ? "encrypt" : "decrypt: bad tag");
}

// ---- HandshakeIK -----------------------------------------------------------

HandshakeIK::HandshakeIK(bool initiator, const Bytes& prologue, KeyPair s, KeyPair e, Bytes rs)
    : initiator_(initiator), s_(std::move(s)), e_(std::move(e)), rs_(std::move(rs)) {
    const Bytes name = bytesOf(kName);   // 32 bytes exactly: used as h, no hash
    h_ = name;
    h_.resize(32, 0);
    ck_ = h_;
    mixHash(prologue);
    mixHash(initiator_ ? rs_ : s_.pub);   // pre-message <- s
}

void HandshakeIK::mixHash(const Bytes& d) { h_ = sha256(cat(h_, d)); }

void HandshakeIK::mixKey(const Bytes& ikm) {
    auto [ck, k] = hkdf2(ck_, ikm);
    ck_ = std::move(ck);
    cs_.initializeKey(k);
}

Bytes HandshakeIK::encryptAndHash(const Bytes& pt) {
    Bytes c = cs_.encrypt(h_, pt);
    mixHash(c);
    return c;
}

Bytes HandshakeIK::decryptAndHash(const Bytes& ct) {
    Bytes p = cs_.decrypt(h_, ct);
    mixHash(ct);
    return p;
}

void HandshakeIK::split() {
    auto [k1, k2] = hkdf2(ck_, Bytes{});
    // The initiator sends on the first key, the responder on the second.
    send_.initializeKey(initiator_ ? k1 : k2);
    recv_.initializeKey(initiator_ ? k2 : k1);
}

Bytes HandshakeIK::writeMessage1(const Bytes& payload) {
    check(initiator_ && rs_.size() == kKeyLen, "message 1: initiator with the responder's key");
    Bytes out = e_.pub;
    mixHash(e_.pub);
    mixKey(dh(e_, rs_));   // es
    out = cat(out, encryptAndHash(s_.pub));
    mixKey(dh(s_, rs_));   // ss
    return cat(out, encryptAndHash(payload));
}

Bytes HandshakeIK::readMessage1(const Bytes& msg) {
    check(!initiator_, "message 1: responder only");
    check(msg.size() >= kKeyLen + kKeyLen + kTagLen + kTagLen, "message 1 too short");
    re_.assign(msg.begin(), msg.begin() + kKeyLen);
    mixHash(re_);
    mixKey(dh(s_, re_));   // es
    rs_ = decryptAndHash(Bytes(msg.begin() + kKeyLen, msg.begin() + kKeyLen + kKeyLen + kTagLen));
    mixKey(dh(s_, rs_));   // ss
    return decryptAndHash(Bytes(msg.begin() + kKeyLen + kKeyLen + kTagLen, msg.end()));
}

Bytes HandshakeIK::writeMessage2(const Bytes& payload) {
    check(!initiator_ && re_.size() == kKeyLen, "message 2: responder after message 1");
    Bytes out = e_.pub;
    mixHash(e_.pub);
    mixKey(dh(e_, re_));   // ee
    mixKey(dh(e_, rs_));   // se
    out = cat(out, encryptAndHash(payload));
    split();
    return out;
}

Bytes HandshakeIK::readMessage2(const Bytes& msg) {
    check(initiator_, "message 2: initiator only");
    check(msg.size() >= kKeyLen + kTagLen, "message 2 too short");
    re_.assign(msg.begin(), msg.begin() + kKeyLen);
    mixHash(re_);
    mixKey(dh(e_, re_));   // ee
    mixKey(dh(s_, re_));   // se
    Bytes p = decryptAndHash(Bytes(msg.begin() + kKeyLen, msg.end()));
    split();
    return p;
}

}  // namespace hms_cpap::remote
