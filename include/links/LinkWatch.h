#pragma once
//
// Every live path's link, in one place: is it up, has it handed over all it
// holds, or did it fail, and why.
//
// A file that stopped growing means the night is over only if the link that
// brings the file was working. So each source (a Sleep Bridge, a card, a
// machine or a ring over Bluetooth, a Mule & Miner) says here, at its own
// events, one of:
//
//   up       it connected. What it holds is not known yet.
//   current  it is connected and everything it holds is here.
//   behind   it is connected and still holds something not sent.
//   fault    it dropped, stalled or did not answer, with the reason.
//   closed   the link was let go on purpose. No fault.
//
// Two things read it:
//
//   judge()   the one answer to "this stopped growing: is it over?". Ended
//             only when the source was current after the whole quiet time.
//   listen()  each change as an Event, for anything that wants to react to a
//             link that failed or came back.
//
// Nothing here runs on a clock or asks a source anything. Times are passed in.
//
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace hms_cpap::links {

using Clock = std::chrono::system_clock;

enum class State { Unknown, Up, Current, Behind, Fault, Closed };

enum class Fault {
    None,
    LinkLost,     // the connection dropped
    Stalled,      // connected, but what it must send stopped coming
    NoAnswer,     // asked, and it did not answer (off, out of range, not reachable)
    Incomplete,   // it answered, and the read did not finish
};

/// How a source holds what the machine writes, which decides what a time away
/// does to the quiet time.
enum class Holds {
    /// It sees the machine only while it runs (a bridge, a Bluetooth stream):
    /// what happened while it was away may never come, so the quiet time
    /// starts again when it is back.
    Stream,
    /// The file itself is read (a card, a folder): what happened while it did
    /// not answer shows at the next read.
    File,
};

enum class Quiet {
    Growing,    // not quiet long enough yet
    Unproven,   // quiet, but the source has not shown it had nothing to send
    Fault,      // quiet because the link failed
    Ended,      // quiet, with the link working all along: the machine stopped
};

inline const char* word(State s) {
    switch (s) {
        case State::Up:      return "up";
        case State::Current: return "current";
        case State::Behind:  return "behind";
        case State::Fault:   return "fault";
        case State::Closed:  return "closed";
        case State::Unknown: break;
    }
    return "unknown";
}

inline const char* word(Fault f) {
    switch (f) {
        case Fault::LinkLost:   return "link_lost";
        case Fault::Stalled:    return "stalled";
        case Fault::NoAnswer:   return "no_answer";
        case Fault::Incomplete: return "incomplete";
        case Fault::None:       break;
    }
    return "";
}

/// One change of a source's link.
struct Event {
    std::string       source;   // the live source's word (LiveState: sleep_bridge, as11_ble, ...)
    std::string       id;       // which one: a sender, a serial
    State             state{State::Unknown};
    State             before{State::Unknown};
    Fault             fault{Fault::None};   // set when state is Fault
    Clock::time_point at{};
    /// The link works again after a fault, which lasted this long.
    std::optional<std::chrono::seconds> recovered_after;
};

/// What is known of one source's link now.
struct Status {
    State             state{State::Unknown};
    Fault             fault{Fault::None};
    Clock::time_point since{};       // when the state last changed
    Clock::time_point connected{};   // when this connection began
    Clock::time_point proven{};      // when it last said it holds nothing
};

class LinkWatch {
public:
    using Listener = std::function<void(const Event&)>;

    void up(const std::string& source, const std::string& id, Clock::time_point now = Clock::now()) {
        set(source, id, State::Up, Fault::None, now);
    }
    void current(const std::string& source, const std::string& id,
                 Clock::time_point now = Clock::now()) {
        set(source, id, State::Current, Fault::None, now);
    }
    void behind(const std::string& source, const std::string& id,
                Clock::time_point now = Clock::now()) {
        set(source, id, State::Behind, Fault::None, now);
    }
    void fault(const std::string& source, const std::string& id, Fault why,
               Clock::time_point now = Clock::now()) {
        set(source, id, State::Fault, why, now);
    }
    /// Let go on purpose. A fault stays one: closing what has failed is no cure.
    void closed(const std::string& source, const std::string& id,
                Clock::time_point now = Clock::now()) {
        set(source, id, State::Closed, Fault::None, now);
    }

    void forget(const std::string& source, const std::string& id) {
        std::lock_guard<std::mutex> lk(mu_);
        all_.erase({source, id});
    }

    Status status(const std::string& source, const std::string& id) const {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = all_.find({source, id});
        return it == all_.end() ? Status{} : it->second;
    }

    /// What came from this source last grew at `last_growth`. Is `need` of
    /// quiet the machine having stopped?
    Quiet judge(const std::string& source, const std::string& id, Holds holds,
                Clock::time_point last_growth, Clock::time_point now,
                std::chrono::seconds need) const {
        if (now - last_growth < need) return Quiet::Growing;
        const Status s = status(source, id);
        if (s.state == State::Fault) return Quiet::Fault;
        if (s.state != State::Current) return Quiet::Unproven;
        const auto from = holds == Holds::Stream && s.connected > last_growth ? s.connected : last_growth;
        return s.proven - from >= need ? Quiet::Ended : Quiet::Unproven;
    }

    /// Told of every change, off the lock, on the thread that said it. It
    /// takes the event and returns.
    void listen(Listener l) {
        std::lock_guard<std::mutex> lk(mu_);
        listeners_.push_back(std::move(l));
    }

    /// Back to how a start finds it (tests, shutdown).
    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        all_.clear();
        listeners_.clear();
    }

private:
    void set(const std::string& source, const std::string& id, State state, Fault why,
             Clock::time_point now) {
        Event e;
        std::vector<Listener> tell;
        {
            std::lock_guard<std::mutex> lk(mu_);
            Status& s = all_[{source, id}];
            if (state == State::Closed && s.state == State::Fault) return;
            const bool was_connected =
                s.state == State::Up || s.state == State::Current || s.state == State::Behind;
            // `up` is always a new connection; the others are one when none was open.
            if (state == State::Up || (!was_connected && state != State::Fault && state != State::Closed))
                s.connected = now;
            if (state == State::Current) s.proven = now;
            if (s.state == state && s.fault == why) return;
            e.source = source;
            e.id     = id;
            e.state  = state;
            e.before = s.state;
            e.fault  = why;
            e.at     = now;
            if (s.state == State::Fault && state != State::Fault)
                e.recovered_after = std::chrono::duration_cast<std::chrono::seconds>(now - s.since);
            s.state = state;
            s.fault = why;
            s.since = now;
            tell    = listeners_;
        }
        for (const auto& l : tell) l(e);
    }

    mutable std::mutex mu_;
    std::map<std::pair<std::string, std::string>, Status> all_;
    std::vector<Listener> listeners_;
};

