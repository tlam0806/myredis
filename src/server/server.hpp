#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "net/poller.hpp"
#include "net/socket.hpp"
#include "server/handler.hpp"
#include "store/store.hpp"

namespace myredis {

struct Connection {
    std::string in;   // received bytes not yet consumed by the parser
    std::string out;  // reply bytes not yet written to the socket
    // No more input will be handled; close as soon as `out` has been sent.
    bool closing = false;
    // stop_reading() was called: it is a system call, so only do it once.
    bool reading_stopped = false;
};

// Single-threaded event loop (phase 1). In phase 3 there will be one of these
// per core, each owning a shard of the keyspace.
class Server {
public:
    explicit Server(uint16_t port, const std::string& address = net::kLoopback);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    uint16_t port() const { return port_; }

    // Runs until stop() is called. stop() may be called from another thread
    // or a signal handler; the loop notices it within ~100 ms.
    void run();
    void stop() { running_.store(false, std::memory_order_relaxed); }

private:
    void accept_all();
    bool on_readable(int fd, Connection& c);  // false if the connection was closed
    bool flush(int fd, Connection& c);        // false if the connection was closed
    void close_conn(int fd);

    int listen_fd_;
    uint16_t port_;
    net::Poller poller_;
    // TODO(phase 2): a flat array indexed by fd is faster than a hash map here.
    std::unordered_map<int, Connection> conns_;
    Store store_;  // shared by all connections of this server
    InputHandler handler_;  // parses and runs each read's commands; reuses its buffers
    std::atomic<bool> running_{true};
};

}  // namespace myredis
