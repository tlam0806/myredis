#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

#include "net/socket.hpp"
#include "server/server.hpp"
#include "server/threaded_server.hpp"

namespace {

struct Options {
    // Default to 6380 so it can run next to a real Redis on 6379 for comparisons.
    int port = 6380;
    std::string bind = myredis::net::kLoopback;
    // Starting values, not tuned yet.
    int shards = 2;
    int client_threads = 2;
    // The phase 2 server: one thread does everything. Kept for comparisons.
    bool single = false;
};

// The value after an option. False if it isn't a whole number in [min, max].
bool parse_number(const char* text, int min, int max, int& out) {
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < min || value > max) return false;
    out = static_cast<int>(value);
    return true;
}

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : "";
        if (arg == "--single") {
            options.single = true;
            continue;
        }
        if (arg == "--bind") {
            if (*value == '\0') return false;
            options.bind = value;
        } else if (arg == "--port") {
            if (!parse_number(value, 0, 65535, options.port)) return false;
        } else if (arg == "--shards") {
            if (!parse_number(value, 1, 256, options.shards)) return false;
        } else if (arg == "--client-threads") {
            if (!parse_number(value, 1, 256, options.client_threads)) return false;
        } else {
            return false;
        }
        ++i;
    }
    return true;
}

// Runs `server` until Ctrl-C or SIGTERM. Works for Server and ThreadedServer.
template <typename S>
void serve(S& server, const Options& options) {
    // The handler may interrupt any thread, whatever it is doing. stop() only
    // sets an atomic flag; the server's destructor does the real shutdown.
    static S* running = nullptr;
    running = &server;
    const auto handler = [](int) { running->stop(); };
    std::signal(SIGINT, handler);
    std::signal(SIGTERM, handler);

    std::printf("myredis listening on %s:%u\n", options.bind.c_str(),
                static_cast<unsigned>(server.port()));
    if (options.bind != myredis::net::kLoopback) {
        std::printf("warning: no password: anyone who can reach this address has full access\n");
    }
    std::fflush(stdout);
    server.run();

    // Shutting down: a second Ctrl-C ends the program at once, and must not
    // reach a server that is being destroyed.
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::fprintf(stderr,
                     "usage: %s [--bind IPV4] [--port N] [--shards N] [--client-threads N] [--single]\n",
                     argv[0]);
        return 2;
    }

    // Writing to a socket the peer has closed must return EPIPE, not kill us.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        const auto port = static_cast<std::uint16_t>(options.port);
        if (options.single) {
            myredis::Server server(port, options.bind);
            serve(server, options);
        } else {
            myredis::ThreadedServer server(port, static_cast<std::size_t>(options.shards),
                                           static_cast<std::size_t>(options.client_threads),
                                           options.bind);
            serve(server, options);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fatal: %s\n", e.what());
        return 1;
    }
    return 0;
}
