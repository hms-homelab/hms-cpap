#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace hms_cpap::prisma {

/**
 * SDD-085: a Löwenstein prisma read over its own Bluetooth. Everything here is
 * the machine's behaviour as observed (SDD-085 section 1), with
 * no transport and no clock, so the unit suite drives it with bytes.
 *
 * Transport: a serial-port service (FEFB) with four characteristics: data to
 * the machine (write without response), data from it (notify), credits to it
 * (write) and credits from it (indicate). One credit lets one data packet go.
 *
 * Framing (version "2.8" in every frame's text), as the bytes come:
 *
 *   u32 BE   total frame length (header + text + signature + CRC)
 *   u8 0x01, u8 0x00, u8 signed (0/1), u8 signature length
 *   ASCII    |<payload_len>|2.8|<msg_id>|<name>|<payload>|
 *   bytes    DER ECDSA signature, only when signed
 *   u32 BE   CRC-32 (the zlib one) over every byte before it
 *
 * A long answer comes in parts: the first frame carries the text's start, the
 * next frames the same 8-byte header and the following bytes of the text
 * only, each with its own CRC, until payload_len bytes have come.
 *
 * This reader only ever reads: the allow-list below is the one gate every
 * frame passes, and anything not on it is refused before it is built.
 */

using Bytes = std::vector<uint8_t>;

// ── GATT ────────────────────────────────────────────────────────────────
inline constexpr const char* kServiceUuid = "0000fefb-0000-1000-8000-00805f9b34fb";
inline constexpr const char* kDataToMachine = "00000001-0000-1000-8000-008025000000";
inline constexpr const char* kDataFromMachine = "00000002-0000-1000-8000-008025000000";
inline constexpr const char* kCreditsToMachine = "00000003-0000-1000-8000-008025000000";
inline constexpr const char* kCreditsFromMachine = "00000004-0000-1000-8000-008025000000";
/// The machine advertises as "prismaSMART ..." (any case); matched without case.
inline constexpr const char* kNamePrefix = "prisma";

inline constexpr const char* kVersion = "2.8";
/// Credits this reader grants at a time, and the level it grants again at.
inline constexpr int kGrant = 40;
inline constexpr int kGrantAtOrBelow = 20;

/// The machine's name looks like a prisma's.
bool isPrismaName(const std::string& name);

/// CRC-32/ISO-HDLC (zlib's crc32), as the frame's trailer holds it.
uint32_t crc32(const uint8_t* data, size_t n);
inline uint32_t crc32(const Bytes& b) { return crc32(b.data(), b.size()); }

// ── the read-only allow-list ────────────────────────────────────────────

/// The only messages this reader may build: the reads it makes, the ack
/// every machine message gets, and the two pairing steps. Never a therapy
/// start or stop, never an update, never any other write.
bool allowed(const std::string& name);
const std::vector<std::string>& allowedNames();
/// The messages sent unsigned: ack and the two pairing steps.
bool sentUnsigned(const std::string& name);

struct Refused : std::runtime_error {
    explicit Refused(const std::string& name) : std::runtime_error("refused: " + name + " is not a read") {}
};

// ── frames ──────────────────────────────────────────────────────────────

/// "|<len>|2.8|<mid>|<name>|<payload>|", the part a signature covers.
Bytes textPart(uint32_t mid, const std::string& name, const Bytes& payload);

/// Signs a text part: DER ECDSA P-256 / SHA-256 (PrismaKey::sign).
using Sign = std::function<Bytes(const Bytes& text)>;

/// One whole frame. Throws Refused for a name off the allow-list. Signed with
/// `sign` unless the message is one sent unsigned (or `sign` is empty).
Bytes buildFrame(uint32_t mid, const std::string& name, const Bytes& payload = {}, const Sign& sign = {});
/// `|0|2.8|<mid>|ack||`, unsigned: the answer to every machine message.
Bytes ackFrame(uint32_t mid);

