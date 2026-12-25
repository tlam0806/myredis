#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "net/poller.hpp"
#include "net/socket.hpp"
#include "server/client_thread.hpp"

namespace myredis {

// Phase 3, step 3: accepts connections and hands them to the client threads.
// It is the only one that owns the listening socket; it never reads or writes
// a client's socket.
//
// Contract (what the tests check):
//  - run() accepts every connection that arrives and hands each one over. It
//    sleeps while there is nothing to accept.
//  - A socket is non-blocking, with TCP_NODELAY, when it is handed over.
//  - Connections are spread evenly: one client thread after the other.
//  - A client thread may refuse a socket (add_connection() returns false):
//    try the next one. If every one refuses, close the socket: until a client
//    thread takes it, it belongs to the acceptor.
//
//  - A failed accept() never ends run(), even when the process is out of fds:
//    later connections must still be served.
//
// Not decided yet: how to wait while the process is out of fds. On Linux the
// connection stays pending, so the poller reports it again at once (macOS
// drops it).
class Acceptor {
public:
    // Listens on address:port; port 0 picks a free one. `clients`: at least
    // one; they must outlive this object.
    Acceptor(std::uint16_t port, std::vector<ClientThread*> clients,
             const std::string& address = net::kLoopback);
    // Closes the listening socket. run() must have returned.
    ~Acceptor();
    Acceptor(const Acceptor&) = delete;
    Acceptor& operator=(const Acceptor&) = delete;

    // The port it listens on.
    std::uint16_t port() const;

    // Accepts connections on the calling thread, until stop(). Returns at once
    // if stop() was called before.
    void run();

    // Any thread, or a signal handler: make run() return, within about 100 ms.
    // A signal handler may only do very little (no locks, no memory
    // allocation, no exceptions): setting an atomic flag is fine.
    void stop();

    // Gives `fd` to a client thread. Returns false, with `fd` closed, if they
    // all refused it. run() calls it; public for the tests. Same thread as
    // run() only: a client thread takes sockets from one thread.
    bool hand_over(int fd);

private:
    void accept_all();

    net::Poller poller_;
    int listen_fd_;  // before port_, which is read from it
    std::uint16_t port_;
    std::vector<ClientThread*> clients_;
    std::atomic<bool> stopping_ = false;
    std::size_t next_ = 0;  // the client thread to try first
};

}  // namespace myredis
