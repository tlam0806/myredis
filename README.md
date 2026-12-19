# myredis

Tự viết lại Redis bằng C++20 để học C++ low-level, networking và concurrency.
Mục tiêu cuối: server **shared-nothing multi-thread** (mỗi core một shard,
giao tiếp qua queue lock-free tự viết), có số liệu so sánh với Redis thật.

## Cài đặt (macOS)

```sh
xcode-select --install          # Apple clang
brew install cmake redis        # redis để so sánh và có redis-cli / redis-benchmark
```

GoogleTest và Google Benchmark được CMake tự tải ở lần configure đầu tiên.

## Build và chạy

```sh
cmake --preset debug   && cmake --build --preset debug   && ctest --preset debug
cmake --preset asan    && cmake --build --preset asan    && ctest --preset asan   # ASan + UBSan
cmake --preset tsan    && cmake --build --preset tsan    && ctest --preset tsan   # ThreadSanitizer
cmake --preset release && cmake --build --preset release                          # benchmark/profiling

./build/release/myredis              # lắng nghe 127.0.0.1:6380
redis-cli -p 6380 ping               # hiện trả "ERR not implemented yet" cho tới khi xong giai đoạn 1
./build/release/myredis_bench        # micro-benchmark (baseline std::unordered_map)
./build/release/myredis_bench_memory # bộ nhớ của Store với 1M key (vài giây)
scripts/bench_vs_redis.sh            # so với Redis thật (sau khi có GET/SET)
scripts/bench.py                     # đo kỹ: tự bật server, 5 vòng xen kẽ, CPU mỗi request (~8 phút)
```

Port mặc định là 6380 để chạy song song với Redis thật ở 6379.

## Cấu trúc

```
src/
  main.cpp                 entry point, --port, xử lý SIGINT/SIGTERM
  net/poller.hpp           interface event loop
  net/poller_kqueue.cpp    backend macOS
  net/poller_epoll.cpp     backend Linux
  net/socket.{hpp,cpp}     listen / non-blocking / TCP_NODELAY
  server/server.{hpp,cpp}  event loop: accept, đọc, ghi, quản lý connection
  server/handler.{hpp,cpp} ← giai đoạn 1 bắt đầu ở đây: RESP parser + command
tests/                     GoogleTest (poller, smoke test end-to-end qua TCP)
bench/                     Google Benchmark
scripts/bench_vs_redis.sh  so với Redis thật bằng redis-benchmark
NOTES.md                   nhật ký thiết kế + số liệu
```

Backend của `Poller` được chọn lúc compile (mỗi OS một file .cpp), không dùng
virtual, nên không có chi phí dispatch trên hot path.

## Lộ trình

### Giai đoạn 0: khung project ✅
- [x] CMake + presets (debug / release / asan / tsan)
- [x] `Poller` với backend kqueue và epoll
- [x] Event loop single-thread, server stub trả lỗi cho mọi request
- [x] Test và benchmark chạy được

### Giai đoạn 1: core single-thread (2–3 tuần)
- [ ] RESP parser **incremental**: xử lý request bị cắt giữa chừng và nhiều request trong một lần đọc (pipelining)
- [ ] Lệnh: `PING`, `ECHO`, `GET`, `SET` (`EX`/`PX`), `DEL`, `EXISTS`, `EXPIRE`, `TTL`, `INCR`
- [ ] Lưu trữ bằng `std::unordered_map` (cố ý, để làm baseline)
- [ ] Unit test cho parser (gồm cả input bị cắt ở mọi vị trí)
- **Xong khi:** `redis-cli` và `redis-benchmark` chạy được, có bảng số liệu đầu tiên so với Redis

### Giai đoạn 2: tối ưu single-thread (2–3 tuần)
- [ ] Hash table tự viết, open addressing (Swiss table hoặc Robin Hood), incremental rehash
- [ ] Small string optimization cho key/value ngắn, arena allocator
- [ ] Expiry: lazy + quét định kỳ có giới hạn thời gian
- [ ] Connection lưu trong mảng theo fd thay vì `unordered_map`
- [ ] Profile bằng Instruments (macOS) / `perf` (Linux)
- **Xong khi:** throughput single-core ngang hoặc hơn Redis, mỗi tối ưu có số liệu trước/sau trong NOTES.md

### Giai đoạn 3: shared-nothing multi-thread (3–4 tuần)
- [ ] N thread, mỗi thread một event loop + một shard
- [ ] `SO_REUSEPORT`, mỗi thread tự accept
- [ ] Queue SPSC lock-free tự viết, lưới N×N giữa các thread để chuyển request cross-shard
- [ ] Đo throughput và p99/p999 ở 1, 2, 4, 8 thread
- **Xong khi:** có biểu đồ scaling so với Redis và giải thích được chỗ nào không scale tuyến tính

### Giai đoạn 4: tùy chọn
- [ ] Sorted set (skiplist), hash, list
- [ ] Persistence bằng AOF
- [ ] Replication bằng Raft

### Ngoài scope
Cluster protocol, Lua, pub/sub, `MULTI`/transactions, ACL.

## Lưu ý khi chạy trên Mac (chip M)
- Không pin thread vào core được, và có cả P-core lẫn E-core, nên số liệu scaling ở giai đoạn 3 sẽ nhiễu.
- Cache line thường là 128 byte: dùng `std::hardware_destructive_interference_size`, đừng hard-code 64.
- **TSan hiện crash lúc khởi động trên macOS 26.5 + Apple clang 17** (lỗi nằm trong runtime TSan, trước khi `main` chạy, không phải lỗi trong code). Trên Mac chỉ dùng preset `asan`; chạy TSan trong máy Linux (OrbStack/Lima) cho tới khi Apple sửa.
- ARM có memory model yếu hơn x86, nên lỗi memory ordering dễ lộ ra hơn. Đó là điểm có lợi khi viết code lock-free.
