# myredis

A rewrite of Redis in C++20, to learn low-level C++, networking and concurrency.
End goal: a **shared-nothing multi-threaded** server (one shard per core,
talking through a hand-written lock-free queue), with numbers compared against
real Redis.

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
scripts/profile.py                   # macOS: where each thread spends its time under load (~10 s)
```

The default port is 6380, so it can run next to real Redis on 6379.

## Results

Requests per second against Redis 7.0.15, in a Linux container on an Apple M4
laptop: 100K keys, 3-byte values, 50 connections, no persistence, the benchmark
on the same machine. Details and earlier results are in [NOTES.md](NOTES.md).

| | Redis (1 core) | `--single` (1 core) | 2 shards + 2 client threads (2–3 cores) |
|---|---|---|---|
| GET, pipeline 100 | 4.77M | 7.70M | **14.9M** |
| SET, pipeline 100 | 4.21M | 8.01M | **14.3M** |
| GET, pipeline 16 | 3.44M | 4.76M | **5.42M** |
| SET, pipeline 16 | 3.31M | 5.40M | **6.00M** |
| GET, pipeline 1 | **632K** | 609K | 515K |
| SET, pipeline 1 | 632K | **825K** | 669K |

Without pipelining, the threads don't help: handing a request to another thread
costs more than running it. Redis also does much more per command than this
server.

## Layout

```
src/
  main.cpp                  entry point, options, handles SIGINT/SIGTERM
  net/poller*               event loop: one interface, kqueue (macOS) and epoll (Linux) backends
  net/socket.*              listen / non-blocking / TCP_NODELAY
  protocol/resp.*           incremental RESP parser
  store/store.*             keys, values and expiry
  store/hash_table.hpp      Robin Hood hash table
  store/incremental_hash_table.hpp  grows a little per operation, without a long pause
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
bench/                      Google Benchmark
scripts/                    benchmarks, profiling, the Linux container
NOTES.md                    design log + numbers
```

The `Poller` backend is picked at compile time (one .cpp file per OS), with no
virtual functions, so there is no dispatch cost on the hot path.

## Roadmap

### Phase 0: project skeleton ✅
- [x] CMake + presets (debug / release / asan / tsan)
- [x] `Poller` with kqueue and epoll backends
- [x] Single-threaded event loop
- [x] Tests and benchmark run

### Phase 1: single-threaded core ✅
- [x] **Incremental** RESP parser: handles requests cut in the middle and several requests in one read (pipelining)
- [x] Commands: `PING`, `ECHO`, `GET`, `SET` (`EX`/`PX`), `DEL`, `EXISTS`, `EXPIRE`, `TTL`, `INCR`
- [x] Storage in `std::unordered_map` (on purpose, as a baseline; replaced in phase 2)
- [x] First numbers against Redis

### Phase 2: single-threaded optimization
- [x] Hand-written Robin Hood hash table, incremental rehash
- [x] Object pool for the table's elements
- [x] Prefetching for groups of pipelined commands
- [x] Profiling on macOS and Linux
- [x] Lazy expiry: an expired key is removed when it is next looked up
- [ ] Periodic sweep for expired keys that nobody looks up, with a time limit
- [ ] Connections stored in an array indexed by fd instead of `unordered_map`

### Phase 3: shared-nothing multi-threading
- [x] Client threads and shards, each shard owning part of the keys
- [x] Hand-written lock-free SPSC queue, one pair for every client thread and shard
- [x] Request memory reused in the queue's slots
- [ ] `DEL` and `EXISTS` with keys on different shards (an error for now)
- [ ] Measure p99/p999 latency of the threaded server
- [ ] Measure scaling with more shards, on a machine with more cores

### Phase 4: optional
- [ ] Sorted set (skiplist), hash, list
- [ ] Persistence with AOF
- [ ] Replication with Raft

### Out of scope
Cluster protocol, Lua, pub/sub, `MULTI`/transactions, ACL.

## Notes for running on a Mac (M chips)
- Threads can't be pinned to cores, and there are both P-cores and E-cores, so scaling numbers are noisy. macOS itself also limits them: even separate servers barely add up. Use `scripts/linux.sh` for multi-threaded measurements.
- The cache line is usually 128 bytes: use `std::hardware_destructive_interference_size`, don't hard-code 64.
- **TSan currently crashes at startup on macOS 26.5 + Apple clang 17** (the bug is in the TSan runtime, before `main` runs, not in this code). Use `scripts/linux.sh tsan`, or build with Homebrew's LLVM (`-DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++ -DSANITIZER=thread`).
- ARM has a weaker memory model than x86, so memory-ordering bugs show up more easily. That's an advantage when writing lock-free code.
