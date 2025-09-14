// SHM SPSC Ring Channel
//
// High-level: A single-producer, single-consumer ring buffer lives in
// POSIX shared memory. Producer and consumer synchronize with atomics
// and Linux futex for blocking waits (no spin busy-waiting).
//
// - Fixed-size slots (slot_size) for each message to keep layout simple
//   and avoid per-message dynamic allocation.
// - Backpressure: push_blocking waits when ring is full; try_push drops
//   on full. pop_blocking waits when empty; try_pop returns false.
// - Shutdown: either side can set a shutdown flag to wake the other and
//   make blocking calls return promptly.
// - Handshake: Writer can wait for a reader to attach before sending.
//
// This header exposes a minimal, easy-to-use API (ShmWriter/ShmReader).
// See test/perf-shm-writer.cpp and test/perf-shm-reader.cpp for usage.
#ifndef SHM_CHANNEL_HPP_
#define SHM_CHANNEL_HPP_

#include <cstdint>
#include <cstddef>
#include <string>

struct ShmRingHeader;

struct ShmChannelConfig {
    std::string name;       // POSIX shm name, e.g. "/detector_ring"
    uint32_t capacity = 1024;  // number of slots
    uint32_t slot_size = 4096; // bytes per slot (fixed)
};

class ShmWriter {
public:
    explicit ShmWriter(const ShmChannelConfig& cfg);
    ~ShmWriter();
    ShmWriter(const ShmWriter&) = delete;
    ShmWriter& operator=(const ShmWriter&) = delete;

    // Blocking push: waits when ring full. Returns false if size > slot_size.
    bool push_blocking(const void* data, size_t size);
    // Try push: returns false if full or size > slot_size.
    bool try_push(const void* data, size_t size);

    uint32_t capacity() const;
    uint32_t slot_size() const;

    // Set shutdown flag and wake any waiters (writer/reader) to unblock.
    void request_shutdown();
    bool is_shutdown() const;

    // Handshake helpers
    // Wait until at least one reader is attached (or shutdown requested).
    void wait_for_reader();
    // Non-blocking check for presence of a reader.
    bool has_reader() const;

    // Stats: attempts = number of push attempts, drops = failed non-blocking pushes
    void get_tx_stats(uint32_t& attempts, uint32_t& drops) const;
    void reset_tx_stats();

private:
    void* mem_ = nullptr;
    size_t mapped_size_ = 0;
    ShmRingHeader* hdr_ = nullptr;
    ShmChannelConfig cfg_;
};

class ShmReader {
public:
    explicit ShmReader(const ShmChannelConfig& cfg);
    ~ShmReader();
    ShmReader(const ShmReader&) = delete;
    ShmReader& operator=(const ShmReader&) = delete;

    // Blocking pop: waits when ring empty. Copies up to max_size bytes, sets out_size to slot_size.
    // Returns false if max_size < slot_size (data truncated) — call again with larger buffer if needed.
    bool pop_blocking(void* out, size_t max_size, size_t& out_size);
    // Try pop: returns false if empty. Same truncation behavior as pop_blocking.
    bool try_pop(void* out, size_t max_size, size_t& out_size);

    uint32_t capacity() const;
    uint32_t slot_size() const;

    void request_shutdown();
    bool is_shutdown() const;

    // Reader attach/detach handled internally in ctor/dtor.

    // Optional helper: check if a writer is currently attached
    bool has_writer() const;

private:
    void* mem_ = nullptr;
    size_t mapped_size_ = 0;
    ShmRingHeader* hdr_ = nullptr;
    ShmChannelConfig cfg_;
};

#endif // SHM_CHANNEL_HPP_
