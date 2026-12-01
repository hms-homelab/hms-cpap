#include "clients/PrismaProtocol.h"

#include <json/json.h>
#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace hms_cpap::prisma {

namespace {

const std::array<uint32_t, 256>& crcTable() {
    static const std::array<uint32_t, 256> t = [] {
        std::array<uint32_t, 256> a{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            a[i] = c;
        }
        return a;
    }();
    return t;
}

void putU32(Bytes& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v >> 24));
    b.push_back(static_cast<uint8_t>(v >> 16));
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v));
}

uint32_t getU32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

std::optional<long long> toInt(const std::string& s) {
    if (s.empty()) return std::nullopt;
    size_t i = s[0] == '-' ? 1 : 0;
    if (i == s.size()) return std::nullopt;
    for (; i < s.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return std::nullopt;
    try {
        return std::stoll(s);
    } catch (...) {
        return std::nullopt;
    }
}

EVP_PKEY* pkey(const std::shared_ptr<void>& k) { return static_cast<EVP_PKEY*>(k.get()); }

std::shared_ptr<void> own(EVP_PKEY* k) {
    return std::shared_ptr<void>(k, [](void* p) { EVP_PKEY_free(static_cast<EVP_PKEY*>(p)); });
}

}  // namespace

bool isPrismaName(const std::string& name) {
    const std::string want = kNamePrefix;
    if (name.size() < want.size()) return false;
    for (size_t i = 0; i < want.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(name[i])) != want[i]) return false;
    return true;
}

