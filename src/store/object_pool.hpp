#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include <sys/mman.h>

namespace myredis {

// Phase 2: a pool of T objects, addressed by 32-bit indexes. The hash table's
// slots will hold an index into a pool instead of the entry itself, so an empty
// slot costs a few bytes instead of a whole entry.
//
// The design, decided on 2026-12-20:
//  - Objects live in chunks of ChunkSize slots. Growing the pool adds a chunk
//    and never moves the objects already there, so an index, a reference and a
//    pointer to an object all stay valid until that object is released.
//  - A released slot is reused by a later allocate(), without extra memory per
//    slot to remember which slots are free.
//  - Chunks of at least 64 KiB come straight from the OS (mmap), like the hash
//    table's large arrays, so destroying the pool gives their memory back at
//    once: macOS malloc, and ASan's quarantine, would keep it. A pool adds a
//    chunk only once per ChunkSize objects, so the two system calls and the
//    rounding up to a 16 KiB page cost little from 4 pages up. Smaller chunks
//    (tests) use operator new.
//  - The pool doesn't know which of its slots are live. Whoever owns the
//    indexes (the hash table) must release every object before the pool is
//    destroyed.
//
// Not copyable: nothing needs it.
template <class T, std::size_t ChunkSize = std::size_t{1} << 16>
class ObjectPool {
public:
    using Index = std::uint32_t;
    static constexpr std::size_t kChunkSize = ChunkSize;

    static_assert(ChunkSize > 0 && (ChunkSize & (ChunkSize - 1)) == 0,
                  "ChunkSize must be a power of two");
    static_assert(ChunkSize <= (std::size_t{1} << 32), "an Index must reach every slot of a chunk");

    // Allocates nothing.
    ObjectPool() = default;

    // Every object must have been released (checked by an assert).
    ~ObjectPool() {
        assert(living_ == 0);
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    // Takes other's chunks: indexes into `other` are now indexes into this pool,
    // and references to its objects stay valid. `other` is left empty, with
    // capacity 0, and can still be used.
    ObjectPool(ObjectPool&& other) noexcept :
        ObjectPool()
    {
        swap(other);
    }

    // Same, but this pool must not hold live objects (checked by an assert).
    ObjectPool& operator=(ObjectPool&& other) noexcept {
        assert(living_ == 0);
        ObjectPool tmp = std::move(other);
        // TODO(phase 2)
        swap(tmp);
        return *this;
    }

    void swap(ObjectPool& other) {
        std::swap(chunks_, other.chunks_);
        std::swap(free_, other.free_);
        std::swap(next_index_, other.next_index_);
        std::swap(living_, other.living_);
    }

    // Builds a T in place from `args` (no temporary T is moved or copied, so T
    // doesn't need to be movable) and returns its index. Reuses a released slot
    // if there is one; otherwise adds a chunk when every slot is taken.
    template <class... Args>
    Index allocate(Args&&... args) {
        reserve(++living_);
        if (free_ != kNoFree) {
            Index ret = free_;
            free_ = union_at(free_).next;
            std::construct_at(&union_at(ret).value, std::forward<Args>(args)...);
            return ret;
        }
        std::construct_at(&union_at(next_index_).value, std::forward<Args>(args)...);
        return next_index_++;
    }

    // Destroys the object at `index`, which must be live. The slot may be
    // handed out again by a later allocate().
    void release(Index index) {
        --living_;
        std::destroy_at(&union_at(index).value);
        union_at(index).next = free_;
        free_ = index;
    }

    // The object at `index`, which must be live.
    T& operator[](Index index) {
        return const_cast<T&>(std::as_const(*this)[index]);
    }

    const T& operator[](Index index) const {
        return union_at(index).value;
    }

    // Live objects: allocated and not released yet.
    std::size_t size() const {
        // TODO(phase 2)
        return living_;
    }

    bool empty() const { return size() == 0; }

    // Slots in the chunks allocated so far, live or not: a multiple of
    // ChunkSize.
    std::size_t capacity() const {
        // TODO(phase 2)
        return ChunkSize * chunks_.size();
    }

    // Makes room for `n` live objects in total: until size() reaches n,
    // allocate() adds no chunk. Never shrinks the pool.
    void reserve(std::size_t n) {
        while (capacity() < n) {
            chunks_.push_back(ChunkPtr(new_chunk()));
        }
    }

private:
    constexpr static Index kNoFree = std::numeric_limits<Index>::max();
    union Entry {
        T value;
        Index next;
        Entry() {}
        ~Entry() {}
    };
    struct Chunk {
        std::array<Entry, ChunkSize> entries;  
    };
    static_assert(alignof(Chunk) <= 4096, "mmap aligns to pages, no more");

    static constexpr std::size_t kMmapThreshold = std::size_t{1} << 16;  // 64 KiB
    static constexpr bool kMmapChunks = sizeof(Chunk) >= kMmapThreshold;

    // A chunk whose slots are left uninitialized (no zeroing).
    static Chunk* new_chunk() {
        void* p;
        if constexpr (kMmapChunks) {
            p = mmap(nullptr, sizeof(Chunk), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) throw std::bad_alloc();
        } else {
            p = ::operator new(sizeof(Chunk), std::align_val_t{alignof(Chunk)});
        }
        return ::new (p) Chunk;  // default-initialization: Entry's constructor does nothing
    }

    struct ChunkDeleter {
        void operator()(Chunk* chunk) const noexcept {
            chunk->~Chunk();  // destroys no T: release() already did
            if constexpr (kMmapChunks) {
                munmap(chunk, sizeof(Chunk));
            } else {
                ::operator delete(chunk, std::align_val_t{alignof(Chunk)});
            }
        }
    };
    using ChunkPtr = std::unique_ptr<Chunk, ChunkDeleter>;

    struct Location {
        Index chunk_index;
        Index offset;
    };

    Location locate(Index index) const {
        assert(index / (Index)ChunkSize < (Index)chunks_.size());
        return Location{index / (Index)ChunkSize, index % (Index)ChunkSize};
    }

    const Entry& union_at(Index index) const {
        Location location = locate(index);
        return chunks_[location.chunk_index]->entries[location.offset];
    } 

    Entry& union_at(Index index) {
        return const_cast<Entry&>(std::as_const(*this).union_at(index));
    } 

    std::vector<ChunkPtr> chunks_;
    Index free_ = kNoFree;
    Index next_index_ = 0;
    std::size_t living_ = 0;
};

}  // namespace myredis
