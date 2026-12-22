#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "server/command_batch.hpp"
#include "store/store.hpp"

namespace myredis {

// Phase 1 entry point. Runs each command as soon as it is parsed. The server
// now uses InputHandler (below); this stays as the simple reference that its
// tests compare with.
//
// Parse and execute every *complete* command at the front of `in` against
// `store`, appending one reply per command to `out` (in order). Then erase the
// consumed bytes from `in` ONCE; bytes of an incomplete command stay in `in`
// until more data arrives.
//
// Returns false on a protocol error: an error reply has been appended to `out`
// and the caller should flush it and close the connection.
bool handle_input(std::string& in, std::string& out, Store& store);

// Whether a client's command name (any case) is `upper` (upper case).
bool is_command(std::string_view name, std::string_view upper);

// Runs one parsed command (`args[0]` is its name, `args` is not empty) and
// appends its reply to `out`. Unknown commands and wrong numbers of arguments
// get an error reply. Used by handle_input and CommandBatch.
void execute(const std::vector<std::string_view>& args, std::string& out, Store& store);

// Phase 2 entry point, used by the server: same contract as handle_input, but
// parses every complete command first, then has a CommandBatch run them all,
// so it can prefetch ahead.
//
// The parsed commands point into `in`: erase the consumed bytes only after
// they have run. The object keeps its buffers between calls, so after the
// first few calls it allocates nothing. One object serves every connection.
class InputHandler {
public:
    bool handle(std::string& in, std::string& out, Store& store);

private:
    // Change these if you like.
    std::vector<CommandBatch::Command> commands_;
    CommandBatch batch_;
};

}  // namespace myredis