uint32_t crc32(const uint8_t* data, size_t n) {
    const auto& t = crcTable();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = t[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ── allow-list ─────────────────────────────────────────────────────────────

const std::vector<std::string>& allowedNames() {
    // SDD-085 section 3.3: reads, the ack, and the two pairing steps. Nothing
    // that starts or stops therapy, updates firmware, or writes anything.
    static const std::vector<std::string> names = {
        "ack",
        "app_passkey_set",
        "app_public_key_set",
        "device_ident_get",
        "therapy_get",
        "base_datetime_get",
        "configuration_get",
        "statistic_durations_get",
        "device_log_info_get",
        "sd2cloud_get",
        "lockstate_get",
        "diagnosis_state_get",
    };
    return names;
}

bool allowed(const std::string& name) {
    const auto& n = allowedNames();
    return std::find(n.begin(), n.end(), name) != n.end();
}

bool sentUnsigned(const std::string& name) {
    return name == "ack" || name == "app_passkey_set" || name == "app_public_key_set";
}

// ── frames ─────────────────────────────────────────────────────────────────

Bytes textPart(uint32_t mid, const std::string& name, const Bytes& payload) {
    const std::string head =
        "|" + std::to_string(payload.size()) + "|" + kVersion + "|" + std::to_string(mid) + "|" + name + "|";
    Bytes t(head.begin(), head.end());
    t.insert(t.end(), payload.begin(), payload.end());
    t.push_back('|');
    return t;
}

Bytes buildFrame(uint32_t mid, const std::string& name, const Bytes& payload, const Sign& sign) {
    if (!allowed(name)) throw Refused(name);
    const Bytes text = textPart(mid, name, payload);
    Bytes sig;
    if (sign && !sentUnsigned(name)) {
        sig = sign(text);
        if (sig.empty() || sig.size() > 255) throw std::runtime_error("could not sign " + name);
    }
    Bytes f;
    putU32(f, static_cast<uint32_t>(4 + 4 + text.size() + sig.size() + 4));
    f.push_back(0x01);
    f.push_back(0x00);
    f.push_back(sig.empty() ? 0x00 : 0x01);
    f.push_back(static_cast<uint8_t>(sig.size()));
    f.insert(f.end(), text.begin(), text.end());
    f.insert(f.end(), sig.begin(), sig.end());
    putU32(f, crc32(f));
    return f;
}

Bytes ackFrame(uint32_t mid) { return buildFrame(mid, "ack"); }

std::optional<Frame> parseFrame(const Bytes& b) {
    if (b.size() < 12) return std::nullopt;
    Frame f;
    f.total = getU32(b.data());
    if (f.total != b.size()) return std::nullopt;
    f.format = b[4];
    f.is_signed = b[6] != 0;
    const size_t siglen = f.is_signed ? b[7] : 0;
    if (8 + siglen + 4 > b.size()) return std::nullopt;
    f.crc_ok = crc32(b.data(), b.size() - 4) == getU32(b.data() + b.size() - 4);
    const size_t text_end = b.size() - 4 - siglen;
    f.text.assign(b.begin() + 8, b.begin() + static_cast<long>(text_end));
    f.signature.assign(b.begin() + static_cast<long>(text_end), b.end() - 4);

    // |<len>|<ver>|<mid>|<name>| at the very start, or this is a continuation.
    const std::string t(f.text.begin(), f.text.end());
    std::vector<size_t> bars;
    for (size_t i = 0; i < t.size() && bars.size() < 5; ++i)
        if (t[i] == '|') bars.push_back(i);
    bool head = bars.size() == 5 && bars[0] == 0;
    std::optional<long long> plen, mid;
    if (head) {
        plen = toInt(t.substr(bars[0] + 1, bars[1] - bars[0] - 1));
        f.version = t.substr(bars[1] + 1, bars[2] - bars[1] - 1);
        mid = toInt(t.substr(bars[2] + 1, bars[3] - bars[2] - 1));
        f.name = t.substr(bars[3] + 1, bars[4] - bars[3] - 1);
        head = plen && *plen >= 0 && mid && *mid >= 0 && !f.version.empty() &&
               std::all_of(f.version.begin(), f.version.end(),
                           [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; }) &&
               std::all_of(f.name.begin(), f.name.end(), [](char c) {
                   return std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) ||
                          c == '_';
               });
    }
    if (!head) {
        f.continuation = true;
        f.name.clear();
        f.version.clear();
        f.payload = f.text;
        return f;
    }
    f.payload_len = static_cast<size_t>(*plen);
    f.mid = static_cast<uint32_t>(*mid);
    const size_t start = bars[4] + 1;
    const size_t have = f.text.size() - start;
    // Whole: the payload and its closing bar. Else the payload's start.
    const size_t take = std::min(have, f.payload_len);
    f.payload.assign(f.text.begin() + static_cast<long>(start), f.text.begin() + static_cast<long>(start + take));
    f.complete = have >= f.payload_len;
    return f;
}

std::vector<Bytes> FrameReader::feed(const uint8_t* data, size_t n) {
    std::vector<Bytes> out;
    buf_.insert(buf_.end(), data, data + n);
    while (buf_.size() >= 4) {
        const uint32_t len = getU32(buf_.data());
        if (len < 12 || len > kMaxFrame) {
            ++desyncs_;
            buf_.clear();
            break;
        }
        if (buf_.size() < len) break;
        out.emplace_back(buf_.begin(), buf_.begin() + len);
        buf_.erase(buf_.begin(), buf_.begin() + len);
    }
    return out;
}

std::optional<Message> Joiner::add(const Frame& f) {
    if (f.continuation) {
        if (!open_) return std::nullopt;
        open_->payload.insert(open_->payload.end(), f.payload.begin(), f.payload.end());
        open_->crc_ok = open_->crc_ok && f.crc_ok;
        open_->parts += 1;
        if (open_->payload.size() < want_) return std::nullopt;
        open_->payload.resize(want_);
        auto m = std::move(*open_);
        open_.reset();
        return m;
    }
    Message m;
    m.name = f.name;
    m.mid = f.mid;
    m.payload = f.payload;
    m.crc_ok = f.crc_ok;
    m.is_signed = f.is_signed;
    // A whole message passes, and a part-message left open stays open: its
    // continuations carry no header, so nothing else can claim them.
    if (f.complete) return m;
    // A new part-message replaces one left open (that one will not complete).
    want_ = f.payload_len;
    open_ = std::move(m);
    return std::nullopt;
}

// ── payloads ───────────────────────────────────────────────────────────────

std::map<std::string, std::string> parseFields(const std::string& payload) {
    std::map<std::string, std::string> out;
    size_t i = 0;
    while (i <= payload.size()) {
        const size_t semi = std::min(payload.find(';', i), payload.size());
        const std::string part = payload.substr(i, semi - i);
        if (!part.empty()) {
            const size_t comma = part.find(',');
            if (comma == std::string::npos) out[part] = "";
            else out[part.substr(0, comma)] = part.substr(comma + 1);
        }
        i = semi + 1;
    }
    return out;
}

bool OnlineValues::any() const {
    return mask_level || soft_start_remaining || soft_start_running || leak || breath_phase || breath_rate ||
           pressure_hpa;
}

std::optional<OnlineValues> parseOnlineValues(const std::string& payload) {
    const auto f = parseFields(payload);
    OnlineValues v;
    auto num = [&](const char* k) -> std::optional<long long> {
        auto it = f.find(k);
        return it == f.end() ? std::nullopt : toInt(it->second);
    };
    if (auto x = num("ML")) v.mask_level = static_cast<int>(*x);
    if (auto x = num("SSRT")) v.soft_start_remaining = static_cast<int>(*x);
    if (auto x = num("SSR")) v.soft_start_running = *x != 0;
    if (auto x = num("LFM")) v.leak = static_cast<double>(*x);
    if (auto x = num("TBF")) v.breath_phase = static_cast<int>(*x);
    if (auto x = num("BF")) v.breath_rate = static_cast<double>(*x);
    if (auto x = num("P")) v.pressure_hpa = static_cast<double>(*x) / 100.0;
    if (!v.any()) return std::nullopt;
    return v;
}

Therapy parseTherapy(const std::string& payload) {
    if (payload == "therapy") return Therapy::On;
    if (payload == "idle") return Therapy::Idle;
    return Therapy::Unknown;
}

const char* therapyName(Therapy t) {
    switch (t) {
        case Therapy::On: return "therapy";
        case Therapy::Idle: return "idle";
        case Therapy::Unknown: return "unknown";
    }
    return "unknown";
}

Identity parseIdentity(const std::string& payload) {
    const auto f = parseFields(payload);
    Identity id;
    if (auto it = f.find("DSN"); it != f.end()) id.serial = it->second;
    if (auto it = f.find("DT"); it != f.end()) id.device_type = it->second;
    if (auto it = f.find("EDT"); it != f.end()) id.extended_type = it->second;
    const auto m = modelOf(id.device_type, id.extended_type);
    id.model_name = m.name;
    id.product_code = m.product_code;
    return id;
}

namespace {
/// "146", "0x92"; -1 for anything else.
long typeNumber(const std::string& s) {
    const bool hex = s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    const std::string d = hex ? s.substr(2) : s;
    if (d.empty() || d.size() > 6) return -1;
    for (const unsigned char c : d)
        if (hex ? !std::isxdigit(c) : !std::isdigit(c)) return -1;
    return std::stol(d, nullptr, hex ? 16 : 10);
}
}  // namespace

Model modelOf(const std::string& device_type, const std::string& extended_type) {
    struct Known {
        long device_type, extended_type;
        const char* name;
        const char* product_code;
    };
    // Only the pairs a real machine has shown, with the model on its label.
    static constexpr Known kKnown[] = {
        {146, 3, "prisma SMART max", "WM090TD"},   // DT 146 (0x92), EDT 3
    };
    const long dt = typeNumber(device_type), edt = typeNumber(extended_type);
    for (const auto& k : kKnown)
        if (k.device_type == dt && k.extended_type == edt) return {k.name, k.product_code};
    return {};
}

std::string trimPadding(const Bytes& payload) {
    size_t n = payload.size();
    while (n > 0 && (payload[n - 1] == 0 || payload[n - 1] == ' ')) --n;
    return std::string(payload.begin(), payload.begin() + static_cast<long>(n));
}

std::string firmwareOf(const std::string& configuration_json) {
    Json::Value j;
    Json::CharReaderBuilder b;
    std::string errs;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    if (!r->parse(configuration_json.data(), configuration_json.data() + configuration_json.size(), &j, &errs) ||
        !j.isObject())
        return "";
    const Json::Value& dev = j["dev"];
    if (dev.isObject() && dev["fwversion"].isString()) return dev["fwversion"].asString();
    return "";
}

// ── key ────────────────────────────────────────────────────────────────────

std::optional<PrismaKey> PrismaKey::generate() {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (!ctx) return std::nullopt;
    EVP_PKEY* k = nullptr;
    const bool ok = EVP_PKEY_keygen_init(ctx) > 0 &&
                    EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) > 0 &&
                    EVP_PKEY_keygen(ctx, &k) > 0;
    EVP_PKEY_CTX_free(ctx);
    if (!ok || !k) return std::nullopt;
    PrismaKey out;
    out.k_ = own(k);
    return out;
}

