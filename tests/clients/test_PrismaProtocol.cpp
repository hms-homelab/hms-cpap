// SDD-085: the prisma's framing, CRC, multipart answers, the reader's key and
// signatures, the read-only allow-list and the 1 Hz line. Every value is made
// up; the shapes are the ones SDD-085 section 1 describes.

#include "PrismaTestMachine.h"
#include "clients/PrismaProtocol.h"

#include <gtest/gtest.h>

using namespace hms_cpap::prisma;
using prismatest::machineFrame;
using prismatest::machineMultipart;
using prismatest::str;

namespace {

std::string hex(const Bytes& b) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (uint8_t c : b) {
        s.push_back(d[c >> 4]);
        s.push_back(d[c & 15]);
    }
    return s;
}

uint32_t u32(const Bytes& b, size_t at) {
    return (uint32_t(b[at]) << 24) | (uint32_t(b[at + 1]) << 16) | (uint32_t(b[at + 2]) << 8) | b[at + 3];
}

}  // namespace

TEST(PrismaCrc, IsZlibsCrc32) {
    // The standard check value of CRC-32/ISO-HDLC.
    const Bytes check = str("123456789");
    EXPECT_EQ(crc32(check), 0xCBF43926u);
    EXPECT_EQ(crc32(Bytes{}), 0u);
}

TEST(PrismaFrame, AnAckIsByteForByteWhatTheMachineSends) {
    const Bytes f = ackFrame(4);
    const std::string text = "|0|2.8|4|ack||";
    ASSERT_EQ(f.size(), 4 + 4 + text.size() + 4);
    EXPECT_EQ(u32(f, 0), f.size());
    EXPECT_EQ(hex(Bytes(f.begin() + 4, f.begin() + 8)), "01000000");
    EXPECT_EQ(std::string(f.begin() + 8, f.end() - 4), text);
    EXPECT_EQ(u32(f, f.size() - 4), crc32(f.data(), f.size() - 4));
    // The same bytes the machine's own ack would have.
    EXPECT_EQ(f, machineFrame(4, "ack", {}));
}

TEST(PrismaFrame, AcksOfLongerIdsGrowAsObserved) {
    // 26 to 28 bytes for one- to three-digit ids.
    EXPECT_EQ(ackFrame(1).size(), 26u);
    EXPECT_EQ(ackFrame(24).size(), 27u);
    EXPECT_EQ(ackFrame(124).size(), 28u);
}

TEST(PrismaFrame, BuildThenParseRoundTrips) {
    const Bytes f = buildFrame(6, "therapy_get");
    const auto p = parseFrame(f);
    ASSERT_TRUE(p.has_value());
    EXPECT_TRUE(p->crc_ok);
    EXPECT_FALSE(p->continuation);
    EXPECT_FALSE(p->is_signed);
    EXPECT_EQ(p->name, "therapy_get");
    EXPECT_EQ(p->mid, 6u);
    EXPECT_EQ(p->version, "2.8");
    EXPECT_EQ(p->payload_len, 0u);
    EXPECT_TRUE(p->complete);

    const auto m = parseFrame(machineFrame(9, "onlinevalues_set", str("ML,1;SSRT,0;SSR,0;LFM,0;TBF,1;BF,10;P,600")));
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->name, "onlinevalues_set");
    EXPECT_EQ(m->mid, 9u);
    EXPECT_EQ(std::string(m->payload.begin(), m->payload.end()), "ML,1;SSRT,0;SSR,0;LFM,0;TBF,1;BF,10;P,600");
}

TEST(PrismaFrame, ABadCrcIsSeen) {
    Bytes f = machineFrame(3, "therapy_set", str("idle"));
    f[10] ^= 0x01;
    const auto p = parseFrame(f);
    ASSERT_TRUE(p.has_value());
    EXPECT_FALSE(p->crc_ok);
}

TEST(PrismaFrame, ALengthThatDisagreesIsNotAFrame) {
    Bytes f = machineFrame(3, "therapy_set", str("idle"));
    f.pop_back();
    EXPECT_FALSE(parseFrame(f).has_value());
    EXPECT_FALSE(parseFrame(Bytes{0, 0, 0, 5}).has_value());
}

TEST(PrismaFrame, APayloadMayHoldBars) {
    // Only the five bars of the head are read as the head.
    const auto p = parseFrame(machineFrame(5, "configuration_set", str("{\"a\":\"x|y\"}")));
    ASSERT_TRUE(p.has_value());
    EXPECT_TRUE(p->complete);
    EXPECT_EQ(std::string(p->payload.begin(), p->payload.end()), "{\"a\":\"x|y\"}");
}

