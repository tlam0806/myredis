#include "server/command_batch.hpp"

#include <algorithm>
#include <cassert>

#include "server/handler.hpp"

namespace myredis {

void CommandBatch::run(std::span<const Command> commands, std::string& out, Store& store) {
    for (std::size_t i = 0; i < commands.size(); i += kGroupSize) {
        run_batch(commands.subspan(i, std::min(kGroupSize, commands.size() - i)), out, store);
    }
}

void CommandBatch::run_batch(std::span<const Command> commands, std::string& out, Store& store) {
    assert(commands.size() <= kGroupSize);
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        if (command.size() < 2) continue;
        hashes_[i] = store.hash_of(command[1]);
        store.prefetch_slot(hashes_[i]);
    }
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        if (command.size() < 2) continue;
        entries_[i] = store.prefetch_element(hashes_[i]);
    }
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        if (command.size() < 2) continue;
        if (entries_[i] != nullptr) {
            __builtin_prefetch(entries_[i]->value.data());
        }
    }
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const Command& command = commands[i];
        execute(command, out, store);
    }
}

}  // namespace myredis
