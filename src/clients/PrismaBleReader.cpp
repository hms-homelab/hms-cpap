#include "clients/PrismaBleReader.h"

#include <iterator>

#include "health/Health.h"
#include "services/PrismaNight.h"
#include "services/PrismaStatistics.h"

#include <algorithm>
#include <deque>
#include <iostream>
#include <map>
#include <set>

namespace hms_cpap {

namespace {

constexpr const char* kTag = "prisma Bluetooth: ";
constexpr int kSlice = 200;   // ms: how often a wait looks at cancel/quit

/// Data both ways and the credits both ways (SDD-085 section 1).
ble::GattSpec linkSpec() {
    ble::GattSpec s;
    s.write_uuid = ble::normalizeUuid(prisma::kDataToMachine);
    s.notify_uuid = ble::normalizeUuid(prisma::kDataFromMachine);
    s.side_write_uuid = ble::normalizeUuid(prisma::kCreditsToMachine);
    s.side_notify_uuid = ble::normalizeUuid(prisma::kCreditsFromMachine);
    return s;
}

}  // namespace

/// One connection: the bytes the link delivers, queued for the reader's
/// thread (callbacks arrive on the backend's), and the session they feed.
struct PrismaBleReader::Conn {
    struct Q {
        std::mutex m;
        std::condition_variable cv;
        std::deque<std::pair<bool, prisma::Bytes>> items;   // true: credits
        bool dropped = false;
    };
    std::shared_ptr<Q> q = std::make_shared<Q>();
    std::unique_ptr<ble::ILink> link;
    std::unique_ptr<prisma::Session> s;
    std::set<uint32_t> waiting;
    std::map<uint32_t, prisma::Message> replies;
    std::string error;
    bool lost = false;

    bool flush() {
        auto o = s->take();
        for (const auto& c : o.credits) {
            const auto w = link->writeSide(c, true);
            if (!w.ok) {
                error = "a credit write failed: " + w.error;
                lost = true;
                return false;
            }
        }
        for (const auto& d : o.data) {
            const auto w = link->write(d, false);
            if (!w.ok) {
                error = "a write failed: " + w.error;
                lost = true;
                return false;
            }
        }
        return true;
    }

    /// Waits up to `ms` for what the link brings, feeds it in, writes what
    /// may go. False once the link is gone.
    bool pump(int ms) {
        std::deque<std::pair<bool, prisma::Bytes>> got;
        bool dropped = false;
        {
            std::unique_lock<std::mutex> lk(q->m);
            q->cv.wait_for(lk, std::chrono::milliseconds(std::max(1, ms)),
                           [&] { return !q->items.empty() || q->dropped; });
            got.swap(q->items);
            dropped = q->dropped;
        }
        for (auto& [credits, b] : got) {
            if (credits) s->onCredits(b);
            else s->onData(b);
        }
        if (!flush()) return false;
        if (dropped) {
            lost = true;
            if (error.empty()) error = "the link dropped";
            return false;
        }
        return true;
    }

