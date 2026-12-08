#pragma once
//
// One heavy job at a time, across processes: a lock on a file.
//
// The local sleep model writing a night's summary takes every core a small
// computer has for a minute. Two at once do not take two minutes: on a
// Raspberry Pi Zero 2 W two summaries beside the service took twenty minutes
// each (2026-12-08), and the service, the one-shot `--local-model-night` and a
// second service on the same data folder each start their own. Whoever writes
// a summary holds this lock while it does; the next one waits its turn.
//
// The lock is the operating system's on an open file (flock, LockFileEx), so
// it is let go when its holder ends, however it ends: there is no stale lock
// to clean up, and the file itself may stay. Two holders in ONE process
// contend too, since each opens the file itself.
//
// A lock that cannot be made (a folder that is not writable) must not stop
// the work it guards: wait() then returns a holder of nothing, and tryTake()
// says it was taken.
//
#include <memory>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace hms_cpap {

class RunLock {
public:
    /// The lock on [path], waited for.
    static std::unique_ptr<RunLock> wait(const std::string& path) { return take(path, true); }

    /// The lock on [path] if nobody holds it, else null.
    static std::unique_ptr<RunLock> tryTake(const std::string& path) { return take(path, false); }

    ~RunLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            OVERLAPPED o{};
            UnlockFileEx(handle_, 0, 1, 0, &o);
            CloseHandle(handle_);
        }
#else
        if (fd_ >= 0) {
            flock(fd_, LOCK_UN);
            close(fd_);
        }
#endif
    }

    RunLock(const RunLock&) = delete;
    RunLock& operator=(const RunLock&) = delete;

    /// False for the holder of nothing wait() returns when the file could not
    /// be opened.
    bool held() const {
#ifdef _WIN32
        return handle_ != INVALID_HANDLE_VALUE;
#else
        return fd_ >= 0;
#endif
    }

private:
    RunLock() = default;

    static std::unique_ptr<RunLock> take(const std::string& path, bool waits) {
        std::unique_ptr<RunLock> lock(new RunLock());
#ifdef _WIN32
        // The path is UTF-8 (a user folder may carry any name).
        const int n = MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
        std::wstring wide(static_cast<size_t>(n > 0 ? n : 0), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), wide.data(), n);
        lock->handle_ = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lock->handle_ == INVALID_HANDLE_VALUE) return lock;   // no file, no gate
        OVERLAPPED o{};
        const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | (waits ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
        if (!LockFileEx(lock->handle_, flags, 0, 1, 0, &o)) {
            CloseHandle(lock->handle_);
            lock->handle_ = INVALID_HANDLE_VALUE;
            return waits ? std::move(lock) : nullptr;
        }
#else
        lock->fd_ = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (lock->fd_ < 0) return lock;                           // no file, no gate
        if (flock(lock->fd_, LOCK_EX | (waits ? 0 : LOCK_NB)) != 0) {
            close(lock->fd_);
            lock->fd_ = -1;
            return waits ? std::move(lock) : nullptr;
        }
#endif
        return lock;
    }

#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

/// The file every writer of a night's summary on this install locks.
inline std::string summaryRunLockPath(const std::string& data_dir) {
    return data_dir + "/local-model.lock";
}

/// A computer where a summary and a card's backlog must not run together:
/// 32-bit ARM, which here is a Raspberry Pi Zero or an older Pi. Both take
/// every core for minutes, and together they starve the sync that is reading
/// tonight.
inline constexpr bool kOneHeavyJobAtATime =
#if defined(__arm__) && !defined(__aarch64__)
    true;
#else
    false;
#endif

}  // namespace hms_cpap
