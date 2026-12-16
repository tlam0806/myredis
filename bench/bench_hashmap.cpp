// Phase 2 baseline: how fast is std::unordered_map at what a GET does?
//
// When you write your own hash table, add BM_MyTableGetHit next to this one
// using the same keys and access pattern, so the numbers compare directly.
// Run the Release build:  ./build/release/myredis_bench

#include <benchmark/benchmark.h>

#include <cstdint>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

std::vector<std::string> make_keys(std::size_t n) {
    std::vector<std::string> keys;
    keys.reserve(n);
    for (std::size_t i = 0; i < n; ++i) keys.push_back("key:" + std::to_string(i));
    return keys;
}

// Random access order, precomputed so the RNG is not part of the measurement.
std::vector<uint32_t> make_order(std::size_t n) {
    std::vector<uint32_t> order(1 << 16);
    std::mt19937 rng(42);
    for (auto& i : order) i = static_cast<uint32_t>(rng() % n);
    return order;
}

void BM_UnorderedMapGetHit(benchmark::State& state) {
    const auto n = static_cast<std::size_t>(state.range(0));
    const auto keys = make_keys(n);
    const auto order = make_order(n);
    std::unordered_map<std::string, std::string> map;
    map.reserve(n);
    for (const auto& k : keys) map.emplace(k, "value");

    std::size_t i = 0;
    for (auto _ : state) {
        auto it = map.find(keys[order[i++ & (order.size() - 1)]]);
        benchmark::DoNotOptimize(it);
    }
    state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
}

void BM_UnorderedMapSetOverwrite(benchmark::State& state) {
    const auto n = static_cast<std::size_t>(state.range(0));
    const auto keys = make_keys(n);
    const auto order = make_order(n);
    std::unordered_map<std::string, std::string> map;
    map.reserve(n);
    for (const auto& k : keys) map.emplace(k, "value");

    std::size_t i = 0;
    for (auto _ : state) {
        map[keys[order[i++ & (order.size() - 1)]]] = "other";
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
}

}  // namespace

// From 1K keys (fits in L1/L2) to 1M keys (well past L3): watch ns/op jump
// as the working set falls out of cache. That jump is what phase 2 attacks.
BENCHMARK(BM_UnorderedMapGetHit)->RangeMultiplier(8)->Range(1 << 10, 1 << 20);
BENCHMARK(BM_UnorderedMapSetOverwrite)->RangeMultiplier(8)->Range(1 << 10, 1 << 20);

BENCHMARK_MAIN();
