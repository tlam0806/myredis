#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "net/socket.hpp"
#include "server/acceptor.hpp"
#include "server/client_thread.hpp"
#include "server/shard.hpp"

namespace myredis {

// Phase 3, step 3: the whole multithreaded server. Same interface as Server,
// so main() can use either.
//
// It owns the shards, the client threads, the acceptor, and the std::threads
// that run them, and wires them together:
//  - every shard has one lane per client thread, and client thread i uses
//    lane i of every shard;
//  - the on_reply of a shard's lane i wakes client thread i. Set it before the
//    threads start (see Shard::Lane).
//
// Threads: run() starts one per shard and one per client thread, and runs the
// acceptor on the calling thread.
//
// Shutting down: the destructor makes every thread it started finish, and
// waits for them, before anything they use is destroyed. It must work whether
// or not run() was ever called, and with clients still connected.
class ThreadedServer {
public:
    // Port 0 picks a free port. At least one shard and one client thread.
    ThreadedServer(std::uint16_t port, std::size_t shard_count, std::size_t client_thread_count,
                   const std::string& address = net::kLoopback);
    // run() must have returned.
    ~ThreadedServer();
    ThreadedServer(const ThreadedServer&) = delete;
    ThreadedServer& operator=(const ThreadedServer&) = delete;

    std::uint16_t port() const;

    // Starts the threads, then accepts connections until stop(). Call it at
    // most once.
    void run();

    // Any thread, or a signal handler: make run() return.
    void stop();

private:
    std::vector<std::unique_ptr<Shard>> shards_;
    std::vector<std::unique_ptr<ClientThread>> clients_;
    std::unique_ptr<Acceptor> acceptor_;
    std::vector<std::thread> threads_;
};

}  // namespace myredis
