// Implementation of a POSIX SHM-based SPSC ring with futex-backed
// blocking waits. Designed for very low-latency and low-CPU IPC when
// both processes run on the same machine.
#include "shm_channel.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>

// Shared header placed at the beginning of the SHM region.
// All fields are 32-bit for cheap atomic ops. The indices are monotonically
// increasing counters (uint32_t wrap-around is fine as long as differences
// are computed modulo 2^32 as in the code).
struct ShmRingHeader {
    char     magic[8];
    uint32_t capacity;
    uint32_t slot_size;
    uint32_t write_index;
    uint32_t read_index;
    uint32_t shutdown;
    uint32_t readers;   // number of attached readers
    uint32_t writers;   // number of attached writers (optional)
    uint32_t tx_attempts; // writer attempts (try+blocking)
    uint32_t tx_drops;    // non-blocking drops when ring is full
};

static inline int futex_wait(uint32_t* addr, uint32_t expected) {
    return syscall(SYS_futex, addr, FUTEX_WAIT, expected, nullptr, nullptr, 0);
}

static inline int futex_wake(uint32_t* addr, int count) {
    return syscall(SYS_futex, addr, FUTEX_WAKE, count, nullptr, nullptr, 0);
}

static inline size_t total_size(uint32_t capacity, uint32_t slot_size) {
    return sizeof(ShmRingHeader) + (size_t)capacity * (size_t)slot_size;
}

static inline bool is_valid(const ShmRingHeader* h) {
    return std::memcmp(h->magic, "RBv1\0\0\0", 8) == 0 && h->capacity > 0 && h->slot_size > 0;
}

static inline void init_header(ShmRingHeader* h, uint32_t capacity, uint32_t slot_size) {
    std::memset(h, 0, sizeof(*h));
    std::memcpy(h->magic, "RBv1\0\0\0", 8);
    h->capacity = capacity;
    h->slot_size = slot_size;
    h->write_index = 0;
    h->read_index = 0;
    h->shutdown = 0;
    h->readers = 0;
    h->writers = 0;
    h->tx_attempts = 0;
    h->tx_drops = 0;
}

static inline void* slot_ptr(void* mem, uint32_t capacity, uint32_t slot_size, uint32_t index) {
    auto* base = reinterpret_cast<unsigned char*>(mem) + sizeof(ShmRingHeader);
    uint32_t slot = index % capacity;
    return base + (size_t)slot * (size_t)slot_size;
}

// ShmWriter
ShmWriter::ShmWriter(const ShmChannelConfig& cfg) : cfg_(cfg) {
    size_t size = total_size(cfg_.capacity, cfg_.slot_size);
    // Create and size the SHM segment
    int fd = shm_open(cfg_.name.c_str(), O_CREAT | O_RDWR, 0666);
    if (fd < 0) throw std::runtime_error(std::string("shm_open: ") + std::strerror(errno));
    if (ftruncate(fd, size) < 0) {
        int e = errno; close(fd);
        throw std::runtime_error(std::string("ftruncate: ") + std::strerror(e));
    }
    mem_ = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int e = errno; close(fd);
    if (mem_ == MAP_FAILED) throw std::runtime_error(std::string("mmap: ") + std::strerror(e));
    mapped_size_ = size;
    hdr_ = reinterpret_cast<ShmRingHeader*>(mem_);
    if (!is_valid(hdr_)) {
        init_header(hdr_, cfg_.capacity, cfg_.slot_size);
    } else {
        if (hdr_->capacity != cfg_.capacity || hdr_->slot_size != cfg_.slot_size)
            throw std::runtime_error("Existing SHM ring layout mismatch");
        // Reset state to make a fresh ring on writer startup
        init_header(hdr_, cfg_.capacity, cfg_.slot_size);
    }
    // Mark writer attached
    __atomic_fetch_add(&hdr_->writers, 1u, __ATOMIC_RELEASE);
}

ShmWriter::~ShmWriter() {
    if (hdr_) __atomic_fetch_sub(&hdr_->writers, 1u, __ATOMIC_RELEASE);
    if (mem_ && mapped_size_) munmap(mem_, mapped_size_);
}