    void close() {
        if (link) link->close();
    }
};

const char* PrismaBleReader::stateCode(PairState s) {
    switch (s) {
        case PairState::Idle: return "idle";
        case PairState::Scanning: return "scanning";
        case PairState::Bonding: return "bonding";
        case PairState::Connecting: return "connecting";
        case PairState::NeedCode: return "need_code";
        case PairState::Registering: return "registering";
        case PairState::Paired: return "paired";
        case PairState::NotFound: return "not_found";
        case PairState::RadioOff: return "radio_off";
        case PairState::Unsupported: return "unsupported";
        case PairState::CodeRefused: return "code_refused";
        case PairState::KeyRefused: return "key_refused";
        case PairState::TimedOut: return "timeout";
        case PairState::Failed: return "failed";
        case PairState::Cancelled: return "cancelled";
    }
    return "failed";
}

const char* PrismaBleReader::linkCode(LinkState s) {
    switch (s) {
        case LinkState::Off: return "off";
        case LinkState::Looking: return "looking";
        case LinkState::Connecting: return "connecting";
        case LinkState::Connected: return "connected";
        case LinkState::Away: return "away";
        case LinkState::RadioOff: return "radio_off";
        case LinkState::PairAgain: return "pair_again";
    }
    return "off";
}

PrismaBleReader::PrismaBleReader(std::string data_dir, std::string address,
                                 std::shared_ptr<ble::ITransport> transport, Timeouts t)
    : data_dir_(std::move(data_dir)), address_(ble::lower(std::move(address))), transport_(std::move(transport)),
      t_(t), store_(data_dir_), live_(std::make_shared<PrismaLiveStats>()) {}

PrismaBleReader::~PrismaBleReader() { stop(); }

std::shared_ptr<ble::ITransport> PrismaBleReader::transport() {
    if (!transport_) transport_ = ble::makeHostTransport(kTag);
    return transport_;
}

bool PrismaBleReader::paired() const {
    const auto st = store_.load();
    return st.paired.has_value() && !st.paired->key_pem.empty();
}

std::optional<PrismaStore::Paired> PrismaBleReader::pairedMachine() const { return store_.load().paired; }

void PrismaBleReader::setNightListener(std::function<void(const Json::Value&)> f) {
    std::lock_guard<std::mutex> lk(mtx_);
    on_night_ = std::move(f);
}

void PrismaBleReader::setTherapyListener(std::function<void(prisma::Therapy)> f) {
    std::lock_guard<std::mutex> lk(mtx_);
    on_therapy_ = std::move(f);
}

bool PrismaBleReader::radioReady(std::string* why) {
    auto t = transport();
    if (!t || !t->available()) {
        *why = "no Bluetooth adapter on this computer";
        return false;
    }
    const auto r = t->radio(true);
    if (r.state == ble::Radio::Ready) return true;
    *why = r.detail.empty() ? "this computer's Bluetooth is off" : r.detail;
    return false;
}

std::optional<ble::Device> PrismaBleReader::find(bool any, int timeout_ms) {
    auto t = transport();
    std::string want = address_;
    if (want.empty() && !any) {
        if (const auto p = store_.load().paired) want = ble::lower(p->address);
    }
    auto match = [&](const ble::Device& d) {
        if (!want.empty()) return ble::lower(d.address) == want;
        return prisma::isPrismaName(d.name);
    };
    auto found = t->discover(match, timeout_ms);
    if (found.device) return found.device;
    if (!found.started) std::cerr << kTag << "the scan did not start: " << found.error << std::endl;
    return std::nullopt;
}

std::unique_ptr<PrismaBleReader::Conn> PrismaBleReader::open(const ble::Device& dev, const prisma::PrismaKey& key,
                                                             std::string* why, ble::LinkError* err,
                                                             int bond_in_link_ms) {
    auto c = std::make_unique<Conn>();
    auto q = c->q;
    ble::LinkHandlers h;
    h.notify = [q](const std::vector<uint8_t>& v) {
        std::lock_guard<std::mutex> lk(q->m);
        q->items.emplace_back(false, v);
        q->cv.notify_all();
    };
    h.side_notify = [q](const std::vector<uint8_t>& v) {
        std::lock_guard<std::mutex> lk(q->m);
        q->items.emplace_back(true, v);
        q->cv.notify_all();
    };
    h.disconnected = [q] {
        std::lock_guard<std::mutex> lk(q->m);
        q->dropped = true;
        q->cv.notify_all();
    };
    ble::ConnectOptions o;
    o.bond_in_link_ms = bond_in_link_ms;
    auto r = transport()->connect(dev, linkSpec(), h, o);
    if (!r.link) {
        *why = r.detail;
        *err = r.error;
        return nullptr;
    }
    c->link = std::move(r.link);
    const size_t piece = c->link->mtu() > 3 ? c->link->mtu() - 3u : 20u;
    c->s = std::make_unique<prisma::Session>(key, piece);
    c->s->begin();
    if (!c->flush()) {
        *why = c->error;
        *err = ble::LinkError::Connect;
        c->close();
        return nullptr;
    }
    return c;
}

bool PrismaBleReader::interrupted() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return quit_ || cancel_ || (pair_requested_ && !pair_running_);
}

template <typename Done>
bool PrismaBleReader::until(Conn& c, int ms, Done done, const std::string& serial) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (interrupted()) return false;
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        const bool up = c.pump(static_cast<int>(std::min<long long>(left, kSlice)));
        for (const auto& m : c.s->takeMessages()) dispatch(c, m, serial);
        if (!up) return done();
    }
    return true;
}

