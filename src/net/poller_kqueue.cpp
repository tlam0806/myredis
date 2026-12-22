#include "net/poller.hpp"

#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <system_error>

namespace myredis::net {
namespace {

constexpr int kMaxBatch = 256;

// wake() uses a user event: not tied to any fd, triggered by another thread
// with NOTE_TRIGGER. Its ident lives apart from the fds' (a kevent is keyed by
// ident and filter), so 0 can't clash with fd 0. EV_CLEAR: once reported it
// resets, and triggers made before the next wait() give one event.
constexpr uintptr_t kWakeIdent = 0;

[[noreturn]] void fail(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

}  // namespace

Poller::Poller() : fd_(::kqueue()) {
    if (fd_ < 0) fail("kqueue");
    struct kevent change;
    EV_SET(&change, kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(fd_, &change, 1, nullptr, 0, nullptr) < 0) {
        ::close(fd_);
        fail("kevent(user)");
    }
}

Poller::~Poller() { ::close(fd_); }

// kqueue has one filter per direction, so each has its own mode: read is
// level-triggered, write is edge-triggered (EV_CLEAR).
void Poller::add(int fd) {
    struct kevent changes[2];
    EV_SET(&changes[0], fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    EV_SET(&changes[1], fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(fd_, changes, 2, nullptr, 0, nullptr) < 0) fail("kevent(add)");
}

void Poller::stop_reading(int fd) {
    // Disabled, not deleted: remove() stops at its first error, so a missing
    // read filter would make it leave the write filter behind.
    struct kevent change;
    EV_SET(&change, fd, EVFILT_READ, EV_DISABLE, 0, 0, nullptr);
    if (::kevent(fd_, &change, 1, nullptr, 0, nullptr) < 0) fail("kevent(stop_reading)");
}

void Poller::remove(int fd) {
    struct kevent changes[2];
    EV_SET(&changes[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    EV_SET(&changes[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    // Errors are ignored: close() also drops the filters, so there is nothing
    // useful to do if they are already gone.
    (void)::kevent(fd_, changes, 2, nullptr, 0, nullptr);
}

void Poller::wake() {
    struct kevent change;
    EV_SET(&change, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    if (::kevent(fd_, &change, 1, nullptr, 0, nullptr) < 0) fail("kevent(trigger)");
}

int Poller::wait(std::span<Event> out, int timeout_ms) {
    if (out.empty()) return 0;
    struct kevent evs[kMaxBatch];
    const int cap = static_cast<int>(std::min<std::size_t>(out.size(), kMaxBatch));

    timespec ts{};
    timespec* tsp = nullptr;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1'000'000L;
        tsp = &ts;
    }

    const int n = ::kevent(fd_, nullptr, 0, evs, cap, tsp);
    if (n < 0) {
        if (errno == EINTR) return 0;
        fail("kevent(wait)");
    }
    for (int i = 0; i < n; ++i) {
        const struct kevent& k = evs[i];
        if (k.filter == EVFILT_USER) {
            out[i] = Event{.fd = -1, .woken = true};
            continue;
        }
        // EV_EOF on the read filter is reported as readable: read() returns 0
        // and the caller closes the connection.
        out[i] = Event{
            .fd = static_cast<int>(k.ident),
            .readable = k.filter == EVFILT_READ,
            .writable = k.filter == EVFILT_WRITE,
            .error = (k.flags & EV_ERROR) != 0,
        };
    }
    return n;
}

}  // namespace myredis::net