std::optional<PrismaKey> PrismaKey::fromPem(const std::string& pem) {
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!bio) return std::nullopt;
    EVP_PKEY* k = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!k) return std::nullopt;
    if (EVP_PKEY_base_id(k) != EVP_PKEY_EC) {
        EVP_PKEY_free(k);
        return std::nullopt;
    }
    PrismaKey out;
    out.k_ = own(k);
    return out;
}

std::string PrismaKey::pem() const {
    if (!k_) return "";
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) return "";
    std::string out;
    if (PEM_write_bio_PKCS8PrivateKey(bio, pkey(k_), nullptr, nullptr, 0, nullptr, nullptr) > 0) {
        char* p = nullptr;
        const long n = BIO_get_mem_data(bio, &p);
        if (n > 0 && p) out.assign(p, static_cast<size_t>(n));
    }
    BIO_free(bio);
    return out;
}

Bytes PrismaKey::publicDer() const {
    if (!k_) return {};
    const int n = i2d_PUBKEY(pkey(k_), nullptr);
    if (n <= 0) return {};
    Bytes out(static_cast<size_t>(n));
    unsigned char* p = out.data();
    if (i2d_PUBKEY(pkey(k_), &p) != n) return {};
    return out;
}

Bytes PrismaKey::sign(const Bytes& data) const {
    if (!k_) return {};
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return {};
    Bytes sig;
    size_t n = 0;
    if (EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, pkey(k_)) > 0 &&
        EVP_DigestSign(ctx, nullptr, &n, data.data(), data.size()) > 0) {
        sig.resize(n);
        if (EVP_DigestSign(ctx, sig.data(), &n, data.data(), data.size()) > 0) sig.resize(n);
        else sig.clear();
    }
    EVP_MD_CTX_free(ctx);
    return sig;
}

