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
  don't both have to be held at full size. (`mmap`/`munmap`: done, see the next
  entry.)

---

## 2026-12-19: Phase 2, large tables come from `mmap` and go back with `munmap`

**Problem:** with 1M keys, myredis used 281–292 MB of RSS, but the table itself
is only about 148 MB. `vmmap` showed 137 MB of `MALLOC_LARGE (empty)`: the old
tables freed after each rehash (74, 37, 18 MB, ...). `free` gives memory back to
malloc, not to the OS, and macOS malloc keeps large freed blocks in case the same
size is asked for again. A table that only grows never asks again. (glibc on
Linux gives large blocks back to the OS by default, so this is mostly a macOS
problem.)

**Change:** `HashTable` gets its two arrays from `allocate<T>(n)` and frees them
with `deallocate<T>(p, n)`:
- Arrays of 1 MiB or more come from `mmap(MAP_PRIVATE | MAP_ANONYMOUS)` and are
  freed with `munmap`, which gives the pages back to the OS at once. Memory from
  `mmap` also starts zeroed.
- Smaller arrays still use `std::allocator`.
- When `mmap` fails it returns `MAP_FAILED`, which is `(void*)-1`, not `nullptr`.
  It is checked and turned into `std::bad_alloc`, as `new` would do.
- Both functions choose the branch from `n * sizeof(T)`, which is the same when
  the array is allocated and when it is freed (`capacity_` both times), so every
  array is freed the way it was allocated.

Why 1 MiB: what `mmap`, writing once to every page, and `munmap` cost on this
Mac (pages are 16 KiB):

| Size | Pages | Total (µs) | Per page (µs) |
|---|---|---|---|
| 16 KiB | 1 | 3.8 | 3.83 |
| 64 KiB | 4 | 7.9 | 1.96 |
| 256 KiB | 16 | 14.3 | 0.89 |
| 1 MiB | 64 | 35.6 | 0.56 |
| 4 MiB | 256 | 148.7 | 0.58 |
| 36 MiB | 2304 | 1310 | 0.57 |

About 3 µs is a fixed cost (two system calls); the rest is one page fault per
page. At 1 MiB the fixed cost is under 10% of the total, and rounding up to whole
pages wastes at most 1.6%. A first draft used 512 bytes: 10,000 tables of 10 keys
then took **157.1 MiB instead of 9.5 MiB**, because each table of 16 slots
(896 bytes) took a whole 16 KiB page. One `Store` has a single table, so this
doesn't show today, but Redis hashes and sets will be many small tables. Linux
also limits a process to about 65,530 separate mappings by default
(`vm.max_map_count`). For comparison, glibc's malloc switches to `mmap` at
128 KiB by default.

Two new tests:
- `LargeTablesWorkLikeSmallOnes`: insert, erase, copy, move, clear and look up on
  a table that takes the `mmap` path (600K elements, 16 MiB of slots), and every
  object destroyed exactly once.
- `GivesTheMemoryOfLargeTablesBackToTheOs`: 1M keys, then once the table is
  destroyed the process's footprint must be back within 8 MiB of where it
  started. Before the change it failed every time: the process still held 33 MiB
  (Release) or 81 MiB (ASan, whose quarantine also keeps freed blocks). After the
  change it passed 10 runs out of 10 in both builds.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1.

```sh
./build/release/myredis_bench_memory      # Store with 1M keys
scripts/bench.py --rounds 3 --servers myredis --myredis <binary>   # old binary, then new
vmmap --summary <pid>
```

Memory (old and new versions measured in the same session):

| Metric | Before | After |
|---|---|---|
| `myredis_bench_memory`, OS footprint, 1M keys | 290.2 MiB | **150.2 MiB** |
| Server RSS, 1M keys (`bench.py`) | 281.0 MB | **152.0 MB** |
| Server RSS, 100K keys | 38.4 MB | **21.4 MB** |
| 10,000 tables of 10 keys | 9.5 MiB | 9.5 MiB |

`vmmap` with 1M keys now shows `VM_ALLOCATE 148.0M`, the table's two arrays from
`mmap`, and no `MALLOC_LARGE` at all. malloc's statistics don't count `mmap`
memory, so `myredis_bench_memory` now names its rows "malloc in use" and
"outside malloc".

Whole server, pipeline 100, 50 clients, 3 rounds per binary, old binary first:

| Keys | Command | Before (req/s) | After (req/s) | Before (CPU ns/req) | After (CPU ns/req) |
|---|---|---|---|---|---|
| 100K | SET | 2.92M | 2.89M | 161 | 161 |
| 100K | GET | 3.03M | 2.97M | 146 | 150 |
| 1M | SET | 2.47M | 2.42M | 230 | 235 |
| 1M | GET | 2.53M | 2.47M | 219 | 224 |

A run of the new binary just before these gave 2.57M GET and 219 ns at 1M keys,
so these differences are within run-to-run noise (about 4%). Once the table has
grown, GET and SET don't allocate at all.

Loading 1M keys like `key:000000000042` into a
`HashTable<std::string, std::string>` (18 regrowths), in ms:

| | Before | After |
|---|---|---|
| First load in a new process (median of 5) | 167.0 | 168.1 |
| Load repeated in the same process (median of 7, two runs) | 155.6, 156.3 | 171.6, 171.5 |

**Observations**
- Memory with 1M keys is about halved. The 150 MiB left is the table itself
  (about 155 bytes per key). Phase 1 used 100.6 MB and Redis 73.1 MB: the slot
  size and the load factor are what remain (next steps).
- In a new process both versions take fresh pages from the OS and pay a page
  fault on each, so the first load costs the same. A repeated load is 10% slower:
  the old version reuses blocks malloc kept, which are already in RAM, while
  every page from `mmap` faults the first time it is written. Faults on the
  roughly 230 MiB of fresh pages explain about 8 ms of the 16 ms; the rest wasn't
  investigated. This only matters if large tables are made and destroyed over
  and over.
- Arrays under 1 MiB still go through malloc, which keeps them after they are
  freed: `MALLOC_SMALL (empty)` is 1.9 MB with 1M keys.
- During a rehash both tables are still alive: at 1M keys, about 74 MiB (old)
  plus 148 MiB (new) at the peak.

**Lessons:**
- `free` gives memory back to the allocator, not necessarily to the OS. To decide
  when memory goes back, ask the OS directly with `mmap`/`munmap`, which is what
  malloc itself does for large blocks.
- `mmap` has a fixed cost and works in whole pages, so it only suits large
  blocks. Choosing the threshold took data: the cost per page, and a workload
  with many small tables, which one `Store` doesn't have.
- Memory must be freed the way it was allocated. While writing this, one
  constructor still used `std::allocator` while the destructor called `munmap`.
  ASan didn't report it where it happened: the program crashed later inside an
  unrelated `new`, most likely because `munmap` had removed part of ASan's own
  heap.
- A memory test must run in a new process. With `--gtest_repeat`, memory held by
  one run is already counted in "before" for the next, and the test falsely
  passed once in 10 on the old code.
- A new allocation path needs the measurement tools to follow: malloc's
  statistics showed 0 bytes in use, because they don't see `mmap` memory.

**Next steps:**
- Shrink the slot from 72 to 64 bytes: store the expiry time as one `int64_t`
  with a special value for "no expiry", instead of a 16-byte `optional`. (Done,
  with a `TimePoint` instead of an `int64_t`: see the next entry.)
- Try a higher maximum load (up to about 0.95).
- Incremental rehash (on the roadmap), so the old and new tables don't both have
  to be held at full size.

---

## 2026-12-19: Phase 2, the hash table slot shrinks from 72 to 64 bytes

**Problem:** each slot of the table inside `Store` took 72 bytes:

| Bytes | Field |
|---|---|
| 0–23 | key (`std::string`) |
| 24–47 | value (`std::string`) |
| 48–63 | expiry, `std::optional<TimePoint>`: 8 for the time, 1 for the flag, 7 of padding |
| 64–71 | hash |

`optional` adds a 1-byte flag, and the size of a struct is rounded up to a
multiple of its alignment (8 here), so 7 bytes were wasted in each of the 2M
slots at 1M keys. And 72 doesn't divide a cache line: on Apple M chips (128-byte
lines) half the slots straddle two lines (16 slots fill 9 lines, and 8 of them
cross a line boundary), and on x86 (64-byte lines) every slot does.

**Change:** `Store::Entry::expires_at` is now a plain `TimePoint`, and the
special value `Store::kNever = TimePoint::max()` means "no expiry".
- `TimePoint` rather than a raw `int64_t`: the same 8 bytes and the same machine
  code, but the compiler still refuses to mix it with plain numbers or other
  units.
- `max()` rather than zero: no real expiry reaches it (about 292 million years
  in milliseconds), while zero is a real time for a clock that starts at its
  epoch, as a test clock can.
- The trap: never compute with `kNever` (`kNever + x` overflows). `ttl()`
  compares with it before subtracting.
- The slot is now 64 bytes: key 24, value 24, expiry 8, hash 8. That is two
  slots per 128-byte line on Apple M chips and one per 64-byte line on x86, and
  none straddle, since large tables come from `mmap` and start on a page
  boundary. (libstdc++ on Linux has a 32-byte `std::string`, so there the slot
  goes from 88 to 80 bytes.)