std::optional<prisma::Message> PrismaBleReader::ask(Conn& c, const std::string& name, int ms,
                                                    const std::string& serial) {
    const auto mid = c.s->request(name);
    if (!mid) return std::nullopt;
    c.waiting.insert(*mid);
    if (!c.flush()) return std::nullopt;
    until(c, ms, [&] { return c.replies.count(*mid) > 0; }, serial);
    c.waiting.erase(*mid);
    auto it = c.replies.find(*mid);
    if (it == c.replies.end()) return std::nullopt;
    auto m = std::move(it->second);
    c.replies.erase(it);
    return m;
}

// ── what the machine says ──────────────────────────────────────────────────

void PrismaBleReader::dispatch(Conn& c, const prisma::Message& m, const std::string& serial) {
    if (m.name == "ack") return;
    const long long now = nowS();
    {
        std::lock_guard<std::mutex> lk(mtx_);
        link_.last_heard = now;
    }
    // An answer to one of ours reuses our id (a nack too).
    if (c.waiting.count(m.mid)) c.replies[m.mid] = m;
    if (serial.empty()) return;   // nothing is recorded before the machine said who it is

    if (m.name == "onlinevalues_set") {
        const auto v = prisma::parseOnlineValues(m.text());
        if (!v) return;
        live_->values(*v);
        // The line comes only while the blower runs; a link made mid-run
        // has not heard therapy start.
        if (therapy_ != prisma::Therapy::Idle) {
            if (!run_start_) openRun(serial, now);
            run_last_ = now;
            store_.runSample(serial, run_start_, PrismaStore::Sample{now, *v});
        }
        return;
    }
    if (m.name == "therapy_set") {
        const auto t = prisma::parseTherapy(m.text());
        if (t == prisma::Therapy::Unknown || t == therapy_) return;
        // Amendment A: the stop is the read's moment (the machine goes to
        // standby and drops Bluetooth soon after). Done by the link loop
        // right after this message, on this link.
        if (t == prisma::Therapy::Idle && therapy_ == prisma::Therapy::On) stop_pull_due_ = true;
        therapy_ = t;
        live_->therapy(t);
        std::function<void(prisma::Therapy)> cb;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            link_.therapy = prisma::therapyName(t);
            cb = on_therapy_;
        }
        if (t == prisma::Therapy::On && !run_start_) openRun(serial, now);
        if (t == prisma::Therapy::Idle && run_start_) closeRun(serial, now, "therapy_off");
        if (cb) cb(t);
        return;
    }
    if (m.name == "configuration_set") {
        const std::string fw = prisma::firmwareOf(prisma::trimPadding(m.payload));
        if (!fw.empty()) store_.noteFirmware(serial, fw, now);
    }
}

void PrismaBleReader::openRun(const std::string& serial, long long at) {
    run_start_ = at;
    run_last_ = at;
    store_.runStarted(serial, at);
    std::cout << kTag << "therapy run started" << std::endl;
}

void PrismaBleReader::closeRun(const std::string& serial, long long at, const std::string& by) {
    if (!run_start_) return;
    const long long start = run_start_;
    store_.runEnded(serial, start, at, by);
    run_start_ = 0;
    run_last_ = 0;
    std::cout << kTag << "therapy run ended (" << by << "), " << (at - start) << " s" << std::endl;
    rebuildNight(serial, PrismaStore::sleepDay(start));
}

void PrismaBleReader::rebuildNight(const std::string& serial, const std::string& sleep_day) {
    const auto night = prisma_night::summarize(serial, sleep_day, store_.runs(serial, sleep_day), nowS(),
                                               store_.statistics(serial, sleep_day));
    if (night.isNull()) return;
    if (!store_.writeNight(serial, night)) {
        std::cerr << kTag << "could not write the night of " << sleep_day << std::endl;
        return;
    }
    std::function<void(const Json::Value&)> cb;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        cb = on_night_;
    }
    if (cb) cb(night);
}

// ── pairing ────────────────────────────────────────────────────────────────

void PrismaBleReader::setPair(PairState s, const std::string& error) {
    std::lock_guard<std::mutex> lk(mtx_);
    pair_.state = s;
    pair_.error = error;
    cv_.notify_all();
}

void PrismaBleReader::setLink(LinkState s, const std::string& detail) {
    std::lock_guard<std::mutex> lk(mtx_);
    link_.state = s;
    link_.detail = detail;
    if (s != LinkState::Connected) {
        link_.connected_since = 0;
        link_.therapy = "unknown";
    }
}

