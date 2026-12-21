#pragma once

#include <span>

namespace myredis::net {

struct Event {
    int fd = -1;
    bool readable = false;  // data available, or peer closed (read() will return 0)
    bool writable = false;
    bool error = false;
};

// Thin wrapper over the OS readiness API: epoll on Linux, kqueue on macOS.
// The backend is chosen at compile time (one .cpp per platform), so there is
// no virtual dispatch on the hot path.
//
// kqueue (macOS): read is level-triggered and toggled by want_read. Write is
// edge-triggered and always on, whatever want_write says: it is reported once
// after add(), then only when a full socket gets room again.
//
// Note: kqueue reports read and write readiness as separate events, so the
// same fd may appear twice in one wait() result. Callers must handle that.
class Poller {
public:
    Poller();
    ~Poller();
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    void add(int fd, bool want_read, bool want_write);
    void modify(int fd, bool want_read, bool want_write);
    void remove(int fd);

    // Blocks for up to timeout_ms (-1 = forever). Returns the number of
    // events written to `out` (0 on timeout or EINTR).
    int wait(std::span<Event> out, int timeout_ms);

private:
    int fd_ = -1;
};

}  // namespace myredis::net
