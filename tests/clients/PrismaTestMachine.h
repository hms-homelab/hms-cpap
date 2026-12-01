#pragma once
//
// A synthetic Löwenstein prisma for the SDD-085 tests: a fake ble::ITransport
// whose link speaks the machine's side of the protocol as SDD-085 observes it
// (credits, framing, the code, the registered key, signatures enforced,
// multipart answers, the 1 Hz line). Nothing here comes from a capture:
// every value is made up.

#include "clients/PrismaProtocol.h"
#include "clients/ble/BleTransport.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace prismatest {

using hms_cpap::prisma::Bytes;
namespace prisma = hms_cpap::prisma;
namespace ble = hms_cpap::ble;

inline Bytes str(const std::string& s) { return Bytes(s.begin(), s.end()); }

/// A frame as the machine builds it (no allow-list: the machine's names).
inline Bytes machineFrame(uint32_t mid, const std::string& name, const Bytes& payload) {
    Bytes text = str("|" + std::to_string(payload.size()) + "|2.8|" + std::to_string(mid) + "|" + name + "|");
    text.insert(text.end(), payload.begin(), payload.end());
    text.push_back('|');
    Bytes f;
    const uint32_t total = static_cast<uint32_t>(4 + 4 + text.size() + 4);
    for (int s = 24; s >= 0; s -= 8) f.push_back(static_cast<uint8_t>(total >> s));
    f.insert(f.end(), {0x01, 0x00, 0x00, 0x00});
    f.insert(f.end(), text.begin(), text.end());
    const uint32_t crc = prisma::crc32(f);
    for (int s = 24; s >= 0; s -= 8) f.push_back(static_cast<uint8_t>(crc >> s));
    return f;
}

/// The same answer in parts: the text cut every `part` bytes, each part its
/// own frame (same header, own CRC), the last padded with NULs as observed.
inline std::vector<Bytes> machineMultipart(uint32_t mid, const std::string& name, const Bytes& payload,
                                           size_t part) {
    Bytes text = str("|" + std::to_string(payload.size()) + "|2.8|" + std::to_string(mid) + "|" + name + "|");
    text.insert(text.end(), payload.begin(), payload.end());
    text.push_back('|');
    std::vector<Bytes> out;
    for (size_t i = 0; i < text.size(); i += part) {
        Bytes chunk(text.begin() + static_cast<long>(i),
                    text.begin() + static_cast<long>(std::min(text.size(), i + part)));
        Bytes f;
        const uint32_t total = static_cast<uint32_t>(4 + 4 + chunk.size() + 4);
        for (int s = 24; s >= 0; s -= 8) f.push_back(static_cast<uint8_t>(total >> s));
        f.insert(f.end(), {0x01, 0x00, 0x00, 0x00});
        f.insert(f.end(), chunk.begin(), chunk.end());
        const uint32_t crc = prisma::crc32(f);
        for (int s = 24; s >= 0; s -= 8) f.push_back(static_cast<uint8_t>(crc >> s));
        out.push_back(std::move(f));
    }
    return out;
}

/// The machine's side.
struct Machine {
    std::mutex m;
    std::string code = "4321";          // on its screen while pairing
    bool bond_known = false;            // it holds this reader's bond
    /// SDD-085 amendment A: the machine keeps a link-layer bond only when the
    /// link that made it stays up for the code. A bond made on a link that
    /// closed first (a separate pair() step) it has dropped: the next
    /// connection's protected subscription is refused, as on Windows.
    bool link_bond = true;
    Bytes registered_key;               // the key registered under the code
    std::string serial = "00000001";
    std::string firmware = "9.99.0001";
    std::string therapy = "idle";
    uint32_t next_mid = 1;
    std::vector<std::string> received;  // every name the reader sent, in order (under rm)
    mutable std::mutex rm;
    std::atomic<int> unsigned_requests{0};
    std::atomic<int> bad_signatures{0};
    std::atomic<int> bundle_refusals{0};   // sd2cloud_get nacked during therapy

