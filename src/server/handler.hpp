#pragma once

#include <string>

#include "store/store.hpp"

namespace myredis {

// Phase 1 entry point.
//
// Parse and execute every *complete* command at the front of `in` against
// `store`, appending one reply per command to `out` (in order). Then erase the
// consumed bytes from `in` ONCE; bytes of an incomplete command stay in `in`
// until more data arrives.
//
// Returns false on a protocol error: an error reply has been appended to `out`
// and the caller should flush it and close the connection.
bool handle_input(std::string& in, std::string& out, Store& store);

}  // namespace myredis
