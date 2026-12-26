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
scripts/bench_vs_redis.sh            # compare with real Redis (once GET/SET exist)
scripts/bench.py                     # thorough: starts the servers, 5 alternating rounds, CPU per request (~8 min)
scripts/linux.sh test                # build and run the tests on Linux (epoll), in a Docker container; also asan, tsan, run
scripts/linux.sh perf                # Linux: where each kind of thread spends its CPU time (e.g. --single, --pipeline 1)
scripts/profile.py                   # macOS: where each thread spends its time under load (~10 s)
```

The default port is 6380, so it can run next to real Redis on 6379.

## Layout

```
src/
  main.cpp                 entry point, options, handles SIGINT/SIGTERM
  net/poller.hpp           event loop interface
  net/poller_kqueue.cpp    macOS backend
  net/poller_epoll.cpp     Linux backend
  net/socket.{hpp,cpp}     listen / non-blocking / TCP_NODELAY
  server/server.{hpp,cpp}  single-threaded server: accept, read, write, run commands
  server/threaded_server.* multithreaded server: owns and wires the three below
  server/acceptor.*        accepts connections, spreads them over the client threads
  server/client_thread.*   reads commands, sends them to the shards, writes replies in order
  server/shard.*           owns part of the keys, runs the commands on them
  server/handler.{hpp,cpp} ← phase 1 starts here: RESP parser + commands
tests/                     GoogleTest (poller, end-to-end smoke test over TCP)
bench/                     Google Benchmark
scripts/bench_vs_redis.sh  compare with real Redis using redis-benchmark
NOTES.md                   design log + numbers
```

The `Poller` backend is picked at compile time (one .cpp file per OS), with no
virtual functions, so there is no dispatch cost on the hot path.

## Roadmap

### Phase 0: project skeleton ✅
- [x] CMake + presets (debug / release / asan / tsan)
- [x] `Poller` with kqueue and epoll backends
- [x] Single-threaded event loop, stub server that answers every request with an error
- [x] Tests and benchmark run

### Phase 1: single-threaded core (2–3 weeks)
- [ ] **Incremental** RESP parser: handles requests cut in the middle and several requests in one read (pipelining)
- [ ] Commands: `PING`, `ECHO`, `GET`, `SET` (`EX`/`PX`), `DEL`, `EXISTS`, `EXPIRE`, `TTL`, `INCR`
- [ ] Storage in `std::unordered_map` (on purpose, as a baseline)
- [ ] Parser unit tests (including input cut at every position)
- **Done when:** `redis-cli` and `redis-benchmark` work, and there is a first table of numbers against Redis

### Phase 2: single-threaded optimization (2–3 weeks)
- [ ] Hand-written hash table, open addressing (Swiss table or Robin Hood), incremental rehash
- [ ] Small string optimization for short keys/values, arena allocator
- [ ] Expiry: lazy + periodic sweep with a time limit
- [ ] Connections stored in an array indexed by fd instead of `unordered_map`
- [ ] Profiling with Instruments (macOS) / `perf` (Linux)
- **Done when:** single-core throughput matches or beats Redis, and every optimization has before/after numbers in NOTES.md

### Phase 3: shared-nothing multi-threading (3–4 weeks)
- [ ] N threads, each with its own event loop + shard
- [ ] `SO_REUSEPORT`, each thread accepts on its own
- [ ] Hand-written lock-free SPSC queue, an N×N mesh between threads to forward cross-shard requests
- [ ] Measure throughput and p99/p999 at 1, 2, 4, 8 threads
- **Done when:** there is a scaling chart against Redis, with an explanation of where it doesn't scale linearly

### Phase 4: optional
- [ ] Sorted set (skiplist), hash, list
- [ ] Persistence with AOF
- [ ] Replication with Raft

### Out of scope
Cluster protocol, Lua, pub/sub, `MULTI`/transactions, ACL.

## Notes for running on a Mac (M chips)
- Threads can't be pinned to cores, and there are both P-cores and E-cores, so phase 3 scaling numbers will be noisy.
- The cache line is usually 128 bytes: use `std::hardware_destructive_interference_size`, don't hard-code 64.
- **TSan currently crashes at startup on macOS 26.5 + Apple clang 17** (the bug is in the TSan runtime, before `main` runs, not in this code). On a Mac use only the `asan` preset; run TSan in a Linux VM (OrbStack/Lima) until Apple fixes it.
- ARM has a weaker memory model than x86, so memory-ordering bugs show up more easily. That's an advantage when writing lock-free code.
