#include "server/server.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>

#include "net/socket.hpp"
#include "server/handler.hpp"

namespace myredis {

Server::Server(uint16_t port)
    : listen_fd_(net::listen_tcp(port)), port_(net::local_port(listen_fd_)) {
    poller_.add(listen_fd_, /*want_read=*/true, /*want_write=*/false);
}

Server::~Server() {
    for (auto& [fd, conn] : conns_) ::close(fd);
    ::close(listen_fd_);
}

void Server::run() {
    std::array<net::Event, 256> events;
    while (running_.load(std::memory_order_relaxed)) {
        const int n = poller_.wait(events, /*timeout_ms=*/100);
        for (int i = 0; i < n; ++i) {
            const net::Event& ev = events[i];
            if (ev.fd == listen_fd_) {
                accept_all();
                continue;
            }
            auto it = conns_.find(ev.fd);
            if (it == conns_.end()) continue;  // closed earlier in this batch
            if (ev.error) {
                close_conn(ev.fd);
                continue;
            }
            if (ev.readable && !on_readable(ev.fd, it->second)) continue;
            if (ev.writable) flush(ev.fd, it->second);
        }
    }
}

void Server::accept_all() {
    for (;;) {
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) std::perror("accept");
            return;
        }
        net::set_nonblocking(fd);
        net::set_nodelay(fd);
        poller_.add(fd, /*want_read=*/true, /*want_write=*/false);
        conns_.emplace(fd, Connection{});
    }
}

bool Server::on_readable(int fd, Connection& c) {
    char buf[16 * 1024];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n > 0) {
            c.in.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {  // peer closed
            close_conn(fd);
            return false;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        close_conn(fd);
        return false;
    }
    handle_input(c.in, c.out);
    return c.out.empty() ? true : flush(fd, c);
}

bool Server::flush(int fd, Connection& c) {
    std::size_t off = 0;
    while (off < c.out.size()) {
        const ssize_t n = ::write(fd, c.out.data() + off, c.out.size() - off);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        close_conn(fd);
        return false;
    }
    c.out.erase(0, off);

    // Only ask for write readiness while there is something left to send;
    // otherwise a level-triggered poller would wake us up constantly.
    const bool want = !c.out.empty();
    if (want != c.want_write) {
        poller_.modify(fd, /*want_read=*/true, want);
        c.want_write = want;
    }
    return true;
}

void Server::close_conn(int fd) {
    poller_.remove(fd);
    ::close(fd);
    conns_.erase(fd);
}

}  // namespace myredis
