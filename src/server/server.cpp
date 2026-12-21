#include "server/server.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>

#include "net/socket.hpp"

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

// Called when `fd` is readable. Returns false if the connection was closed
// (`c` is then destroyed: don't touch it).
//
//  - Read what has arrived into c.in. The socket is non-blocking.
//  - A read shorter than the buffer emptied the socket: stop without the
//    extra read() that would only return EAGAIN. Read is level-triggered, so
//    anything arriving later is reported by the next wait.
//  - Let handle_input() run the complete commands, then send the replies.
//  - read() == 0: the client is done sending, but may still be reading. Answer
//    the commands it already sent, then close.
//  - handle_input() == false: send the error reply, then close.
//  - Any real read error: close right away.
//  - epoll may report a hang-up as readable even if we stopped asking for
//    reads, so this can be called while c.closing is already set.
bool Server::on_readable(int fd, Connection& c) {
    if (c.closing) {
        return flush(fd, c);
    }
    char buf[16 * 1024];
    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            c.in.append(buf, n);
            if (n < (ssize_t)sizeof(buf)) {
                break;
            }
            continue;
        }
        if (n == 0) {
            c.closing = true;
            break;
        }
        if (n == -1) {
            if (errno == EAGAIN) break;
            close_conn(fd);
            return false;
        }
    }
    if (!handler_.handle(c.in, c.out, store_)) c.closing = true;
    return flush(fd, c);
}

// Sends as much of c.out as the socket accepts right now. Returns false if the
// connection was closed (`c` is then destroyed: don't touch it).
//
//  - write() may accept only part of the data, or nothing (EAGAIN). Keep the
//    rest in c.out and let the poller tell us when to continue; never block or
//    retry in a loop, other clients are waiting.
//  - c.closing and nothing left to send: close.
//  - Write interest is never touched: on kqueue the write filter is
//    edge-triggered and always on (see poller.hpp), so the next writable
//    event, once the socket has room, sends what is left. Only read interest
//    changes (off once closing), and modify() runs only when it does.
bool Server::flush(int fd, Connection& c) {
    while (c.out.size()) {
        ssize_t n = write(fd, c.out.data(), c.out.size());
        if (n == -1) {
            if (errno == EAGAIN) break;
            close_conn(fd);
            return false;
        }
        c.out.erase(0, n);
    }
    if (c.closing && c.out.empty()) {
        close_conn(fd);
        return false;
    }
    // Compute the interest first and compare it with what the poller has:
    // each modify() is a system call (kevent / epoll_ctl), and most batches
    // change nothing.
    const bool want_read = !c.closing;
    if (want_read != c.want_read) {
        poller_.modify(fd, want_read, false);
        c.want_read = want_read;
    }
    return true;
}

void Server::close_conn(int fd) {
    poller_.remove(fd);
    ::close(fd);
    conns_.erase(fd);
}

}  // namespace myredis