bool PrismaBleReader::pairStart() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (pair_requested_ || pair_running_) return false;
        pair_requested_ = true;
        cancel_ = false;
        code_.reset();
        pair_ = PairStatus{};
        pair_.state = PairState::Scanning;
        cv_.notify_all();
    }
    ensureThread();
    return true;
}

bool PrismaBleReader::pairCode(const std::string& code) {
    if (code.size() != 4 || !std::all_of(code.begin(), code.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    std::lock_guard<std::mutex> lk(mtx_);
    if (pair_.state != PairState::NeedCode || code_) return false;
    code_ = code;
    cv_.notify_all();
    return true;
}

void PrismaBleReader::pairCancel() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!pair_requested_ && !pair_running_) return;
    cancel_ = true;
    cv_.notify_all();
}

bool PrismaBleReader::pairing() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return pair_requested_ || pair_running_;
}

PrismaBleReader::PairStatus PrismaBleReader::pairStatus() const {
    std::lock_guard<std::mutex> lk(mtx_);
    PairStatus s = pair_;
    if (s.state == PairState::NeedCode) {
        const auto left =
            std::chrono::duration_cast<std::chrono::seconds>(code_deadline_ - std::chrono::steady_clock::now());
        s.seconds_left = static_cast<int>(std::max<long long>(0, left.count()));
    }
    return s;
}

void PrismaBleReader::doPair() {
    auto cancelled = [&] {
        std::lock_guard<std::mutex> lk(mtx_);
        return cancel_ || quit_;
    };
    std::string why;
    if (!radioReady(&why)) {
        std::cerr << kTag << "pairing: " << why << std::endl;
        setPair(PairState::RadioOff, why);
        return;
    }
    std::cout << kTag << "pairing: looking for a prisma (Bluetooth on at the machine)" << std::endl;
    auto dev = find(true, t_.scan_ms);
    if (cancelled()) return setPair(PairState::Cancelled);
    if (!dev) return setPair(PairState::NotFound, "no prisma was advertising");
    {
        std::lock_guard<std::mutex> lk(mtx_);
        pair_.machine_name = dev->name;
        pair_.state = PairState::Bonding;
    }
    std::cout << kTag << "pairing with " << dev->name << " (" << dev->address << ")" << std::endl;

    // Amendment A: the OS bond (Just Works, no code at this step) is made
    // INSIDE the connection that then carries the machine's code and the key.
    // A bond made on its own link first, which then closed, the machine drops
    // (proven on Windows 2026-12-01: only the in-link bond held).
    auto key = prisma::PrismaKey::generate();
    if (!key) return setPair(PairState::Failed, "could not make a key");

    std::unique_ptr<Conn> c;
    for (int attempt = 0; attempt < 3 && !c; ++attempt) {
        ble::LinkError err = ble::LinkError::None;
        c = open(*dev, *key, &why, &err, t_.pair_ms);
        if (c) setPair(PairState::Connecting);
        if (cancelled()) {
            if (c) c->close();
            return setPair(PairState::Cancelled);
        }
        if (!c && err == ble::LinkError::Notify && transport()->bonded(*dev).value_or(false)) {
            // An OS bond the machine no longer holds (it drops one whose
            // link closed before the code): let it go, the next attempt
            // bonds again inside its link.
            std::cerr << kTag << "pairing: the machine refused this computer's old bond; removing it" << std::endl;
            transport()->unpair(*dev);
        }
        if (!c) {
            std::cerr << kTag << "pairing: connect attempt " << (attempt + 1) << " failed (" << why << ")" << std::endl;
            waitOrWake(2000);
        }
    }
    if (!c) return setPair(PairState::Failed, "could not connect: " + why);

    const std::string none;
    if (!until(*c, t_.machine_ms, [&] { return c->s->machineSpoke(); }, none)) {
        c->close();
        if (cancelled()) return setPair(PairState::Cancelled);
        return setPair(PairState::TimedOut, c->lost ? c->error : "the machine did not ask for its code");
    }

    if (c->s->step() == prisma::Session::Step::NeedCode) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            pair_.state = PairState::NeedCode;
            code_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(t_.code_ms);
            cv_.notify_all();
        }
        std::cout << kTag << "pairing: the machine shows a code; waiting for it" << std::endl;
        std::optional<std::string> code;
        until(
            *c, t_.code_ms,
            [&] {
                std::lock_guard<std::mutex> lk(mtx_);
                code = code_;
                return code.has_value();
            },
            none);
        if (!code) {
            c->close();
            if (cancelled()) return setPair(PairState::Cancelled);
            return setPair(PairState::TimedOut, c->lost ? c->error : "no code was typed in time");
        }
        c->s->code(*code);
        c->flush();
    }
    setPair(PairState::Registering);
    using Step = prisma::Session::Step;
    auto settled = [&] {
        const auto s = c->s->step();
        return s == Step::Ready || s == Step::CodeRefused || s == Step::KeyRefused;
    };
    until(*c, t_.answer_ms, settled, none);
    const auto step = c->s->step();
    if (step != Step::Ready) {
        c->close();
        if (cancelled()) return setPair(PairState::Cancelled);
        if (step == Step::CodeRefused) return setPair(PairState::CodeRefused, "the machine did not take the code");
        if (step == Step::KeyRefused)
            return setPair(PairState::KeyRefused, "the machine holds another reader's key");
        return setPair(PairState::TimedOut, c->lost ? c->error : "the machine did not answer the key");
    }

    // Who it is, and its firmware (SDD-085 3.5).
    std::string serial, firmware;
    prisma::Identity ident;
    if (auto id = ask(*c, "device_ident_get", t_.answer_ms, none); id && id->name != "nack") {
        ident = prisma::parseIdentity(id->text());
        serial = ident.serial;
    }
    if (auto cfg = ask(*c, "configuration_get", t_.answer_ms, none); cfg && cfg->name != "nack")
        firmware = prisma::firmwareOf(prisma::trimPadding(cfg->payload));
    c->close();

    auto st = store_.load();
    PrismaStore::Paired p;
    p.address = dev->address;
    p.name = dev->name;
    p.id = dev->id;
    p.paired_at = nowS();
    p.serial = serial;
    p.key_pem = key->pem();
    st.paired = p;
    PrismaStore::noteIdentity(st, ident);   // serial, types, model, article number
    if (!store_.save(st)) return setPair(PairState::Failed, "paired, but the pairing could not be saved");
    if (!serial.empty() && !firmware.empty()) store_.noteFirmware(serial, firmware, nowS());
    {
        std::lock_guard<std::mutex> lk(mtx_);
        pair_again_ = false;
    }
    health::model().deviceHeard("prisma_ble", serial.empty() ? std::string("prisma_ble") : serial, firmware);
    std::cout << kTag << "paired with " << dev->name << std::endl;
    setPair(PairState::Paired);
}