/// This process's links.
inline LinkWatch& watch() {
    static LinkWatch w;
    return w;
}

/// How long therapy is held on over a link that failed and has not come back.
inline constexpr std::chrono::seconds kHoldLimit{15 * 60};

/// Therapy held on across a fault, for a source whose machine says itself when
/// therapy ends: a lost link is not that word. Held until the machine is heard
/// again, or for kHoldLimit.
class TherapyHold {
public:
    void begin(const std::string& unit, Clock::time_point now = Clock::now()) {
        std::lock_guard<std::mutex> lk(mu_);
        held_.emplace(unit, now);   // the first fault counts, not each retry
    }
    bool held(const std::string& unit) const {
        std::lock_guard<std::mutex> lk(mu_);
        return held_.count(unit) != 0;
    }
    /// The machine was heard: no longer held. True when it was.
    bool release(const std::string& unit) {
        std::lock_guard<std::mutex> lk(mu_);
        return held_.erase(unit) != 0;
    }
    /// The units held for the limit or longer, no longer held.
    std::vector<std::string> expired(Clock::time_point now = Clock::now(),
                                     std::chrono::seconds limit = kHoldLimit) {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<std::string> out;
        for (auto it = held_.begin(); it != held_.end();) {
            if (now - it->second < limit) { ++it; continue; }
            out.push_back(it->first);
            it = held_.erase(it);
        }
        return out;
    }
    /// All of them, no longer held (a stop).
    std::vector<std::string> all() { return expired(Clock::time_point::max(), std::chrono::seconds(0)); }

private:
    mutable std::mutex mu_;
    std::map<std::string, Clock::time_point> held_;
};

}  // namespace hms_cpap::links
