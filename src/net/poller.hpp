#pragma once

#include <span>

namespace myredis::net {

struct Event {
    int fd = -1;
    bool readable = false;  // data available, or peer closed (read() will return 0)
    bool writable = false;
    bool error = false;
    // Not a socket event: another thread called wake(). fd is -1.
    bool woken = false;
};

// Thin wrapper over the OS readiness API: epoll on Linux, kqueue on macOS.
// The backend is chosen at compile time (one .cpp per platform), so there is
// no virtual dispatch on the hot path.
//
// Read is level-triggered: reported on every wait() while there is data or the
// peer has closed. Write is edge-triggered: reported once after add(), then
// when a full socket gets room again. epoll may also report it once more when
// the peer closes, so a writable event doesn't mean the socket was full before.
//
// Read and write readiness are separate events, so the same fd may appear
// twice in one wait() result. Callers must handle that.
class Poller {
public:
    Poller();
    ~Poller();
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    // Watches both directions.
    void add(int fd);
    // No more readable events for this fd; writable ones still come. For a
    // connection that takes no more input but still has replies to send. It
    // can't be undone. Call it only on an fd that is added.
    void stop_reading(int fd);
    // No more events. Removing an open fd that was already removed does nothing.
    void remove(int fd);

    // Any thread: make the current or the next wait() return, with an Event
    // whose `woken` is set. Wakes that come before that wait() aren't lost:
    // the kernel keeps them, and several of them give a single event.
    void wake();

    // Blocks for up to timeout_ms (-1 = forever). Returns the number of
    // events written to `out` (0 on timeout or EINTR).
    int wait(std::span<Event> out, int timeout_ms);

private:
    int fd_ = -1;
    // epoll only; unused with kqueue.
    [[maybe_unused]] int wake_fd_ = -1;   // the eventfd behind wake()
    [[maybe_unused]] int write_fd_ = -1;  // a second epoll, for writable events
};

}  // namespace myredis::net