Sign PrismaKey::signer() const {
    auto self = *this;
    return [self](const Bytes& text) { return self.sign(text); };
}

bool PrismaKey::verify(const Bytes& public_der, const Bytes& data, const Bytes& signature) {
    const unsigned char* p = public_der.data();
    EVP_PKEY* k = d2i_PUBKEY(nullptr, &p, static_cast<long>(public_der.size()));
    if (!k) return false;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    bool ok = false;
    if (ctx && EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, k) > 0)
        ok = EVP_DigestVerify(ctx, signature.data(), signature.size(), data.data(), data.size()) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(k);
    return ok;
}

// ── session ────────────────────────────────────────────────────────────────

const char* Session::stepName(Step s) {
    switch (s) {
        case Step::WaitingForMachine: return "waiting";
        case Step::NeedCode: return "need_code";
        case Step::SentCode: return "sent_code";
        case Step::SentKey: return "sent_key";
        case Step::Ready: return "ready";
        case Step::CodeRefused: return "code_refused";
        case Step::KeyRefused: return "key_refused";
    }
    return "waiting";
}

Session::Session(PrismaKey key, size_t piece) : key_(std::move(key)), piece_(piece < 1 ? 20 : piece) {}

void Session::begin() {
    if (started_) return;
    started_ = true;
    rx_left_ += kGrant;
    grants_.push_back(Bytes{static_cast<uint8_t>(kGrant)});
}

