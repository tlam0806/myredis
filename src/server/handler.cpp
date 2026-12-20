#include <vector>
#include <cassert>
#include <algorithm>
#include <cctype>
#include <variant>

#include "server/handler.hpp"
#include "protocol/resp.hpp"
#include "util/parse_int.hpp"

namespace myredis {



namespace {

void reply_wrong_args(std::string& out, std::string_view cmd) {
    out += "-ERR wrong number of arguments for '";
    out += cmd;
    out += "' command\r\n";
}

bool is_command(std::string_view name, std::string_view upper) {
    return std::equal(name.begin(), name.end(), upper.begin(), upper.end(),
                      [](unsigned char a, unsigned char b) { return std::toupper(a) == b; });
}

void reply_bulk(std::string& out, std::string_view msg) {
    out += "$";
    out += std::to_string(msg.size());
    out += "\r\n";
    out += msg;
    out += "\r\n";
}

void reply_integer(std::string& out, long long n) {
    out += ":" + std::to_string(n) + "\r\n";
}



using Args = std::vector<std::string_view>;

// One function per command. Each can rely on having the right number of
// arguments: that is checked before it is called.

void cmd_ping(const Args& args, std::string& out, Store&) {
    if (args.size() == 1) {
        out += "+PONG\r\n";
    } else {
        reply_bulk(out, args[1]);
    }
}

void cmd_echo(const Args& args, std::string& out, Store&) {
    reply_bulk(out, args[1]);
}

// SET key value [EX seconds | PX milliseconds]
void cmd_set(const Args& args, std::string& out, Store& store) {
    std::string_view key = args[1];
    std::string_view value = args[2];
    if (args.size() == 3) {
        store.set(key, value);
        out += "+OK\r\n";
    } else if (args.size() == 5 && (is_command(args[3], "EX") || is_command(args[3], "PX"))) {
        // Check everything before touching the store: a SET that fails must
        // leave the old value and the old expiry alone.
        const std::optional<std::int64_t> amount = parse_int(args[4]);
        if (!amount) {
            out += "-ERR value is not an integer or out of range\r\n";
            return;
        }
        const std::int64_t ms_per_unit = is_command(args[3], "EX") ? 1000 : 1;
        if (*amount <= 0 || *amount > Store::kMaxTtl.count() / ms_per_unit) {
            out += "-ERR invalid expire time in 'set' command\r\n";
            return;
        }
        store.set(key, value);  // first, because it clears the expiry
        store.expire(key, std::chrono::milliseconds{*amount * ms_per_unit});
        out += "+OK\r\n";
    } else {
        out += "-ERR syntax error\r\n";
    }
}

void cmd_get(const Args& args, std::string& out, Store& store) {
    std::string_view key = args[1];
    std::optional<std::string_view> value = store.get(key);
    if (value) {
        reply_bulk(out, *value);
    } else {
        out += "$-1\r\n";
    }
}

void cmd_del(const Args& args, std::string& out, Store& store) {
    int count = 0;
    for (std::size_t i = 1; i < args.size(); ++i) {
        count += store.del(args[i]);
    }
    reply_integer(out, count);
}

void cmd_exists(const Args& args, std::string& out, Store& store) {
    int count = 0;
    for (std::size_t i = 1; i < args.size(); ++i) {
        count += store.exists(args[i]);
    }
    reply_integer(out, count);
}

void cmd_incr(const Args& args, std::string& out, Store& store) {
    std::variant<std::int64_t, Store::IncrError> result = store.incr(args[1]);
    if (auto* error = std::get_if<Store::IncrError>(&result)) {
        if (*error == Store::IncrError::kNotAnInteger) {
            out += "-ERR value is not an integer or out of range\r\n";
        } else {
            out += "-ERR increment or decrement would overflow\r\n";
        }
    } else {
        std::int64_t value = std::get<std::int64_t>(result);
        reply_integer(out, value);
    }
}

void cmd_ttl(const Args& args, std::string& out, Store& store) {
    std::variant<std::chrono::milliseconds, Store::NoExpiry, Store::NoSuchKey> result = store.ttl(args[1]);
    if (std::holds_alternative<Store::NoSuchKey>(result)) {
        reply_integer(out, -2);
        return;
    }
    if (std::holds_alternative<Store::NoExpiry>(result)) {
        reply_integer(out, -1);
        return;
    }
    std::chrono::milliseconds ms = std::get<std::chrono::milliseconds>(result);
    std::int64_t seconds = (ms.count() + 500) / 1000;
    reply_integer(out, seconds);
}

void cmd_expire(const Args& args, std::string& out, Store& store) {
    std::string_view key = args[1];
    std::optional<std::int64_t> seconds = parse_int(args[2]);
    if (!seconds) {
        out += "-ERR value is not an integer or out of range\r\n";
        return;
    }
    constexpr std::int64_t kMaxSeconds = Store::kMaxTtl.count() / 1000;
    if (*seconds > kMaxSeconds || *seconds < -kMaxSeconds) {
        out += "-ERR invalid expire time in 'expire' command\r\n";
        return;
    }
    std::chrono::milliseconds ms{*seconds * 1000};    
    if (!store.expire(key, ms)) {
        reply_integer(out, 0);
    } else {
        reply_integer(out, 1);
    }
}

struct CommandSpec {
    std::string_view name;
    std::size_t min_args;  // including the name
    std::size_t max_args;
    void (*run)(const Args& args, std::string& out, Store& store);
};

constexpr CommandSpec kCommands[] = {
    {"PING", 1, 2, cmd_ping},
    {"ECHO", 2, 2, cmd_echo},
    {"SET", 3, resp::kMaxArgs, cmd_set},
    {"GET", 2, 2, cmd_get},
    {"DEL", 2, resp::kMaxArgs, cmd_del},
    {"EXISTS", 2, resp::kMaxArgs, cmd_exists},
    {"INCR", 2, 2, cmd_incr},
    {"EXPIRE", 3, 3, cmd_expire},
    {"TTL", 2, 2, cmd_ttl}
};

} // end of namespace

void execute(const Args& args, std::string& out, Store& store) {
    assert(args.size());
    std::string_view cmd = args[0];
    for (const CommandSpec& spec : kCommands) {
        if (is_command(cmd, spec.name)) {
            if (spec.min_args <= args.size() && args.size() <= spec.max_args) {
                spec.run(args, out, store);
            } else {
                reply_wrong_args(out, spec.name);
            }
            return;
        }
    }
    out += "-ERR unknown command\r\n";
}

bool handle_input(std::string& in, std::string& out, Store& store) {
    std::string_view buf = in;
    while (buf.size()) {
        resp::ParseResult parse_result = resp::parse_command(buf);
        if (auto* error = std::get_if<resp::ProtocolError>(&parse_result)) {
            out += "-ERR " + std::string(error->reason) + "\r\n";
            return false;
        }
        if (std::holds_alternative<resp::Incomplete>(parse_result)) {
            break;
        }
        auto& [args, rest] = std::get<resp::Command>(parse_result);
        execute(args, out, store);
        buf = rest;
    }
    in.erase(0, in.size() - buf.size());
    return true;
}



bool InputHandler::handle(std::string& in, std::string& out, Store& store) {
    // TODO(phase 2): parse every complete command into commands_, then
    // batch_.run(commands_, out, store).
    auto run_all_commands = [this, &out, &store] () {
        batch_.run(commands_, out, store);
        commands_.clear();
    };

    std::string_view buf = in;
    while (buf.size()) {
        resp::ParseResult parse_result = resp::parse_command(buf);
        if (auto* error = std::get_if<resp::ProtocolError>(&parse_result)) {
            run_all_commands();
            out += "-ERR " + std::string(error->reason) + "\r\n";
            return false;
        }
        if (std::holds_alternative<resp::Incomplete>(parse_result)) {
            break;
        }
        auto& [args, rest] = std::get<resp::Command>(parse_result);
        commands_.push_back(std::move(args));
        buf = rest;
    }
    run_all_commands();
    in.erase(0, in.size() - buf.size());
    return true;
}

}  // namespace myredis