**A slowdown that only measuring caught:** the first version of `find` checked
`entry->expires_at <= now_()`, one comparison, since no time is later than
`kNever`. Every test passed, but GET got 37% slower (1M keys: 56.6 → 77.6 ns),
even at 10K keys, where everything fits in cache. The old check,
`entry->expires_at && *entry->expires_at <= now_()`, never read the clock for a
key without an expiry, because `&&` stops at the first false test. The new one
read it on every lookup: a call through `std::function` plus a read of the
system clock. That cost about 7 ns at 10K and 100K keys, and 21 ns at 1M keys
(not investigated; a guess is that the call keeps the CPU from starting the next
lookup's memory access early). The fix tests the cheap condition first:
`entry->expires_at != kNever && entry->expires_at <= now_()`.

Two new tests:
- `KeysWithoutExpiryDontReadTheClock` counts clock reads during `get`,
  `exists`, `ttl`, `incr` and `del` on keys without an expiry: it must be 0. On
  the first version it was 5.
- `EntryIsTheValueAndTheExpiryWithNoPadding`: a `static_assert` that
  `Store::Entry` is exactly a `std::string` plus a `TimePoint`.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1.

```sh
./build/release/myredis_bench_memory [keys]
# Store::get: 4M hits on random keys, median of 7 passes (a scratch program,
# built once per version, the versions run alternately)
scripts/bench.py --rounds 2 --servers myredis --myredis <binary>   # old, new, new, old
```

Memory (`myredis_bench_memory`, OS footprint):

| Keys | 72-byte slot | 64-byte slot |
|---|---|---|
| 1M | 149.4–150.2 MiB | **133.3–134.0 MiB** (−11%) |
| 100K | 19.3–19.4 MiB | **17.2 MiB** |

2^21 slots × 8 bytes = 16 MiB, exactly the difference at 1M keys.

`Store::get`, ns per hit (range over 3 alternating runs; the middle column comes
from an earlier session):

| Keys | 72-byte slot | 64-byte, clock read on every lookup | 64-byte, final |
|---|---|---|---|
| 1M | 56.6–57.5 | 77.5–78.5 | **52.7–53.2** (−7%) |
| 100K | 15.2–15.5 | 22.7–23.4 | **14.1–14.3** (−7%) |
| 10K | 19.4–19.7 | 26.0–26.5 | **19.0–19.2** (−2%) |

Whole server (`scripts/bench.py`, pipeline 100, 50 clients). The machine slowed
down during the run: without pipelining, where nearly all the time is spent in
the kernel and the slot can't matter, throughput fell from 43.1K to 37.2K
requests/s between the first run and the last. The runs went old, new, new, old,
so each cell averages a version's two runs, which cancels a steady drift:

| Keys | Command | 72-byte (req/s) | 64-byte (req/s) | 72-byte (CPU ns/req) | 64-byte (CPU ns/req) |
|---|---|---|---|---|---|
| 100K | SET | 2.85M | 2.94M | 167 | 158 |
| 100K | GET | 2.93M | 3.07M | 154 | 142 |
| 1M | SET | 2.40M | 2.50M | 239 | 224 |
| 1M | GET | 2.46M | 2.59M | 228 | 212 |

Server RSS: 152.0 → 135.9 MB with 1M keys, 21.4 → 19.2 MB with 100K keys.

Every average leans the same way (3–5% more requests/s, 5–8% less CPU), but the
same averaging still left 3–5% differences in the runs without pipelining, where
the slot can't matter. And `Store::get` saves about 4 ns out of about 220 ns of
CPU per request, about 2%. So the whole-server gain is within noise: the
`Store::get` numbers above are the reliable ones.

**Observations**
- The gain is 7% once the table no longer fits in cache (100K and 1M keys) and
  2% at 10K keys: what fewer slots straddling two lines, and more slots per
  line, would give.
- With 1M keys the table is now 134 MiB, 140 bytes per key (phase 1: 100.6 MB,
  Redis: 73.1 MB). At 1M keys the table is only 48% full, so the maximum load
  factor is the next lever.
- Both versions are slower at 10K keys than at 100K. Not investigated yet.

**Lessons:**
- `optional<T>` costs a flag plus padding up to the alignment of `T`: 16 bytes
  for an 8-byte `T`. A special value costs nothing, but it must be a value that
  can never occur, and code must never compute with it.
- Changing how data is stored can silently remove a shortcut the old code had
  by accident: the "has a value" test of `optional` also skipped the clock
  read. Tests check results, not cost, so only the benchmark caught it. A test
  now counts clock reads.
- A slowdown that stays the same when the data fits in cache points at extra
  CPU work, not memory.

**Next steps:**
- Try a higher maximum load: 1M keys in 2^20 slots is a load of 0.954, so a
  maximum of 0.96 would halve the table at that size. (Measured: kept 0.75, see
  the next entry.)
- Read the clock once per batch of commands instead of once per lookup of a key
  that has an expiry, if such keys become common.
- Incremental rehash (on the roadmap).

---

## 2026-12-19: Phase 2, maximum load factor sweep: keep 0.75

**Problem:** with 1M keys the table is only 48% full (2^21 slots), so about half
of its 132 MiB holds empty slots. A higher maximum load lets the table fill up
more before it doubles. Is there a better value than 0.75?

**Change:** none to the code: `kMaxLoadFactor` stays 0.75. Seven values were
measured with a scratch program, built once per value against a copy of
`hash_table.hpp` with that value and a measurement-only `mean_probe_distance()`.
The table is `HashTable<std::string, Store::Entry, std::hash<std::string_view>>`,
so slots are 64 bytes as in `Store`. For each value:
- insert: average time per insert while loading the keys, regrowth included;
- GET hit: 4M lookups of random keys that are there, median of 5 passes;
- GET miss: 4M lookups of keys that aren't there, median of 5 passes;
- erase + insert: erase up to 100K random keys, then insert them back, time per
  key, median of 5 passes;
- mean and max distance of an element from its home slot.

Three rounds over the seven values, in reverse order in the second round. Each
cell is the median of the three rounds; the largest spread of GET hit between
rounds was 3.7 ns.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. Times in ns.

*Same table size, each filled to its maximum load* (2^20 slots, 66 MiB, the
largest key count that doesn't regrow). This is the cost of the load itself:

| Max load | Keys | Insert | GET hit | GET miss | Erase + insert | Mean distance | Max distance |
|---|---|---|---|---|---|---|---|
| **0.75** | 786K | 83.1 | **54.5** | 58.3 | 236 | 1.51 | 23 |
| 0.80 | 839K | 88.5 | 68.3 | 65.1 | 286 | 2.01 | 27 |
| 0.85 | 891K | 98.6 | 90.3 | 71.2 | 380 | 2.87 | 38 |
| 0.875 | 918K | 105.9 | 97.4 | 78.2 | 434 | 3.55 | 53 |
| 0.90 | 944K | 117.1 | 104.0 | 82.7 | 508 | 4.58 | 63 |
| 0.95 | 996K | 165.5 | 112.7 | 89.6 | 899 | 9.78 | 108 |
| 0.96 | 1.007M | 191.5 | 116.8 | 92.8 | 1097 | 12.43 | 134 |

*Exactly 1M keys*, the capacity the table picks for itself:

| Max load | Slots | Memory | Insert | GET hit | GET miss | Erase + insert |
|---|---|---|---|---|---|---|
| 0.75 | 2^21 | 132 MiB | 96.3 | 42.1 | 33.2 | 119 |
| 0.80 | 2^21 | 132 MiB | 103.2 | 43.1 | 34.1 | 117 |
| 0.85 | 2^21 | 132 MiB | 113.3 | 42.7 | 33.4 | 120 |
| 0.875 | 2^21 | 132 MiB | 122.7 | 42.2 | 33.5 | 119 |
| 0.90 | 2^21 | 132 MiB | 133.0 | 42.5 | 34.2 | 123 |
| 0.95 | 2^21 | 132 MiB | 184.4 | 42.2 | 33.8 | 118 |
| 0.96 | 2^20 | **66 MiB** | 184.3 | **113.4** | **94.0** | **971** |


*Theory, and memory over all key counts:*

| Max load | Mean distance, linear probing theory | Measured | Slots per key, average | Memory vs 0.75 |
|---|---|---|---|---|
| 0.75 | 1.50 | 1.51 | 1.92 | — |
| 0.80 | 2.00 | 2.01 | 1.80 | −6% |
| 0.85 | 2.83 | 2.87 | 1.70 | −12% |
| 0.875 | 3.50 | 3.55 | 1.65 | −14% |
| 0.90 | 4.50 | 4.58 | 1.60 | −17% |
| 0.95 | 9.50 | 9.78 | 1.52 | −21% |
| 0.96 | 12.00 | 12.43 | 1.50 | −22% |

The theory column is Knuth's average for a successful search with linear
probing, (1 + 1/(1 − load)) / 2 probes, minus the home slot itself. The average
slots per key, 1 / (max load × ln 2), assumes key counts spread evenly on a log
scale: with doubling, the real load always lies between half the maximum and the
maximum.

**Observations**
- The cost of a lookup climbs fast with the load: from 0.75 to 0.80 GET is 25%
  slower when the table is full, and 79% slower at 0.875. Erase + insert climbs
  even faster (+84% at 0.875, 3.8× at 0.95), because both have to shift longer
  runs of slots.
- With 1M keys, every value from 0.75 to 0.95 gives the same table: 1M keys fit
  in 2^20 slots only from a load of 0.954. Only 0.96 halves the memory, and then
  GET is 2.7× slower and erase + insert 8× slower. A single key count can make a
  value look useless (0.75 to 0.95) or magic (0.96).
- Loading 1M keys still gets slower with a higher maximum (96 → 184 ns per
  insert at 0.95) even though the final table is the same: every intermediate
  table fills up to the maximum before it doubles.
- Robin Hood doesn't shorten the average distance: the measured averages match
  plain linear probing's within 4%. It only shortens the longest ones (the
  hash table tests measured 22–24 with Robin Hood, 113–225 with plain linear
  probing, on the same keys at about 76% full).
- The lookup gets slower by more than the extra steps should cost. A guess, not
  verified: the walk becomes long and of unpredictable length, so the CPU can't
  guess where the loop ends, and can no longer start the memory access of the
  next lookup early.

**Decision:** keep 0.75. 0.80 saves 6% of memory on average for 25% slower GET
in a full table, 0.875 and 0.90 cost 79–91% on GET for 14–17%, and 0.95 and
0.96 more than double it for 21–22%. They would also break the test `CapacityIsAPowerOfTwoAndNeverTooFull`, which
checks that the table is never more than 95% full.

**Lessons:**
- With a table that doubles, the maximum load factor changes memory only for the
  key counts just below each doubling. Measure several key counts, plus the
  worst point (just before regrowth), which decides the slowest lookups.
- Check the theory first: linear probing's formula predicted the measured
  distances within 4%, and with it the shape of the whole sweep.
- Memory is better attacked through the layout: every empty slot still costs
  66 bytes, and about half the slots are empty.

**Next steps:**
- A compact layout, like Python's `dict`: probe over an array of 4-byte indices
  (plus the 2-byte distances), and keep the 64-byte entries themselves in a
  dense array. With 1M keys: about 12 MiB of indices and distances plus 61 MiB
  of entries, about 73 MiB instead of 132, if the entries array comes from
  `mmap`, where pages never written cost no memory. It costs one more memory
  access per lookup, which has to be measured.
- Read the clock once per batch of commands (see the previous entry).
- Incremental rehash (on the roadmap).

---

## 2026-12-20: myredis vs Redis on the current code, with max latency and a growth run

**Problem:** the last comparison with Redis (2026-12-19) was made before the
`mmap` and 64-byte-slot changes, and it could not show the next problem to fix.
When the table doubles, it moves every element at once, inside one SET, and the
single-threaded server answers nobody meanwhile. `scripts/bench.py` missed that
for two reasons: it loads the keys before measuring, so no doubling happens
during a measurement, and it reported p99, which one pause per doubling barely
moves.

**Change:** `scripts/bench.py` now also reports the **max** latency (the
slowest request of a measurement), and ends with a **growth run**: each round
starts a fresh, empty server and sends 3M SETs on random keys out of 100M
(about 2.96M distinct keys), pipeline 16, so the table doubles during the
measurement. Nothing changed in the server.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. Redis 8.12.2, persistence off. 50
clients, 3-byte values, median of 5 rounds alternating between the servers.

```sh
scripts/bench.py   # about 10 minutes
```

*Steady state* (keys loaded before measuring):

| Keys | Pipeline | Command | myredis req/s | Redis req/s | myredis p99 (ms) | Redis p99 (ms) | myredis max (ms) | Redis max (ms) |
|---|---|---|---|---|---|---|---|---|
| 100K | 1 | SET | 40.8K | 41.2K | 1.57 | 1.69 | 2.17 | 2.29 |
| 100K | 1 | GET | 40.1K | 40.5K | 1.76 | 1.74 | 2.73 | 2.83 |
| 100K | 16 | SET | 631K | 624K | 1.43 | 1.64 | 2.22 | 2.58 |
| 100K | 16 | GET | 631K | 634K | 1.52 | 1.42 | 2.25 | 2.16 |
| 100K | 100 | SET | **2.86M** | 1.70M | 3.47 | 3.81 | 4.58 | 8.12 |
| 100K | 100 | GET | **3.01M** | 2.20M | 3.32 | 2.99 | 4.70 | 4.05 |
| 1M | 100 | SET | **2.51M** | 1.64M | 3.91 | 3.79 | 4.50 | 5.00 |
| 1M | 100 | GET | **2.59M** | 2.07M | 3.77 | **3.10** | 4.44 | 4.17 |

CPU running server code per request (ns), pipeline 100: 100K SET 169 vs 424,
100K GET 152 vs 291, 1M SET 228 vs 450, 1M GET 213 vs 316.

Memory (RSS) after loading: 100K keys 19.2 vs 14.9 MB, 1M keys **134.9 vs
73.0 MB**.

*Growth run* (fresh empty server, 3M SETs, almost all new keys):

| Server | requests/s | p99 (ms) | max (ms), median | max (ms), min–max | RSS at the end |
|---|---|---|---|---|---|
| myredis | 592K | 1.79 | **38.0** | 37.3–59.5 | 266.6 MB |
| Redis | 580K | 2.10 | **3.7** | 3.3–10.6 | 221.9 MB |

*The pause itself*, without the network: a scratch program timed every
`Store::set` while loading 2M keys into one `Store` (`-O2`, 3 runs):

| | time |
|---|---|
| a typical SET (median) | 0.042 µs |
| SET p99.99 | 1.2–1.6 µs |
| the SET that doubles the table at 786,433 keys | 16.5–22.1 ms |
| the SET that doubles the table at 1,572,865 keys | **33.4–46.6 ms** |

**Observations**
- Throughput with pipeline 100 is unchanged since 2026-12-19 within noise
  (1M keys: SET 2.44M → 2.51M, GET 2.51M → 2.59M), still 25–68% above Redis.
  CPU per request in server code is 40–67% of Redis's.
- p99 at 1M keys is still worse than Redis on GET (3.77 vs 3.10 ms), while
  throughput is higher. The cause is still not known.
- Max latency is similar to Redis when the table doesn't grow (4–5 ms with
  pipeline 100 for both).