    std::vector<std::string> sent() const {
        std::lock_guard<std::mutex> lk(rm);
        return received;
    }
    int count(const std::string& name) const {
        std::lock_guard<std::mutex> lk(rm);
        return static_cast<int>(std::count(received.begin(), received.end(), name));
    }
    int reader_grants = 0;               // credits the reader granted, in total
    bool answer_reads = true;
    size_t multipart_part = 300;
    /// The bundle's statistics (JSON text, sent as a JSON string inside it).
    std::string statistics = R"({"days":[]})";
    /// Called with a signed read's name after its ack; true: it is not answered.
    std::function<bool(const std::string&)> on_read;

    static std::string escaped(const std::string& s) {
        std::string o;
        for (char c : s) {
            if (c == '"' || c == '\\') o.push_back('\\');
            o.push_back(c);
        }
        return o;
    }
    std::function<void(const Bytes&)> deliver;   // to the reader's data notify
    std::function<void(const Bytes&)> credit;    // to the reader's credits indicate

    void send(const Bytes& frame) {
        // In 20-byte pieces, as packets arrive.
        for (size_t i = 0; i < frame.size(); i += 20)
            if (deliver)
                deliver(Bytes(frame.begin() + static_cast<long>(i),
                              frame.begin() + static_cast<long>(std::min(frame.size(), i + 20))));
    }

    void push(const std::string& name, const std::string& payload) {
        uint32_t mid;
        {
            std::lock_guard<std::mutex> lk(m);
            mid = next_mid;
            next_mid += 2;
        }
        send(machineFrame(mid, name, str(payload)));
    }

    /// The link came up and both subscriptions are on.
    void linkUp() {
        if (credit) credit(Bytes{142});
        push("app_passkey_get", bond_known ? "false" : "true");
    }

    std::string answerTo(const std::string& name) {
        if (name == "device_ident_get") return "DT,146;EDT,3;DSN," + serial;
        if (name == "therapy_get") return therapy;
        if (name == "configuration_get")
            return R"({"version":"1.10.7","dev":{"fwversion":")" + firmware + R"(","devid":146},"cfg":{"1":146}})";
        if (name == "statistic_durations_get") return "120,125";
        if (name == "device_log_info_get") return R"({"fileSize":1000,"result":"FINISHED"})";
        if (name == "base_datetime_get") return "20300101000000,3600";
        return "";
    }

    void onFrame(const Bytes& raw) {
        const auto f = prisma::parseFrame(raw);
        if (!f || f->continuation) return;
        {
            std::lock_guard<std::mutex> lk(rm);
            received.push_back(f->name);
        }
        if (f->name == "ack") return;
        if (f->name == "app_passkey_set") {
            const std::string got(f->payload.begin(), f->payload.end());
            send(machineFrame(f->mid, got == code ? "ack" : "nack", {}));
            if (got == code) bond_known = true;
            return;
        }
        if (f->name == "app_public_key_set") {
            if (registered_key.empty() || registered_key == f->payload) {
                registered_key = f->payload;
                send(machineFrame(f->mid, "ack", {}));
            } else {
                send(machineFrame(f->mid, "nack", {}));
            }
            return;
        }
        // A read: signed by the registered key, or refused.
        if (!f->is_signed) {
            ++unsigned_requests;
            send(machineFrame(f->mid, "nack", {}));
            return;
        }
        if (registered_key.empty() || !prisma::PrismaKey::verify(registered_key, f->text, f->signature)) {
            ++bad_signatures;   // silence, as observed
            return;
        }
        if (f->name == "sd2cloud_get" && therapy == "therapy") {
            ++bundle_refusals;
            send(machineFrame(f->mid, "nack", {}));   // served only when idle (2026-12-01)
            return;
        }
        send(machineFrame(f->mid, "ack", {}));
        if (!answer_reads) return;
        const std::string base = f->name.substr(0, f->name.size() - 4);   // "_get" off
        if (on_read) {
            auto hook = on_read;
            if (hook(f->name)) return;   // the hook took it (e.g. dropped the link)
        }
        if (f->name == "sd2cloud_get") {
            std::string bundle = R"({"configuration":"{}","statistics":")" + escaped(statistics) +
                                 R"(","signature":"c2ln"})";
            bundle.append(400, ' ');   // long enough for three parts
            for (const auto& part : machineMultipart(f->mid, "sd2cloud_set", str(bundle), multipart_part)) send(part);
            return;
        }
        send(machineFrame(f->mid, base + "_set", str(answerTo(f->name))));
    }
};

