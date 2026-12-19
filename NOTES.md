# Design log

Record every design or optimization decision as one entry, using the template
below. This is the document to review before interviews, so always include
numbers and reasons.

State the machine (CPU, core count, OS) and the benchmark command, so the
measurement can be rerun.

---

## YYYY-MM-DD: <name of the change>

**Problem:** what is slow / wrong, and how was it found (profile, benchmark, test)?

**Change:** what was done, and why this approach instead of the alternatives.

**Results:**

| Metric | Before | After |
|---|---|---|
| throughput (ops/s) | | |
| p99 latency | | |
| cache misses / op | | |

**Lessons:**

---

## Baseline: std::unordered_map (remeasured on the Mac, 2026-12-18)

Machine: Apple M4, 10 cores, macOS 26.5.1. Command:
`./build/release/myredis_bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true`
(median of 5 runs; keys like `key:123`, 5-byte values, random access).

| Keys | GET hit (ns/op) | SET overwrite (ns/op) |
|---|---|---|
| 1K | 12.1 | 13.5 |
| 4K | 15.8 | 16.8 |
| 32K | 19.0 | 19.6 |
| 256K | 30.9 | 31.1 |
| 1M | 64.9 | 70.2 |

Observations:
- ns/op grows about 5× once the data no longer fits in cache (GET 12 → 65 ns).
  This is what the phase 2 hash table has to improve.
- At 256K keys, results vary a lot between runs (17–37%), so treat numbers at
  that size as estimates.
- In the server, GET with 1M keys costs about 393 ns of CPU per request, while
  the map lookup here is only 65 ns. The rest is parsing, writing the reply and
  `malloc`. Also, the lookups here are independent, so the CPU can wait on
  several cache misses at once; in the server there is other work between two
  lookups, which makes that harder. So the micro-benchmark probably
  underestimates the cost of a cache miss in the real server.

---

## 2026-12-16: Phase 1 vs real Redis

Machine: Apple M4, 10 cores, 16 GB, macOS 26.5.1. Redis 8.12.2, persistence off,
1 I/O thread. myredis built with the `release` preset. 50 clients, 3-byte values.

```sh
redis-server --port 16379 --save "" --appendonly no
./build/release/myredis --port 16380
redis-benchmark -p <port> -t set,get -P <pipeline> -r <keys> -n <requests> -c 50
```

Each cell is the median of 5 rounds, with the two servers run alternately. Keys
are loaded before measuring. Rerun everything with `scripts/bench.py`.

**Throughput (requests/s)**

| Pipeline | Keys | Command | myredis | Redis |
|---|---|---|---|---|
| 1 | 100K | SET | 38.4K | 39.2K |
| 1 | 100K | GET | 38.4K | 38.7K |
| 16 | 100K | SET | 613K | 594K |
| 16 | 100K | GET | 605K | 604K |
| 100 | 100K | SET | **2.65M** | 1.73M |
| 100 | 100K | GET | **2.73M** | 2.12M |
| 100 | 1M | SET | 1.73M | 1.57M |
| 100 | 1M | GET | 1.76M | **1.85M** |

**Server CPU time per request (ns): server code / kernel**

| Pipeline | Keys | Command | myredis | Redis |
|---|---|---|---|---|
| 1 | 100K | GET | 1160 / 19600 | 1760 / 19360 |
| 16 | 100K | GET | 250 / 1220 | 393 / 1203 |
| 100 | 100K | SET | 189 / 190 | 418 / 160 |
| 100 | 100K | GET | 172 / 192 | 301 / 170 |
| 100 | 1M | SET | 400 / 174 | 465 / 170 |
| 100 | 1M | GET | 393 / 175 | 352 / 186 |

**p99 (ms)**

| Pipeline | Keys | Command | myredis | Redis |
|---|---|---|---|---|
| 1 | 100K | GET | 1.77 | 1.75 |
| 16 | 100K | GET | 1.50 | 1.43 |
| 100 | 100K | GET | 3.64 | 2.88 |
| 100 | 1M | SET | 5.62 | 3.81 |
| 100 | 1M | GET | 5.54 | 3.28 |

**Memory (RSS) with 1M keys:** myredis 100.6 MB, Redis 72.9 MB, i.e. about 104
and 69 bytes per key. One `unordered_map` node alone is 80 bytes (pointer +
hash 16, key 24, value 24, expiry time 16), not counting the bucket array.

**Observations**

- Without pipelining both are equal, because about 94% of myredis's CPU time is
  in the kernel (`read`, `write`, `kevent`). Optimizing the hash table doesn't
  help there.
- Pipeline 100 and 100K keys: myredis is 53% faster (SET) and 29% faster (GET).
  That doesn't mean the design is better: Redis does more work per command.
- From 100K to 1M keys, myredis's code gets more than 2× slower (GET 172 → 393
  ns), while Redis only gets about 50 ns slower. The commands are identical, only
  the data is bigger, so the most likely cause is cache misses (not measured
  directly with counters yet).
