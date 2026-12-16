#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

#include "server/server.hpp"

namespace {

myredis::Server* g_server = nullptr;

void on_signal(int) {
    if (g_server) g_server->stop();
}

}  // namespace

int main(int argc, char** argv) {
    // Default to 6380 so it can run next to a real Redis on 6379 for comparisons.
    int port = 6380;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = std::atoi(argv[++i]);
        } else {
            std::fprintf(stderr, "usage: %s [--port N]\n", argv[0]);
            return 2;
        }
    }

    // Writing to a socket the peer has closed must return EPIPE, not kill us.
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    try {
        myredis::Server server(static_cast<uint16_t>(port));
        g_server = &server;
        std::printf("myredis listening on 127.0.0.1:%u\n", server.port());
        server.run();
        g_server = nullptr;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fatal: %s\n", e.what());
        return 1;
    }
    return 0;
}
