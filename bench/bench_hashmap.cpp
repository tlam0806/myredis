// Phase 2: how fast is our HashTable at what a GET / SET does, compared with
// the std::unordered_map baseline? Both use the same keys and the same random
// access order, so the numbers compare directly.
// Run the Release build:  ./build/release/myredis_bench

#include <benchmark/benchmark.h>

#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "store/hash_table.hpp"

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

// std::hash<std::string_view> returns the same value as std::hash<std::string>,
// so both tables pay for the same hash function (ours adds mix() on top). It is
// also what Store will use, to look keys up by string_view without a copy.
using MyTable = myredis::HashTable<std::string, std::string, std::hash<std::string_view>>;

MyTable make_my_table(const std::vector<std::string>& keys) {
    MyTable table;
    table.reserve(keys.size());
    for (const auto& k : keys) table.try_emplace(k, "value");
    return table;
}

// Shows the load the table really runs at. With n a power of two, reserve(n)
// rounds the capacity up to 2n, so the load is 0.5 whatever kMaxLoadFactor is
// (as long as it is below 1). To see the effect of tuning kMaxLoadFactor, also
// run sizes that are not powers of two.
void report_load(benchmark::State& state, const MyTable& table) {
    state.counters["load"] =
        static_cast<double>(table.size()) / static_cast<double>(table.capacity());
}

void BM_MyTableGetHit(benchmark::State& state) {
    const auto n = static_cast<std::size_t>(state.range(0));
    const auto keys = make_keys(n);
    const auto order = make_order(n);
    const MyTable table = make_my_table(keys);
    if (table.size() != n) {
        state.SkipWithError("table does not hold every key");
        return;
    }

    std::size_t i = 0;
    for (auto _ : state) {
        const std::string* v = table.find(keys[order[i++ & (order.size() - 1)]]);
        benchmark::DoNotOptimize(v);
    }
    state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
    report_load(state, table);
}

void BM_MyTableSetOverwrite(benchmark::State& state) {
    const auto n = static_cast<std::size_t>(state.range(0));
    const auto keys = make_keys(n);
    const auto order = make_order(n);
    MyTable table = make_my_table(keys);
    if (table.size() != n) {
        state.SkipWithError("table does not hold every key");
        return;
    }

    std::size_t i = 0;
    for (auto _ : state) {
        // Same work as map[key] = "other": the key is always there, so
        // try_emplace finds it and returns its value without building one.
        *table.try_emplace(keys[order[i++ & (order.size() - 1)]]).first = "other";
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(static_cast<int64_t>(state.iterations()));
    report_load(state, table);
}

}  // namespace

// From 1K keys (fits in L1/L2) to 1M keys (well past L3): watch ns/op jump
// as the working set falls out of cache. That jump is what phase 2 attacks.
BENCHMARK(BM_UnorderedMapGetHit)->RangeMultiplier(8)->Range(1 << 10, 1 << 20);
BENCHMARK(BM_MyTableGetHit)->RangeMultiplier(8)->Range(1 << 10, 1 << 20);
BENCHMARK(BM_UnorderedMapSetOverwrite)->RangeMultiplier(8)->Range(1 << 10, 1 << 20);
BENCHMARK(BM_MyTableSetOverwrite)->RangeMultiplier(8)->Range(1 << 10, 1 << 20);

BENCHMARK_MAIN();