bool ShmWriter::push_blocking(const void* data, size_t size) {
    if (size > hdr_->slot_size) return false; // cannot fit
    while (true) {
        if (hdr_->shutdown) return false;
        uint32_t wr = __atomic_load_n(&hdr_->write_index, __ATOMIC_ACQUIRE);
        uint32_t rd = __atomic_load_n(&hdr_->read_index, __ATOMIC_ACQUIRE);
        // Ring has space if distance < capacity (modulo arithmetic)
        if ((uint32_t)(wr - rd) < hdr_->capacity) {
            void* dst = slot_ptr(mem_, hdr_->capacity, hdr_->slot_size, wr);
            std::memcpy(dst, data, size);
            if (size < hdr_->slot_size) std::memset((unsigned char*)dst + size, 0, hdr_->slot_size - size);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            __atomic_store_n(&hdr_->write_index, wr + 1, __ATOMIC_RELEASE);
            futex_wake(&hdr_->write_index, 1);
            __atomic_fetch_add(&hdr_->tx_attempts, 1u, __ATOMIC_RELEASE);
            return true;
        }
        // full -> wait for reader to advance
        if (hdr_->shutdown) return false;
        futex_wait(&hdr_->read_index, rd);
    }
}

bool ShmWriter::try_push(const void* data, size_t size) {
    if (size > hdr_->slot_size) return false; // cannot fit
    uint32_t wr = __atomic_load_n(&hdr_->write_index, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&hdr_->read_index, __ATOMIC_ACQUIRE);
    __atomic_fetch_add(&hdr_->tx_attempts, 1u, __ATOMIC_RELEASE);
    if ((uint32_t)(wr - rd) >= hdr_->capacity) { __atomic_fetch_add(&hdr_->tx_drops, 1u, __ATOMIC_RELEASE); return false; }
    void* dst = slot_ptr(mem_, hdr_->capacity, hdr_->slot_size, wr);
    std::memcpy(dst, data, size);
    if (size < hdr_->slot_size) std::memset((unsigned char*)dst + size, 0, hdr_->slot_size - size);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&hdr_->write_index, wr + 1, __ATOMIC_RELEASE);
    futex_wake(&hdr_->write_index, 1);
    return true;
}

uint32_t ShmWriter::capacity() const { return hdr_->capacity; }
uint32_t ShmWriter::slot_size() const { return hdr_->slot_size; }

void ShmWriter::request_shutdown() {
    if (!hdr_) return;
    __atomic_store_n(&hdr_->shutdown, 1u, __ATOMIC_RELEASE);
    futex_wake(&hdr_->read_index, 0x7fffffff);
    futex_wake(&hdr_->write_index, 0x7fffffff);
    futex_wake(&hdr_->readers, 0x7fffffff);
}

bool ShmWriter::is_shutdown() const { return hdr_ ? (__atomic_load_n(&hdr_->shutdown, __ATOMIC_ACQUIRE) != 0) : true; }

void ShmWriter::wait_for_reader() {
    if (!hdr_) return;
    while (!is_shutdown()) {
        uint32_t r = __atomic_load_n(&hdr_->readers, __ATOMIC_ACQUIRE);
        if (r > 0) return;
        futex_wait(&hdr_->readers, 0);
    }
}

bool ShmWriter::has_reader() const {
    if (!hdr_) return false;
    return __atomic_load_n(&hdr_->readers, __ATOMIC_ACQUIRE) > 0;
}

void ShmWriter::get_tx_stats(uint32_t& attempts, uint32_t& drops) const {
    attempts = hdr_ ? __atomic_load_n(&hdr_->tx_attempts, __ATOMIC_ACQUIRE) : 0u;
    drops = hdr_ ? __atomic_load_n(&hdr_->tx_drops, __ATOMIC_ACQUIRE) : 0u;
}

void ShmWriter::reset_tx_stats() {
    if (!hdr_) return;
    __atomic_store_n(&hdr_->tx_attempts, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&hdr_->tx_drops, 0u, __ATOMIC_RELEASE);
}