void Session::onCredits(const Bytes& b) {
    // One byte: how many packets the machine takes now.
    if (!b.empty()) tx_credits_ += b[0];
}

void Session::onData(const Bytes& b) {
    --rx_left_;
    if (rx_left_ <= kGrantAtOrBelow) {
        rx_left_ += kGrant;
        grants_.push_back(Bytes{static_cast<uint8_t>(kGrant)});
    }
    for (const auto& raw : reader_.feed(b)) {
        auto f = parseFrame(raw);
        if (!f) continue;
        if (!f->crc_ok) ++crc_failures_;
        if (auto m = joiner_.add(*f)) {
            if (m->name != "ack" && m->name != "nack") sendFrame(ackFrame(m->mid));
            handle(*m);
            inbox_.push_back(std::move(*m));
        }
    }
}

void Session::handle(const Message& m) {
    if (m.name == "app_passkey_get") {
        spoke_ = true;
        if (step_ != Step::WaitingForMachine) return;
        if (m.text() == "true") {
            code_asked_ = true;
            step_ = Step::NeedCode;
        } else {
            sendKey();
        }
        return;
    }
    if (m.name == "ack") {
        if (step_ == Step::SentCode && code_mid_ && m.mid == *code_mid_) sendKey();
        else if (step_ == Step::SentKey && key_mid_ && m.mid == *key_mid_) step_ = Step::Ready;
        return;
    }
    if (m.name == "nack") {
        if (step_ == Step::SentCode && code_mid_ && m.mid == *code_mid_) step_ = Step::CodeRefused;
        else if (step_ == Step::SentKey && key_mid_ && m.mid == *key_mid_) step_ = Step::KeyRefused;
    }
}

void Session::sendKey() {
    key_mid_ = next_mid_;
    next_mid_ += 2;
    sendFrame(buildFrame(*key_mid_, "app_public_key_set", key_.publicDer()));
    step_ = Step::SentKey;
}

bool Session::code(const std::string& digits) {
    if (step_ != Step::NeedCode || digits.size() != 4 ||
        !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    code_mid_ = next_mid_;
    next_mid_ += 2;
    sendFrame(buildFrame(*code_mid_, "app_passkey_set", Bytes(digits.begin(), digits.end())));
    step_ = Step::SentCode;
    return true;
}

std::optional<uint32_t> Session::request(const std::string& name, const Bytes& payload) {
    if (!allowed(name) || sentUnsigned(name)) throw Refused(name);
    if (step_ != Step::Ready) return std::nullopt;
    const uint32_t mid = next_mid_;
    next_mid_ += 2;
    sendFrame(buildFrame(mid, name, payload, key_.signer()));
    return mid;
}

void Session::sendFrame(const Bytes& frame) {
    for (size_t i = 0; i < frame.size(); i += piece_)
        pending_.emplace_back(frame.begin() + static_cast<long>(i),
                              frame.begin() + static_cast<long>(std::min(frame.size(), i + piece_)));
}

Session::Out Session::take() {
    Out o;
    o.credits.swap(grants_);
    size_t n = 0;
    while (n < pending_.size() && tx_credits_ > 0) {
        o.data.push_back(std::move(pending_[n]));
        --tx_credits_;
        ++n;
    }
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<long>(n));
    return o;
}

std::vector<Message> Session::takeMessages() {
    std::vector<Message> out;
    out.swap(inbox_);
    return out;
}

}  // namespace hms_cpap::prisma