- When the table grows, the max latency is **38 ms vs 3.7 ms**: about one
  doubling at 1.57M keys, exactly the pause the scratch program measured (33–47
  ms). p99 doesn't see it (1.79 vs 2.10 ms, even better than Redis): one pause
  per doubling is far fewer than 1% of the requests. Each doubling takes twice
  as long as the previous one, so the one at 6.3M keys would take about 150 ms.
- Redis doesn't pause because it rehashes incrementally: during a resize it
  keeps both tables and moves a few buckets on each operation.
- Memory: myredis still uses 1.85× Redis's memory at 1M keys. During the growth
  run the gap is smaller (266.6 vs 221.9 MB at about 2.96M keys), because at
  that count myredis's table is fuller (2.96M keys in 2^22 slots, 71%).

**Lessons:**
- p99 hides rare pauses. A pause once per doubling is invisible in p99 and
  obvious in max: measure the max, or p99.99, when looking for stalls.
- A benchmark that loads its data first never measures the cost of growing.
  Measure the growth path on its own.

**Next steps:**
- Incremental rehash: during a doubling, keep the old table and move a few of
  its slots on each insert. The minimum rate, if one step moves one element or
  skips one empty slot: the old table (C slots, 0.75C elements) needs up to
  1.75C steps, and the new table (2C slots) takes about 0.75C inserts before it
  would have to grow itself, so 1.75 / 0.75 = 2.33, rounded up to 3 steps per
  insert.

## 2026-12-20: Phase 2, incremental rehash: the doubling pause goes from 38 ms to 3.6 ms

**Problem:** when the table doubled, one SET moved every element into the new
table while the single-threaded server answered nobody. The growth run of the
previous entry measured a max latency of 38.0 ms against 3.7 ms for Redis, and
the pause doubles with the table.

**Change:** `IncrementalHashTable` (`src/store/incremental_hash_table.hpp`)
wraps two `HashTable`s, and `Store` now uses it.
- When the table would grow, it starts a *migration* instead: the current
  table becomes the old table, and a new one with twice the slots takes every
  new key. The old table only shrinks. `find` and `erase` look in both tables.
- A cursor walks the old table from slot 0. One step either moves the element
  at the cursor into the new table, reusing its stored hash, or, if the slot is
  empty, advances the cursor. After a move the cursor stays put: backward-shift
  erase may slide another element into that slot.
- Each `try_emplace` of a key that isn't in the old table first does 3 steps
  (why 3: see the previous entry). When the old table is empty, it is freed.
- An overwrite of an existing key at the threshold doesn't start a migration.
- `migrate(steps)` is public, so the event loop can do steps while idle
  later. Nothing calls it yet.
- `HashTable` got the hooks the wrapper needs: `would_grow`, `grown_capacity`,
  `occupied_at`, `move_entry_to`, and a public `swap`.
- 18 new tests in `tests/test_incremental_hash_table.cpp` (157 in all), checked
  against 19 deliberately broken copies.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. Redis 8.12.2, persistence off. 50
clients, 3-byte values, median of 5 rounds alternating between the servers.

```sh
scripts/bench.py   # about 10 minutes
```

*Growth run* (fresh empty server, 3M SETs, almost all new keys):

| Server | requests/s | p99 (ms) | max (ms), median | max (ms), min–max | RSS at the end |
|---|---|---|---|---|---|
| myredis before | 592K | 1.79 | 38.0 | 37.3–59.5 | 266.6 MB |
| **myredis now** | 606K | 1.81 | **3.6** | 3.4–4.0 | 266.6 MB |
| Redis | 589K | 2.01 | 3.3 | 3.1–3.6 | 221.9 MB |

*Steady state* (keys loaded before measuring, so no migration happens during
the measurement):

| Keys | Pipeline | Command | myredis req/s before | myredis req/s now | Redis req/s | myredis p99 (ms) | Redis p99 (ms) | myredis max (ms) | Redis max (ms) |
|---|---|---|---|---|---|---|---|---|---|
| 100K | 1 | SET | 40.8K | 41.1K | 41.2K | 1.57 | 1.60 | 2.16 | 3.12 |
| 100K | 1 | GET | 40.1K | 40.6K | 40.6K | 1.59 | 1.54 | 2.29 | 2.63 |
| 100K | 16 | SET | 631K | 634K | 625K | 1.59 | 1.74 | 2.23 | 2.33 |
| 100K | 16 | GET | 631K | 634K | 624K | 1.61 | 1.62 | 2.25 | 2.27 |
| 100K | 100 | SET | 2.86M | 3.02M | 1.74M | 3.28 | 3.61 | 4.04 | 4.83 |
| 100K | 100 | GET | 3.01M | 3.18M | 2.23M | 3.10 | 2.85 | 4.02 | 3.92 |
| 1M | 100 | SET | 2.51M | 2.55M | 1.65M | 3.86 | 3.77 | 4.33 | 4.95 |
| 1M | 100 | GET | 2.59M | 2.64M | 2.09M | 3.70 | 3.04 | 4.09 | 4.07 |

CPU running server code per request (ns), pipeline 100, myredis now vs
Redis: 100K SET 154 vs 414, 100K GET 136 vs 285, 1M SET 220 vs 445, 1M GET 206
vs 314.

Memory (RSS) after loading: 100K keys 19.2 vs 14.8 MB, 1M keys 135.5 vs
73.1 MB (before: 19.2 and 134.9 MB).

*The pause itself*, without the network: a scratch program timed every
`Store::set` while loading keys into one `Store` (`-O2`, 3 runs each):

| | plain table (before) | incremental (now) |
|---|---|---|
| a typical SET (median) | 0.042 µs | 0.084 µs |
| SET p99.99 | 1.2–1.6 µs | 6.3–6.6 µs |
| slowest SET up to 2M keys | **33.4–46.6 ms** (the doubling at 1,572,865 keys) | **1.3–1.5 ms** (the end of a migration, at 1,398,101 keys) |
| slowest SET up to 3M keys | | 1.8–3.0 ms (the end of a migration, at 2,796,202 keys) |

What the slowest SETs of the incremental table do, up to 3M keys:

| SET | time |
|---|---|
| starts a migration at 786,433 / 1,572,865 keys | up to 0.25 / 0.4–0.5 ms |
| ends a migration (frees the old table) at 699,050 / 1,398,101 / 2,796,202 keys | 0.5–0.7 / 1.3–1.5 / 1.8–3.0 ms |
| a few SETs just after the start at 1,572,865 keys (around 1,585,000) | 0.5–1.1 ms, in 2 of 3 runs |

The table on its own, with `Store`'s 64-byte slot, 2M keys, random keys
(scratch program, `-O2`): GET hit 46–47 ns for both tables once no migration
is under way, 70–73 ns during a migration. SET on an existing key 54 ns
(plain) vs 66 ns (incremental) once no migration is under way, 81–83 ns during
one.

Memory of `Store` alone (`myredis_bench_memory`): 133.2 MiB (plain) vs
**200.0 MiB** (incremental) with 1M keys, 133.2 vs 133.8 MiB with 1.4M keys.

**Observations**
- The growth run's max latency fell from 38.0 to 3.6 ms, within 10% of Redis
  (3.3 ms). p99 and throughput didn't change.
- Steady-state throughput didn't drop. The numbers are up to 6% higher than in
  the previous entry, which is within the noise between two runs on different
  occasions. CPU per request in server code went down slightly (1M SET 228 →
  220 ns), so the extra checks cost nothing measurable through the network.
- Inside `Store`, the median SET doubled (0.042 → 0.084 µs): about 78% of
  inserts happen during a migration, and each of those does a lookup in both
  tables and moves about 1.3 elements (3 steps, of which 0.75 / 1.75 are
  moves). At 2.5M requests/s the server spends
  about 400 ns per request, so this doesn't show.
- SET on an existing key is 12 ns slower than with the plain table even when no
  migration is under way. The division in `would_grow` is not the cause (an
  integer comparison changed nothing); the cause is not known.
- The pause is not gone: the SET that ends a migration takes 1.3–1.5 ms at
  1.4M keys and 1.8–3.0 ms at 2.8M keys. It still doubles with the table, only
  20–35× smaller than before (33–47 ms for the doubling at 1.57M keys).
- Memory at 1M keys reads 200 MiB instead of 133 MiB, because the measurement
  falls in the middle of a migration (from 786,433 to 1,398,101 keys), while
  both tables are allocated. The plain table reached the same peak, but only
  for the 30 ms of its rehash. Redis also keeps both tables while it resizes.
- The 1M-key RSS of `scripts/bench.py` didn't change (135.5 MB): its loading
  phase sends 15 SETs per key, and SETs on keys that are already in the new
  table also do migration steps, so the migration ends before the
  measurement.

**Lessons:**
- Spreading the work removes the big pause but leaves the work that can't be
  split into steps: allocating the new table and freeing the old one. Those
  still grow with the table.
- An amortized design moves the cost to the median: the typical insert got
  twice as slow, and the trade is worth it only because the worst case got 20
  to 35 times faster.
- Look at which operations are the slowest, not only how slow the slowest one
  is: the tail is now made of migration starts and ends, not of moves.

**Next steps (problems to solve):**
- The SET that ends a migration takes 1.8–3.0 ms at 2.8M keys, and the one that
  starts it 0.4–0.5 ms at 1.57M keys. Both double with the table: if that goes
  on, ending the migration out of a 2^23-slot table (at about 11M keys) would
  take 7–12 ms. Find out where that time goes.
- A few SETs right after a migration starts take 0.5–1.1 ms. Not explained.
- A migration only advances on inserts. A server that only receives GETs after
  a burst of new keys keeps both tables allocated, 1.5× the table's memory, for
  as long as the GETs go on.
- Memory is still 1.85× Redis's at 1M keys.

## 2026-12-20: Phase 2, elements move into an object pool: half the memory at 1M keys

**Problem:** with 1M keys myredis used 135.5 MB against 73.1 MB for Redis
(1.85×). Every slot of the table held a whole 64-byte element, so the empty
quarter of the slots, and the second table during a migration, cost as much
as full slots. A migration also moved whole elements between the tables.

**Change:** two steps.
1. The slot stores a 32-bit hash instead of a distance. The distance from the
   home slot is computed from it, `(index - hash) & (capacity - 1)`, and a key
   whose hash is 0 is stored as 1, because 0 marks an empty slot. The hash is
   compared before the key, so a probe calls `==` only on a likely match.