struct Frame {
    uint32_t total = 0;
    uint8_t format = 0;        // byte 4, 0x01 on every frame seen
    bool is_signed = false;
    Bytes text;                // the ASCII part (a continuation's raw bytes)
    Bytes signature;
    bool crc_ok = false;
    // From the text, unless this is a continuation:
    bool continuation = false;
    std::string version;
    uint32_t mid = 0;
    std::string name;
    size_t payload_len = 0;
    Bytes payload;             // what the text holds of it (all of it unless multipart)
    bool complete = false;     // payload_len bytes are here
};
/// nullopt when the bytes are not a frame (too short, length disagrees).
std::optional<Frame> parseFrame(const Bytes& frame);

/// Cuts the data stream from the machine into frames by their length prefix.
/// A length that cannot be a frame drops what is buffered (desync).
class FrameReader {
public:
    std::vector<Bytes> feed(const uint8_t* data, size_t n);
    std::vector<Bytes> feed(const Bytes& b) { return feed(b.data(), b.size()); }
    int desyncs() const { return desyncs_; }
    size_t buffered() const { return buf_.size(); }
    void reset() { buf_.clear(); }
    static constexpr uint32_t kMaxFrame = 65536;

private:
    Bytes buf_;
    int desyncs_ = 0;
};

/// One message, its parts joined.
struct Message {
    std::string name;
    uint32_t mid = 0;
    Bytes payload;
    bool crc_ok = true;        // every part's CRC held
    bool is_signed = false;
    int parts = 1;
    std::string text() const { return std::string(payload.begin(), payload.end()); }
};

/// Joins a multipart answer: a first frame short of its payload_len, then
/// continuation frames until the length is reached (cut to it). Amendment A:
/// sd2cloud_set came as 3 frames for 3345 payload bytes on 2026-12-01. A
/// whole message arriving between the parts passes without closing the open
/// one; a new first-part replaces it.
class Joiner {
public:
    /// The message, once whole. A continuation with nothing open is dropped.
    std::optional<Message> add(const Frame& f);
    bool open() const { return open_.has_value(); }
    void reset() { open_.reset(); }

private:
    std::optional<Message> open_;
    size_t want_ = 0;
};

// ── payloads ────────────────────────────────────────────────────────────

/// "K,V;K,V" into a map; a field without a comma keeps an empty value.
std::map<std::string, std::string> parseFields(const std::string& payload);

/// onlinevalues_set, about once a second while the blower runs.
struct OnlineValues {
    std::optional<int> mask_level;           // ML: 1..4, a mask-fit bucket
    std::optional<int> soft_start_remaining; // SSRT
    std::optional<bool> soft_start_running;  // SSR
    std::optional<double> leak;              // LFM: mean leak flow, unscaled (unit not confirmed)
    std::optional<int> breath_phase;         // TBF
    std::optional<double> breath_rate;       // BF: breaths per minute
    std::optional<double> pressure_hpa;      // P: hPa x 100 on the wire
    bool any() const;
};
std::optional<OnlineValues> parseOnlineValues(const std::string& payload);

/// therapy_set: "therapy", "idle", or anything else ("unknown").
enum class Therapy { Unknown, Idle, On };
Therapy parseTherapy(const std::string& payload);
const char* therapyName(Therapy t);

/// device_ident_set "DT,146;EDT,3;DSN,<serial>". The machine names no model
/// as text: model_name and product_code (the article number on its label)
/// come from modelOf, "" for a type pair not in its table.
struct Identity {
    std::string serial, device_type, extended_type;
    std::string model_name, product_code;
};
Identity parseIdentity(const std::string& payload);

/// The model and article number of a device type pair (DT and EDT, decimal
/// or "0x" hex), from the pairs a real machine has shown. Both "" for any
/// other pair: never guessed.
struct Model {
    std::string name, product_code;
};
Model modelOf(const std::string& device_type, const std::string& extended_type);

/// The firmware version configuration_set's JSON names (dev.fwversion), "" when none.
std::string firmwareOf(const std::string& configuration_json);

/// Trailing NULs and spaces off (a multipart answer pads its last part).
std::string trimPadding(const Bytes& payload);

// ── the reader's own key (P-256) ────────────────────────────────────────

