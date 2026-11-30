// SDD-085: a real Bluetooth capture (an HCI snoop log, btsnoop format) of a
// prisma talking to a reader, replayed through this reader's framing,
// multipart join, ack builder, signature check and session. A capture holds
// a person's machine (its serial, keys, signatures), so none is kept here:
// HMS_PRISMA_REPLAY points at one (several separated by ':'), and without it
// the test is skipped. It prints counts only, never a payload.

#include "clients/PrismaProtocol.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace hms_cpap::prisma;

namespace {

uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

/// One ATT value the capture carries, in order.
struct Packet {
    bool from_machine = false;
    bool credits = false;   // a credits packet, not data
    Bytes value;
    bool new_link = false;  // the first packet after a connection came up
};

/// btsnoop (H4 datalink) -> HCI ACL -> L2CAP (CID 4, ATT) -> the serial
/// service's values: write commands and notifications carry data,
/// indications carry the machine's credits. Write requests (subscriptions,
/// the reader's credits) are left out.
std::vector<Packet> readCapture(const std::string& path) {
    std::vector<Packet> out;
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (d.size() < 16 || std::string(d.begin(), d.begin() + 7) != "btsnoop") return out;
    std::map<std::pair<int, bool>, std::pair<size_t, Bytes>> acl;   // (handle, from_machine) -> (len, buf)
    bool link_came_up = false;
    size_t off = 16;
    while (off + 24 <= d.size()) {
        const uint32_t incl = be32(&d[off + 4]);
        const uint32_t flags = be32(&d[off + 8]);
        if (off + 24 + incl > d.size()) break;
        const uint8_t* pkt = &d[off + 24];
        off += 24 + incl;
        if (incl < 1) continue;
        const bool received = flags & 1;   // controller -> host: from the machine
        if (pkt[0] == 0x04 && incl >= 4 && pkt[1] == 0x3E && (pkt[3] == 0x01 || pkt[3] == 0x0A)) {
            link_came_up = true;
            acl.clear();
            continue;
        }
        if (pkt[0] != 0x02 || incl < 5) continue;
        const uint16_t hf = le16(pkt + 1);
        const int handle = hf & 0x0FFF;
        const int pb = (hf >> 12) & 3;
        const Bytes data(pkt + 5, pkt + incl);
        auto key = std::make_pair(handle, received);
        if (pb == 0 || pb == 2) {
            if (data.size() < 4) continue;
            acl[key] = {le16(data.data()), data};
        } else {
            auto it = acl.find(key);
            if (it == acl.end()) continue;
            it->second.second.insert(it->second.second.end(), data.begin(), data.end());
        }
        auto& [len, buf] = acl[key];
        if (buf.size() < len + 4) continue;
        const uint16_t cid = le16(&buf[2]);
        const Bytes att(buf.begin() + 4, buf.begin() + 4 + static_cast<long>(len));
        acl.erase(key);
        if (cid != 4 || att.size() < 3) continue;
        const uint8_t op = att[0];
        Packet p;
        p.value.assign(att.begin() + 3, att.end());
        if (op == 0x52 && !received) {
            p.from_machine = false;
        } else if (op == 0x1B && received) {
            p.from_machine = true;
        } else if (op == 0x1D && received) {
            p.from_machine = true;
            p.credits = true;
        } else {
            continue;
        }
        p.new_link = link_came_up;
        link_came_up = false;
        out.push_back(std::move(p));
    }
    return out;
}

std::vector<std::string> paths() {
    std::vector<std::string> out;
    const char* env = std::getenv("HMS_PRISMA_REPLAY");
    if (!env || !*env) return out;
    std::stringstream ss(env);
    std::string p;
    while (std::getline(ss, p, ':'))
        if (!p.empty()) out.push_back(p);
    return out;
}

}  // namespace

