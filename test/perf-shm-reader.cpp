#include <chrono>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <sys/resource.h>

#include <shm_channel.hpp>
#include "perf-unix-binary-common.hpp"
#include <vector>

using Clock = std::chrono::steady_clock;
using Microunits = std::chrono::microseconds;

static volatile bool running = true;
static ShmReader* g_reader = nullptr;
static void quitHandler(int) {
    running = false;
    if (g_reader) g_reader->request_shutdown();
}

static uint64_t nowMicros() {
    return std::chrono::duration_cast<Microunits>(Clock::now().time_since_epoch()).count();
}

static double cpu_percent_since(const rusage& prev, const Clock::time_point& tprev,
                                rusage& curr, const Clock::time_point& tcurr) {
    getrusage(RUSAGE_SELF, &curr);
    auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(tcurr - tprev).count();
    if (wall_ms <= 0) return 0.0;
    auto ut = curr.ru_utime, st = curr.ru_stime;
    long cur_us = ut.tv_sec * 1000000L + ut.tv_usec + st.tv_sec * 1000000L + st.tv_usec;
    ut = prev.ru_utime; st = prev.ru_stime;
    long prev_us = ut.tv_sec * 1000000L + ut.tv_usec + st.tv_sec * 1000000L + st.tv_usec;
    double cpu_ms = (cur_us - prev_us) / 1000.0;
    return 100.0 * cpu_ms / wall_ms; // percent of one CPU
}

int main(int argc, const char** argv) {
    std::signal(SIGINT, quitHandler);

    std::string shm_name = "/detector_ring";
    size_t print_first = 0;   // how many objects to print (0 = disabled)
    size_t print_every = 1;   // print every Nth message
    if (argc > 1) shm_name = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--print=", 0) == 0) {
            print_first = std::stoul(arg.substr(8));
            if (print_first == 0) print_first = 1;
        } else if (arg.rfind("--sample=", 0) == 0) {
            print_every = std::max<size_t>(1, std::stoul(arg.substr(9)));
        }
    }

    // Attach reader (open existing)
    // Capacity/slot_size not used when opening; we will read actual values from SHM
    ShmChannelConfig cfg; cfg.name = shm_name;
    ShmReader reader(cfg);
    g_reader = &reader;
    std::cout << "Attached ring: capacity=" << reader.capacity() << " slot_size=" << reader.slot_size() << std::endl;

    uint64_t msgs = 0; uint64_t bytes = 0; uint64_t last_recv_us = 0;
    uint64_t seq_counter = 0;
    double ia_sum = 0.0, ia_min = 1e9, ia_max = 0.0;
    auto last_rep = Clock::now();
    rusage prev_ru{}; getrusage(RUSAGE_SELF, &prev_ru);
    auto prev_t = last_rep;

    std::vector<char> buf(reader.slot_size());
    while (running) {
        // Consume one message (blocking)
        size_t out_size = 0;
        bool ok = reader.pop_blocking(buf.data(), buf.size(), out_size);
        if (!ok) {
            // Likely shutdown requested; break gracefully
            if (reader.is_shutdown()) break;
            else continue;
        }
        if (out_size > buf.size()) buf.resize(out_size);
        ++msgs; bytes += out_size;

        // Decode binary message and optionally print details
        if (out_size >= sizeof(DetMsgHeader)) {
            auto* hdr = reinterpret_cast<const DetMsgHeader*>(buf.data());
            size_t count = hdr->count;
            const DetObjectBin* objs = reinterpret_cast<const DetObjectBin*>(buf.data() + sizeof(DetMsgHeader));
            bool want_exit = false;
            if (print_first > 0 && (seq_counter % print_every == 0)) {
                size_t to_print = std::min(print_first, count);
                std::cout << "[RX] seq=" << hdr->seq
                          << " ts_us=" << hdr->send_ts_us
                          << " count=" << count << std::endl;
                for (size_t i = 0; i < to_print; ++i) {
                    if (!running) { want_exit = true; break; }
                    std::cout << "  id=" << objs[i].id
                              << " score=" << objs[i].score
                              << " x=" << objs[i].x
                              << " y=" << objs[i].y
                              << " w=" << objs[i].w
                              << " h=" << objs[i].h << std::endl;
                }
            }
            ++seq_counter;
            if (want_exit) break;
        }

        uint64_t now_us = nowMicros();
        if (last_recv_us != 0) {
            double ia = (now_us - last_recv_us) / 1000.0;
            ia_sum += ia; ia_min = std::min(ia_min, ia); ia_max = std::max(ia_max, ia);
        }
        last_recv_us = now_us;

        // Report
        auto now = Clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_rep).count() >= 1000) {
            rusage cur_ru{}; auto cpu = cpu_percent_since(prev_ru, prev_t, cur_ru, now);
            prev_ru = cur_ru; prev_t = now;
            double mbps = bytes / 1e6;
            double avg_ia = (msgs > 1) ? ia_sum / (msgs - 1) : 0.0;
            std::cout << "SHM Reader => rx/s:" << msgs
                      << " MB/s:" << std::fixed << std::setprecision(2) << mbps
                      << " CPU%:" << std::setprecision(1) << cpu
                      << " avg_ia_ms:" << std::setprecision(2) << avg_ia
                      << std::endl;
            msgs = 0; bytes = 0; ia_sum = 0.0; ia_min = 1e9; ia_max = 0.0; last_rep = now;
        }
        if (!running) break;
    }

    return 0;
}