- Redis handles 1M keys better partly thanks to `lookahead 16`: it parses several
  commands ahead and prefetches their keys. With `lookahead 1`, Redis drops by
  about 16%:

  | 1M keys, pipeline 100 (median of 3 rounds) | SET | GET |
  |---|---|---|
  | Redis, lookahead 16 (default) | 1.69M | 2.17M |
  | Redis, lookahead 1 | 1.41M | 1.80M |
  | myredis | 1.69M | 1.75M |

- myredis's p99 is worse at pipeline 100. Cause not found yet.

**Reliability:** other processes were running on the machine during the
measurement, and Redis GET with 1M keys differed by about 17% between two runs.
Don't draw conclusions from differences below 15–20%.

**Lesson:** a sampling profiler can point at the wrong place. In two profiles of
the same SET load with 1M keys, about 35–40% of samples landed in
`parse_command` one time, and in a clock read inside `free` the other time. Most
likely the CPU is waiting for memory, and the wait gets charged to the code that
runs right after it. Comparing two data sizes is more reliable.

**To improve in phase 2:** GET with 1M keys (393 ns) and memory per key (104 bytes).

---

## 2026-12-19: Phase 2, a Robin Hood hash table replaces `std::unordered_map` in Store

**Problem:** in phase 1, GET with 1M keys cost 393 ns of CPU per request,
against 172 ns with 100K keys: twice as slow only because the data is bigger,
most likely because of cache misses. `unordered_map` allocates a separate node
for each element, so every lookup goes through the bucket array and then to a
node somewhere in the heap. Also, `Store` had to build a `std::string(key)` for
every lookup, because `unordered_map::find` doesn't accept a `string_view`
(unless the hash is "transparent", and even then `erase` and `try_emplace`
still don't accept one).

**Change:** `src/store/hash_table.hpp`, then switched `Store` over to it.
- Open addressing, Robin Hood, erase by backward shift: no tombstones, so the
  table doesn't slow down after many erases.
- One slot array holds key, value and hash (the hash is compared before the
  key, and reused on rehash instead of being recomputed). A separate `uint16_t`
  array holds each element's distance from its home slot.
- The hash is mixed (`mix`) before use, because `std::hash<int>` returns the
  number itself. Capacity is a power of 2, max load 0.75. The home slot is
  `hash & (capacity - 1)` instead of `hash % capacity`: same result, but no
  division.
- Lookups take any type the Hash accepts. `Store` uses
  `std::hash<std::string_view>`, so every command looks keys up directly with the
  request's `string_view`, without copying the key.
- A difference to remember: elements move when other keys are inserted or
  erased, so a pointer or `string_view` into the table is only valid until the
  next change to the table (`unordered_map` never moves its nodes).

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. Redis 8.12.2, persistence off.

```sh
./build/release/myredis_bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true
scripts/bench.py          # 5 rounds alternating with Redis, 50 clients, 3-byte values
vmmap --summary <pid>     # separates memory in use from memory malloc keeps
```

*Hash table only* (`myredis_bench`, ns/op, median of 5 runs, measured in the same
session as `unordered_map`). Measured while the table still used
`hash % capacity`, before the switch to `&`:

| Keys | GET `unordered_map` | GET HashTable | SET `unordered_map` | SET HashTable |
|---|---|---|---|---|
| 1K | 12.3 | 14.1 | 13.2 | 16.0 |
| 4K | 15.6 | 14.7 | 16.8 | 17.1 |
| 32K | 17.4 | 17.3 | 19.6 | 20.9 |
| 256K | 23.3 | 24.1 | 25.3 | 23.3 |
| 1M | 55.2 | **46.2** | 57.0 | **38.4** |

At every size above, the table runs at load 0.5: the key counts are powers of 2,
so `reserve(n)` rounds the capacity up to 2n.

*`%` vs `&`* (ns/op): `myredis_bench` built twice, once with `hash % capacity_`
and once with `hash & (capacity_ - 1)`, run alternately for 2 rounds, median of
5 runs per round. Each cell shows the numbers from both rounds:

| Keys | GET `%` | GET `&` | SET `%` | SET `&` |
|---|---|---|---|---|
| 1K | 14.4, 14.3 | **13.2, 13.2** | 15.9, 15.8 | **14.7, 14.6** |
| 256K | 23.3, 20.9 | 19.9, 20.1 | 27.4, 23.4 | 22.2, 22.3 |
| 1M | 37.9, 33.5 | 33.2, 35.5 | 40.7, 37.5 | 36.7, 37.6 |

*Whole server* (`scripts/bench.py`, with `&`), CPU time running server code per
request (ns):

| Keys | Pipeline | Command | Phase 1 | Phase 2 | Redis |
|---|---|---|---|---|---|
| 100K | 1 | GET | 1160 | 960 | 1600 |
| 100K | 16 | GET | 250 | 213 | 380 |
| 100K | 100 | SET | 189 | 157 | 423 |
| 100K | 100 | GET | 172 | 145 | 290 |
| 1M | 100 | SET | 400 | **235** | 454 |
| 1M | 100 | GET | 393 | **223** | 321 |

Throughput (requests/s):

| Keys | Pipeline | Command | Phase 1 | Phase 2 | Redis |
|---|---|---|---|---|---|
| 100K | 1 | GET | 38.4K | 41.4K | 40.8K |
| 100K | 16 | GET | 605K | 622K | 618K |
| 100K | 100 | SET | 2.65M | 2.95M | 1.71M |
| 100K | 100 | GET | 2.73M | 3.06M | 2.2M |
| 1M | 100 | SET | 1.73M | **2.44M** | 1.61M |
| 1M | 100 | GET | 1.76M | **2.51M** | 2.04M |

p99 (ms):

| Keys | Pipeline | Command | Phase 1 | Phase 2 | Redis |
|---|---|---|---|---|---|
| 100K | 100 | GET | 3.64 | 3.25 | 2.98 |
| 1M | 100 | SET | 5.62 | 4.02 | 3.91 |
| 1M | 100 | GET | 5.54 | 3.90 | 3.13 |

Memory (RSS) with 1M keys: **280 MB** (phase 1: 100.6 MB, Redis: 73.1 MB).
With 100K keys: 38.5 MB (Redis: 14.9 MB). `vmmap` with 1M keys:

```
MALLOC_LARGE           148.5M   the current table
MALLOC_LARGE (empty)   137.2M   old tables freed after each rehash, still held by malloc
```

**Observations**

- GET target with 1M keys met: 393 → 223 ns (−43%), now faster than Redis
  (321 ns). SET with 1M keys: 400 → 235 ns (−41%). Throughput up about 42%.
- The extra cost of going from 100K to 1M keys dropped from +221 ns to +78 ns
  (Redis: +31 ns). The hash table removes most of the cost of cache misses, but
  not as much as Redis, which also prefetches keys thanks to `lookahead`.
- In the micro-benchmark (still with `%`), when the data fits in cache (1K keys)
  the new table was 15–20% slower than `unordered_map`: without cache misses only
  CPU work is left, and the new table does extra work: `mix()` and
  `hash % capacity_` (a division).
- Switching `%` to `&` is about 8% faster at 1K keys, with no clear difference at
  1M keys: when the data fits in cache the division matters, and when the CPU is
  waiting for memory the division is hidden. After the switch, at 1K keys the new
  table is only 3–5% slower than `unordered_map` (13.0–13.2 vs 12.6 ns); the rest
  is most likely `mix()`.
- Without pipelining nothing changed significantly: both myredis and Redis went
  up 5–9% compared with the earlier run, so that is the machine, not the hash
  table. Most of the time is still spent in the kernel.
- p99 is clearly better (1M GET 5.54 → 3.90 ms) but still worse than Redis on GET.
- **Memory is much worse**, for two reasons:
  - The table in use is 148.5 MB, about 156 bytes per key (phase 1: about 104).
    Each slot is 72 bytes (key 24, value 24, `optional<TimePoint>` 16, hash 8),
    plus 2 bytes of distance. 1M keys exceed load 0.75 of 2^20 slots, so the
    table doubles to 2^21: about half the slots are empty.
  - 137 MB are old tables (74 MB, 37 MB, 18 MB, ...) freed after each rehash.
    macOS malloc keeps these large blocks for reuse, so they still count in RSS.

**Reliability:** Redis gave numbers close to the 2026-12-16 run (1M keys: GET
2.04M vs 1.85M, SET 1.61M vs 1.57M), so comparing the two phases of myredis is
fair. Redis GET with 1M keys still varied between 1.77M and 2.04M across rounds.
myredis's improvement at 1M keys (about 42%) is much larger than the 15–20% noise.

The micro-benchmark at 1M keys also varies a lot between runs: the same code
(`%`) measured 46.2 ns for GET in the first run but 33.5–37.9 ns in the A/B run.
The first run with `&` gave 32.2 ns, which looked like `&` was 30% faster, but
the alternating A/B run shows almost no difference.

**Lessons:**
- Open addressing clearly wins when the data doesn't fit in cache, but can lose
  when it does, if each lookup costs extra computation. Only measuring several
  data sizes shows both sides.
- To compare two versions of the code, build both and run them alternately in
  the same session. Numbers from two separate runs can differ by up to 30% (as
  with `%` and `&` at 1M keys).
- RSS isn't only live data: the allocator keeps memory that was freed.
  `vmmap --summary` separates the two.
- With power-of-2 capacities, the real load ranges from 37.5% to 75% depending on
  the key count. Measuring with key counts that are powers of 2 always gives load
  50%, so changing `kMaxLoadFactor` shows no difference: other sizes must be
  measured too.

**Next steps:**
- Shrink the slot from 72 to 64 bytes: store the expiry time as one `int64_t`
  with a special value for "no expiry", instead of a 16-byte `optional`. 64
  divides the cache line evenly (128 bytes on Apple M chips, 64 on x86), so no
  slot straddles two cache lines.
- Try a higher maximum load: about 980K keys fit in 2^20 slots if up to 0.95 is
  allowed.
- Give old tables back to the OS (`mmap`/`munmap` for large tables), or rehash a
  bit at a time (incremental rehash, on the roadmap) so the old and new tables
  don't both have to be held at full size.