TEST(PrismaFrameReader, CutsTheStreamIntoFramesAcrossPackets) {
    const Bytes a = machineFrame(1, "app_passkey_get", str("true"));
    const Bytes b = machineFrame(3, "therapy_set", str("idle"));
    Bytes stream = a;
    stream.insert(stream.end(), b.begin(), b.end());
    FrameReader r;
    std::vector<Bytes> got;
    for (size_t i = 0; i < stream.size(); i += 7) {
        auto part = r.feed(Bytes(stream.begin() + static_cast<long>(i),
                                 stream.begin() + static_cast<long>(std::min(stream.size(), i + 7))));
        got.insert(got.end(), part.begin(), part.end());
    }
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0], a);
    EXPECT_EQ(got[1], b);
    EXPECT_EQ(r.buffered(), 0u);
}

TEST(PrismaFrameReader, ALengthThatCannotBeAFrameDropsTheBuffer) {
    FrameReader r;
    EXPECT_TRUE(r.feed(Bytes{0xff, 0xff, 0xff, 0xff, 1, 2, 3}).empty());
    EXPECT_EQ(r.desyncs(), 1);
    EXPECT_EQ(r.buffered(), 0u);
    // And the next frame reads.
    EXPECT_EQ(r.feed(machineFrame(1, "ack", {})).size(), 1u);
}

TEST(PrismaMultipart, PartsJoinToThePayloadLength) {
    std::string payload = "{\"configuration\":\"{}\",\"statistics\":\"{}\"}";
    payload.append(500, 'x');
    const auto parts = machineMultipart(24, "sd2cloud_set", str(payload), 200);
    ASSERT_GE(parts.size(), 3u);
    Joiner j;
    std::optional<Message> m;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto f = parseFrame(parts[i]);
        ASSERT_TRUE(f.has_value());
        EXPECT_TRUE(f->crc_ok);
        EXPECT_EQ(f->continuation, i > 0);
        auto got = j.add(*f);
        if (i + 1 < parts.size()) EXPECT_FALSE(got.has_value());
        else m = got;
    }
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->name, "sd2cloud_set");
    EXPECT_EQ(m->mid, 24u);
    EXPECT_EQ(m->parts, static_cast<int>(parts.size()));
    EXPECT_EQ(m->text(), payload);
    EXPECT_TRUE(m->crc_ok);
}

TEST(PrismaMultipart, NulPaddingInTheLastPartIsTrimmedForReading) {
    Bytes payload = str("{\"a\":1}");
    payload.insert(payload.end(), 5, 0);
    EXPECT_EQ(trimPadding(payload), "{\"a\":1}");
}

TEST(PrismaMultipart, AContinuationWithNothingOpenIsDropped) {
    const auto parts = machineMultipart(2, "sd2cloud_set", str(std::string(300, 'y')), 100);
    Joiner j;
    const auto f = parseFrame(parts[1]);
    ASSERT_TRUE(f.has_value());
    EXPECT_FALSE(j.add(*f).has_value());
    EXPECT_FALSE(j.open());
}

// Amendment A: the bundle pulled at a therapy stop came as one 3345-byte
// payload in three frames, the last padded with NULs. Synthetic content, the
// same shape.
TEST(PrismaMultipart, AThreeFrameBundleJoinsThroughTheSessionAndIsAckedOnce) {
    std::string json = R"({"configuration":"{}","statistics":"{\"version\":\"0.0.0\",\"days\":[]}",)"
                       R"("signature":"AAAA","certificate":"-----BEGIN TEST-----\nZmFrZQ==\n-----END TEST-----"})";
    json.append(1500, ' ');
    Bytes payload = str(json);
    payload.resize(3345, 0);   // NUL-padded to the length the header states
    const auto parts = machineMultipart(8, "sd2cloud_set", payload, 1290);
    ASSERT_EQ(parts.size(), 3u);
    for (size_t i = 1; i < parts.size(); ++i) {
        const auto f = parseFrame(parts[i]);
        ASSERT_TRUE(f.has_value());
        EXPECT_TRUE(f->continuation);
        EXPECT_TRUE(f->crc_ok);
    }

    auto key = PrismaKey::generate();
    ASSERT_TRUE(key.has_value());
    Session s(*key, 20);
    s.begin();
    s.onCredits(Bytes{142});
    Bytes stream;
    for (const auto& p : parts) stream.insert(stream.end(), p.begin(), p.end());
    for (size_t i = 0; i < stream.size(); i += 20)   // as ATT packets come
        s.onData(Bytes(stream.begin() + static_cast<long>(i),
                       stream.begin() + static_cast<long>(std::min(stream.size(), i + 20))));
    const auto msgs = s.takeMessages();
    ASSERT_EQ(msgs.size(), 1u);
    EXPECT_EQ(msgs[0].name, "sd2cloud_set");
    EXPECT_EQ(msgs[0].mid, 8u);
    EXPECT_EQ(msgs[0].parts, 3);
    EXPECT_TRUE(msgs[0].crc_ok);
    EXPECT_EQ(msgs[0].payload.size(), 3345u);
    EXPECT_EQ(trimPadding(msgs[0].payload), json.substr(0, json.find_last_not_of(' ') + 1));
    EXPECT_EQ(s.crcFailures(), 0);
    // One ack, for the whole message, not one per frame.
    Bytes out;
    for (const auto& d : s.take().data) out.insert(out.end(), d.begin(), d.end());
    EXPECT_EQ(out, ackFrame(8));
}

