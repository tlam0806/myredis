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

---

## 2026-12-19: Giai đoạn 2, hash table Robin Hood thay `std::unordered_map` trong Store

**Vấn đề:** ở giai đoạn 1, GET với 1M key tốn 393 ns CPU mỗi request, so với 172 ns
ở 100K key: chậm hơn 2 lần chỉ vì dữ liệu lớn hơn, nhiều khả năng do cache miss.
`unordered_map` cấp một node riêng cho mỗi phần tử, nên mỗi lần tra phải đi qua
mảng bucket rồi tới một node nằm ở chỗ bất kỳ trong heap. Ngoài ra `Store` phải tạo
`std::string(key)` cho mỗi lần tra, vì `unordered_map::find` không nhận `string_view`
(trừ khi dùng hash "transparent", và kể cả khi đó `erase`, `try_emplace` vẫn không nhận).

**Thay đổi:** `src/store/hash_table.hpp`, rồi đổi `Store` sang dùng nó.
- Open addressing, Robin Hood, xóa bằng backward shift: không có tombstone, nên bảng
  không chậm dần sau nhiều lần xóa.
- Một mảng slot chứa key, value và hash (so sánh hash trước key; dùng lại hash khi
  rehash, không phải tính lại). Một mảng `uint16_t` riêng chứa khoảng cách tới ô nhà.
- Hash được trộn (`mix`) trước khi dùng, vì `std::hash<int>` trả về chính số đó.
  Capacity là lũy thừa của 2, load tối đa 0.75. Ô nhà là `hash & (capacity - 1)`
  thay vì `hash % capacity`: cùng kết quả, nhưng không cần phép chia.
- Tra bằng bất kỳ kiểu nào mà Hash nhận. `Store` dùng `std::hash<std::string_view>`,
  nên mọi lệnh tra thẳng bằng `string_view` của request, không copy key.
- Khác biệt cần nhớ: phần tử bị di chuyển khi thêm hoặc xóa key khác, nên con trỏ
  hay `string_view` trỏ vào bảng chỉ dùng được tới lần sửa bảng tiếp theo
  (`unordered_map` thì không bao giờ di chuyển node).

**Kết quả:**

Máy: Apple M4, 10 core, macOS 26.5.1. Redis 8.12.2, tắt persistence.

```sh
./build/release/myredis_bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true
scripts/bench.py          # 5 vòng xen kẽ với Redis, 50 client, value 3 byte
vmmap --summary <pid>     # tách bộ nhớ đang dùng và bộ nhớ malloc giữ lại
```

*Chỉ hash table* (`myredis_bench`, ns/op, median 5 lần, đo cùng lúc với `unordered_map`).
Đo khi bảng còn dùng `hash % capacity`, trước khi đổi sang `&`:

| Số key | GET `unordered_map` | GET HashTable | SET `unordered_map` | SET HashTable |
|---|---|---|---|---|
| 1K | 12.3 | 14.1 | 13.2 | 16.0 |
| 4K | 15.6 | 14.7 | 16.8 | 17.1 |
| 32K | 17.4 | 17.3 | 19.6 | 20.9 |
| 256K | 23.3 | 24.1 | 25.3 | 23.3 |
| 1M | 55.2 | **46.2** | 57.0 | **38.4** |

Ở mọi cỡ trên, bảng chạy ở load 0.5: số key là lũy thừa của 2 nên `reserve(n)` làm
tròn capacity lên 2n.

*`%` so với `&`* (ns/op): build `myredis_bench` hai lần, một bản với `hash % capacity_`,
một bản với `hash & (capacity_ - 1)`, chạy xen kẽ 2 vòng, mỗi vòng median 5 lần.
Mỗi ô là số của 2 vòng:

| Số key | GET `%` | GET `&` | SET `%` | SET `&` |
|---|---|---|---|---|
| 1K | 14.4, 14.3 | **13.2, 13.2** | 15.9, 15.8 | **14.7, 14.6** |
| 256K | 23.3, 20.9 | 19.9, 20.1 | 27.4, 23.4 | 22.2, 22.3 |
| 1M | 37.9, 33.5 | 33.2, 35.5 | 40.7, 37.5 | 36.7, 37.6 |

*Cả server* (`scripts/bench.py`, đã có `&`), thời gian CPU chạy code của server mỗi
request (ns):

| Số key | Pipeline | Lệnh | Giai đoạn 1 | Giai đoạn 2 | Redis |
|---|---|---|---|---|---|
| 100K | 1 | GET | 1160 | 960 | 1600 |
| 100K | 16 | GET | 250 | 213 | 380 |
| 100K | 100 | SET | 189 | 157 | 423 |
| 100K | 100 | GET | 172 | 145 | 290 |
| 1M | 100 | SET | 400 | **235** | 454 |
| 1M | 100 | GET | 393 | **223** | 321 |

Throughput (request/s):

| Số key | Pipeline | Lệnh | Giai đoạn 1 | Giai đoạn 2 | Redis |
|---|---|---|---|---|---|
| 100K | 1 | GET | 38.4K | 41.4K | 40.8K |
| 100K | 16 | GET | 605K | 622K | 618K |
| 100K | 100 | SET | 2.65M | 2.95M | 1.71M |
| 100K | 100 | GET | 2.73M | 3.06M | 2.2M |
| 1M | 100 | SET | 1.73M | **2.44M** | 1.61M |
| 1M | 100 | GET | 1.76M | **2.51M** | 2.04M |

p99 (ms):

