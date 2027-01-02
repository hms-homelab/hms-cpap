#pragma once

#include <chrono>
#include <optional>

/**
 * When to ask an O2 Ring for its files.
 *
 * A ring does not always list the recording the instant it goes off the
 * finger: the file can take several seconds to appear, and an O2Ring-S file
 * may be listed before it is whole. So when a session ends the ring's file is
 * marked as owed, and the ring is asked on each poll where it answers and is
 * off the finger, until an ask saves a new file or kMaxTries asks have been
 * made. Nothing waits and nothing sleeps: the next poll is the retry.
 *
 * The end of a session is only seen when the ring answers while it is worn.
 * If the link drops early in the night and the ring is not found again until
 * it is off the finger, no end is seen. So a ring that answers off the finger
 * after kLongAbsence or more without an answer is asked once too: a night it
 * recorded out of reach is read that morning, and a ring that was only away
 * has nothing new to download.
 */
class O2RingFileWatch {
public:
    /// How many asks one session's end buys before the file is given up on
    /// until the next session ends. At a poll every 30 s (O2RingWorker) they
    /// span two minutes.
    static constexpr int kMaxTries = 5;

    /// How long without an answer makes the next answer worth an ask.
    static constexpr std::chrono::minutes kLongAbsence{30};

    using Clock = std::chrono::steady_clock;

    /// Called once per poll with what the poll saw. True means the ring should
    /// be asked for its files now: a session has ended, its file is still
    /// owed, the ring answered, and it is off the finger.
    bool shouldCollect(bool active, bool reachable) { return shouldCollect(active, reachable, Clock::now()); }

    bool shouldCollect(bool active, bool reachable, Clock::time_point now) {
        if (active) {                 // on the finger: a session is under way
            was_active_ = true;
            away_since_.reset();
            return false;
        }
        if (!reachable) {             // no answer says nothing; keep waiting
            if (!away_since_) away_since_ = now;
            return false;
        }
        const bool back = away_since_ && now - *away_since_ >= kLongAbsence;
        away_since_.reset();
        if (was_active_) {            // the session has just ended
            was_active_ = false;
            owed_ = true;
            tries_ = 0;
            after_absence_ = false;
        } else if (back && !owed_) {  // back after a long time out of reach
            owed_ = true;
            tries_ = 0;
            after_absence_ = true;
        }
        if (!owed_) return false;
        if (tries_ >= kMaxTries) {    // asked enough; the next session starts over
            owed_ = false;
            return false;
        }
        ++tries_;
        return true;
    }

    /// What the ask found: a new file saved clears the debt.
    void collected(bool saved) {
        if (saved) owed_ = false;
    }

    /// The ask just made is the first since a session ended.
    bool firstTry() const { return tries_ == 1; }
    /// The asks under way are for a ring back after a long absence, not for
    /// a session seen to end.
    bool afterAbsence() const { return after_absence_; }
    int tries() const { return tries_; }
    bool owed() const { return owed_; }

private:
    bool was_active_ = false;
    bool owed_ = false;
    int tries_ = 0;
    bool after_absence_ = false;
    std::optional<Clock::time_point> away_since_;
};
