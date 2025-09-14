
## SHM IPC (Shared Memory Ring + Futex)

This repository now provides a high‑performance, low‑latency inter‑process communication (IPC) library using POSIX shared memory and a lock‑free SPSC (single‑producer, single‑consumer) ring buffer with Linux futex for blocking waits.

It is designed for continuous, real‑time signals such as gimbal/camera control and object detection bounding boxes on the same machine with minimal CPU usage.

### Library
- Target: `shm-ipc` (static)
- Headers: `libs/shm/shm_channel.hpp`
- API:
  - `ShmWriter` to create/init a ring and push messages (blocking or try).
  - `ShmReader` to attach and pop messages (blocking or try).

### Build

```bash
cmake -S . -B build
cmake --build build -j
```

### Examples (in `test/`)
- Writer: `build/test/test_perf_shm_writer /detector_ring 1024 100 1000`
  - Options: `--no-handshake`, `--non-blocking|--nb`, `--no-interval`, `--firehose`, `--print=N`, `--sample=M`
- Reader: `build/test/test_perf_shm_reader /detector_ring [--print=N] [--sample=M]`

Where the writer arguments are: `shm_name capacity objects_per_msg interval_us`.

See `test/README.md` for more details and usage patterns.

### How it works (quick tour)
- Fixed-size slots in SHM: every message fits in one slot of size `slot_size` bytes.
- SPSC ring indices: `write_index` and `read_index` are monotonic counters. Ring full when `(write - read) >= capacity`.
- Synchronization: atomics for publication order; futex on indices for blocking (no busy wait).
- Shutdown: either side sets a flag and wakes futex waiters — long waits exit promptly (Ctrl+C friendly).
- Handshake: writer can wait until at least one reader is attached (via a shared `readers` counter).

### Detection payload schema (demo)
- Header `DetMsgHeader { seq, send_ts_us, count }`
- Array `DetObjectBin { id, score, x, y, w, h }[count]`
- Example visualization: run writer/reader with `--print=5 --sample=60` to print first 5 objects every 60 messages.

# shm_send_data
