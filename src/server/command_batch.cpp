#include "server/command_batch.hpp"

#include "server/handler.hpp"

namespace myredis {

void CommandBatch::run(std::span<const Command> commands, std::string& out, Store& store) {
    for (std::size_t i = 0; i < commands.size(); i += kGroupSize) {
        std::span<const Command> batch(commands.begin() + i, commands.begin() + std::min(commands.size(), i + kGroupSize));
        run_batch(batch, out, store);
    }
}

void CommandBatch::run_batch(std::span<const Command> commands, std::string& out, Store& store) {
    hashes_.resize(commands.size());
    // TODO(phase 2). execute() (server/handler.hpp) runs one command.
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        if (command.size() < 2) continue;
        hashes_[i] = store.hash_of(command[1]);
        store.prefetch_slot(hashes_[i]);
    }
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        if (command.size() < 2) continue;
        store.prefetch_element(hashes_[i]);
    }
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        execute(command, out, store);
    }
}

}  // namespace myredis
