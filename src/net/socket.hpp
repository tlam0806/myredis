#pragma once

#include <cstdint>
#include <string>

namespace myredis::net {

// This machine only. The default everywhere: there is no password, so listening
// on another address lets anyone who can reach it read and change the data.
inline constexpr const char* kLoopback = "127.0.0.1";

// Creates a non-blocking TCP socket listening on address:port. `address` is an
// IPv4 address of this machine, or "0.0.0.0" for all of them.
// port = 0 picks a free port (useful in tests; read it back with local_port).
int listen_tcp(uint16_t port, const std::string& address = kLoopback, int backlog = 1024);

uint16_t local_port(int fd);
void set_nonblocking(int fd);
void set_nodelay(int fd);

}  // namespace myredis::net