/// A ble::ITransport around one Machine.
struct Transport : ble::ITransport {
    std::shared_ptr<Machine> machine = std::make_shared<Machine>();
    ble::Device device{"dev-1", "aa:bb:cc:dd:ee:02", "prismaSMART *000001", {}, -50, true};
    bool advertising = true;
    bool os_bond = false;
    int pair_calls = 0, unpair_calls = 0, connects = 0;
    bool just_works_asked = false;
    int bonds_in_link = 0;               // connects that made the OS bond inside the link
    ble::ConnectOptions last_options;
    /// Amendment A, a machine in low power: the next connects' ATT MTUs (23
    /// is a weak link), and connects that find no characteristics.
    std::vector<uint16_t> next_mtus;
    int fail_connects = 0;
    ble::GattSpec last_spec;
    std::mutex lm;
    ble::LinkHandlers current;   // the live link's handlers, for pushes

    struct Link : ble::ILink {
        std::shared_ptr<Machine> machine;
        prisma::FrameReader reader;
        std::atomic<bool> up{true};
        Transport* owner = nullptr;
        ble::WriteResult write(const std::vector<uint8_t>& piece, bool) override {
            ble::WriteResult r;
            if (!up) {
                r.error = "closed";
                return r;
            }
            r.ok = true;
            for (const auto& f : reader.feed(piece)) machine->onFrame(f);
            return r;
        }
        ble::WriteResult writeSide(const std::vector<uint8_t>& piece, bool) override {
            ble::WriteResult r;
            r.ok = up.load();
            if (!piece.empty()) machine->reader_grants += piece[0];
            return r;
        }
        uint16_t link_mtu = 128;   // a full link; 23 is a weak one
        uint16_t mtu() const override { return link_mtu; }
        bool connected() const override { return up; }
        void close() override {
            up = false;
            machine->deliver = nullptr;
            machine->credit = nullptr;
        }
    };

    const char* backend() const override { return "fake"; }
    bool available() const override { return true; }
    ble::RadioStatus radio(bool) override { return {ble::Radio::Ready, "", "fake0"}; }
    std::vector<ble::Device> known() override { return {}; }
    ble::DiscoverResult discover(const std::function<bool(const ble::Device&)>& match, int) override {
        ble::DiscoverResult r;
        if (advertising && match(device)) r.device = device;
        return r;
    }
    ble::ConnectResult connect(const ble::Device&, const ble::GattSpec& spec, ble::LinkHandlers h,
                               const ble::ConnectOptions& o) override {
        ++connects;
        last_spec = spec;
        last_options = o;
        ble::ConnectResult r;
        if (!os_bond && o.bond_in_link_ms > 0) {
            os_bond = true;
            machine->link_bond = true;
            r.bonded_in_link = true;
            ++bonds_in_link;
        } else if (!os_bond || !machine->link_bond) {
            r.error = ble::LinkError::Notify;
            r.detail = "Insufficient Authentication";
            return r;
        }
        if (fail_connects > 0) {
            --fail_connects;
            r.error = ble::LinkError::NoCharacteristics;
            r.detail = "the characteristics were not found";
            return r;
        }
        auto l = std::make_unique<Link>();
        if (!next_mtus.empty()) {
            l->link_mtu = next_mtus.front();
            next_mtus.erase(next_mtus.begin());
        }
        l->machine = machine;
        l->owner = this;
        machine->deliver = h.notify;
        machine->credit = h.side_notify;
        {
            std::lock_guard<std::mutex> lk(lm);
            current = h;
        }
        machine->linkUp();
        r.link = std::move(l);
        return r;
    }
    ble::PairResult pair(const ble::Device&, const ble::GattSpec&, ble::PairHandlers h, int) override {
        ++pair_calls;
        just_works_asked = h.just_works;
        os_bond = true;
        machine->link_bond = false;   // that link closed before the code: dropped
        return {ble::PairOutcome::Paired, ""};
    }
    std::optional<bool> bonded(const ble::Device&) override { return os_bond; }
    bool unpair(const ble::Device&) override {
        ++unpair_calls;
        os_bond = false;
        machine->bond_known = false;
        machine->link_bond = false;
        return true;
    }
    /// The link drops (the machine went out of reach).
    void drop() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lk(lm);
            cb = current.disconnected;
        }
        machine->deliver = nullptr;
        if (cb) cb();
    }
};

}  // namespace prismatest