2. Keys and values live in an `ObjectPool` (`src/store/object_pool.hpp`), and a
   slot is 8 bytes: the hash and the element's 32-bit index in the pool.
   - The pool keeps objects in chunks of 65,536 slots. Growing adds a chunk,
     and objects never move. A released slot goes on a free list threaded
     through the free slots themselves (a union of `T` and the next index), so
     the pool keeps no separate bookkeeping per slot.
   - Chunks of 64 KiB or more come from `mmap` and go back with `munmap`, like
     the table's large arrays (Store's chunks are 3.5 MiB).
   - `IncrementalHashTable` owns one pool and gives it to both of its tables:
     a migration step now moves an 8-byte slot, and the element stays put.
     Growing a plain table also moves only slots, and doesn't rehash any key.
   - Pointers returned by `find` and `try_emplace` now stay valid until that
     element is erased, even across a migration.
   - `HashTable` is no longer copyable: tables can share a pool, and nothing
     needed a copy.
   - 15 new tests in `tests/test_object_pool.cpp` (171 in all), checked
     against 16 deliberately broken copies of the pool.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. Redis 8.12.2, persistence off. 50
clients, 3-byte values, median of 5 rounds alternating between the servers.
"Before" is the previous entry.

```sh
scripts/bench.py   # about 10 minutes
```

*Memory* (RSS after loading the keys):

| Keys | myredis before | **myredis now** | Redis |
|---|---|---|---|
| 100K | 19.2 MB | **10.6 MB** | 14.9 MB |
| 1M | 135.5 MB | **72.0 MB** | 73.0 MB |
| growth run, at the end (about 2.96M keys) | 266.6 MB | **193.1 MB** | 221.9 MB |

*Growth run* (fresh empty server, 3M SETs, almost all new keys):

| Server | requests/s | p99 (ms) | max (ms), median | max (ms), min–max |
|---|---|---|---|---|
| myredis before | 606K | 1.81 | 3.6 | 3.4–4.0 |
| **myredis now** | 543K | 1.63 | 3.0 | 2.7–4.9 |
| Redis | 533K | 2.11 | 3.5 | 3.3–3.6 |

*Steady state:*

| Keys | Pipeline | Command | myredis req/s before | myredis req/s now | Redis req/s | myredis p99 (ms) | Redis p99 (ms) | myredis max (ms) | Redis max (ms) |
|---|---|---|---|---|---|---|---|---|---|
| 100K | 1 | SET | 41.1K | 39.6K | 40.1K | 1.74 | 1.77 | 2.75 | 3.30 |
| 100K | 1 | GET | 40.6K | 39.4K | 38.8K | 1.74 | 1.71 | 9.36 | 2.81 |
| 100K | 16 | SET | 634K | 598K | 583K | 1.57 | 1.91 | 2.47 | 2.61 |
| 100K | 16 | GET | 634K | 595K | 596K | 1.67 | 1.60 | 6.50 | 2.45 |
| 100K | 100 | SET | 3.02M | 2.90M | 1.68M | 3.42 | 3.91 | 4.75 | 5.46 |
| 100K | 100 | GET | 3.18M | 3.06M | 2.16M | 3.25 | 3.03 | 4.57 | 4.28 |
| 1M | 100 | SET | 2.55M | 2.23M | 1.62M | 4.39 | 3.85 | 4.91 | 4.98 |
| 1M | 100 | GET | 2.64M | 2.33M | 2.03M | 4.17 | 3.11 | 4.83 | 3.92 |

CPU running server code per request (ns), pipeline 100, before → now (Redis):
100K SET 154 → 163 (429), 100K GET 136 → 144 (294), 1M SET 220 → 280 (452),
1M GET 206 → 264 (321).

This run used the pool with 512 KiB-and-up chunks from `new`, before the
`mmap` change; a rerun of the scratch programs below found no difference
in speed or memory between the two.

*`Store` alone* (scratch programs, `-O2`, 2M random keys for the speed rows):

| | before | now |
|---|---|---|
| memory with 1M keys (in the middle of a migration) | 199.3 MiB | **78.6 MiB** |
| memory with 1.4M keys | 133.2 MiB | **92.0 MiB** |
| GET hit, no migration under way | 46–49 ns | 61–67 ns |
| GET hit, during a migration | 72–77 ns | 113–122 ns |
| SET on an existing key, no migration under way | 65–66 ns | 86–90 ns |
| insert p99.99 | 6.5 µs | 1.0–1.3 µs |
| slowest SET up to 2M keys | 1.3–1.5 ms (ends a migration, at 1,398,101 keys) | 1.6–1.8 ms (starts a migration, at 1,572,865 keys) |

Step 1 alone (hash instead of distance, elements still in the slots) cost
2 ns per GET (46.4 → 48.4 ns) and saved 8% of `Store`'s memory (133.2 →
122.0 MiB at 1.4M keys). A 64-bit hash was worse: GET during a migration
101–105 ns, because the slot array no longer fit in the 16 MiB L2 cache.

**Observations**
- myredis now uses no more memory than Redis: the same at 1M keys, 29% less
  at 100K keys and 13% less at the end of the growth run.
- Every GET hit now makes two dependent memory accesses, the slot and then
  the element in the pool. Inside `Store` that costs 15–20 ns per GET without
  a migration and about 40 ns during one. Through the network it shows only at
  1M keys: 12–13% fewer requests/s, 58 ns more CPU per GET. At 100K keys the
  pool fits in cache and throughput fell by 4%.
- Part of the drop is noise between occasions: Redis itself was 2–10% slower
  in this run than in the previous entry.
- myredis is still faster than Redis at pipeline 100 with 1M keys: 15% on
  GET and 38% on SET (it was 26% and 55%).
- Moving 8 bytes per migration step instead of 64 brought the insert tail down
  (p99.99 6.5 → 1.0–1.3 µs), and the growth run's max latency is now below
  Redis's.
- The slowest SET is no longer the end of a migration but its start, which
  allocates the new slot array (32 MiB at 2^22 slots). It got slower than the
  start was before (0.4–0.5 ms), though the array is 4× smaller.

**Lessons:**
- Indirection trades latency for memory: one more dependent load per lookup,
  and in return the empty slots and the second table cost 8 bytes each instead
  of 64.
- Keep what a probe reads small: the probe loop reads only the 8-byte slots,
  so the array stays in cache longer, and the element is read once, at the end.
- Measure memory where the OS counts it, and under ASan too: ASan's quarantine
  kept the pool's freed chunks until they came from `mmap`.

**Next steps (problems to solve):**
- A GET hit now waits on two cache misses in a row, slot then element. At 1M
  keys that costs 12–13% of throughput.
- The SET that starts a migration takes 1.6–1.8 ms at 1.57M keys, more than it
  did with a 4× larger array. Not explained.
- The pool never gives chunks back: after deleting most keys, their chunks stay
  allocated, with the free slots scattered through them.
- The pool's 32-bit index caps it at 2^32 objects, and nothing checks for that
  limit yet.

---

## 2026-12-21: Phase 2, pipelined commands run in groups with prefetching: +26% GET at 1M keys

**Problem:** the previous entry left every GET hit waiting on two cache misses
in a row, the slot and then the element in the pool. The server handled one
command at a time, so these misses came one after another, even though with a
pipeline the next commands were already sitting in the input buffer. At 1M
keys and pipeline 100 a GET took 266 ns of CPU.

**Change:** group prefetching. While the CPU waits for one key's memory, it
issues loads for the next keys, so the misses of a group overlap.
- `InputHandler` (`src/server/handler.hpp`) parses every complete command of
  a read into a reused vector of `string_view`s, hands them to `CommandBatch`,
  and only then erases the consumed bytes from the input. The views point
  into the input buffer, so erasing first would corrupt the commands.
- `CommandBatch` (`src/server/command_batch.cpp`) takes the commands 16 at a
  time. For each group, three passes:
  1. hash each command's key (its second word) and prefetch its home slot;
  2. prefetch each key's element: walk the slots, which are in cache by now,
     to the first slot with the same hash;
  3. run the commands in order with the existing `execute()`.
  Commands without an argument (bare `PING`) are skipped in passes 1 and 2.
- Only the hashes are kept between the passes, never a slot or an element: a
  SET or DEL earlier in the group can move slots, and a migration can move
  them to the other table. Pass 3 does every lookup again, in order, so the
  replies are exactly those of running the commands one by one. A prefetch is
  only a hint: a wrong one costs time, never correctness.
- New `HashTable` / `IncrementalHashTable` / `Store` methods: `hash_of`,
  `prefetch_slot`, `prefetch_element` (`__builtin_prefetch`). During a
  migration, the incremental table guesses the table from the key's home slot
  in the old table: before the cursor, it has moved to the new table.
- Why groups of a fixed size, instead of prefetching the whole read: one read
  can hold thousands of commands. Prefetching all of them before running the
  first would evict the early lines before they are used, and a core can only
  keep a limited number of misses in flight.
- Why not keep each slot's index from pass 2 to skip the final lookup: it
  can be stale after an earlier command of the group, and checking that it
  isn't costs as much as the lookup, which now hits the cache.
- The `cmd_*` functions are unchanged: the final lookup hashes the key a
  second time. `handle_input`, the phase 1 loop, stays as the reference the
  tests compare against.
- 25 new tests (196 in all): 10 on prefetching (empty tables, tables without
  a pool, wrapping clusters, stale hashes across erases and migrations, no
  call to the hash function, nothing changed), 8 on `CommandBatch` against
  `execute()`, 7 on `InputHandler` against `handle_input` (split reads,
  protocol errors, random streams). A scratch draft was checked against 15
  deliberately broken copies, all caught under ASan + UBSan.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. 50 clients, 3-byte values, median
of 5 rounds. "Before" is `d3228b7` (previous entry), run as the baseline in the
same rounds as the new build, the order reversed every round:

```sh
scripts/bench.py --servers myredis --baseline <d3228b7 build>/build/release/myredis
```

| Keys | Pipeline | Command | req/s before → **now** | change | min–max overlap | p99 (ms) | CPU code (ns/req) |
|---|---|---|---|---|---|---|---|
| 100K | 1 | SET | 40K → 39.6K | −1.0% | yes | 1.74 → 1.74 | 1120 → 1160 |
| 100K | 1 | GET | 40K → 39.7K | −0.8% | yes | 1.73 → 1.61 | 1120 → 1080 |
| 100K | 16 | SET | 615K → 605K | −1.6% | yes | 1.53 → 1.61 | 303 → 223 |
| 100K | 16 | GET | 608K → 604K | −0.7% | yes | 1.62 → 1.62 | 297 → 217 |
| 100K | 100 | SET | 2.64M → 2.80M | +6.1% | yes | 3.72 → 3.51 | 192 → 166 |
| 100K | 100 | GET | 2.71M → 2.85M | +5.4% | yes | 3.65 → 3.44 | 180 → 156 |
| 1M | 100 | SET | 2.07M → **2.54M** | **+22.8%** | no | 4.70 → 3.85 | 312 → **190** |
| 1M | 100 | GET | 2.12M → **2.66M** | **+25.6%** | no | 4.60 → 3.66 | 299 → **184** |
| growth run | 16 | SET | 579K → 575K | −0.7% | | max 4.0 → 3.0 | |

Memory is unchanged (71.8 MB at 1M keys, 192.4 MB at the end of the growth
run).

A first measurement ran the two builds one after the other (two runs of the
script, 5 rounds each). It found the same gain at 1M keys (GET 2.32M → 2.84M,
+22%) but also a 3–5% loss at 100K keys, pipeline 100, and 4–9% at pipeline 1
and 16. Run in the same rounds, those losses are gone: they were drift of the
machine between the two runs. `bench.py` got `--baseline` for this.

**Observations**
- At 1M keys and pipeline 100: +23% SET, +26% GET, 38–39% less CPU per request,
  p99 down 18–20%. The min–max ranges of the two builds don't overlap.
- It more than gives back what the object pool cost at 1M keys (12–13% in the
  previous entry).