class PrismaKey {
public:
    /// A new key; nullopt when OpenSSL could not make one.
    static std::optional<PrismaKey> generate();
    /// From a PEM private key (PKCS#8 or SEC1); nullopt when it is not one.
    static std::optional<PrismaKey> fromPem(const std::string& pem);
    /// The private key, PEM PKCS#8 (kept in prisma.json, 0600).
    std::string pem() const;
    /// The public key, DER SubjectPublicKeyInfo: app_public_key_set's payload.
    Bytes publicDer() const;
    /// DER ECDSA over SHA-256 of `data`; empty on failure.
    Bytes sign(const Bytes& data) const;
    Sign signer() const;
    /// A DER signature over `data` holds for the DER public key.
    static bool verify(const Bytes& public_der, const Bytes& data, const Bytes& signature);

private:
    std::shared_ptr<void> k_;   // EVP_PKEY
};

// ── one connection: credits, frames, acks, pairing, reads ───────────────

/**
 * Everything a connection carries, as a state machine fed with what the two
 * notifying characteristics deliver, and drained of what must be written.
 *
 *  - Credits: a data packet goes only while the machine has granted credits;
 *    this side grants kGrant as soon as it starts and again once its own
 *    grant runs down to kGrantAtOrBelow.
 *  - Every message the machine sends (except an ack or a nack) is acked.
 *  - Pairing and reconnect: the machine opens with app_passkey_get; "true"
 *    asks for the code on its screen (code()), then this side registers its
 *    key; "false" (the bond is known) goes straight to the key. The key
 *    acked means Ready; a nack means the machine holds another key.
 *  - Reads: request() sends a signed allow-listed read once Ready.
 */
class Session {
public:
    enum class Step {
        WaitingForMachine,   // nothing from the machine yet
        NeedCode,            // the machine shows a code; code() sends it
        SentCode,
        SentKey,
        Ready,
        CodeRefused,         // the machine refused the code
        KeyRefused,          // the machine holds another reader's key: pair again
    };
    static const char* stepName(Step s);

    /// `piece`: the largest data packet the link takes (its MTU - 3).
    Session(PrismaKey key, size_t piece);

    /// Call once the notifications are on: the first credit grant.
    void begin();
    /// A credits indication from the machine.
    void onCredits(const Bytes& b);
    /// A data notification from the machine.
    void onData(const Bytes& b);

    /// What must be written now: credit grants, and the data packets the
    /// machine's credits allow (the rest wait for more credits).
    struct Out {
        std::vector<Bytes> credits;
        std::vector<Bytes> data;
    };
    Out take();

    Step step() const { return step_; }
    /// True once app_passkey_get came (`codeAsked()` says which answer).
    bool machineSpoke() const { return spoke_; }
    bool codeAsked() const { return code_asked_; }

    /// The code from the machine's screen; false unless NeedCode and four digits.
    bool code(const std::string& digits);

    /// Sends a signed read; its message id, nullopt unless Ready. Throws
    /// Refused for a name off the allow-list.
    std::optional<uint32_t> request(const std::string& name, const Bytes& payload = {});

    /// Messages from the machine since the last call (acks included).
    std::vector<Message> takeMessages();

    int txCredits() const { return tx_credits_; }
    int rxLeft() const { return rx_left_; }
    int crcFailures() const { return crc_failures_; }
    size_t pendingPackets() const { return pending_.size(); }

private:
    void sendFrame(const Bytes& frame);
    void handle(const Message& m);
    void sendKey();

    PrismaKey key_;
    size_t piece_;
    FrameReader reader_;
    Joiner joiner_;
    Step step_ = Step::WaitingForMachine;
    bool spoke_ = false;
    bool code_asked_ = false;
    uint32_t next_mid_ = 0;
    std::optional<uint32_t> code_mid_, key_mid_;
    int tx_credits_ = 0;
    int rx_left_ = 0;
    bool started_ = false;
    std::vector<Bytes> grants_;
    std::vector<Bytes> pending_;   // data packets waiting for credits
    std::vector<Message> inbox_;
    int crc_failures_ = 0;
};

}  // namespace hms_cpap::prisma
