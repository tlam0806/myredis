#include "server/server.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>

#include "net/socket.hpp"

namespace myredis {

Server::Server(uint16_t port, const std::string& address)
    : listen_fd_(net::listen_tcp(port, address)), port_(net::local_port(listen_fd_)) {
    poller_.add(listen_fd_);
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
        poller_.add(fd);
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
//  - Writable events are always on and edge-triggered (see poller.hpp), so
//    the next one, once the socket has room, sends what is left. Readable
//    events are turned off, once, when closing.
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
    if (c.closing && !c.reading_stopped) {
        poller_.stop_reading(fd);
        c.reading_stopped = true;
    }
    return true;
}

void Server::close_conn(int fd) {
    poller_.remove(fd);
    ::close(fd);
    conns_.erase(fd);
}

}  // namespace myredis