- At 100K keys the slots and elements fit in the 16 MiB L2 cache: there is
  little to hide, and no measurable difference either way (+5–6% at pipeline
  100, inside the noise). Hashing every key twice and walking its slots twice
  doesn't show.
- At pipeline 16 the server's own code got 25% cheaper per request (300 → 220
  ns), but throughput didn't move: each request also spends about 1200 ns in
  the kernel (system calls), and that is what limits it there.
- Absolute numbers are lower than when each server runs alone (the baseline
  did 2.32M GET/s alone at 1M keys, 2.12M here): compare builds within one run,
  not across runs.

**Lessons:**
- Prefetching needs independent work to overlap with. Pipelining provides
  it: the next commands are already in the buffer.
- Keep only what can't go stale. Hashes stay valid; positions in a table that
  earlier commands modify don't.
- A hint can't be tested for being right, only for being safe. The tests
  catch out-of-bounds reads (empty table, wrapping cluster, missing pool) under
  ASan, but a prefetch of the wrong line passes them all; only the benchmark
  shows whether it helps.
- A `string_view` is only as alive as the buffer it points into: erasing the
  consumed input before running the commands corrupted the first command.
- A gain that depends on cache misses only shows when the data is bigger than
  the cache: +26% at 1M keys, nothing measurable at 100K.
- Compare two builds in the same rounds, alternating. Measured one after the
  other, the machine's drift produced a 3–9% "loss" that didn't exist, and it
  would have sent the next step after the wrong problem.

**Next steps (problems to solve):**
- Every key is hashed twice and its slots walked twice (prefetch, then the real
  lookup). No measurable cost in this run, even at 100K keys.
- An element is 56 bytes, so about 3 elements in 8 cross a 128-byte line, and
  the prefetch brings only the first line. The value and the expiry time, which
  a GET reads, are the part that lands in the second. Not measured: the
  hardware may already fetch the next line.
- During a migration the guess "home slot before the cursor means the key has
  moved" is wrong for the wrapped keys at the start of the old table.
- No limit on what one read can queue: a client that streams a huge pipeline
  fills the input, the command vector and the output before anything is sent.

---

## 2026-12-21: Phase 2, prefetch the element's second cache line too: about +5% GET at 1M keys (not proven)

**Problem:** the previous entry's prefetch loads only the cache line that holds
an element's first byte. An element is 56 bytes (key 24, value 24, expiry 8)
and an Apple M cache line is 128, so some elements spill into the next line,
and that part (the value and the expiry, which a GET reads) wasn't prefetched.
Also asked: does the slot walk itself often leave its first line?

A scratch program (fill a table with redis-benchmark's keys, then walk every
stored key and 200K missing ones, using the real addresses) measured both:

| Keys | Load | Mean slots per hit | Hits of 1 slot | Slots span 2 lines: hits / misses | Element crosses a line |
|---|---|---|---|---|---|
| 100K | 0.38 | 1.31 | 75% | 1.9% / 3.2% | 37.5% |
| 1M | 0.48 | 1.46 | 67% | 2.8% / 4.3% | 37.5% |
| 1.2M | 0.57 | 1.67 | 58% | 4.2% / 6.0% | 37.5% |
| 1.4M | 0.67 | 2.00 | 47% | 6.3% / 8.3% | 37.5% |
| 1.57M | 0.75 (the limit) | 2.49 | 37% | 9.3% / 11.7% | 37.5% |

- 37.5% is exactly 6 in 16: 16 elements take 896 bytes, exactly 7 lines, so
  the pattern repeats every 16 elements. Exactly 6 in 16 also means the
  pool's chunks start on a line boundary.
- The slot walk reaches a second line in only 2–3% of lookups at the
  benchmark's sizes, under 10% even in a table full to the limit. Not worth a
  prefetch that every lookup would pay for.

**Change:** one more `__builtin_prefetch` in `HashTable::prefetch_element`, on
the element's last byte (`reinterpret_cast<char*>(ptr) + sizeof(*ptr) - 1`).
It brings the next line only when the element crosses into it; otherwise it
asks again for a line already on its way, which costs next to nothing.
Prefetching `ptr + 128` instead would load an extra line for every element,
also the 62.5% that fit in one. `sizeof(*ptr)` doesn't read the element: the
operand of `sizeof` is never evaluated.

Alternative not tried: pad elements to 64 bytes (two per line, none
crossing), at the cost of 8 bytes per element, 14% more element memory. Worth
comparing only because this prefetch seems to help.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. 50 clients, 3-byte values, median
of 5 rounds, the baseline (`435b327`, the previous entry) and the new build
alternating in the same rounds:

```sh
scripts/bench.py --servers myredis --baseline <435b327 build>/build/release/myredis
```

| Keys | Pipeline | Command | req/s before → now | change | min–max overlap | p99 (ms) | CPU code (ns/req) |
|---|---|---|---|---|---|---|---|
| 100K | 1 | SET | 38.5K → 38.7K | +0.6% | yes | 1.81 → 1.74 | 1160 → 1160 |
| 100K | 1 | GET | 38.7K → 38.9K | +0.5% | yes | 1.75 → 1.77 | 1120 → 1120 |
| 100K | 16 | SET | 574K → 568K | −1.2% | yes | 1.57 → 1.69 | 240 → 227 |
| 100K | 16 | GET | 541K → 532K | −1.7% | yes | 1.68 → 1.74 | 237 → 220 |
| 100K | 100 | SET | 2.41M → 2.49M | +3.0% | yes | 4.05 → 4.00 | 191 → 185 |
| 100K | 100 | GET | 2.62M → 2.66M | +1.2% | yes | 3.78 → 3.71 | 166 → 163 |
| 1M | 100 | SET | 2.44M → 2.51M | +2.9% | yes | 4.00 → 3.82 | 202 → 191 |
| 1M | 100 | GET | 2.49M → **2.62M** | **+5.5%** | yes | 3.85 → 3.68 | 194 → **167** |
| growth run | 16 | SET | 538K → 538K | 0.0% | | max 3.0 → 3.0 | |

**Observations**
- The gain is where the theory puts it: GET at 1M keys, +5.5% and 14% less
  CPU per request. GET reads the value and the expiry, the part of the
  element that lands in the second line. SET gains less (+2.9%, −5% CPU),
  though it writes the same fields; not explained.
- At 100K keys everything is in cache, and nothing changes.
- Not proven: the min–max ranges overlap, mostly because of one slow baseline
  round at 1M keys (GET 2.15M against 2.49–2.51M for the others). Kept anyway:
  the direction matches the theory, and nothing got slower.
- The baseline ran 2.49M GET/s here and 2.66M in the previous entry's run:
  absolute numbers move between runs, so only the change within a run counts.

**Lessons:**
- Count before optimizing: the slot-walk idea looked as plausible as the
  element one, and the measurement ruled it out in one run (2–3% of lookups).
- A prefetch of the last byte, not of the next line, covers a crossing object
  only when it crosses.
- Five rounds can leave a 5% change unproven: one slow round is enough to make
  the ranges overlap.

