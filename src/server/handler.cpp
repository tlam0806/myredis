#include "server/handler.hpp"

namespace myredis {

void handle_input(std::string& in, std::string& out) {
    // TODO(phase 1): replace this stub with a real RESP parser + command
    // dispatch (PING, ECHO, GET, SET, DEL, EXISTS, EXPIRE, TTL, INCR).
    //
    // For now every chunk of input gets an error reply, which is enough to
    // check the event loop end-to-end with redis-cli.
    if (in.empty()) return;
    in.clear();
    out += "-ERR not implemented yet\r\n";
}

}  // namespace myredis
