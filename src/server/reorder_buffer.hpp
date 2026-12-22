#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace myredis {

// Puts the replies of one connection back in the order of its commands.
//
// A connection's commands go to several shards, which answer in any order.
// Each command gets the next sequence number (reserve()); its reply comes back
// with that number (put()); drain() hands out the replies in sequence order
// and stops at the first one that hasn't arrived.
//
// A command is outstanding from reserve() until drain() hands out its reply.
// At most `capacity` commands are outstanding, and their numbers are always
// consecutive, so the replies fit in a ring of `capacity` slots.
//
// Used by one thread (the client thread that owns the connection): no locks.
class ReorderBuffer {
public:
    using Sequence = std::uint64_t;
    // `capacity` is at least 1. It needn't be a power of two.
    explicit ReorderBuffer(std::size_t capacity);

    // `capacity` commands are outstanding: reserve() must not be called until
    // drain() makes room.
    bool full() const;

    // No command is outstanding: every reply has arrived and been drained.
    bool empty() const;

    // The sequence number of the next command: 0, 1, 2, ...
    // Requires !full(). Every number handed out must get a put(), or drain()
    // stops there forever.
    Sequence reserve();

    // The reply to command `seq` has arrived. Requires `seq` to be outstanding
    // and not put() before, and `bytes` not to be empty (no RESP reply is).
    void put(Sequence seq, std::string bytes);

    // Appends to `out`, in order, every reply that is ready: from the oldest
    // outstanding command up to the first whose reply hasn't arrived.
    void drain(std::string& out);

private:
    // Add what you need.
    std::vector<std::string> buffer_;
    Sequence next_to_reserve = 0;
    Sequence next_to_drain = 0;

};
}  // namespace myredis

