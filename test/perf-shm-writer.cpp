#include <chrono>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <sys/resource.h>

#include <shm_channel.hpp>
#include "perf-unix-binary-common.hpp"

using Clock = std::chrono::steady_clock;
using Microunits = std::chrono::microseconds;

static volatile bool running = true;
static ShmWriter* g_writer = nullptr;
static void quitHandler(int) {
    running = false;
    if (g_writer) g_writer->request_shutdown();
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

    std::string shm_name = "/detector_ring"; // POSIX shm name without /tmp prefix
    int capacity = 1024;
    int objects_per_msg = 100;
    int interval_us = 1000; // 1 kHz
    bool no_interval = false;     // send as fast as possible
    bool non_blocking = false;    // do not wait when ring is full (drop)
    bool no_handshake = false;    // start without waiting for reader
    size_t print_first = 0;       // print N first objects of each message (0 = disabled)
    size_t print_every = 1;       // print every Nth message

    if (argc > 1) shm_name = argv[1];
    if (argc > 2) capacity = std::stoi(argv[2]);
    if (argc > 3) objects_per_msg = std::stoi(argv[3]);
    if (argc > 4) interval_us = std::stoi(argv[4]);
    for (int i = 5; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--firehose") { no_interval = true; non_blocking = true; }
        else if (arg == "--no-interval") no_interval = true;
        else if (arg == "--non-blocking" || arg == "--nb") non_blocking = true;
        else if (arg == "--no-handshake") no_handshake = true;
        else if (arg.rfind("--print=", 0) == 0) {
            print_first = std::stoul(arg.substr(8));
            if (print_first == 0) print_first = 1;
        } else if (arg.rfind("--sample=", 0) == 0) {
            print_every = std::max<size_t>(1, std::stoul(arg.substr(9)));
        }
    }

    size_t slot_size = det_msg_size(objects_per_msg);
    ShmChannelConfig cfg;
    cfg.name = shm_name;
    cfg.capacity = capacity;
    cfg.slot_size = (uint32_t)slot_size;
    ShmWriter writer(cfg);
    g_writer = &writer;

    std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<float> score_dist(0.3f, 0.99f);
    std::uniform_int_distribution<int> coord_dist(0, 640);
    std::uniform_int_distribution<int> size_dist(10, 200);

    std::vector<char> buf(slot_size);
    auto fill_msg = [&](uint64_t seq) {
        auto* hdr = reinterpret_cast<DetMsgHeader*>(buf.data());
        hdr->seq = seq;
        hdr->send_ts_us = nowMicros();
        hdr->count = static_cast<uint32_t>(objects_per_msg);
        auto* objs = reinterpret_cast<DetObjectBin*>(buf.data() + sizeof(DetMsgHeader));
        for (int i = 0; i < objects_per_msg; ++i) {
            objs[i].id = i;
            objs[i].score = score_dist(rng);
            objs[i].x = coord_dist(rng);
            objs[i].y = coord_dist(rng);
            objs[i].w = size_dist(rng);
            objs[i].h = size_dist(rng);
        }
    };

    // Handshake: wait until a reader attaches unless disabled
    if (!no_handshake) {
        std::cout << "Waiting for reader to attach..." << std::endl;
        writer.wait_for_reader();
        if (writer.is_shutdown()) return 0;
        std::cout << "Reader detected. Starting transmission." << std::endl;
    }

    uint64_t seq = 0;
    auto last_send = Clock::now();
    uint64_t msgs = 0; uint64_t bytes = 0;
    auto last_rep = Clock::now();
    rusage prev_ru{}; getrusage(RUSAGE_SELF, &prev_ru);
    auto prev_t = last_rep;
    uint32_t last_attempts = 0, last_drops = 0;

    while (running) {
        // If reader detached and handshake is enabled, pause and wait
        if (!no_handshake && !writer.has_reader()) {
            std::cout << "Reader lost. Waiting to re-attach..." << std::endl;
            writer.wait_for_reader();
            if (writer.is_shutdown() || !running) break;
            std::cout << "Reader detected. Resuming." << std::endl;
        }

        auto now = Clock::now();
        if (no_interval) {
            // firehose mode: run continuously, no sleep
            fill_msg(seq);
            bool pushed = non_blocking
                            ? writer.try_push(buf.data(), buf.size())
                            : writer.push_blocking(buf.data(), buf.size());
            if (!pushed && writer.is_shutdown()) break;
            if (pushed) {
                if (print_first > 0 && (seq % print_every == 0)) {
                    auto* hdr = reinterpret_cast<const DetMsgHeader*>(buf.data());
                    auto* objs = reinterpret_cast<const DetObjectBin*>(buf.data() + sizeof(DetMsgHeader));
                    size_t to_print = std::min<size_t>(print_first, hdr->count);
                    std::cout << "[TX] seq=" << hdr->seq << " ts_us=" << hdr->send_ts_us
                              << " count=" << hdr->count << std::endl;
                    for (size_t i = 0; i < to_print; ++i) {
                        std::cout << "  id=" << objs[i].id
                                  << " score=" << objs[i].score
                                  << " x=" << objs[i].x
                                  << " y=" << objs[i].y
                                  << " w=" << objs[i].w
                                  << " h=" << objs[i].h << std::endl;
                    }
                }
                ++seq; ++msgs; bytes += slot_size;
            }
        } else {
            int burst = 0;
            while (std::chrono::duration_cast<Microunits>(now - last_send).count() >= interval_us && burst < 32) {
                last_send += Microunits(interval_us);

                fill_msg(seq);
                bool pushed = non_blocking
                                ? writer.try_push(buf.data(), buf.size())
                                : writer.push_blocking(buf.data(), buf.size());
                if (!pushed && writer.is_shutdown()) { running = false; break; }
                if (pushed) {
                    if (print_first > 0 && (seq % print_every == 0)) {
                        auto* hdr = reinterpret_cast<const DetMsgHeader*>(buf.data());
                        auto* objs = reinterpret_cast<const DetObjectBin*>(buf.data() + sizeof(DetMsgHeader));
                        size_t to_print = std::min<size_t>(print_first, hdr->count);
                        std::cout << "[TX] seq=" << hdr->seq << " ts_us=" << hdr->send_ts_us
                                  << " count=" << hdr->count << std::endl;
                        for (size_t i = 0; i < to_print; ++i) {
                            std::cout << "  id=" << objs[i].id
                                      << " score=" << objs[i].score
                                      << " x=" << objs[i].x
                                      << " y=" << objs[i].y
                                      << " w=" << objs[i].w
                                      << " h=" << objs[i].h << std::endl;
                        }
                    }
                    ++seq; ++msgs; bytes += slot_size;
                }

                ++burst; now = Clock::now();
            }
            if (writer.is_shutdown()) break;
        }

        // Report each second
        now = Clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_rep).count() >= 1000) {
            rusage cur_ru{}; auto cpu = cpu_percent_since(prev_ru, prev_t, cur_ru, now);
            prev_ru = cur_ru; prev_t = now;
            double mbps = bytes / 1e6;
            uint32_t attempts=0, drops=0; writer.get_tx_stats(attempts, drops);
            uint32_t delta_attempts = attempts - last_attempts;
            uint32_t delta_drops = drops - last_drops;
            last_attempts = attempts; last_drops = drops;
            std::cout << "SHM Writer => tx/s:" << msgs
                      << " MB/s:" << std::fixed << std::setprecision(2) << mbps
                      << " CPU%:" << std::setprecision(1) << cpu
                      << " attempts/s:" << delta_attempts
                      << " drops/s:" << delta_drops
                      << std::endl;
            msgs = 0; bytes = 0; last_rep = now;
        }

        if (!no_interval) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return 0;
}
