#pragma once

#include <cstddef>

namespace myredis {

// Cache line size of the target, for alignment and padding.
//
// Not std::hardware_destructive_interference_size: libc++ reports 64 on arm64,
// but Apple M-series cores use 128-byte lines. Two atomics 64 bytes apart
// would still share a line there and bounce between cores (false sharing).
// 128 is also safe on x86 (64-byte lines, but the adjacent-line prefetcher
// pulls lines in pairs).
inline constexpr std::size_t kCacheLine = 128;

}  // namespace myredis
