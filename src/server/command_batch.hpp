#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "store/store.hpp"

namespace myredis {

// Phase 2: runs parsed commands in groups, so the cache misses of their lookups
// overlap instead of coming one after another.
//
// Run one at a time, each lookup waits for its slot, then for its element,
// before the next command starts. With pipelining, the server already holds
// the next commands while it waits.
//
// Design (decided 2026-12-21):
//  - InputHandler (server/handler.hpp) parses; this class only prefetches and
//    runs. It gets the commands already parsed, and appends the replies
//    straight to the connection's output buffer (no buffer of its own to copy
//    from).
//  - Commands are taken kGroupSize at a time. For a group: hash each command's
//    key and prefetch its slot; then prefetch each key's element (its slot is
//    in cache by then); then prefetch each value's buffer, whose address is in
//    the element (in cache by then); then run the commands, in order, with
//    execute().
//  - The hashes and the entries found are kept between the prefetch passes,
//    which run before any command of the group. The run pass uses neither: a
//    SET earlier in the group may move slots around or free an entry. Each
//    command does its real lookup, in order, so the replies are exactly those
//    of running the commands one at a time. Only the time changes.
//  - The hashes and entries fit in fixed arrays of kGroupSize, so running
//    allocates nothing. One object serves every connection of a server.
class CommandBatch {
public:
    // Commands handled together: enough to overlap the misses, few enough that
    // the first lines prefetched are still in cache when they are used.
    static constexpr std::size_t kGroupSize = 16;

    // A parsed command: its name, then its arguments. Views into the
    // connection's input buffer.
    using Command = std::vector<std::string_view>;

    // Runs `commands` (none of them empty) in order against `store`, appending
    // one reply per command to `out`, as calling execute() on each would.
    void run(std::span<const Command> commands, std::string& out, Store& store);

private:
    // Runs one group: at most kGroupSize commands.
    void run_batch(std::span<const Command> commands, std::string& out, Store& store);
    
    // The hashes of the current group's keys (an entry is unused for a command
    // without a key).
    std::array<Store::KeyHash, kGroupSize> hashes_{};
    // The entries the element prefetch found (nullptr: none, or a command
    // without a key). Read only by the value prefetch pass, before any command
    // of the group runs: a command can free or move an entry, so they are never
    // used to answer one.
    std::array<const Store::Entry*, kGroupSize> entries_{};
};

}  // namespace myredis
