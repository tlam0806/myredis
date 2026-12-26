#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>

#include "util/cache_line.hpp"

namespace myredis {

// Bounded single-producer, single-consumer queue: a ring buffer that one
// thread pushes into and one other thread pops from, without locks.
//
// - Exactly one producer thread calls try_push(), try_reserve() and publish(),
//   and exactly one consumer thread calls try_pop(), front() and pop().
//   Anything else is a data race.
// - Capacity must be a power of two, so a position maps to a slot with a mask.
// - T must be default-constructible and move-assignable: the slots are T
//   objects that live as long as the queue. try_push() and try_pop() move an
//   item in and out, and leave a moved-from T behind; try_reserve() and
//   front() give access to the slot itself, so an item's memory stays there
//   for the next one.
//
// How it works:
// - head_ and tail_ count pops and pushes since the start; they only grow
//   (2^64 operations never wrap in practice). The queue holds tail_ - head_
//   items, slot index = position & (Capacity - 1).
// - Only the producer writes tail_, only the consumer writes head_. Each side
//   reads the other's counter with acquire and publishes its own with
//   release: the consumer sees a slot's contents once it sees the tail_ that
//   covers it, and the producer reuses a slot only after the consumer has
//   finished with it.
// - Each side keeps a private copy of the other's counter and reloads it only
//   when the copy says full (producer) or empty (consumer). Without it, every
//   push and pop would read a line the other core keeps writing.
// - The producer's fields, the consumer's fields and the slots sit on
//   separate cache lines, so the two cores don't invalidate each other's line
//   on every operation (false sharing).
template <typename T, std::size_t Capacity>
class SpscQueue {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two");
    static_assert(std::is_default_constructible_v<T>);
    static_assert(std::is_move_assignable_v<T>);

public:
    SpscQueue() = default;
    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    static constexpr std::size_t capacity() { return Capacity; }

    // Producer only. Returns false, and leaves `value` untouched, if the
    // queue is full.
    template <typename U>
    bool try_push(U&& value) {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cached_ == Capacity) {
            head_cached_ = head_.load(std::memory_order_acquire);
            if (tail - head_cached_ == Capacity) return false;
        }
        slots_[tail & kMask] = std::forward<U>(value);
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer only. Returns false, and leaves `out` untouched, if the queue
    // is empty.
    bool try_pop(T& out) {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cached_) {
            tail_cached_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cached_) return false;
        }
        out = std::move(slots_[head & kMask]);
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // The four functions below work on an item inside its slot, instead of moving
    // it in and out. The slot's T is never replaced, so the memory it owns stays
    // with it and is there for the next item:
    //
    //   producer:  if (T* slot = q.try_reserve()) { ...fill *slot...; q.publish(); }
    //   consumer:  if (T* item = q.front())       { ...use *item...;  q.pop(); }

    // Producer only: the next free slot, or nullptr if the queue is full. It
    // still holds an old item: overwrite all of it. The consumer can't see the
    // slot before publish(); until then, calling this again gives the same slot.
    T* try_reserve() {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cached_ == Capacity) {
            head_cached_ = head_.load(std::memory_order_acquire);
            if (tail - head_cached_ == Capacity) {
                return nullptr;
            }
        }
        return &slots_[tail & kMask];
    }

    // Producer only: hands the slot from try_reserve() to the consumer. The
    // producer must not touch it any more. Needs a try_reserve() that succeeded.
    void publish() {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        tail_.store(tail + 1, std::memory_order_release);
    }

    // Consumer only: the oldest item, or nullptr if the queue is empty. It stays
    // in the queue, and the producer leaves it alone, until pop().
    T* front() {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cached_) {
            tail_cached_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cached_) {
                return nullptr;
            }
        }
        return &slots_[head & kMask];
    }

    // Consumer only: gives the slot from front() back to the producer, with its
    // T as it is. The consumer must not touch it any more, nor anything that
    // points into it. Needs a front() that succeeded.
    void pop() {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        head_.store(head + 1, std::memory_order_release);
    }

    // Producer only: true if a push would fail right now. If it returns false,
    // the next try_push() succeeds: only the producer fills the queue, and the
    // consumer can only make room. (Not const: it refreshes the cached head.)
    bool full() {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cached_ < Capacity) return false;
        head_cached_ = head_.load(std::memory_order_acquire);
        return tail - head_cached_ == Capacity;
    }

    // Consumer only: true if there is nothing to pop right now. The producer
    // may push right after this returns.
    bool empty() const {
        return head_.load(std::memory_order_relaxed) == tail_.load(std::memory_order_acquire);
    }

private:
    static constexpr std::size_t kMask = Capacity - 1;

    // Producer's line: its counter and its copy of the consumer's.
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
    std::size_t head_cached_ = 0;

    // Consumer's line.
    alignas(kCacheLine) std::atomic<std::size_t> head_{0};
    std::size_t tail_cached_ = 0;

    alignas(kCacheLine) std::array<T, Capacity> slots_{};
};

}  // namespace myredis
