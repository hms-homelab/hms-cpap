#include "mule/MulePrisma.h"

#include "sleepbridge/BatchStore.h"   // durableWrite

#include <algorithm>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace hms_cpap::mule {

namespace fs = std::filesystem;

namespace {

constexpr const char* kTag = "[mule prisma] ";

// The .prsr the miner writes (hms-mm's prisma_proto.h):
//   "PRSR" 0x01, then items: kind u8 | len u32 LE | payload[len]
//     0x01 ASKED  mid u32 LE | name     one per read sent, in order
//     0x02 FRAME  the machine's frame, byte for byte
//     0x03 END    result u8 | answered u8 | asked u8   always last
constexpr uint8_t kItemAsked = 0x01;
constexpr uint8_t kItemFrame = 0x02;
constexpr uint8_t kItemEnd   = 0x03;

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
           static_cast<uint32_t>(p[3]) << 24;
}

std::string compact(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w["indentation"] = "";
    return Json::writeString(w, v);
}

CommandAnswer refusal(int status, const std::string& result, const std::string& why) {
    CommandAnswer a;
    a.status         = status;
    a.body["ok"]     = false;
    a.body["result"] = result;
    a.body["error"]  = why;
    return a;
}

/// The token a failed prisma_read answered with: the miner's own when it
/// says one, else "no_answer".
std::string failToken(const Json::Value& result) {
    const Json::Value& inner = result["result"];
    if (inner.isObject() && inner["prisma_read"].isObject() && inner["prisma_read"]["error"].isString() &&
        !inner["prisma_read"]["error"].asString().empty())
        return inner["prisma_read"]["error"].asString();
    if (result["error"].isString() && !result["error"].asString().empty()) return result["error"].asString();
    return "no_answer";
}

}  // namespace

MulePrisma::MulePrisma(Options opt, MuleService& service)
    : opt_(std::move(opt)), svc_(service), store_(opt_.data_dir) {}

void MulePrisma::setNightListener(std::function<void(const std::string&, const std::string&)> f) {
    std::lock_guard<std::mutex> lk(mu_);
    night_listener_ = std::move(f);
}

MulePrisma::Unit& MulePrisma::unit(const std::string& name) {
    auto it = units_.find(name);
    if (it != units_.end()) return it->second;
    Unit& u = units_[name];
    u.live = std::make_shared<PrismaLiveStats>();
    u.rec  = std::make_unique<PrismaRecorder>(store_, u.live, [this] { return nowS(); });
    // Called with mu_ held by whoever fed the recorder: the listener only
    // queues work for the host's worker.
    u.rec->setNightListener([this, name](const Json::Value& night) {
        const std::string serial = night.get("serial", "").asString();
        std::cout << kTag << name << ": summary-only night " << night.get("sleep_day", "").asString() << std::endl;
        if (night_listener_)
            night_listener_(serial.empty() ? units_[name].serial : serial, night.get("sleep_day", "").asString());
    });
    return u;
}

void MulePrisma::noteSerial(Unit& u, const std::string& serial) {
    if (serial.empty() || serial == u.serial) return;
    u.serial = PrismaStore::safeSerial(serial);
}

void MulePrisma::hearOne(const std::string& name, Unit& u, const prisma::Message& m) {
    if (m.name == "device_ident_set") {
        const auto id = prisma::parseIdentity(prisma::trimPadding(m.payload));
        if (!id.serial.empty()) {
            noteSerial(u, id.serial);
            auto st = store_.load();
            PrismaStore::noteIdentity(st, id);
            store_.save(st);
        }
        return;
    }
    const auto h = u.rec->hear(m, u.serial);
    if (h.therapy_changed)
        std::cout << kTag << name << ": therapy " << prisma::therapyName(h.therapy) << std::endl;
}

void MulePrisma::onLiveFrame(const std::string& name, const std::string& frame) {
    std::lock_guard<std::mutex> lk(mu_);
    Unit& u = unit(name);
    if (!u.linked) {
        u.linked = true;   // a frame is the link's own word
        u.live->connected(true);
    }
    for (const auto& f : u.reader.feed(reinterpret_cast<const uint8_t*>(frame.data()), frame.size())) {
        const auto parsed = prisma::parseFrame(f);
        if (!parsed || !parsed->crc_ok) continue;   // a damaged frame is not recorded
        if (auto m = u.joiner.add(*parsed)) hearOne(name, u, *m);
    }
}

