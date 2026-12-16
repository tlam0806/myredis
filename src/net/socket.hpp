#pragma once

#include <cstdint>

namespace myredis::net {

// Creates a non-blocking TCP socket listening on 127.0.0.1:port.
// port = 0 picks a free port (useful in tests; read it back with local_port).
int listen_tcp(uint16_t port, int backlog = 1024);

uint16_t local_port(int fd);
void set_nonblocking(int fd);
void set_nodelay(int fd);

}  // namespace myredis::net
