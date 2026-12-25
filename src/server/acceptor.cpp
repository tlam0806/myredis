#include "server/acceptor.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <utility>

#include "net/socket.hpp"

namespace myredis {

Acceptor::Acceptor(std::uint16_t port, std::vector<ClientThread*> clients,
                   const std::string& address) :
    listen_fd_(net::listen_tcp(port, address)),
    port_(net::local_port(listen_fd_)),
    clients_(std::move(clients))
{
    poller_.add(listen_fd_);
}

Acceptor::~Acceptor() {
    ::close(listen_fd_);
}

std::uint16_t Acceptor::port() const {
    return port_;
}

void Acceptor::run() {
    // Only the listening socket is in this poller.
    std::array<net::Event, 1> events;
    while (!stopping_.load(std::memory_order_relaxed)) {
        if (poller_.wait(events, /*timeout_ms=*/100) > 0) accept_all();
    }
}

// Takes every connection that is waiting. An error only ends this pass: the
// poller reports the listening socket again when there is something to accept.
void Acceptor::accept_all() {
    for (;;) {
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) std::perror("accept");
            return;
        }
        net::set_nonblocking(fd);
        net::set_nodelay(fd);
        hand_over(fd);  // closes fd if nobody takes it
    }
}

void Acceptor::stop() {
    stopping_.store(true, std::memory_order_relaxed);
}

bool Acceptor::hand_over(int fd) {
    std::size_t last = next_;
    do {
        bool added = clients_[next_]->add_connection(fd);
        next_ = (next_ + 1) % clients_.size();
        if (added) return true;
    } while (next_ != last);
    ::close(fd);
    return false;
}

}  // namespace myredis