void MulePrisma::onState(const std::string& name, const Json::Value& state) {
    const Json::Value& p = state["prisma"];
    if (!p.isObject()) return;
    bool read = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        Unit& u = unit(name);
        if (u.serial.empty() && p["machine"].isString()) noteSerial(u, p["machine"].asString());
        const bool linked = p.get("linked", false).asBool();
        if (linked && !u.linked) {
            u.rec->linkUp();
            u.reader.reset();
            u.joiner.reset();
        }
        if (!linked && u.linked) u.rec->linkLost(u.serial);
        u.linked = linked;
        u.live->connected(linked);
        // The night the miner pulled at the stop: asked for when it appears,
        // never while therapy runs.
        const bool held = p["held"].isString() && !p["held"].asString().empty();
        read = held && !u.held && p.get("therapy", "").asString() != "on";
        u.held = held;
    }
    if (read) {
        const auto a = readNow(name, /*automatic=*/true);
        std::cout << kTag << name << ": the night held since the stop "
                  << (a.status == 200 ? "is asked for" : "not asked (" + a.body.get("result", "").asString() + ")")
                  << std::endl;
    }
}

CommandAnswer MulePrisma::readNow(const std::string& name, bool automatic) {
    const MuleService::Brief b = svc_.brief(name);
    if (!b.known) return refusal(404, "unknown", "no Mule & Miner \"" + name + "\" has connected here");
    const Json::Value& p = b.state["prisma"];
    if (!p.isObject() || !p.get("enabled", false).asBool())
        return refusal(409, "mode_off", "the unit is not in prisma mode");
    if (!p.get("paired", false).asBool()) return refusal(409, "not_paired", "the unit holds no prisma pairing");
    if (!b.online) return refusal(409, "offline", "the unit is not connected");
    if (p.get("therapy", "").asString() == "on")
        return refusal(409, "therapy", "the machine is in therapy: it is read after the night");
    if (p.get("busy", false).asBool() ||
        std::any_of(b.unanswered.begin(), b.unanswered.end(),
                    [](const std::string& c) { return c == "prisma_read" || c == "prisma_bond"; }))
        return refusal(409, "busy", "a prisma read or pairing is already under way on this unit");
    Json::Value req(Json::objectValue);
    req["cmd"] = "prisma_read";
    {
        std::lock_guard<std::mutex> lk(mu_);
        Json::Value local = loadLocal(name);
        Json::Value lr = local["last_read"].isObject() ? local["last_read"] : Json::Value(Json::objectValue);
        lr["attempt_at"] = static_cast<Json::Int64>(nowS());
        local["last_read"] = lr;
        saveLocal(name, local);
    }
    CommandAnswer a = svc_.queueCommand(name, req, automatic);
    if (a.status == 200) a.body["result"] = "reading";
    return a;
}

MulePrisma::Applied MulePrisma::apply(const std::string& name, const std::string& bytes) {
    Applied r;
    const auto* b = reinterpret_cast<const uint8_t*>(bytes.data());
    const size_t n = bytes.size();
    if (n < 5 || std::memcmp(b, "PRSR", 4) != 0 || b[4] != 1) {
        r.error = "not a .prsr";
        return r;
    }
    // Every answer first, then stored under the machine's serial (the
    // identity's answer may come after the bundle's).
    std::map<uint32_t, std::string> asked;
    std::vector<prisma::Message> answers;
    std::vector<std::string> errors;
    prisma::Joiner joiner;
    std::string serial;
    bool ended = false;
    size_t at = 5;
    while (at + 5 <= n && !ended) {
        const uint8_t kind = b[at];
        const uint32_t len = le32(b + at + 1);
        if (len > n - at - 5) {
            r.error = "the file is cut short";
            return r;
        }
        const uint8_t* p = b + at + 5;
        if (kind == kItemAsked && len >= 4) {
            asked[le32(p)] = std::string(reinterpret_cast<const char*>(p + 4), len - 4);
        } else if (kind == kItemFrame) {
            const auto f = prisma::parseFrame(prisma::Bytes(p, p + len));
            if (f) {
                if (!f->crc_ok) errors.push_back("a damaged frame" + (f->name.empty() ? "" : " in " + f->name));
                if (auto m = joiner.add(*f)) {
                    if (m->name == "device_ident_set") {
                        const auto id = prisma::parseIdentity(prisma::trimPadding(m->payload));
                        if (!id.serial.empty()) {
                            serial = id.serial;
                            auto st = store_.load();
                            PrismaStore::noteIdentity(st, id);
                            store_.save(st);
                        }
                    } else if (m->name == "nack" && asked.count(m->mid)) {
                        errors.push_back("the machine refused " + asked[m->mid]);
                    } else if (m->name != "ack" && m->name != "nack" && asked.count(m->mid)) {
                        answers.push_back(*m);
                    }
                }
            }
        } else if (kind == kItemEnd && len >= 3) {
            r.answered = p[1];
            r.asked = p[2];
            if (p[0] != 0) errors.push_back("the read ended early (miner result " + std::to_string(p[0]) + ")");
            ended = true;
        }
        at += 5 + len;
    }
    if (!ended) {
        r.error = "the file has no end";
        return r;
    }
    r.file_ok = true;
    std::lock_guard<std::mutex> lk(mu_);
    Unit& u = unit(name);
    if (!serial.empty()) noteSerial(u, serial);
    r.serial = u.serial;
    if (r.serial.empty()) {
        r.error = "the machine's serial is not known yet";
        return r;
    }
    const long long now = nowS();
    for (const auto& m : answers) {
        if (u.rec->storeAnswer(r.serial, m, now, errors)) ++r.stored;
        else errors.push_back("could not store " + m.name);
    }
    auto st = store_.load();
    auto& mach = st.machines[r.serial];
    mach.serial = r.serial;
    mach.last_attempt_at = now;
    mach.last_files = r.stored;
    for (size_t i = 0; i < errors.size(); ++i) r.error += (i ? "; " : "") + errors[i];
    mach.last_error = r.error;
    if (r.error.empty()) mach.last_read_at = now;
    store_.save(st);
    return r;
}