TEST(PrismaMultipart, AWholeMessageBetweenThePartsPassesAndTheJoinGoesOn) {
    std::string payload(700, 'z');
    const auto parts = machineMultipart(10, "sd2cloud_set", str(payload), 300);
    ASSERT_EQ(parts.size(), 3u);
    Joiner j;
    EXPECT_FALSE(j.add(*parseFrame(parts[0])).has_value());
    const auto between = j.add(*parseFrame(machineFrame(11, "humidifier_set", str("disconnected"))));
    ASSERT_TRUE(between.has_value());
    EXPECT_EQ(between->name, "humidifier_set");
    EXPECT_TRUE(j.open());
    EXPECT_FALSE(j.add(*parseFrame(parts[1])).has_value());
    const auto m = j.add(*parseFrame(parts[2]));
    ASSERT_TRUE(m.has_value());
    EXPECT_EQ(m->text(), payload);
    EXPECT_EQ(m->parts, 3);
}

TEST(PrismaAllowList, OnlyReadsAckAndThePairingStepsAreBuilt) {
    for (const char* name : {"therapy_start", "therapy_stop", "update_upload_set", "update_ready_get",
                             "app_random_token_set", "configuration_set", "base_datetime_set", "device_log_get",
                             "anything"}) {
        EXPECT_FALSE(allowed(name)) << name;
        EXPECT_THROW(buildFrame(2, name), Refused) << name;
    }
    for (const auto& name : allowedNames()) {
        EXPECT_TRUE(name == "ack" || name == "app_passkey_set" || name == "app_public_key_set" ||
                    (name.size() > 4 && name.substr(name.size() - 4) == "_get"))
            << name;
        EXPECT_EQ(name.rfind("update_", 0), std::string::npos) << name;
        EXPECT_EQ(name.rfind("therapy_st", 0), std::string::npos) << name;
    }
}

TEST(PrismaAllowList, ASessionRefusesAWriteEvenWhenReady) {
    auto key = PrismaKey::generate();
    ASSERT_TRUE(key.has_value());
    Session s(*key, 20);
    EXPECT_THROW(s.request("therapy_start"), Refused);
    EXPECT_THROW(s.request("update_upload_set"), Refused);
    EXPECT_THROW(s.request("ack"), Refused);
}

TEST(PrismaKey, ItsSignatureOverTheTextVerifiesWithItsPublicKey) {
    auto key = PrismaKey::generate();
    ASSERT_TRUE(key.has_value());
    const Bytes pub = key->publicDer();
    EXPECT_EQ(pub.size(), 91u);   // a P-256 SubjectPublicKeyInfo
    const Bytes f = buildFrame(8, "configuration_get", {}, key->signer());
    const auto p = parseFrame(f);
    ASSERT_TRUE(p.has_value());
    EXPECT_TRUE(p->crc_ok);
    EXPECT_TRUE(p->is_signed);
    EXPECT_EQ(f[6], 0x01);
    EXPECT_EQ(f[7], p->signature.size());
    EXPECT_GE(p->signature.size(), 68u);
    EXPECT_LE(p->signature.size(), 72u);
    EXPECT_EQ(p->text, textPart(8, "configuration_get", {}));
    EXPECT_TRUE(PrismaKey::verify(pub, p->text, p->signature));
    // Another key's does not.
    auto other = PrismaKey::generate();
    ASSERT_TRUE(other.has_value());
    EXPECT_FALSE(PrismaKey::verify(other->publicDer(), p->text, p->signature));
    // Nor does a changed text.
    Bytes t = p->text;
    t[1] ^= 1;
    EXPECT_FALSE(PrismaKey::verify(pub, t, p->signature));
}

