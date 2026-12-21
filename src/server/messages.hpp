#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace myredis {

// What a client thread and a shard thread send each other through their
// queues (util/spsc_queue.hpp).
//
// Both own their bytes. A request can't hold views into the connection's input
// buffer: the client thread erases from it and appends to it (which may
// reallocate) while the shard is still reading. A reply is built on the shard
// thread and appended to the connection's output buffer later, on the client
// thread.
//
// `conn` and `seq` say where a reply goes: the shard copies them from the
// request to its reply, and the client thread uses them to put the replies of
// one connection back in the order its commands arrived.

struct Request {
    // The connection on the client thread that sent it (its fd).
    int conn = -1;
    // Position of the command in that connection's stream: 0, 1, 2, ...
    std::uint64_t seq = 0;
    // The command's name, then its arguments. Not empty.
    std::vector<std::string> args;
};

struct Reply {
    int conn = -1;
    std::uint64_t seq = 0;
    // The RESP reply, ready to append to the connection's output buffer.
    std::string bytes;
};

}  // namespace myredis