// ── the link ───────────────────────────────────────────────────────────────

void PrismaBleReader::ensureThread() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (thread_started_) return;
    thread_started_ = true;
    quit_ = false;
    thread_ = std::thread([this] { run(); });
}

void PrismaBleReader::start() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        linking_ = true;
        wake_ = true;
        cv_.notify_all();
    }
    ensureThread();
}

void PrismaBleReader::stop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        quit_ = true;
        cancel_ = true;
        cv_.notify_all();
    }
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lk(mtx_);
    thread_started_ = false;
    quit_ = false;
    cancel_ = false;
    pair_requested_ = false;
    pair_running_ = false;
}

void PrismaBleReader::waitOrWake(int ms) {
    std::unique_lock<std::mutex> lk(mtx_);
    cv_.wait_for(lk, std::chrono::milliseconds(ms),
                 [&] { return quit_ || wake_ || cancel_ || (pair_requested_ && !pair_running_); });
    wake_ = false;
}

void PrismaBleReader::run() {
    for (;;) {
        bool pair = false, go = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (quit_) break;
            if (pair_requested_) {
                pair_requested_ = false;
                pair_running_ = true;
                pair = true;
            }
            go = linking_ && !pair_again_;
        }
        if (pair) {
            setLink(LinkState::Off, "pairing");
            live_->connected(false);
            doPair();
            std::lock_guard<std::mutex> lk(mtx_);
            pair_running_ = false;
            cancel_ = false;
            code_.reset();
            continue;
        }
        if (!go || !paired()) {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!pair_again_) {
                    link_.state = LinkState::Off;
                    link_.detail = paired() ? "" : "not paired";
                }
            }
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait(lk, [&] { return quit_ || pair_requested_ || wake_; });
            wake_ = false;
            continue;
        }
        linkOnce();
        LinkState s;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            s = link_.state;
        }
        if (s == LinkState::PairAgain) continue;
        const bool quick = quick_retry_;
        quick_retry_ = false;
        waitOrWake(!quick && (s == LinkState::Away || s == LinkState::RadioOff) ? t_.not_found_ms
                                                                                 : t_.reconnect_ms);
    }
    live_->connected(false);
}

