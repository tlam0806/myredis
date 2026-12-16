#include "net/poller.hpp"

#include <sys/epoll.h>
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

uint32_t mask(bool want_read, bool want_write) {
    return (want_read ? static_cast<uint32_t>(EPOLLIN) : 0u) |
           (want_write ? static_cast<uint32_t>(EPOLLOUT) : 0u);
}

void ctl(int epfd, int op, int fd, uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(epfd, op, fd, &ev) < 0) fail("epoll_ctl");
}

}  // namespace

Poller::Poller() : fd_(::epoll_create1(EPOLL_CLOEXEC)) {
    if (fd_ < 0) fail("epoll_create1");
}

Poller::~Poller() { ::close(fd_); }

void Poller::add(int fd, bool want_read, bool want_write) {
    ctl(fd_, EPOLL_CTL_ADD, fd, mask(want_read, want_write));
}

void Poller::modify(int fd, bool want_read, bool want_write) {
    ctl(fd_, EPOLL_CTL_MOD, fd, mask(want_read, want_write));
}

void Poller::remove(int fd) { ctl(fd_, EPOLL_CTL_DEL, fd, 0); }

int Poller::wait(std::span<Event> out, int timeout_ms) {
    if (out.empty()) return 0;
    epoll_event evs[kMaxBatch];
    const int cap = static_cast<int>(std::min<std::size_t>(out.size(), kMaxBatch));
    const int n = ::epoll_wait(fd_, evs, cap, timeout_ms);
    if (n < 0) {
        if (errno == EINTR) return 0;
        fail("epoll_wait");
    }
    for (int i = 0; i < n; ++i) {
        const uint32_t e = evs[i].events;
        out[i] = Event{
            .fd = evs[i].data.fd,
            .readable = (e & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0,
            .writable = (e & EPOLLOUT) != 0,
            .error = (e & EPOLLERR) != 0,
        };
    }
    return n;
}

}  // namespace myredis::net