void MulePrisma::onAnswer(const MuleService::Answered& a) {
    if (a.cmd != "prisma_read") return;
    const long long now = nowS();
    Json::Value lr(Json::objectValue);
    lr["attempt_at"] = static_cast<Json::Int64>(now);
    lr["files"] = 0;
    std::string outcome;
    if (!a.result.get("ok", false).asBool()) {
        lr["error"] = failToken(a.result);
        outcome = "not read: " + lr["error"].asString();
    } else if (a.bytes_cut) {
        lr["error"] = "too_large";
        outcome = "too large: not kept";
    } else if (a.bytes.empty()) {
        lr["error"] = "no_bytes";
        outcome = "no bytes came";
    } else {
        const Applied r = apply(a.serial, a.bytes);
        lr["files"] = r.stored;
        lr["answered"] = r.answered;
        lr["asked"] = r.asked;
        lr["error"] = r.error;
        if (r.file_ok && r.error.empty()) lr["at"] = static_cast<Json::Int64>(now);
        outcome = std::to_string(r.stored) + " answer(s) stored, " + std::to_string(r.answered) + " of " +
                  std::to_string(r.asked) + " answered" + (r.error.empty() ? "" : " (" + r.error + ")");
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        Json::Value local = loadLocal(a.serial);
        Json::Value prev = local["last_read"].isObject() ? local["last_read"] : Json::Value(Json::objectValue);
        if (!lr.isMember("at") && prev.isMember("at")) lr["at"] = prev["at"];   // the last one that came whole
        local["last_read"] = lr;
        saveLocal(a.serial, local);
    }
    svc_.setOutcome(a.req_id, outcome);
    std::cout << kTag << a.serial << ": " << outcome << std::endl;
}

Json::Value MulePrisma::view(const std::string& name) const {
    Json::Value v(Json::objectValue);
    std::string serial;
    Json::Value live = Json::Value(Json::nullValue);
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = units_.find(name);
        if (it != units_.end()) {
            serial = it->second.serial;
            live = it->second.live->toJson(true);
        }
        const Json::Value local = loadLocal(name);
        v["last_read"] = local["last_read"].isObject() ? local["last_read"] : Json::Value(Json::nullValue);
    }
    v["machine"] = serial;
    v["live"] = live;
    v["model"] = "";
    v["firmware"] = "";
    int nights = 0;
    if (!serial.empty()) {
        const auto st = store_.load();
        if (const auto m = st.machines.find(serial); m != st.machines.end()) {
            v["model"] = m->second.model_name;
            v["firmware"] = m->second.firmware;
        }
        for (const auto& night : store_.nights(400))
            if (night.get("serial", "").asString() == serial) ++nights;
    }
    v["nights"] = nights;
    return v;
}

Json::Value MulePrisma::loadLocal(const std::string& name) const {
    std::ifstream in(fs::path(opt_.units_root) / name / "prisma.json");
    if (!in) return Json::Value(Json::objectValue);
    Json::Value v;
    Json::CharReaderBuilder rb;
    if (!Json::parseFromStream(rb, in, &v, nullptr) || !v.isObject()) return Json::Value(Json::objectValue);
    return v;
}

void MulePrisma::saveLocal(const std::string& name, const Json::Value& v) const {
    const fs::path dir = fs::path(opt_.units_root) / name;
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string text = compact(v);
    std::string err;
    if (!sleepbridge::durableWrite((dir / "prisma.json").string(), text.data(), text.size(), &err))
        std::cerr << kTag << name << ": prisma.json not written: " << err << std::endl;
}

}  // namespace hms_cpap::mule