void PrismaBleReader::linkOnce() {
    const auto st = store_.load();
    if (!st.paired) return;
    const auto key = prisma::PrismaKey::fromPem(st.paired->key_pem);
    if (!key) {
        std::lock_guard<std::mutex> lk(mtx_);
        pair_again_ = true;
        link_.state = LinkState::PairAgain;
        link_.detail = "this reader's key is missing or unreadable: pair again";
        return;
    }
    std::string why;
    if (!radioReady(&why)) {
        setLink(LinkState::RadioOff, why);
        return;
    }
    const std::string health_id = st.paired->serial.empty() ? std::string("prisma_ble") : st.paired->serial;
    setLink(LinkState::Looking);
    auto dev = find(false, t_.scan_ms);
    if (interrupted()) return setLink(LinkState::Off);
    if (!dev && !st.paired->id.empty()) {
        // Amendment A: a prisma in standby stops advertising, yet a direct
        // connect to its bonded address still reaches it (2026-12-01).
        ble::Device d;
        d.id = st.paired->id;
        d.address = st.paired->address;
        d.name = st.paired->name;
        dev = d;
    }
    if (!dev) {
        health::model().deviceAway("prisma_ble", health_id);
        return setLink(LinkState::Away, st.paired->name + " was not advertising (off, out of range, or held by "
                                                          "another reader)");
    }
    setLink(LinkState::Connecting);
    ble::LinkError err = ble::LinkError::None;
    auto c = open(*dev, *key, &why, &err);
    if (!c) {
        std::cerr << kTag << "could not connect: " << why << std::endl;
        health::model().deviceAway("prisma_ble", health_id);
        // Amendment A: a machine in low power often gives a link without its
        // characteristics, or none, before a full one: try again soon.
        quick_retry_ = true;
        return setLink(LinkState::Away, err == ble::LinkError::Notify
                                             ? "the machine refused the subscription (" + why + ")"
                                             : "could not connect: " + why);
    }
    // Amendment A: the first link to a machine in low power is often a weak
    // one (20-byte writes) that drops within seconds, while a full one
    // (125-byte writes) holds all night. A weak link is let go and made
    // again, a few times; then whatever comes is taken.
    if (const uint16_t mtu = c->link->mtu(); mtu > 0 && mtu < kFullLinkMtu && weak_links_ < kWeakLinksRefused) {
        ++weak_links_;
        c->close();
        quick_retry_ = true;
        std::cerr << kTag << "a weak link (ATT MTU " << mtu << "): making it again" << std::endl;
        return setLink(LinkState::Away, "a weak link (ATT MTU " + std::to_string(mtu) + "); trying again");
    }
    weak_links_ = 0;

    // The machine opens; the bond known means no code, and the key it was
    // paired with is sent again.
    const std::string none;
    using Step = prisma::Session::Step;
    until(*c, t_.machine_ms, [&] { return c->s->machineSpoke(); }, none);
    if (c->s->step() == Step::WaitingForMachine) {
        c->close();
        return setLink(LinkState::Away, c->lost ? c->error : "the machine did not open the link");
    }
    if (c->s->step() == Step::NeedCode) {
        c->close();
        std::cerr << kTag << "the machine asks for a code again: its pairing is gone, pair again" << std::endl;
        std::lock_guard<std::mutex> lk(mtx_);
        pair_again_ = true;
        link_.state = LinkState::PairAgain;
        link_.detail = "the machine asked for a new code: pair again";
        return;
    }
    until(*c, t_.answer_ms, [&] { return c->s->step() != Step::SentKey; }, none);
    if (c->s->step() == Step::KeyRefused) {
        c->close();
        std::cerr << kTag << "the machine refused this reader's key: pair again" << std::endl;
        std::lock_guard<std::mutex> lk(mtx_);
        pair_again_ = true;
        link_.state = LinkState::PairAgain;
        link_.detail = "the machine refused this reader's key: pair again";
        return;
    }
    if (c->s->step() != Step::Ready) {
        c->close();
        return setLink(LinkState::Away, c->lost ? c->error : "the machine did not answer the key");
    }

    // Who it is (a swapped machine under the same bond shows here), its
    // therapy state and its firmware.
    std::string serial = st.paired->serial;
    std::string firmware;
    if (auto id = ask(*c, "device_ident_get", t_.answer_ms, none); id && id->name != "nack") {
        const auto ident = prisma::parseIdentity(id->text());
        if (!ident.serial.empty()) {
            auto now = store_.load();
            const auto it = now.machines.find(ident.serial);
            // A swapped machine under the same bond, or one paired before its
            // model was read from its types: write what the answer says.
            const bool unnamed = it == now.machines.end() || it->second.model_name.empty();
            if (ident.serial != serial || (unnamed && !ident.model_name.empty())) {
                serial = ident.serial;
                if (now.paired) now.paired->serial = serial;
                PrismaStore::noteIdentity(now, ident);
                store_.save(now);
            }
        }
    }
    if (serial.empty()) serial = "unknown";
    {
        std::lock_guard<std::mutex> lk(mtx_);
        link_.state = LinkState::Connected;
        link_.detail.clear();
        link_.connected_since = nowS();
    }
    live_->connected(true);
    therapy_ = prisma::Therapy::Unknown;
    if (auto th = ask(*c, "therapy_get", t_.answer_ms, serial); th && th->name != "nack") {
        // dispatch already took it in (therapy_set under our id)
    }
    if (auto cfg = ask(*c, "configuration_get", t_.answer_ms, serial); cfg && cfg->name != "nack") {
        firmware = prisma::firmwareOf(prisma::trimPadding(cfg->payload));
        if (!firmware.empty()) store_.noteFirmware(serial, firmware, nowS());
    }
    health::model().deviceHeard("prisma_ble", serial, firmware);
    std::cout << kTag << "connected to " << st.paired->name << " (therapy " << prisma::therapyName(therapy_) << ")"
              << std::endl;

    // Held until it drops, a pairing is asked for, or the reader stops.
    while (!interrupted()) {
        if (!c->pump(kSlice)) {
            for (const auto& m : c->s->takeMessages()) dispatch(*c, m, serial);
            break;
        }
        for (const auto& m : c->s->takeMessages()) dispatch(*c, m, serial);
        // D2: never while therapy runs, nor while its state is not known: the
        // machine refuses sd2cloud during therapy (nack, 2026-12-01).
        // Amendment A: the stop asks by itself.
        if ((read_requested_.load() || stop_pull_due_.load()) && therapy_ == prisma::Therapy::Idle)
            doRead(*c, serial);
        if (c->lost) break;
    }
    const bool lost = c->lost;
    const std::string err_text = c->error;
    c->close();
    // Amendment A: the link went during therapy, so its stop will not be
    // heard here. The bundle stays on the machine (read 10 min after a stop
    // once): the next link that finds it idle reads it, never during therapy.
    if (lost && therapy_ == prisma::Therapy::On) stop_pull_due_ = true;
    if (lost) quick_retry_ = true;
    if (run_start_) closeRun(serial, run_last_ ? run_last_ : nowS(), "link_lost");
    therapy_ = prisma::Therapy::Unknown;
    live_->connected(false);
    if (lost) {
        std::cout << kTag << "the link dropped (" << err_text << ")" << std::endl;
        setLink(LinkState::Away, err_text);
    } else {
        setLink(LinkState::Off);
    }
}

