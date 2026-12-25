#include "net/poller.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <system_error>

namespace myredis::net {
namespace {

constexpr int kMaxBatch = 256;

[[noreturn]] void fail(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

void add_to(int epfd, int fd, uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) < 0) fail("epoll_ctl(add)");
}

// ENOENT: already removed, which is allowed (same as the kqueue version).
void remove_from(int epfd, int fd) {
    if (::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr) < 0 && errno != ENOENT) {
        fail("epoll_ctl(del)");
    }
}

}  // namespace

// epoll has one registration per fd, and EPOLLET applies to both directions.
// To get level-triggered reads and edge-triggered writes, each socket is in
// two epolls: fd_ for reading, write_fd_ for writing. write_fd_ is itself in
// fd_, which reports it as readable while it has events, so one epoll_wait on
// fd_ covers both.
//
// When the peer closes, the kernel wakes write_fd_ too, and as the socket is
// still writable it is reported once more. kqueue doesn't do that.
Poller::Poller() : fd_(::epoll_create1(EPOLL_CLOEXEC)) {
    if (fd_ < 0) fail("epoll_create1");
    try {
        write_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (write_fd_ < 0) fail("epoll_create1");
        add_to(fd_, write_fd_, EPOLLIN);
        // wake() writes to an eventfd: a counter the kernel keeps, readable
        // while it isn't zero, so a wake before the next wait isn't lost.
        wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wake_fd_ < 0) fail("eventfd");
        add_to(fd_, wake_fd_, EPOLLIN);
    } catch (...) {
        if (wake_fd_ >= 0) ::close(wake_fd_);
        if (write_fd_ >= 0) ::close(write_fd_);
        ::close(fd_);
        throw;
    }
}

Poller::~Poller() {
    ::close(wake_fd_);
    ::close(write_fd_);
    ::close(fd_);
}

void Poller::wake() {
    const uint64_t one = 1;
    // EAGAIN only if the counter is about to overflow: it is readable anyway.
    (void)!::write(wake_fd_, &one, sizeof one);
}

void Poller::add(int fd) {
    add_to(fd_, fd, EPOLLIN);
    add_to(write_fd_, fd, EPOLLOUT | EPOLLET);
}

// Removed from fd_, not kept with an empty mask: epoll reports EPOLLHUP
// whatever the mask, and level-triggered it would come back on every wait.
void Poller::stop_reading(int fd) { remove_from(fd_, fd); }

void Poller::remove(int fd) {
    remove_from(fd_, fd);
    remove_from(write_fd_, fd);
}

int Poller::wait(std::span<Event> out, int timeout_ms) {
    if (out.empty()) return 0;
    epoll_event evs[kMaxBatch];
    const int cap = static_cast<int>(std::min<std::size_t>(out.size(), kMaxBatch));
    const int n = ::epoll_wait(fd_, evs, cap, timeout_ms);
    if (n < 0) {
        if (errno == EINTR) return 0;
        fail("epoll_wait");
    }
    int count = 0;
    bool any_writable = false;
    for (int i = 0; i < n; ++i) {
        const int fd = evs[i].data.fd;
        const uint32_t e = evs[i].events;
        if (fd == write_fd_) {
            any_writable = true;
        } else if (fd == wake_fd_) {
            uint64_t wakes;
            (void)!::read(wake_fd_, &wakes, sizeof wakes);  // back to zero
            out[count++] = Event{.fd = -1, .woken = true};
        } else {
            out[count++] = Event{
                .fd = fd,
                .readable = (e & (EPOLLIN | EPOLLHUP)) != 0,
                .error = (e & EPOLLERR) != 0,
            };
        }
    }
    if (!any_writable) return count;

    // write_fd_ took one of the n places, so there is room for at least one
    // event. Those that don't fit stay in write_fd_ for the next wait().
    const int writable = ::epoll_wait(write_fd_, evs, cap - count, 0);
    if (writable < 0) {
        if (errno == EINTR) return count;
        fail("epoll_wait(write)");
    }
    for (int i = 0; i < writable; ++i) {
        const uint32_t e = evs[i].events;
        out[count++] = Event{
            .fd = evs[i].data.fd,
            .writable = (e & (EPOLLOUT | EPOLLHUP)) != 0,
            .error = (e & EPOLLERR) != 0,
        };
    }
    return count;
}

}  // namespace myredis::net