// ShmReader
ShmReader::ShmReader(const ShmChannelConfig& cfg) : cfg_(cfg) {
    // size hint is not needed; we map actual file size
    // Attach to an existing SHM segment created by the writer
    int fd = shm_open(cfg_.name.c_str(), O_RDWR, 0666);
    if (fd < 0) throw std::runtime_error(std::string("shm_open: ") + std::strerror(errno));
    struct stat st{};
    if (fstat(fd, &st) < 0) {
        int e = errno; close(fd);
        throw std::runtime_error(std::string("fstat: ") + std::strerror(e));
    }
    mapped_size_ = st.st_size;
    mem_ = mmap(nullptr, mapped_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int e = errno; close(fd);
    if (mem_ == MAP_FAILED) throw std::runtime_error(std::string("mmap: ") + std::strerror(e));
    hdr_ = reinterpret_cast<ShmRingHeader*>(mem_);
    if (!is_valid(hdr_)) throw std::runtime_error("Invalid SHM ring header");
    // Mark reader attached and notify any waiters
    __atomic_fetch_add(&hdr_->readers, 1u, __ATOMIC_RELEASE);
    futex_wake(&hdr_->readers, 1);
}

ShmReader::~ShmReader() {
    if (hdr_) {
        __atomic_fetch_sub(&hdr_->readers, 1u, __ATOMIC_RELEASE);
        futex_wake(&hdr_->readers, 1);
    }
    if (mem_ && mapped_size_) munmap(mem_, mapped_size_);
}

bool ShmReader::pop_blocking(void* out, size_t max_size, size_t& out_size) {
    while (true) {
        if (hdr_->shutdown) return false;
        // If no writer is attached and there is no pending data, stop waiting
        if (__atomic_load_n(&hdr_->writers, __ATOMIC_ACQUIRE) == 0) {
            uint32_t wr_now = __atomic_load_n(&hdr_->write_index, __ATOMIC_ACQUIRE);
            uint32_t rd_now = __atomic_load_n(&hdr_->read_index, __ATOMIC_ACQUIRE);
            if (wr_now == rd_now) return false;
        }
        uint32_t wr = __atomic_load_n(&hdr_->write_index, __ATOMIC_ACQUIRE);
        uint32_t rd = __atomic_load_n(&hdr_->read_index, __ATOMIC_ACQUIRE);
        if (wr != rd) {
            void* src = slot_ptr(mem_, hdr_->capacity, hdr_->slot_size, rd);
            out_size = hdr_->slot_size;
            bool ok = true;
            if (max_size < out_size) ok = false; // truncation
            std::memcpy(out, src, ok ? out_size : max_size);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            __atomic_store_n(&hdr_->read_index, rd + 1, __ATOMIC_RELEASE);
            futex_wake(&hdr_->read_index, 1);
            return ok;
        }
        // empty -> wait for writer
        if (hdr_->shutdown) return false;
        futex_wait(&hdr_->write_index, wr);
    }
}

bool ShmReader::try_pop(void* out, size_t max_size, size_t& out_size) {
    uint32_t wr = __atomic_load_n(&hdr_->write_index, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&hdr_->read_index, __ATOMIC_ACQUIRE);
    if (wr == rd) return false;
    void* src = slot_ptr(mem_, hdr_->capacity, hdr_->slot_size, rd);
    out_size = hdr_->slot_size;
    bool ok = true;
    if (max_size < out_size) ok = false;
    std::memcpy(out, src, ok ? out_size : max_size);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    __atomic_store_n(&hdr_->read_index, rd + 1, __ATOMIC_RELEASE);
    futex_wake(&hdr_->read_index, 1);
    return ok;
}

uint32_t ShmReader::capacity() const { return hdr_->capacity; }
uint32_t ShmReader::slot_size() const { return hdr_->slot_size; }

void ShmReader::request_shutdown() {
    if (!hdr_) return;
    __atomic_store_n(&hdr_->shutdown, 1u, __ATOMIC_RELEASE);
    futex_wake(&hdr_->read_index, 0x7fffffff);
    futex_wake(&hdr_->write_index, 0x7fffffff);
}

bool ShmReader::is_shutdown() const { return hdr_ ? (__atomic_load_n(&hdr_->shutdown, __ATOMIC_ACQUIRE) != 0) : true; }

bool ShmReader::has_writer() const {
    return hdr_ ? (__atomic_load_n(&hdr_->writers, __ATOMIC_ACQUIRE) > 0) : false;
}
