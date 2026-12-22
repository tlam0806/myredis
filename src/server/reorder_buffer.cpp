#include "server/reorder_buffer.hpp"

namespace myredis {

ReorderBuffer::ReorderBuffer(std::size_t capacity) :
    buffer_(capacity)
{
}

bool ReorderBuffer::full() const {
    // TODO: your code.
    return next_to_reserve - next_to_drain == buffer_.size();
}

bool ReorderBuffer::empty() const {
    // TODO: your code.
    return next_to_reserve - next_to_drain == 0;
}

ReorderBuffer::Sequence ReorderBuffer::reserve() {
    // TODO: your code.
    return next_to_reserve++;
}

void ReorderBuffer::put(Sequence seq, std::string bytes) {
    // TODO: your code.
    std::size_t index = seq % buffer_.size();
    buffer_[index] = std::move(bytes);
}

void ReorderBuffer::drain(std::string& out) {
    // TODO: your code.
    while (!empty()) {
        std::size_t index = next_to_drain % buffer_.size();
        if (buffer_[index].empty()) return;
        ++next_to_drain;
        out += buffer_[index];
        buffer_[index].clear();
    }
}

}  // namespace myredis
