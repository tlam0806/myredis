# myredis

A Redis clone in C++20, written from scratch to learn low-level C++, networking
and concurrency. It speaks the Redis protocol, so `redis-cli` and
`redis-benchmark` work with it, and it runs on macOS (kqueue) and Linux (epoll).

It has two servers: a **single-threaded** one, like Redis, and a **shared-nothing
multi-threaded** one, where threads own separate parts of the keys and talk
through a hand-written lock-free queue.

The project is finished as a learning project, not meant for production: see
[what is missing](#what-is-missing). Every step, including the ones that didn't
work, is in the design log, [NOTES.md](NOTES.md).

## What was built

- **Networking:** a non-blocking event loop over kqueue and epoll, and a RESP
  parser that handles requests cut in the middle and pipelining.
- **Commands:** `PING`, `ECHO`, `GET`, `SET` (`EX`/`PX`), `DEL`, `EXISTS`,
  `EXPIRE`, `TTL`, `INCR`.
- **Storage:** a Robin Hood hash table with incremental rehashing (a few slots move
  on each insert, instead of all of them at once), its elements in an object pool,
  and large arrays straight from `mmap`.
- **Prefetching:** the single-threaded server runs pipelined commands in groups of
  16, so that their cache misses overlap.
- **Threads:** a lock-free single-producer single-consumer (SPSC) queue whose slots
  are reused in place, shards, client threads, and a buffer that puts replies back
  in order.
- **Tools:** 285 tests, also run under ASan, UBSan and TSan (TSan: the threading
  tests), benchmarks that alternate between two builds, a profiler script, and a
  latency load generator.

How a request travels through the multi-threaded server:

```
           acceptor: hands each new connection to a client thread
                               |
client --> client thread --[SPSC queue]--> shard: owns part of the keys,
client <-- (read, parse, <-[SPSC queue]--         runs the command
            reorder, write)
```

Only one thread ever touches a key, so the data needs no locks.

## Results

### Throughput

Requests per second against Redis 7.0.15, in a Linux container on an Apple M4
laptop: 100K keys, 3-byte values, 50 connections, no persistence, the benchmark
on the same machine.

| | Redis (1 core) | `--single` (1 core) | 2 shards + 2 client threads (2–3 cores) |
|---|---|---|---|
| GET, pipeline 100 | 4.77M | 7.70M | **14.9M** |
| SET, pipeline 100 | 4.21M | 8.01M | **14.3M** |
| GET, pipeline 16 | 3.44M | 4.76M | **5.42M** |
| SET, pipeline 16 | 3.31M | 5.40M | **6.00M** |
| GET, pipeline 1 | **632K** | 609K | 515K |
| SET, pipeline 1 | 632K | **825K** | 669K |

Redis does much more per command than this server, so this doesn't make it a
better design.

### Latency

p99 in microseconds when requests arrive at a fixed rate, whether or not the
server keeps up (90% GET, 10% SET, 50 connections, same container, median of 3
rounds):

| Requests/s | Pipeline | Redis | `--single` | 2 + 2 threads |
|---|---|---|---|---|
| 50K | 1 | 24 | **21** | 72 |
| 200K | 1 | 29 | **25** | 116 |
| 600K | 1 | 240 | **30** | 218 |
| 1M | 100 | 153 | **67** | 139 |
| 3M | 100 | 520 | **79** | 532 |
| 5M | 100 | can't keep up | **207** | 1,023 |
| 7M | 100 | can't keep up | **824** | 3,112 |
| 9M | 100 | not measured | can't keep up: 8.6M/s | **collapses to 2.6M/s** |

The threads win on throughput when requests are pipelined, but lose on latency,
and the threaded server handles overload badly. Both are explained below.

### What each step changed

| Step | Effect |
|---|---|
| Robin Hood table instead of `std::unordered_map` | GET at 1M keys: 1.76M → 2.51M/s |
| Incremental rehashing | longest pause while growing: 38 → 3.6 ms |
| Elements in an object pool, 8-byte slots | memory at 1M keys: 135 → 72 MB (Redis: 73 MB), but GET 12% slower |
| Prefetching in groups of 16 | GET at 1M keys: +26% |
| `SET` overwrites the old value in place | SET at 1M keys, 23-byte values: +20% |
| Threads: one wakeup per batch, not per reply | GET, pipeline 100: +76% |
| Threads: request memory reused in the queue | GET, pipeline 100: +43% |

The last row was measured on Linux, the others on macOS. Each percentage compares
with the version just before, so they can't be multiplied together.

## What we learned

Low-level details we ran into while building this. Most have their full story in
[NOTES.md](NOTES.md).

### C++
- **`&p->value` doesn't read `*p` from memory.** It only adds an offset to the
  pointer. A load happens when the value is used. So a prefetch pass can return
  `&element->value` without waiting for the element to arrive. In the same way,
  `sizeof(*p)` never touches `*p`.
- **With a single writer, `load` + `store` beats `fetch_add`.** All three are atomic,
  but `fetch_add` also promises that no other thread writes in between. On x86 that
  takes a `lock`ed instruction, while a relaxed load and a release store are plain
  `mov`s. With two writers, load + store would lose updates. (Known costs, not
  measured here.)
- **`s = view` reuses the string's buffer; `s = std::string(view)` doesn't.** The
  second allocates a new buffer and frees the old one, even though it moves. Fixing
  that gave +20% SET at 1M keys with 23-byte values.
- **`v = {}` and `v.clear()` keep a vector's memory.** `v = std::vector<T>()` frees
  it. To know what a reused object really holds, count `capacity()`, not `size()`.
- **A 23rd byte costs a cache miss.** libc++ keeps strings of up to 22 bytes inside
  the object, and longer ones on the heap: +60 ns per GET at 1M keys.
- **`optional<T>` of 8 bytes takes 16:** one byte for the flag, seven of padding. A
  special value (`TimePoint::max()`) takes none.
- **`&&` can hide a cost.** `expires_at && *expires_at <= now()` never read the clock
  for keys without an expiry. Rewritten as one comparison, it always did: GET got
  37% slower, and every test still passed.
- **Arguments are built before the call.** `try_emplace(key, std::string(v))` pays
  for the string even when the key exists. Passing the `string_view` doesn't.
- **`std::vector<Shard>` doesn't compile if a `Shard` can't be moved,** even after
  `reserve()`: the code that moves elements must compile even if it never runs.

### CPU and memory
- **A core can read before its own earlier write is visible to others,** because the
  write waits in a store buffer. Two threads that each write one variable and then
  read the other's can both see the old value, on x86 too. Release/acquire doesn't
  prevent it; a `seq_cst` fence on both sides does. This is how a wakeup gets lost.
- **`free` on another thread is expensive.** malloc's per-thread cache only helps
  when the same thread allocates and frees. Client threads only allocated and shards
  only freed, and `free` took 51% of the shards' CPU time.
- **Apple's cache line is 128 bytes, but libc++ says 64.** Two atomics 64 bytes apart
  would still share a line and slow each other down (false sharing).
- **Prefetch the object's last byte, not the next line.** A 56-byte element crosses
  a line 6 times out of 16. Prefetching the last byte loads a second line only then.
- **A chain of pointers is prefetched one link per pass.** Slot, element and value
  each hold the address of the next, so the next address is only known once the
  previous one has arrived.
- **`hash & (capacity - 1)` instead of `%` only helps in cache.** It saved about 8%
  at 1K keys, and nothing clear at 1M, where waiting for memory hides the division.

### Operating system
- **`free` gives memory back to malloc, not to the OS.** On macOS, 137 MB of old
  tables stayed in the process. `munmap` gives it back at once.
- **`mmap` works in whole pages** (16 KB on this Mac), and the first write to each
  one costs a page fault, about 0.5 µs. Using it for tiny tables took 157 MB instead
  of 9.5 MB.
- **Level-triggered means "there is data", edge-triggered "new data arrived".** With
  edge-triggered reads you must read until `EAGAIN`, or both sides can wait forever.
  With level-triggered you may stop after a short read and save a system call.
- **A signal handler can deadlock a thread with itself,** by taking a mutex that the
  interrupted thread already holds. Ours only sets an atomic flag.
- **A virtual machine is not as slow as we expected.** When the guest has the same
  CPU architecture as the host, nearly all its instructions run directly on the CPU,
  and a system call goes to the guest's own kernel without leaving the VM. The extra
  cost is in the cases that need the host, such as waking a sleeping virtual CPU, and
  in address translation, which has a second level. In our Linux VM, `--single`
  answered 6.4M GETs/s, against 3.3M directly on macOS: the operating system mattered
  more than the VM. (The VM's own cost was not measured.)
- **A container is not a virtual machine.** It is a normal process with its own view
  of the system, on the host's kernel. Linux containers need a Linux kernel, so on a
  Mac they run inside a VM.

### Measuring
- **`redis-benchmark` hides overload,** because it waits for replies. The same
  server did 14M requests/s there, and collapsed at 9M/s sent at a fixed rate.
- **p99 hides rare pauses.** Doubling the table stopped the server for 38 ms, and
  only the maximum showed it.
- **Check that the test itself can scale.** On macOS, three servers that share
  nothing were no faster in total than one.
- **Compare two builds in alternating rounds.** One after the other, the machine's
  drift showed a 3–9% loss that didn't exist.

## What is missing

- **Overload protection in the threaded server.** It reads from a client without
  limit, and copies all the waiting input again each time it takes some commands
  from it. Once it falls behind, this copying takes about 40% of its CPU time, so it
  falls further behind: at 9M requests/s its memory grew from 23 to 491 MB in 3
  seconds. It needs to stop reading from a client that is too far ahead, and to
  remember a position instead of copying.
- `DEL` and `EXISTS` with keys on different shards return an error in the threaded
  server.
- Expired keys are removed only when they are next looked up.
- Scaling was not measured beyond the few fast cores of a laptop, or with the
  benchmark on a separate machine.
- No persistence, replication, authentication, or other data types (lists, hashes,
  sorted sets).

## Setup (macOS)

```sh
xcode-select --install          # Apple clang
brew install cmake redis        # redis for comparison, plus redis-cli / redis-benchmark
```

CMake downloads GoogleTest and Google Benchmark on the first configure.

## Build and run

```sh
cmake --preset debug   && cmake --build --preset debug   && ctest --preset debug
cmake --preset asan    && cmake --build --preset asan    && ctest --preset asan   # ASan + UBSan
cmake --preset tsan    && cmake --build --preset tsan    && ctest --preset tsan   # ThreadSanitizer
cmake --preset release && cmake --build --preset release                          # benchmark/profiling

./build/release/myredis              # listens on 127.0.0.1:6380, 2 shards and 2 client threads
./build/release/myredis --shards 4 --client-threads 4
./build/release/myredis --bind 10.0.0.5   # another machine can connect. No password: private networks only
./build/release/myredis --single     # the single-threaded server of phase 2
redis-cli -p 6380 ping
./build/release/myredis_bench        # micro-benchmark (baseline std::unordered_map)
./build/release/myredis_bench_memory # memory used by Store with 1M keys (a few seconds)
scripts/bench_vs_redis.sh            # compare with real Redis
scripts/bench.py                     # thorough: starts the servers, 5 alternating rounds, CPU per request (~8 min)
scripts/linux.sh test                # build and run the tests on Linux (epoll), in a Docker container; also asan, tsan, run
scripts/linux.sh perf                # Linux: where each kind of thread spends its CPU time (e.g. --single, --pipeline 1)
scripts/linux.sh latency             # Linux: p50 to p99.99 at fixed loads, against Redis (~80 s)
scripts/profile.py                   # macOS: where each thread spends its time under load (~10 s)
```

The default port is 6380, so it can run next to real Redis on 6379.

## Layout

```
src/
  main.cpp                  entry point, options, handles SIGINT/SIGTERM
  net/poller*               event loop: one interface, kqueue (macOS) and epoll (Linux) backends
  net/socket.*              listen / non-blocking / TCP_NODELAY
  protocol/resp.*           incremental RESP parser
  store/store.*             keys, values and expiry
  store/hash_table.hpp      Robin Hood hash table
  store/incremental_hash_table.hpp  incremental rehashing: grows without a long pause
  store/object_pool.hpp     memory for the table's elements
  server/server.*           single-threaded server: accept, read, write, run commands
  server/handler.*          the commands
  server/command_batch.*    runs pipelined commands in groups, with prefetching (single-threaded server)
  server/threaded_server.*  multithreaded server: owns and wires the three below
  server/acceptor.*         accepts connections, spreads them over the client threads
  server/client_thread.*    reads commands, sends them to the shards, writes replies in order
  server/shard.*            owns part of the keys, runs the commands on them
  server/reorder_buffer.*   puts one connection's replies back in order
  util/spsc_queue.hpp       lock-free queue between a client thread and a shard
tests/                      GoogleTest: every part on its own, and whole servers over TCP
bench/                      micro-benchmarks, memory per key, and the latency load generator
scripts/                    benchmarks, profiling, the Linux container
NOTES.md                    design log + numbers
```

The `Poller` backend is picked at compile time (one .cpp file per OS), with no
virtual functions, so there is no dispatch cost on the hot path.

## Notes for running on a Mac (M chips)
- Threads can't be pinned to cores, and there are both P-cores and E-cores, so scaling numbers are noisy. macOS itself also limits them: even separate servers barely add up. Use `scripts/linux.sh` for multi-threaded measurements.
- The cache line is 128 bytes, but `std::hardware_destructive_interference_size` says 64 there: use `kCacheLine` from `src/util/cache_line.hpp`.
- **TSan currently crashes at startup on macOS 26.5 + Apple clang 17** (the bug is in the TSan runtime, before `main` runs, not in this code). Use `scripts/linux.sh tsan`, or build with Homebrew's LLVM (`-DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++ -DSANITIZER=thread`).
- ARM has a weaker memory model than x86, so memory-ordering bugs show up more easily. That's an advantage when writing lock-free code.