| Số key | Pipeline | Lệnh | Giai đoạn 1 | Giai đoạn 2 | Redis |
|---|---|---|---|---|---|
| 100K | 100 | GET | 3.64 | 3.25 | 2.98 |
| 1M | 100 | SET | 5.62 | 4.02 | 3.91 |
| 1M | 100 | GET | 5.54 | 3.90 | 3.13 |

Bộ nhớ (RSS) với 1M key: **280 MB** (giai đoạn 1: 100.6 MB, Redis: 73.1 MB).
Với 100K key: 38.5 MB (Redis: 14.9 MB). `vmmap` khi có 1M key:

```
MALLOC_LARGE           148.5M   bảng hiện tại
MALLOC_LARGE (empty)   137.2M   các bảng cũ đã free sau mỗi lần rehash, malloc vẫn giữ
```

**Nhận xét**

- Đạt mục tiêu GET với 1M key: 393 → 223 ns (−43%), giờ nhanh hơn Redis (321 ns).
  SET 1M key: 400 → 235 ns (−41%). Throughput tăng khoảng 42%.
- Phần chậm thêm khi đi từ 100K lên 1M key giảm từ +221 ns xuống +78 ns (Redis:
  +31 ns). Hash table bỏ được phần lớn chi phí cache miss, nhưng chưa bằng Redis,
  vốn còn prefetch key nhờ `lookahead`.
- Trong micro-benchmark (khi còn dùng `%`), lúc dữ liệu vừa cache (1K key) bảng mới
  lại chậm hơn `unordered_map` 15–20%: không có cache miss thì chỉ còn công việc của
  CPU, mà bảng mới làm thêm `mix()` và phép `hash % capacity_` (một phép chia).
- Đổi `%` sang `&` nhanh hơn khoảng 8% ở 1K key, và không khác rõ ở 1M key: khi
  dữ liệu vừa cache thì phép chia đáng kể, còn khi phải chờ bộ nhớ thì phép chia bị
  che mất. Sau khi đổi, ở 1K key bảng mới chỉ còn chậm hơn `unordered_map` khoảng
  3–5% (13.0–13.2 so với 12.6 ns); phần còn lại nhiều khả năng là `mix()`.
- Không pipeline thì không đổi gì đáng kể: cả myredis lẫn Redis đều tăng 5–9% so với
  lần đo trước, tức là do máy, không phải do hash table. Phần lớn thời gian vẫn nằm
  trong kernel.
- p99 tốt hơn rõ (1M GET 5.54 → 3.90 ms) nhưng vẫn kém Redis ở GET.
- **Bộ nhớ tệ hơn nhiều**, vì hai lý do:
  - Bảng đang dùng là 148.5 MB, khoảng 156 byte mỗi key (giai đoạn 1: khoảng 104).
    Mỗi slot 72 byte (key 24, value 24, `optional<TimePoint>` 16, hash 8), cộng 2 byte
    khoảng cách. 1M key vượt load 0.75 của 2^20 slot nên bảng gấp đôi lên 2^21:
    khoảng một nửa số slot trống.
  - 137 MB là các bảng cũ (74 MB, 37 MB, 18 MB, ...) đã free sau mỗi lần rehash.
    malloc của macOS giữ các khối lớn này để dùng lại, nên chúng vẫn tính vào RSS.

**Độ tin cậy:** Redis trong lần đo này cho số gần lần đo 2026-12-16 (1M key: GET
2.04M so với 1.85M, SET 1.61M so với 1.57M), nên so hai giai đoạn của myredis là
hợp lý. Redis GET 1M key vẫn dao động 1.77M–2.04M giữa các vòng. Mức cải thiện của
myredis ở 1M key (khoảng 42%) lớn hơn nhiều so với mức nhiễu 15–20%.

Micro-benchmark ở 1M key cũng dao động mạnh giữa các lần chạy: cùng một code (`%`),
GET đo được 46.2 ns ở lần chạy đầu nhưng 33.5–37.9 ns ở lần chạy A/B. Lần chạy đầu
có `&` cho 32.2 ns, trông như `&` nhanh hơn 30%, nhưng chạy A/B xen kẽ cho thấy gần
như không khác.

**Bài học:**
- Open addressing thắng rõ khi dữ liệu không vừa cache, nhưng có thể thua khi dữ liệu
  vừa cache nếu mỗi lần tra tốn thêm việc tính toán. Phải đo nhiều cỡ dữ liệu mới thấy
  được cả hai phía.
- Muốn so hai phiên bản code thì build cả hai và chạy xen kẽ trong cùng một lần đo.
  So số của hai lần chạy khác nhau có thể lệch tới 30% (như `%` và `&` ở 1M key).
- RSS không chỉ là dữ liệu đang dùng: allocator giữ lại bộ nhớ đã free.
  `vmmap --summary` tách được hai phần đó.
- Với capacity lũy thừa của 2, load thật dao động từ 37.5% đến 75% tùy số key. Đo với
  số key là lũy thừa của 2 thì load luôn là 50%, nên đổi `kMaxLoadFactor` sẽ không
  thấy khác gì: phải đo thêm cỡ khác.

**Việc tiếp theo:**
- Giảm slot từ 72 xuống 64 byte (đúng một cache line): lưu thời điểm hết hạn bằng một
  `int64_t` với giá trị đặc biệt cho "không hết hạn", thay vì `optional` 16 byte.
- Thử load tối đa cao hơn: khoảng 980K key vừa 2^20 slot nếu cho phép tới 0.95.
- Trả bảng cũ cho hệ điều hành (`mmap`/`munmap` cho bảng lớn), hoặc rehash từng phần
  (incremental rehash, có trong lộ trình) để không cần giữ cả bảng cũ lẫn bảng mới.
