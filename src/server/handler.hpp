#pragma once

#include <string>

namespace myredis {

// Phase 1 entry point.
//
// Parse as many *complete* RESP commands from `in` as possible, execute them,
// append the replies to `out`, and erase the consumed bytes from `in`.
// Bytes belonging to an incomplete command must stay in `in` until more data
// arrives (TCP can split a command anywhere, or pack several into one read).
void handle_input(std::string& in, std::string& out);

}  // namespace myredis