// ── the after-night read ───────────────────────────────────────────────────

bool PrismaBleReader::requestRead(const std::string& why) {
    if (!paired()) return false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (pair_requested_ || pair_running_) return false;
        read_why_ = why;
        wake_ = true;
        cv_.notify_all();
    }
    read_requested_ = true;
    std::cout << kTag << "a read is asked for (" << why << ")" << std::endl;
    return true;
}

std::optional<PrismaBleReader::ReadResult> PrismaBleReader::lastRead() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return last_read_;
}

void PrismaBleReader::doRead(Conn& c, const std::string& serial) {
    reading_ = true;
    read_requested_ = false;
    const bool at_stop = stop_pull_due_.exchange(false);
    if (at_stop) std::cout << kTag << "therapy stopped: reading the night's bundle now" << std::endl;
    ReadResult r;
    r.at = nowS();
    std::vector<std::string> errors;
    // D1: the bundle (configuration and per-day statistics), the
    // configuration, the two duration counters and the log's info, kept as
    // they came for later decoding. Amendment A: the bundle and the counters
    // first, they are what the stop is read for before the machine sleeps.
    const std::pair<const char*, int> reads[] = {
        {"sd2cloud_get", t_.bundle_ms},
        {"statistic_durations_get", t_.answer_ms},
        {"configuration_get", t_.answer_ms},
        {"device_log_info_get", t_.answer_ms},
        // Parser SDD-015 W6: the machine's own clock, so the night's files
        // carry its wall time (the only place the machine states it).
        {"base_datetime_get", t_.answer_ms},
    };
    bool storage_failed = false;
    bool refused_bundle = false;
    for (const auto& [name, ms] : reads) {
        if (c.lost || interrupted()) break;
        auto m = ask(c, name, ms, serial);
        if (!m) {
            errors.push_back(std::string("no answer to ") + name);
            continue;
        }
        if (m->name == "nack") {
            errors.push_back(std::string("the machine refused ") + name);
            // It serves the bundle only when idle: a refusal means therapy
            // runs after all, and the next stop reads it (no retry before).
            if (std::string(name) == "sd2cloud_get") {
                errors.back() += " (therapy running?); it is read again at the stop";
                refused_bundle = true;
            }
            continue;
        }
        if (!m->crc_ok) errors.push_back(std::string("a damaged frame in ") + m->name);
        if (store_.writeRaw(serial, m->name, m->payload, r.at).empty()) {
            storage_failed = true;
            errors.push_back(std::string("could not store ") + m->name);
            continue;
        }
        ++r.files;
        if (m->name == "sd2cloud_set") {
            // Amendment A: the machine's own days, provisional, beside the
            // raw bundle; each day's night is written again with them.
            if (const auto b = prisma_stats::decode(prisma::trimPadding(m->payload))) {
                for (const auto& d : b->days) {
                    if (d.sleep_day.empty()) continue;
                    if (!store_.writeStatistics(serial, d.sleep_day, prisma_stats::toJson(d))) continue;
                    rebuildNight(serial, d.sleep_day);
                }
            } else {
                errors.push_back("the bundle's statistics could not be read");
            }
        }
        if (m->name == "configuration_set") {
            const std::string fw = prisma::firmwareOf(prisma::trimPadding(m->payload));
            if (!fw.empty()) store_.noteFirmware(serial, fw, r.at);
        }
    }
    r.ok = errors.empty() && r.files == static_cast<int>(std::size(reads));
    r.code = r.ok              ? "ok"
             : c.lost          ? "link_lost"
             : storage_failed  ? "storage"
             : refused_bundle  ? "in_therapy"
                               : "protocol";
    // The stop's read lost with its link: the next link (the machine woken)
    // does it, without anyone asking again.
    if (at_stop && c.lost && r.files == 0) stop_pull_due_ = true;
    if (!r.ok) {
        if (c.lost && std::find(errors.begin(), errors.end(), c.error) == errors.end()) errors.push_back(c.error);
        for (size_t i = 0; i < errors.size(); ++i) r.error += (i ? "; " : "") + errors[i];
    }
    auto st = store_.load();
    auto& m = st.machines[serial];
    m.serial = serial;
    m.last_attempt_at = r.at;
    m.last_files = r.files;
    m.last_error = r.error;
    if (r.ok) m.last_read_at = r.at;
    store_.save(st);
    {
        std::lock_guard<std::mutex> lk(mtx_);
        last_read_ = r;
    }
    reading_ = false;
    if (r.ok) std::cout << kTag << "read: " << r.files << " answers stored" << std::endl;
    else std::cerr << kTag << "read: " << r.error << std::endl;
}

PrismaBleReader::LinkStatus PrismaBleReader::linkStatus() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return link_;
}

bool PrismaBleReader::forget() {
    const bool was_linking = [&] {
        std::lock_guard<std::mutex> lk(mtx_);
        return linking_;
    }();
    stop();
    bool removed = false;
    auto st = store_.load();
    if (st.paired) {
        if (auto t = transport()) {
            ble::Device d;
            d.id = st.paired->id;
            d.address = st.paired->address;
            d.name = st.paired->name;
            removed = t->unpair(d);
        }
        st.paired.reset();
        store_.save(st);
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        pair_again_ = false;
        pair_ = PairStatus{};
        link_ = LinkStatus{};
        last_read_.reset();
    }
    read_requested_ = false;
    stop_pull_due_ = false;
    if (was_linking) start();
    return removed;
}

}  // namespace hms_cpap
