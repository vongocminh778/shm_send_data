Hướng dẫn sử dụng SHM IPC (Shared Memory Ring + Futex)

Công cụ này cung cấp thư viện `shm-ipc` cho truyền dữ liệu cực nhanh giữa 2 tiến trình trên cùng máy theo mô hình SPSC (1 producer ↔ 1 consumer).

Thư viện
- Header: `libs/shm/shm_channel.hpp`
- Target: `shm-ipc`
- API chính:
  - `ShmWriter{ name, capacity, slot_size }`
    - `push_blocking(void* data, size)` – chặn khi đầy
    - `try_push(void* data, size)` – không chặn, trả về false nếu đầy
  - `ShmReader{ name }`
    - `pop_blocking(void* out, max_size, out_size)` – chặn khi rỗng
    - `try_pop(void* out, max_size, out_size)` – không chặn, false nếu rỗng

Build
```bash
cmake -S . -B build
cmake --build build -j
```

Ví dụ chạy (perf)
- Writer (tạo ring + ghi dữ liệu nhị phân bounding boxes):
  - `taskset -c 0 build/test/test_perf_shm_writer /detector_ring 1024 100 1000`
  - Tham số: `shm_name` `capacity` `objects_per_msg` `interval_us`
  - Tuỳ chọn:
    - `--no-handshake`: không chờ reader, gửi ngay
    - `--non-blocking`|`--nb`: không chờ khi full (drop)
    - `--no-interval`: bỏ rate limit (gửi liên tục, có thể block nếu full)
    - `--firehose`: bằng `--no-interval` + `--non-blocking` (gửi nhanh nhất, drop khi full)
    - `--print=N`: in N object đầu tiên của mỗi gói gửi
    - `--sample=M`: chỉ in mỗi M gói một lần
- Reader (đọc ring):
  - `taskset -c 1 build/test/test_perf_shm_reader /detector_ring [--print=N] [--sample=M]`
  - `--print=N`: in N object đầu tiên mỗi gói nhận; `--sample=M`: mỗi M gói in một lần

Khuyến nghị
- Pin CPU: đặt Writer/Reader trên 2 core khác nhau để giảm jitter.
- Tăng `capacity` để hấp thụ burst; `slot_size` là kích thước 1 message cố định (header + mảng bbox).
- Sử dụng nhị phân thay vì JSON để giảm CPU.

Phát hiện tràn/dropped (non-blocking)
- Dùng chế độ `--non-blocking` hoặc `--firehose`, Writer sẽ báo:
  - `attempts/s`: số lần cố gắng gửi mỗi giây
  - `drops/s`: số lần không gửi được do ring full mỗi giây
- Nếu `drops/s > 0`, hệ thống đang quá tải (Reader không kịp rút hoặc `capacity` quá nhỏ).
- Ở chế độ blocking (`push_blocking`), mặc định không drop: Writer sẽ chờ khi full.

Hiển thị nội dung gói (trực quan)
- Bật `--print=5 --sample=60` để mỗi 60 gói in 5 object đầu tiên:
  - Writer: `... --print=5 --sample=60`
  - Reader: `... --print=5 --sample=60`
  - Dòng in ví dụ:
    - `[TX] seq=123 ts_us=... count=100` tiếp theo là các dòng `id, score, x, y, w, h`
    - `[RX] seq=123 ts_us=... count=100` và các object tương tự

Thiết kế message demo
- Định nghĩa tại `test/perf-unix-binary-common.hpp`:
  - `DetMsgHeader{ seq, send_ts_us, count }`
  - `DetObjectBin{ id, score, x, y, w, h }`

Lưu ý
- Shared memory nằm tại `/dev/shm/<shm_name>`.
- Nếu thay đổi `capacity/slot_size`, hãy xóa ring cũ: `rm /dev/shm/<shm_name>` rồi chạy lại Writer.