**Next steps (problems to solve):**
- The +5% isn't proven: more rounds would settle it.
- SET on an existing key still misses on the old value's heap buffer when the
  value is longer than the 22 bytes of the short-string buffer (not the case
  with the benchmark's 3-byte values).
- Every key is hashed twice and its slots walked twice (from the previous
  entry): no measurable cost so far.

---

## 2026-12-21: Phase 2, SET overwrites a value in place: +20% SET at 1M keys with 23-byte values

**Problem:** every benchmark so far used 3-byte values, which libc++ keeps
inside the `std::string` itself (up to 22 bytes). Longer values live in a
separate heap buffer. `bench.py` got `--value-size`, `--configs` and
`--no-growth` to measure what that costs (myredis alone, 1M keys, pipeline
100, 5 rounds):

| Value size | GET req/s | GET CPU code (ns) | SET req/s | SET CPU code (ns) | RSS |
|---|---|---|---|---|---|
| 3 | 3.30M | 135 | 3.12M | 154 | 72.6 MB |
| 22 | 3.00M | 146 | 2.89M | 162 | 72.8 MB |
| **23** | **2.60M** | **206** | **2.23M** | **274** | **103.4 MB** |
| 64 | 2.50M | 220 | 2.14M | 290 | 150.6 MB |
| 256 | 1.95M | 256 | 1.85M | 349 | 382.8 MB |
| 1024 | 0.99M | 366 | 1.06M | 438 | 1389 MB |

- 22 → 23 bytes changes almost nothing but where the bytes live: GET +60 ns
  (a third dependent miss, on the value's buffer, after the slot and the
  element), SET +112 ns, and 31 MB more (a 24-byte buffer takes malloc's
  32-byte block).
- From 256 bytes on, the kernel time grows (252 → 636 ns per GET at 1024
  bytes): the cost is moving bytes through the socket, not the lookup.

Why SET paid twice what GET did: it was

```cpp
*map.try_emplace(key).first = Entry{std::string(value), kNever};
```

The temporary `std::string(value)` mallocs a new buffer, and moving it into
the entry frees the old one (cold memory: `free` touches malloc's bookkeeping
next to it), even though the old buffer had room. One malloc and one free per
SET, on every overwrite.

**Change:** three attempts.
1. `entry.value = std::string(value);`: reuses the `Entry`, but the
   temporary still mallocs and the move still frees. No better.
2. `entry.value = value;` (assignment from the `string_view`, C++17): copies
   into the existing buffer when it fits, no malloc, no free. SET +19.6% at
   1M keys, but RSS +15 MB (102.9 → 118.3 MB): a new key now started as an
   empty string and grew to 23 bytes, and a growing string reserves room
   (capacity 47, a 48-byte block) where one built from the bytes gets exactly
   24 (a 32-byte block).
3. Kept: build new keys from the bytes, assign into existing ones.

```cpp
auto [it, inserted] = map.try_emplace(key, value, kNever);
if (!inserted) {
    it->value = value;
    it->expires_at = kNever;
}
```

`Entry` got a constructor from `(string_view, TimePoint)`. Without it,
`Entry(sv, kNever)` doesn't compile: C++20's parentheses on an aggregate
copy-initialize each member, and `std::string`'s constructor from a
`string_view` is `explicit`. A member initializer is direct-initialization,
so the constructor can use it. Passing a `std::string` to `try_emplace`
instead would also compile, but the argument is built before `try_emplace`
knows whether the key exists: every overwrite would malloc and free it again.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. 50 clients, 23-byte values, median
of 5 rounds, the baseline (`d022b54`, the previous entry) and the new build
alternating in the same rounds:

```sh
scripts/bench.py --servers myredis --baseline <d022b54 build>/build/release/myredis \
    --configs 1M:100,100K:100 --no-growth --value-size 23
```

| Keys | Command | req/s before → now | change | min–max overlap | p99 (ms) | CPU code (ns/req) |
|---|---|---|---|---|---|---|
| 100K | SET | 2.76M → **3.07M** | **+11.2%** | no | 3.49 → 3.19 | 190 → 156 |
| 100K | GET | 3.27M → 3.26M | −0.1% | yes | 3.00 → 3.01 | 134 → 134 |
| 1M | SET | 2.25M → **2.68M** | **+19.5%** | no | 4.37 → 3.72 | 271 → **181** |
| 1M | GET | 2.60M → 2.62M | +0.8% | yes | 3.79 → 3.74 | 202 → 201 |

| RSS after loading | before | attempt 2 | **kept** |
|---|---|---|---|
| 100K keys | 13.8 MB | 15.4 MB | **13.8 MB** |
| 1M keys | 102.9 MB | 118.3 MB | **103.4 MB** |

With 3-byte values (attempt 2, same method) nothing changed: ±2%, overlapping
ranges, same memory.

**Observations**
- An overwrite now costs 90 ns less CPU at 1M keys: most of the 112 ns that
  the heap buffer added to SET was the malloc and the free, not the copy.
- The gain grows with the table (+11% at 100K keys, +20% at 1M): the old
  buffer that `free` touched was more often out of cache.
- GET is unchanged: it never built a string. It still pays its 60 ns for the
  value's buffer.

**Lessons:**
- Assign in place, don't build and move. `s = sv` reuses `s`'s buffer;
  `s = std::string(sv)` always mallocs a new one and frees the old one. A move
  is cheap next to a copy, but the object it replaces still gets destroyed.
- A temporary in `x = T(args)` on a hot path is the warning sign: can `x`
  take `args` directly (`operator=` from a view, `assign`, `emplace`)?
- Reusing a buffer brings the capacity policy with it: a string that grows
  reserves room for more growth. Build at the exact size when the size is
  known, and grow only what already exists.
- Arguments are evaluated before the call: passing a `std::string` to
  `try_emplace` pays for it even when the key exists. Pass the view, and let
  the element's constructor build the string only if it is needed.
- One changed byte can isolate one cost: 22 → 23 bytes changes only where the
  value lives.

**Next steps (problems to solve):**
- GET with a value of 23 bytes or more waits on a third dependent miss, the
  value's heap buffer, which no prefetch covers: 60 ns per GET at 1M keys.
- A value of 23 bytes costs 31 bytes of heap on top of the element (a 32-byte
  malloc block per buffer).
- An overwrite keeps the old capacity: a key that once held 1 KB and now
  holds 3 bytes keeps its 1 KB buffer.
- INCR passes `std::to_string(0)` to `try_emplace`, built on every call even
  when the key exists (short, so no malloc, but the same pattern).

---

## 2026-12-21: Phase 2, prefetch GET's value buffer in its own pass: +10% GET at 1M keys with 23-byte values

**Problem:** a value of 23 bytes or more lives in a heap buffer outside the
element (previous entry). A GET then waits on three dependent misses: the
slot, the element, then the buffer, whose address is stored in the element.
The batch hid the first two. The 22 → 23 byte step cost GET 60 ns of CPU at
1M keys (146 → 206 ns).

**Change:** a fourth pass in each group of 16, between the element prefetch
and the run:
1. hash each key, prefetch its slot;
2. prefetch its element, and keep the pointer to the value it found;
3. **new:** for each value found, prefetch `value.data()`, the buffer;
4. run the commands in order with `execute()`.
- `HashTable::prefetch_element` now returns `const V*`: the value of the
  first slot whose 32-bit hash matches, or `nullptr`. `Element` stays
  private, and the table doesn't need to know `V` is a string: only the batch
  reads `Entry::value`. `IncrementalHashTable` and `Store` forward it.
- Why a separate pass: the buffer's address is inside the element, so it can
  only be read once the element has arrived. Reading it in pass 2, right
  after prefetching the element, would wait for it; in pass 3 the 16 elements
  have had time to land, and the 16 buffer misses travel together.
- Pass 3 is the first prefetch pass that reads memory through a pointer the
  table gave. That is safe only because no command of the group has run yet:
  nothing can have freed or moved the element. The pointers are never used to
  answer a command; pass 4 looks every key up again, in order.
- For a value of 22 bytes or less, `data()` points inside the element, which
  is already in cache: the prefetch is harmless, no branch needed.
- Only the first line of the buffer is prefetched. For a long value, the
  hardware prefetcher streams the following lines once `memcpy` reads the
  first ones in order; prefetching every line of a 1 KB value would mean 128
  prefetches per group, more than a core keeps in flight.

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. 50 clients, median of 5 rounds,
pipeline 100, the baseline (`038da92`, the previous entry) and the new build
alternating in the same rounds:

```sh
scripts/bench.py --servers myredis --baseline <038da92 build>/build/release/myredis \
    --configs 1M:100,100K:100 --no-growth --value-size 23   # also 1024 and 3
```

| Value size | Keys | Command | req/s before → now | change | min–max overlap | CPU code (ns/req) |
|---|---|---|---|---|---|---|
| 23 | 1M | GET | 2.68M → **2.96M** | **+10.2%** | no | 197 → **157** |
| 23 | 100K | GET | 3.39M → 3.29M | −3.0% | yes | 128 → 133 |
| 23 | 1M | SET | 2.80M → 2.77M | −1.2% | yes | 175 → 179 |
| 23 | 100K | SET | 3.11M → 3.08M | −1.0% | yes | 150 → 156 |
| 1024 | 1M | GET | 994K → 1.01M | +1.7% | yes | 372 → 344 |
| 1024 | 100K | GET | 1.17M → 1.18M | +1.4% | yes | 314 → 304 |
| 1024 | 1M | SET | 961K → 1.02M | +5.7% | yes | 394 → 369 |
| 3 | 1M | GET | 2.55M → 2.51M | −1.3% | yes | 175 → 179 |
| 3 | 100K | GET | 2.59M → 2.64M | +1.8% | yes | 165 → 164 |

**Observations**
- 23-byte values at 1M keys: GET +10%, 40 ns less CPU per request, two thirds
  of the 60 ns the heap buffer cost. 157 ns is close to the 146 ns of a
  22-byte value, which has no buffer.
- At 100K keys everything is in cache: nothing to hide, and the −3% (inside
  the noise) fits an extra pass that costs a few nanoseconds.
- 1024-byte values: GET's code CPU falls 28 ns, but each GET also spends about
  635 ns in the kernel sending 1 KB through the socket, which sets the pace.
  Throughput can't show whether a second line would help long values.
- 3-byte values: no buffer, and the extra pass costs nothing measurable.
- SET doesn't use pass 3's result: unchanged.

**Lessons:**
- A chain of dependent misses is hidden one link per pass: each pass can only
  prefetch what the previous one brought in. Slot → element → buffer took
  three passes.
- `&ptr->value` doesn't read memory: the compiler turns it into
  `ptr + offsetof(Element, value)`, one add of a constant. Taking a member's
  address (`&x.member`, `&arr[i]`, `ptr + n`) only computes a location; a load
  happens only when a value is used (compared, copied, passed by value). So
  `prefetch_element` can return `&ptr->value` without waiting for the element,
  and the first real read of the element is in the next pass
  (`entries_[i]->value.data()` reads the string header).
- Returning a pointer from a prefetch turns a hint into something read: it
  is safe only while nothing has changed the table, so it must stay inside
  the prefetch passes.
- Once the kernel dominates (1 KB values), a gain in the server's code
  doesn't show in throughput: read the CPU per request too.

**Next steps (problems to solve):**
- 10–20 ns of the 60 ns are still there at 23 bytes. About 1 buffer in 8
  crosses a 128-byte line, and only the first line is prefetched.
- No test checks the pointer `prefetch_element` returns (only that it is safe
  to call).
- `std::hardware_destructive_interference_size` is 64 in libc++ on arm64,
  though the M-series line is 128: code that needs the line size has no
  constant for it yet.

---

## 2026-12-21: Network, fewer system calls per batch: no measurable change, so the next step is more cores

**Problem:** after each batch the server made system calls that did nothing
useful most of the time:
- `flush` called `poller_.modify()` after every batch, one `kevent` each
  time, even when the interest hadn't changed.
- `on_readable` always read until `EAGAIN`: after a read that already emptied
  the socket, one more `read()` that returns nothing.
- Write interest was switched on when a write hit `EAGAIN` and off once
  `c.out` was empty: two `kevent` calls for every client that fills its socket.

**Change:** three steps, each measured against the previous one.
1. `flush` computes the interest and calls `modify()` only when it differs
   from what the poller has.
2. A read shorter than the 16 KiB buffer ends the read loop. That is safe
   because read stays **level-triggered**: if more data arrives, or the peer
   closes, the next `kevent` reports the socket again.
3. On kqueue, the write filter is **edge-triggered** (`EV_ADD | EV_CLEAR`) and
   always on: it is reported once after `add()`, then only when a full socket
   gets room again. `flush` never touches write interest; leftovers stay in
   `c.out` until that event. `Connection::want_write` is gone. The Poller API
   keeps its `want_write` parameter for the epoll backend.
- Why not edge-triggered reads too: with edge-triggered, a socket is reported
  when *new* data arrives, not while data is there. Stopping before `EAGAIN`
  can leave bytes that are never reported again, and both sides hang (the
  client waits for replies to commands the server never read). So the
  `EAGAIN` read becomes mandatory: the opposite of step 2.
- Why edge-triggered writes are safe: the server controls what it sends, and
  only needs to hear when a full socket has room. Level-triggered write
  interest left on with nothing to send would make `kevent` return at once,
  forever: the loop spins at 100% CPU. That is why it used to be toggled.
- kqueue has one filter per direction, so read and write can use different
  modes. epoll has one registration per fd: `EPOLLET` applies to both
  directions, so this split can't be copied as is (see Next steps).

**Results:**

Machine: Apple M4, 10 cores, macOS 26.5.1. 50 clients, 3-byte values, median
of 5 rounds, baseline and new build alternating in the same rounds:

```sh
scripts/bench.py --servers myredis --baseline <baseline build>/build/release/myredis --no-growth
```

Step 1 (baseline `05d24f9`):

| Keys | Pipeline | Command | req/s before → now | change | min–max overlap | CPU code (ns/req) |
|---|---|---|---|---|---|---|
| 100K | 1 | SET | 39.3K → 38.7K | −1.5% | yes | 1200 → 1120 |
| 100K | 1 | GET | 39.0K → 38.9K | −0.4% | yes | 1120 → 1080 |
| 100K | 16 | GET | 526K → 517K | −1.8% | yes | 223 → 227 |
| 100K | 100 | GET | 2.34M → 2.32M | −0.9% | yes | 181 → 182 |
| 1M | 100 | GET | 2.48M → 2.48M | +0.0% | yes | 180 → 182 |

Steps 2 and 3 (baseline: `05d24f9` plus step 1):

| Keys | Pipeline | Command | req/s before → now | change | min–max overlap | CPU code (ns/req) | CPU kernel (ns/req) |
|---|---|---|---|---|---|---|---|
| 100K | 1 | SET | 40.2K → 40.6K | +1.0% | yes | 1080 → 1000 | 18520 → 18760 |
| 100K | 1 | GET | 40.1K → 39.5K | −1.6% | yes | 1040 → 960 | 18640 → 19200 |
| 100K | 16 | GET | 598K → 608K | +1.7% | yes | 200 → 193 | 1233 → 1237 |
| 100K | 100 | SET | 2.41M → 2.51M | +4.3% | yes | 190 → 185 | 211 → 209 |
| 100K | 100 | GET | 2.56M → 2.59M | +1.0% | yes | 166 → 167 | 217 → 214 |
| 1M | 100 | SET | 2.27M → 2.30M | +1.4% | yes | 209 → 209 | 224 → 221 |
| 1M | 100 | GET | 2.41M → 2.41M | +0.2% | yes | 185 → 185 | 226 → 225 |

**Observations**
- Every range overlaps: no step is measurable in throughput. The only trace is
  at pipeline 1, where the server's own CPU falls by 40–80 ns (step 1) and
  80 ns (steps 2 and 3) per request.
- Why so little: these were the *cheap* calls. At pipeline 1, the kernel
  spends about 19 µs per request in the real `read`, `write` and wakeup of
  the loopback TCP path; a skipped `kevent` or empty `read` is a small part
  of that, and the server is not the bottleneck there (80% CPU). At pipeline
  100 the extra calls were already shared by 100 commands.
- Where the time goes at pipeline 100, per request: about 185 ns in the
  server's code (parsing, hash table, replies) and about 215 ns in the
  kernel. The server runs at 99–100% CPU there: it is the bottleneck.

**Lessons:**
- Level-triggered means "there is data", edge-triggered means "new data
  arrived". With edge-triggered you must drain to `EAGAIN`; with
  level-triggered you may stop early and the next wait catches up.
- `EV_ENABLE` / `EV_DISABLE` (on or off) and `EV_CLEAR` (edge or level) are
  independent flags. `EV_ADD` alone already enables a filter.
- Removing a system call only shows if it was an expensive one, or if the
  thread making it is the bottleneck. Measure before guessing: the CPU per
  request (code vs kernel) says where the time actually goes.
- One thread already makes about one `read`, one `write` and a share of a
  `kevent` per batch, close to the floor on macOS. The remaining room is not
  fewer system calls but more cores making them.

**Next steps (problems to solve):**
- At pipeline 100 the server uses 100% of **one** core; the other 9 are idle.
  Throughput is capped by one thread, and both halves of its time (the
  kernel's I/O and the server's code) run on that core. Spreading the work
  means more than one thread touches the keys: two threads running INCR on
  the same key can both read 5 and both write 6.
- The epoll backend still uses `want_write`, but `flush` now always passes
  `false`: on Linux, a reply that doesn't fit in the socket is never sent.
  Only the macOS build is correct.

---

## 2026-12-24: Phase 3, how `ThreadedServer` holds objects that can't be moved or aren't ready yet

**Problem:** `ThreadedServer` owns the shards, the client threads and the
acceptor, but plain members don't work:
- `std::vector<Shard>` doesn't compile. A `Shard` can't be copied or moved (it
  holds a mutex, and client threads keep its address), and `emplace_back`
  contains the code that moves the elements to a bigger block. `reserve()`
  doesn't help: that code must compile even if it never runs. `ClientThread`
  has the same problem.
- `Acceptor acceptor_` is created before the constructor's body runs, but it
  needs pointers to client threads that the body creates.

**Options:**

| | Can't be moved | Not ready yet |
|---|---|---|
| `std::unique_ptr<T>` | yes: a vector moves only the pointers | yes: starts empty |
| `std::deque<T>` | yes: `emplace_back` adds a block and never moves elements | no |
| `std::optional<T>` | no: a vector would still have to move it | yes: starts empty, no separate allocation |
| default constructor + `init()` | yes, with `vector<T> v(n)` | yes, but an object can exist unready, and `init()` can be forgotten |

Speed doesn't matter here: a few objects, created once at startup.

**Lessons:**
- Reasons to use `unique_ptr`: create the object later, keep an object that
  can't be moved in a vector, let it outlive the function that made it, or
  choose its type at run time (a pointer to a base class).
- If creating it later is the only reason, `std::optional` says it more
  precisely.
- Both can be empty, and using an empty one is undefined behavior. When a
  member can be built in the initializer list, build it there.
- Members are initialized in the order they are declared, not the order of the
  initializer list, and destroyed in the reverse order.
- One owner, many borrowers: `ThreadedServer` owns the objects, everyone else
  keeps plain pointers. That is safe only because every thread is joined
  before anything is destroyed.

---

## 2026-12-24: Phase 3, a tricky bug avoided: a signal handler that takes a lock can deadlock with its own thread

**Problem:** Ctrl-C calls `ThreadedServer::stop()` from a signal handler. The
handler interrupts any thread: we can't control which one, or what it was
doing. Suppose `stop()` also called `Shard::stop()`, which takes the shard's
mutex:

1. A client thread is inside `Shard::notify()` and holds the mutex.
2. Ctrl-C: the handler runs **on that same thread**, which is paused.
3. The handler calls `Shard::stop()` and waits for the mutex.
4. Only the paused thread can release it, and it can't continue until the
   handler returns. Deadlock: one thread waits for itself, and the server
   never stops.

It is tricky because it needs Ctrl-C to land in the few nanoseconds where the
mutex is held, so tests would almost never show it. We found it by reasoning,
before writing the code.

**Change:**
- `ThreadedServer::stop()` only makes the acceptor's `run()` return, by
  setting an atomic flag.
- The destructor stops the client threads and the shards, then joins every
  thread. It is normal code on the main thread and interrupts nobody: a thread
  that holds the lock keeps running and soon releases it.

**Lessons:**
- In a signal handler: no locks, no memory allocation, no `join()`. Setting a
  lock-free atomic flag is fine.
- `stop()` asks a thread to finish; `join()` waits until it has. Every join
  comes before anything the threads use is destroyed.

## 2026-12-24: Phase 3, the threaded server was slower; one wakeup per batch, +76% GET at pipeline 100

**Problem:** the first benchmark of the threaded server (2 shards + 2 client
threads) against the single-threaded one (`--single`). GET, 100K keys:

| Clients | Pipeline | `--single` | threaded |
|---|---|---|---|
| 1 | 1 | 16.8K | 14.6K (-13%) |
| 50 | 1 | 42.2K | 41.7K (same, within noise) |
| 50 | 100 | 3.33M | 1.78M (-47%) |

More threads made it worse. At pipeline 100 every shard and client thread was
about 90% busy, but a profile (`sample`) showed what with: the shards spent 77%
of their time in `Poller::wake()`, one `kevent` system call **per reply**.

**Rejected:**
- Wake only if the reply queue was empty before the push. The client thread can
  empty the queue and go to sleep between the check and the push: the reply is
  stuck (a lost wakeup). The shard would be guessing what another thread does.
- Wake when `run_once()` returns 0. That is when *all* lanes are idle, so one
  busy client thread delays the replies of the others without limit.

**Change:** after pushing a reply, `Shard::run_once()` wakes the client thread
only if that lane has no more requests, or its reply queue is full. In any other
case the shard comes back to the lane and checks again after the next push, so
no reply is left without a wakeup.

**Result** (50 clients, 3-byte values, median of 3 alternating rounds, Apple M4;
a background process was using one core):

| Pipeline | Command | before | after | change | p99 (ms) |
|---|---|---|---|---|---|
| 100 | GET | 1.77M | 3.12M | +76% | 3.82 → 2.23 |
| 100 | SET | 2.04M | 2.89M | +42% | 3.63 → 2.21 |
| 1 | GET, SET | 40K | 40K | none | |

Against `--single` in a separate run it is still behind: GET 2.88M vs 3.23M
(-11%), SET 2.62M vs 3.06M (-14%).

**Lessons:**
- "Busy" is not "useful": look at what a thread is busy with.
- Decide when to signal from what the thread knows about its own work, and
  signal after the data is visible.

**Next problem:** the bottleneck moved to the client threads, about 98% busy
while the shards sleep 39% of the time. About 22% of a client thread is
`write()`, and 15% is moving memory, probably mostly the erase from the input
buffer after every command.

## 2026-12-24: Phase 3, one erase and one notify per input: +8% GET at pipeline 100, level with the single-threaded server

**Problem:** the client threads were the bottleneck. For every command,
`dispatch` erased it from the front of the input buffer (moving all the
remaining bytes: about 14% of the thread's time) and called `Shard::notify()`,
which takes the shard's mutex (about 9%).

**Change:**
- `dispatch_impl` walks a `string_view` over the input and returns what is left;
  `dispatch` stores it back once. Whatever way the loop ends, the consumed bytes
  are removed.
- `dispatch_impl` marks the shards it pushed to; `dispatch` notifies each of
  them once, after the pushes.

**Result** (50 clients, 100K keys, pipeline 100, 2 shards + 2 client threads,
median of 5 alternating rounds, Apple M4; a background process used one core):

| Command | before | after | change |
|---|---|---|---|
| GET | 3.04M (2.87–3.21) | 3.27M (3.14–3.46) | +8% |
| SET | 2.81M (2.70–2.98) | 3.07M (2.96–3.29) | +9% |

Pipeline 1: about the same. Against `--single` in a separate run: GET 3.16M vs
3.24M (-2%), SET 2.93M vs 3.12M (-6%); GET p99 2.06 vs 2.45 ms. redis-benchmark
used 99% of a core there. With 2 client threads GET was -3% and SET +10%, with
overlapping ranges: a tie.

**The first half alone didn't help.** With only the erase fixed, GET was at -5%
(ranges overlap). The profile showed why: the client threads now spent 17-18% in
`notify()`, 10% asleep waiting for the mutex. Most likely, faster pushes meant
more notifies, and more collisions with a shard going to sleep. After the
second half, notify and its lock take 1-2%.

**Bugs on the way:**
- Early `return`s that skipped the erase: the same commands ran again, forever.
- `buffer = rest` right after parsing: when the request queue was full, the
  command was dropped without an error. Only a test that counts INCRs saw it.
- `should_notify_(shards.size())` in the constructor, after `shards` had been
  moved into `shards_`: size 0, then a segfault.

**Lessons:**
- "At most 1 / (1 - 0.14)" assumes that the other costs stay the same. With
  threads they may not: measure after every change.
- With `--threads`, redis-benchmark appears to measure time in 0.25 s steps:
  short runs all gave exactly 2.86M. Use runs of several seconds.

**Next problem:** the tie costs about 3 cores instead of 1. A GET takes about
730 ns of CPU in our code, against 132 ns with `--single`: the price of passing
it between threads (copied strings, allocations, queues, reorder buffer).

## 2026-12-25: Phase 3, the parser reuses the caller's vector: -40% CPU in our code per request, same throughput

**Problem:** `malloc` and `free` took about 31% of each client thread. (Part of
it shows up in the profile as `mach_absolute_time`: macOS's `free()` calls it.)
Short strings are stored inside `std::string`, so the characters weren't the
cause: the vectors were. One GET cost 3 allocations: 2 while the parser's vector
of `string_view`s grew, and 1 for the request's vector of `string`s.

**Change:** `parse_command` fills a vector owned by the caller. `ClientThread`
keeps one as a member and passes it every time, so a GET now costs 1
allocation. The old server still uses a new vector per command, because it
collects several commands before running them.

**Rejected:**
- A `static` vector in the parser: shared by all client threads, a data race.
- Parsing into `std::string`s and moving them into the request: the same number
  of copies and allocations, but wasted work when the command isn't sent
  (incomplete, queue full, answered locally).
- A ring buffer per connection, with shards reading the arguments in place: no
  allocation and no copy at all. But it must never split a command at its end,
  needs another path for commands bigger than the ring, must pause reading when
  full, and keep the bytes alive for a broken connection. Too much for the one
  allocation left: `malloc` and `free` are now 2% of a client thread and 5% of a
  shard.

**Result** (50 clients, 100K keys, pipeline 100, 2 shards + 2 client threads,
median of 5 alternating rounds, Apple M4; the machine was noisy):

| | GET before | GET after | SET before | SET after |
|---|---|---|---|---|
| CPU in our code (ns/request) | 708 | 424 | 750 | 426 |
| CPU in the kernel (ns/request) | 314 | 400 | 296 | 392 |
| server CPU | 313% | 238% | 290% | 240% |
| requests/s | 2.98M | 2.92M | 2.73M | 2.93M |

The ranges of requests/s overlap a lot: no clear change. With 2
redis-benchmark threads (only 2 rounds) GET went from 2.86M to 2.63M and SET
from 2.63M to 2.70M. Against `--single`: -6% for both.

**Lesson:** less CPU per request isn't more requests per second when the CPU is
no longer the limit: client threads now wait 27% of the time, shards 65%.

**Next problem:** kernel time per request went up by about 30%, and `write()` is
now 39% of a client thread. A guess, not measured: the client threads wake up
more often, with fewer replies each time, and make more and smaller writes.

`scripts/profile.py` is new: it runs the server under load and shows what each
thread spends its time on.

## 2026-12-25: Phase 3, this Mac can't show whether the threaded server scales

**Problem:** after the last three changes, does it help to use more shards or
more client threads?

**Replies per `write()`:** the guess from the last entry was right. With
temporary counters (GET, 50 clients, pipeline 100), replies per `write()` went
from 80 to 58 when the parser change made the client threads faster. Shards send
fewer wakeups than before (1.9 per 100 commands instead of 3.6, so about one per
shard). But a client thread that is already waiting reacts to each one, with the
replies ready at that moment. When it was slow, several batches piled up into
one pass. Not changed: holding replies back would add latency.

**Thread counts** (GET, 100K keys, pipeline 100, 2 redis-benchmark processes,
median of 3 alternating rounds, Apple M4; a background process used one core):

| Shards + client threads | 3-byte values | server cores | 4 KB values | server cores |
|---|---|---|---|---|
| `--single` | 3.30M | 1.0 | 443K | 1.0 |
| 1 + 1 | 2.97M | 1.4 | 423K | 1.4 |
| 1 + 2 | 2.84M | 1.7 | 414K | 1.4 |
| 1 + 3 | 2.71M | 1.8 | 407K | 1.6 |
| 2 + 1 | 2.70M | 1.5 | 422K | 1.6 |
| 2 + 2 | 2.76M | 2.2 | 418K | 1.6 |
| 2 + 3 | 2.65M | 2.2 | 420K | 1.8 |

With 4 KB values the ranges overlap. More threads never helped, although
neither the server's threads nor the benchmark processes (54% of a core each,
with 4 KB values) were fully busy.

**The check that explains it:** separate `--single` servers, each with its own
data and its own redis-benchmark (25 clients). They share nothing, so their total
should grow with their number:

| Total GET/s | 1 server | 2 servers | 3 servers |
|---|---|---|---|
| 4 KB values, pipeline 100 | 330K | 313K | 329K |
| 3-byte values, pipeline 100 | 2.44M | 2.70M | 2.66M |
| 3-byte values, pipeline 1 | 30.6K | 29.8K | 29.4K |

It doesn't. The limit is something they all share, most likely how macOS handles
local TCP connections, plus the few fast cores (4). Not found out exactly.

**What this means:**
- CPU per request is still a valid measurement here; requests/s with more
  threads is not.
- These numbers don't show that 1 + 1 is the best setup, so the default stays
  at 2 + 2, still not tuned.

**Lesson:** before blaming a design for not scaling, check that the test itself
can scale.

**Next problem:** measure on Linux, if possible with the benchmark on another
machine. The epoll backend has never been run there, only type-checked.

## 2026-12-26: Phase 3, first run on Linux: the threaded server scales, +35% GET at pipeline 100

**Problem:** the epoll backend had never been run, and macOS couldn't show
whether threads help (last entry).

**Change:**
- `scripts/linux.sh` builds and tests in an Ubuntu 24.04 container (OrbStack, on
  the same Mac): `test`, `asan`, `tsan`, `run`, `shell`.
- `--bind` listens on another address, for a benchmark on a second machine. The
  default is still 127.0.0.1, because there is no password.

**epoll:** all 274 tests pass, also with ASan and TSan (TSan: the poller, queue
and threading tests). Two poller tests failed at first, because they asked for
too much: when the peer closes, epoll reports the socket as writable once more,
which kqueue doesn't. The server only tries a write with nothing to send. The
contract in `poller.hpp` now allows it, and the tests check that it doesn't
repeat.

**Can the test scale?** Separate `--single` servers, each with its own
redis-benchmark (GET, 25 clients each, median of 3 rounds):

| Total GET/s | 1 server | 2 servers | 3 servers |
|---|---|---|---|
| pipeline 100 | 5.63M | 11.4M | 15.4M |
| pipeline 1 | 360K | 688K | 1.01M |

Yes, so the limit in the last entry was macOS, not the server.

**Result** (Linux container on an Apple M4, 4 fast cores; GET, 100K keys, 3-byte
values, 2 redis-benchmark processes with 25 clients each, median of 3
alternating rounds):

| Shards + client threads | pipeline 100 | server cores | pipeline 1 | server cores |
|---|---|---|---|---|
| `--single` | 6.44M (6.20–7.52) | 1.0 | 643K (486–668) | 0.8 |
| 1 + 1 | 4.52M (4.30–4.65) | 1.8 | 649K (640–688) | 1.2 |
| 1 + 2 | 7.68M (7.56–7.75) | 2.2 | 458K (454–460) | 1.0 |
| 2 + 2 | 8.70M (8.19–9.16) | 3.7 | 535K (456–573) | 1.7 |

At pipeline 100, 2 + 2 is 35% faster than `--single`, on 3.7 cores instead of 1.
At pipeline 1, threads don't help, and the numbers are noisy.

**Next problem:** 3.7 times the CPU for 1.35 times the throughput. And more
shards can't be tried here: the server and the benchmark share 4 fast cores.

## 2026-12-26: Reuse the request slots, +43% GET at pipeline 100

**Problem:** the threaded server used 3.7 cores for 1.35 times the throughput of
`--single`. `scripts/linux.sh perf` (new: Linux perf, as a call tree per kind of
thread) showed why: the shards spent 51% of their CPU time in `free()`, and the
client threads 47% in `malloc()`, most of it in one atomic compare-and-swap.

**Why so slow:** a request's `args` (a vector of strings) were allocated on a
client thread and freed on a shard. malloc keeps a small cache per thread, which
makes a `new` and a `delete` on the same thread cheap. Here one side only takes
and the other only gives back, so both fall through to glibc's shared lists, and
the cache line of those lists travels between the cores. (The explanation fits
the profile; it wasn't tested separately.)

**Change:** the memory never leaves the queue. `SpscQueue` got `try_reserve()` +
`publish()` and `front()` + `pop()`, which work on an item inside its slot. The
client thread assigns the new arguments over the old ones, which reuses both the
vector's array and the strings' blocks.

**Rules that come with it:**
- `pop()` only after the last use of the item, and of anything that points into
  it: `views_` are string_views into the slot.
- Whoever fills a slot must overwrite all of it. `execute()` appends, so the
  reply's bytes are cleared first.
- Reused memory grows but never shrinks. 20,000 `SET`s of 100 KB to one key left
  201 MB in the slots. Now the shard gives a request's memory back if it holds
  more than 4 KB: 8 MB. It counts `capacity()` of the whole request; `size()`, or
  each string alone, would miss cases.
- `v = {}` keeps a vector's memory (it assigns an empty list), and so does
  `clear()`. `v = std::vector<T>()` frees it.
- A load and a store are enough instead of `fetch_add` when only one thread writes
  the counter, as in `publish()` and `pop()`. All three are atomic, but `fetch_add`
  also promises that no other thread writes between its read and its write. With two
  or more writers, load + store would lose updates: there `fetch_add` is needed.
  An earlier version of this note said load + store is faster. Measured on
  2026-12-27 (Apple M4, macOS, 100M increments, median of 7), it hardly matters here:

  | | load + store (release) | `fetch_add` (release) |
  |---|---|---|
  | one counter | 1.59 ns | 1.60 ns |
  | one counter, another thread reading it | 1.64 ns | 1.66 ns |
  | 16 separate counters in turn | 0.29 ns | 0.57 ns |

  On one counter each increment waits for the previous one, which hides the
  difference. A GET takes about 186 ns of CPU, so the queue wouldn't show it either.
  On x86 `fetch_add` takes a `lock`ed instruction (typically around 20 cycles), while
  a relaxed load and a release store are plain `mov`s, so the gap should be bigger
  there. Not measured.

**Result** (Linux container on an Apple M4, GET/SET, 100K keys, 3-byte values, 2
redis-benchmark processes with 25 clients each, 2 shards + 2 client threads,
median of 4 rounds; measured before the 4 KB limit, which made no measurable
difference):

| | Before | After | CPU per request |
|---|---|---|---|
| GET, pipeline 100 | 9.66M (8.6–9.9) | 13.8M (12.2–14.8) | 395 → 186 ns |
| SET, pipeline 100 | 9.38M (8.43–9.38) | 14.1M (13.8–15.0) | 422 → 209 ns |
| GET, pipeline 1 | 499K (467–644) | 547K (515–636) | 3167 → 3033 ns |
| SET, pipeline 1 | 647K (617–664) | 657K (642–666) | 3433 → 3117 ns |

Against Redis 7.0.15 (no persistence, same machine and load, median of 3 rounds):

| | Redis | `--single` | 2 + 2 | cores (2 + 2) |
|---|---|---|---|---|
| GET, pipeline 100 | 4.77M | 7.70M | 14.9M | 2.7 |
| SET, pipeline 100 | 4.21M | 8.01M | 14.3M | 3.0 |
| GET, pipeline 16 | 3.44M | 4.76M | 5.42M | 2.0 |
| SET, pipeline 16 | 3.31M | 5.40M | 6.00M | 2.6 |
| GET, pipeline 1 | 632K | 609K | 515K | 1.6 |
| SET, pipeline 1 | 632K | 825K | 669K | 2.1 |

Redis used 1 core. With 4 I/O threads it was no faster in this setup. It also
does much more per command than this server.

**Next problem:** without pipelining, the threads don't help: 2 + 2 is slower
than `--single`, with more than twice the CPU.

## 2026-12-26: Skipping needless wakeups: measured and rejected

**Problem:** at pipeline 1 the threaded server is slower than `--single`. The
profile showed the shards spending 32% of their CPU time in `Poller::wake()`, a
`write()` system call, often for a client thread that was already awake.

**Idea:** the client thread sets a `sleeping_` flag, and a shard only wakes it
if the flag is set.

**The trap:** the client thread has to set the flag, *then* check the reply
queues once more, *then* sleep; the shard pushes the reply, then reads the flag.
Even so a wakeup can be lost. Each side writes one variable and reads the other,
and a core may do the read while its own write still waits in its store buffer,
so both can see the old value. Release/acquire doesn't order a write before a
later read of another variable (x86 reorders these too). It takes a
`seq_cst` fence between the two, on both sides.

**Measured** with a prototype (Linux container, GET, 2 shards + 2 client
threads). Wakeups that found the client thread already awake:

| Load | Requests per wakeup | Already awake |
|---|---|---|
| pipeline 1, 2 connections | 1.0 | 13% |
| pipeline 1, 50 connections | 2.7 | 75% |
| pipeline 1, 200 connections | 3.3 | 87% |
| pipeline 16, 50 connections | 24.8 | 92% |
| pipeline 100, 50 connections | 31.5 | 99% |

Requests per second, median of 5 rounds:

| Load | Now | Skipping | `--single` |
|---|---|---|---|
| pipeline 1, 2 connections | 61.5K (52–96) | 62.9K (59–84) | 88.8K (78–186) |
| pipeline 1, 50 connections | 534K (445–573) | 487K (435–570) | 698K (623–756) |
| pipeline 1, 200 connections | 838K (797–861) | 848K (817–853) | 785K (427–811) |
| pipeline 16, 50 connections | 5.42M (5.30–5.71) | 5.68M (4.20–5.80) | 5.18M (4.67–6.14) |
| pipeline 100, 50 connections | 14.1M (13.3–14.6) | 12.7M (10.9–13.7) | 7.20M (6.80–7.76) |

**Rejected:** most wakeups are needless, but skipping them gains nothing. The
shards use only 0.5 of the server's 1.7 cores at pipeline 1, so 32% of them is
little. The only visible difference is at pipeline 100, and it is a loss. (Maybe
because a needless wakeup makes the next `epoll_wait` return at once, instead of
letting the thread fall asleep. Not tested.)

**Why threads don't help at pipeline 1:** every request needs its own `read()`
and `write()`, because each reply goes to another socket, and `--single` pays
for those too (1,230 ns of CPU per request, against 3,070 for 2 + 2). The
threaded server adds two handovers between threads, for a lookup that is tiny.
With 200 connections it keeps up with `--single`, as each wakeup covers more
requests. Fewer system calls than one per reply would take `io_uring`.
