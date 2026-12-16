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

## Baseline: std::unordered_map (giai đoạn 0)

Máy: Linux VM aarch64, 4 core. Lệnh: `./build/release/myredis_bench`

| Số key | GET hit (ns/op) | SET overwrite (ns/op) |
|---|---|---|
| 1K | 14.7 | 18.3 |
| 4K | 17.6 | 24.2 |
| 32K | 19.3 | 81.7 |
| 256K | 48.7 | 95.6 |
| 1M | 83.7 | 139 |

Nhận xét: ns/op tăng khoảng 5–7 lần khi working set vượt khỏi cache. Đây là
thứ hash table tự viết ở giai đoạn 2 phải cải thiện. Hãy đo lại trên Mac của
bạn và thay bảng này bằng số của bạn.