TEST(PrismaCaptureReplay, TheCaptureReadsThroughThisReader) {
    const auto files = paths();
    if (files.empty()) GTEST_SKIP() << "HMS_PRISMA_REPLAY is not set: no capture to replay";
    for (const auto& path : files) {
        const auto packets = readCapture(path);
        ASSERT_FALSE(packets.empty()) << path << ": no serial-service traffic found (not a btsnoop log?)";

        FrameReader from_machine, from_reader;
        Joiner joiner;
        std::vector<Message> machine_msgs;
        std::vector<Frame> reader_frames;
        int frames = 0, crc_bad = 0;
        // One session per connection, fed what the machine sent.
        auto key = PrismaKey::generate();
        ASSERT_TRUE(key.has_value());
        std::unique_ptr<Session> session;
        int sessions = 0, session_msgs = 0, session_crc = 0, spoke = 0;
        auto close = [&] {
            if (!session) return;
            session_msgs += static_cast<int>(session->takeMessages().size());
            session_crc += session->crcFailures();
            spoke += session->machineSpoke() ? 1 : 0;
        };
        for (const auto& p : packets) {
            if (p.new_link) {
                close();
                session = std::make_unique<Session>(*key, 125);
                session->begin();
                ++sessions;
                from_machine.reset();
                from_reader.reset();
                joiner.reset();
            }
            if (!session) {
                session = std::make_unique<Session>(*key, 125);
                session->begin();
                ++sessions;
            }
            if (p.credits) {
                session->onCredits(p.value);
                continue;
            }
            if (p.from_machine) {
                session->onData(p.value);
                for (const auto& raw : from_machine.feed(p.value)) {
                    ++frames;
                    const auto f = parseFrame(raw);
                    ASSERT_TRUE(f.has_value());
                    crc_bad += f->crc_ok ? 0 : 1;
                    if (auto m = joiner.add(*f)) machine_msgs.push_back(std::move(*m));
                }
            } else {
                for (const auto& raw : from_reader.feed(p.value)) {
                    ++frames;
                    const auto f = parseFrame(raw);
                    ASSERT_TRUE(f.has_value());
                    crc_bad += f->crc_ok ? 0 : 1;
                    if (f->continuation) continue;
                    // This reader's ack is byte for byte the one in the capture.
                    if (f->name == "ack") EXPECT_EQ(raw, ackFrame(f->mid)) << "ack of mid " << f->mid;
                    reader_frames.push_back(*f);
                }
            }
        }
        close();

        // Signatures: every signed request verifies with the key registered
        // on that link (the last app_public_key_set before it).
        int signed_ok = 0, signed_bad = 0;
        Bytes reg;
        for (const auto& f : reader_frames) {
            if (f.name == "app_public_key_set") reg = f.payload;
            if (!f.is_signed) continue;
            if (!reg.empty() && PrismaKey::verify(reg, f.text, f.signature)) ++signed_ok;
            else ++signed_bad;
        }
        int multipart = 0, online = 0, online_ok = 0;
        for (const auto& m : machine_msgs) {
            if (m.parts > 1) {
                ++multipart;
                EXPECT_TRUE(m.crc_ok);
            }
            if (m.name == "onlinevalues_set") {
                ++online;
                online_ok += parseOnlineValues(m.text()).has_value() ? 1 : 0;
            }
        }
        std::cout << "[replay] " << packets.size() << " packets, " << frames << " frames, " << crc_bad
                  << " CRC failures, " << machine_msgs.size() << " machine messages (" << multipart
                  << " multipart, " << online << " live lines), " << reader_frames.size() << " reader frames, "
                  << signed_ok << " signatures verified, " << signed_bad << " not, " << sessions << " link(s)"
                  << std::endl;
        EXPECT_EQ(crc_bad, 0);
        EXPECT_EQ(session_crc, 0);
        EXPECT_GT(machine_msgs.size(), 0u);
        EXPECT_EQ(session_msgs, static_cast<int>(machine_msgs.size()));
        EXPECT_EQ(online_ok, online);
        EXPECT_EQ(signed_bad, 0);
        EXPECT_GE(spoke, 1);   // the machine opened at least one link with app_passkey_get
    }
}
