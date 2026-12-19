# Nhật ký thiết kế

Mỗi quyết định thiết kế hoặc tối ưu ghi một mục theo mẫu dưới. Đây là tài liệu
để ôn trước phỏng vấn, nên luôn kèm số liệu và lý do.

Ghi rõ máy đo (CPU, số core, OS) và lệnh benchmark để có thể chạy lại.

---

## YYYY-MM-DD: <tên thay đổi>

**Vấn đề:** cái gì chậm / sai, phát hiện bằng cách nào (profile, benchmark, test)?

**Thay đổi:** làm gì, vì sao chọn cách này thay vì phương án khác.

**Kết quả:**

| Chỉ số | Trước | Sau |
|---|---|---|
| throughput (ops/s) | | |
| p99 latency | | |
| cache miss / op | | |

**Bài học:**

---

## Baseline: std::unordered_map (đo lại trên Mac, 2026-12-18)

Máy: Apple M4, 10 core, macOS 26.5.1. Lệnh:
`./build/release/myredis_bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true`
(median của 5 lần; key dạng `key:123`, value 5 byte, truy cập ngẫu nhiên).

| Số key | GET hit (ns/op) | SET overwrite (ns/op) |
|---|---|---|
| 1K | 12.1 | 13.5 |
| 4K | 15.8 | 16.8 |
| 32K | 19.0 | 19.6 |
| 256K | 30.9 | 31.1 |
| 1M | 64.9 | 70.2 |

Nhận xét:
- ns/op tăng khoảng 5 lần khi dữ liệu không còn nằm vừa cache (GET 12 → 65 ns).
  Đây là thứ hash table tự viết ở giai đoạn 2 phải cải thiện.
- Ở 256K key, kết quả dao động mạnh giữa các lần đo (17–37%), nên chỉ xem số ở
  cỡ đó là ước lượng.
- Trong server, GET với 1M key tốn khoảng 393 ns CPU mỗi request, mà ở đây tra
  map chỉ 65 ns. Phần còn lại là parse, ghi reply, `malloc`. Ngoài ra, ở đây các
  lần tra độc lập nhau nên CPU có thể chờ nhiều cache miss cùng lúc; trong server,
  giữa hai lần tra có nhiều việc khác nên khó làm vậy. Vì thế micro-benchmark
  nhiều khả năng đánh giá thấp giá của cache miss trong server thật.

---

## 2026-12-16: Giai đoạn 1 so với Redis thật

Máy: Apple M4, 10 core, 16 GB, macOS 26.5.1. Redis 8.12.2, tắt persistence,
1 I/O thread. myredis build bằng preset `release`. 50 client, value 3 byte.

```sh
redis-server --port 16379 --save "" --appendonly no
./build/release/myredis --port 16380
redis-benchmark -p <port> -t set,get -P <pipeline> -r <số key> -n <số request> -c 50
```

Mỗi ô là median của 5 vòng, hai server chạy xen kẽ nhau. Nạp sẵn key trước khi đo.
Chạy lại toàn bộ bằng `scripts/bench.py`.

**Throughput (request/s)**

| Pipeline | Số key | Lệnh | myredis | Redis |
|---|---|---|---|---|
| 1 | 100K | SET | 38.4K | 39.2K |
| 1 | 100K | GET | 38.4K | 38.7K |
| 16 | 100K | SET | 613K | 594K |
| 16 | 100K | GET | 605K | 604K |
| 100 | 100K | SET | **2.65M** | 1.73M |
| 100 | 100K | GET | **2.73M** | 2.12M |
| 100 | 1M | SET | 1.73M | 1.57M |
| 100 | 1M | GET | 1.76M | **1.85M** |

**Thời gian CPU của server cho mỗi request (ns): code của server / kernel**

| Pipeline | Số key | Lệnh | myredis | Redis |
|---|---|---|---|---|
| 1 | 100K | GET | 1160 / 19600 | 1760 / 19360 |
| 16 | 100K | GET | 250 / 1220 | 393 / 1203 |
| 100 | 100K | SET | 189 / 190 | 418 / 160 |
| 100 | 100K | GET | 172 / 192 | 301 / 170 |
| 100 | 1M | SET | 400 / 174 | 465 / 170 |
| 100 | 1M | GET | 393 / 175 | 352 / 186 |

**p99 (ms)**

| Pipeline | Số key | Lệnh | myredis | Redis |
|---|---|---|---|---|
| 1 | 100K | GET | 1.77 | 1.75 |
| 16 | 100K | GET | 1.50 | 1.43 |
| 100 | 100K | GET | 3.64 | 2.88 |
| 100 | 1M | SET | 5.62 | 3.81 |
| 100 | 1M | GET | 5.54 | 3.28 |

**Bộ nhớ (RSS) với 1M key:** myredis 100.6 MB, Redis 72.9 MB, tức khoảng 104 và
69 byte mỗi key. Riêng một node của `unordered_map` đã là 80 byte (con trỏ +
hash 16, key 24, value 24, thời điểm hết hạn 16), chưa tính mảng bucket.

**Nhận xét**

- Không pipeline thì hai bên bằng nhau, vì khoảng 94% CPU của myredis nằm trong
  kernel (`read`, `write`, `kevent`). Tối ưu hash table không giúp gì ở đây.
- Pipeline 100 và 100K key: myredis nhanh hơn 53% (SET) và 29% (GET). Không có
  nghĩa là thiết kế tốt hơn: Redis làm nhiều việc hơn cho mỗi lệnh.
- Từ 100K lên 1M key, code của myredis chậm đi hơn 2 lần (GET 172 → 393 ns), còn
  Redis chỉ chậm thêm khoảng 50 ns. Lệnh y hệt nhau, chỉ có dữ liệu lớn hơn, nên
  nguyên nhân hợp lý nhất là cache miss (chưa đo trực tiếp bằng counter).
- Redis chịu 1M key tốt hơn một phần nhờ `lookahead 16`: parse trước nhiều lệnh
  rồi prefetch key. Đặt `lookahead 1` thì Redis giảm khoảng 16%:

  | 1M key, pipeline 100 (median 3 vòng) | SET | GET |
  |---|---|---|
  | Redis, lookahead 16 (mặc định) | 1.69M | 2.17M |
  | Redis, lookahead 1 | 1.41M | 1.80M |
  | myredis | 1.69M | 1.75M |

- p99 của myredis kém hơn khi pipeline 100. Chưa tìm nguyên nhân.

**Độ tin cậy:** máy có tiến trình khác chạy nền trong lúc đo, và Redis GET với 1M
key chênh khoảng 17% giữa hai lần đo. Đừng kết luận từ chênh lệch dưới 15–20%.

**Bài học:** profiler dạng sampling có thể chỉ sai chỗ. Hai lần profile cùng một
tải SET 1M key, khoảng 35–40% mẫu lúc rơi vào `parse_command`, lúc rơi vào lệnh
đọc đồng hồ bên trong `free`. Nhiều khả năng CPU đang chờ bộ nhớ, và thời gian chờ
bị tính cho đoạn code chạy ngay sau đó. So sánh hai cỡ dữ liệu đáng tin hơn.

**Giai đoạn 2 cần cải thiện:** GET với 1M key (393 ns) và bộ nhớ mỗi key (104 byte).