TEST(PrismaKey, ThePairingStepsAndTheAckGoUnsigned) {
    auto key = PrismaKey::generate();
    ASSERT_TRUE(key.has_value());
    EXPECT_EQ(buildFrame(0, "app_passkey_set", str("1234"), key->signer())[6], 0x00);
    EXPECT_EQ(buildFrame(2, "app_public_key_set", key->publicDer(), key->signer())[6], 0x00);
    EXPECT_EQ(buildFrame(3, "ack", {}, key->signer())[6], 0x00);
}

TEST(PrismaKey, SurvivesPem) {
    auto key = PrismaKey::generate();
    ASSERT_TRUE(key.has_value());
    const std::string pem = key->pem();
    EXPECT_NE(pem.find("BEGIN PRIVATE KEY"), std::string::npos);
    auto back = PrismaKey::fromPem(pem);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->publicDer(), key->publicDer());
    const Bytes data = str("|0|2.8|4|therapy_get||");
    EXPECT_TRUE(PrismaKey::verify(key->publicDer(), data, back->sign(data)));
    EXPECT_FALSE(PrismaKey::fromPem("not a key").has_value());
}

TEST(PrismaPayloads, OnlineValuesAreNamedAndScaled) {
    const auto v = parseOnlineValues("ML,2;SSRT,0;SSR,1;LFM,23;TBF,1;BF,14;P,1212");
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(v->mask_level, 2);
    EXPECT_EQ(v->soft_start_remaining, 0);
    EXPECT_EQ(v->soft_start_running, true);
    EXPECT_DOUBLE_EQ(*v->leak, 23.0);
    EXPECT_EQ(v->breath_phase, 1);
    EXPECT_DOUBLE_EQ(*v->breath_rate, 14.0);
    EXPECT_DOUBLE_EQ(*v->pressure_hpa, 12.12);   // hPa x 100 on the wire
}

TEST(PrismaPayloads, AMissingOrBadFieldIsLeftOut) {
    const auto v = parseOnlineValues("ML,x;P,600");
    ASSERT_TRUE(v.has_value());
    EXPECT_FALSE(v->mask_level.has_value());
    EXPECT_DOUBLE_EQ(*v->pressure_hpa, 6.0);
    EXPECT_FALSE(parseOnlineValues("").has_value());
    EXPECT_FALSE(parseOnlineValues("nonsense").has_value());
}

TEST(PrismaPayloads, TherapyIdentityAndFirmware) {
    EXPECT_EQ(parseTherapy("therapy"), Therapy::On);
    EXPECT_EQ(parseTherapy("idle"), Therapy::Idle);
    EXPECT_EQ(parseTherapy("unknown"), Therapy::Unknown);
    const auto id = parseIdentity("DT,146;EDT,3;DSN,00000001");
    EXPECT_EQ(id.serial, "00000001");
    EXPECT_EQ(id.device_type, "146");
    EXPECT_EQ(id.extended_type, "3");
    EXPECT_EQ(id.model_name, "prisma SMART max");
    EXPECT_EQ(id.product_code, "WM090TD");
    EXPECT_EQ(firmwareOf(R"({"dev":{"fwversion":"9.99.0001"}})"), "9.99.0001");
    EXPECT_EQ(firmwareOf("not json"), "");
}

TEST(PrismaPayloads, OnlyATypePairSeenOnARealMachineNamesAModel) {
    EXPECT_EQ(modelOf("146", "3").name, "prisma SMART max");
    EXPECT_EQ(modelOf("0x92", "0x3").product_code, "WM090TD") << "the card's config.pscfg spells it in hex";
    for (const auto& [dt, edt] : std::vector<std::pair<std::string, std::string>>{
             {"146", "2"}, {"147", "3"}, {"", ""}, {"146", ""}, {"x", "3"}, {"0x", "3"}}) {
        const auto m = modelOf(dt, edt);
        EXPECT_EQ(m.name, "") << dt << "/" << edt;
        EXPECT_EQ(m.product_code, "") << dt << "/" << edt;
    }
    const auto unknown = parseIdentity("DT,147;EDT,1;DSN,00000002");
    EXPECT_EQ(unknown.serial, "00000002");
    EXPECT_EQ(unknown.model_name, "") << "never guessed";
}

TEST(PrismaPayloads, TheNameLooksLikeAPrisma) {
    EXPECT_TRUE(isPrismaName("prismaSMART *000001"));
    EXPECT_TRUE(isPrismaName("prismasmart 00000001"));
    EXPECT_FALSE(isPrismaName("PR BT 0001"));
    EXPECT_FALSE(isPrismaName("pris"));
}
