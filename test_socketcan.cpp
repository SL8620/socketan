// test_socketcan.cpp
#include "socketcan_driver.hpp"
#include <iostream>
#include <chrono>
#include <thread>
#include <csignal>  // For signal handling
#include <vector>
#include <atomic>
#include <cstring>
#include <map>
#include <pthread.h>
#include <sched.h>
#include <errno.h>

// Global flag for shutdown
std::atomic<bool> shutdown_flag(false);

// Signal handler for graceful shutdown
void signalHandler(int signum) {
    std::cout << "Interrupt signal (" << signum << ") received. Shutting down..." << std::endl;
    shutdown_flag = true;
}

struct IfStats {
    std::atomic<uint64_t> tx_attempt{0}; // attempted to send
    std::atomic<uint64_t> tx_failed{0};  // failed to enqueue
    std::atomic<uint64_t> tx_sent{0};    // successful send() returns true
    std::atomic<uint64_t> rx_recv{0};    // received frames
};

int main() {
    signal(SIGINT, signalHandler);

    // interfaces: can0..can3
    std::vector<std::string> ifs = {"can0", "can1", "can2", "can3"};

    // map interface -> stats (use shared_ptr because IfStats contains atomics and is not copyable)
    std::map<std::string, std::shared_ptr<IfStats>> stats;
    for (auto &ifn : ifs) stats.emplace(ifn, std::make_shared<IfStats>());

    // Create drivers
    std::vector<std::unique_ptr<SocketCanDriver>> drivers;
    drivers.reserve(ifs.size());

    for (auto &ifn : ifs) {
        // Capture the shared_ptr for this interface to avoid map lookups and races
        auto sp = stats.at(ifn);
        auto cb = [sp](const struct can_frame& frame) {
            (void)frame;
            sp->rx_recv.fetch_add(1, std::memory_order_relaxed);
        };

        drivers.emplace_back(std::make_unique<SocketCanDriver>(ifn, cb));
    }

    // start all drivers
    for (auto &d : drivers) {
        if (!d->start()) {
            std::cerr << "Failed to start driver for an interface." << std::endl;
            return 1;
        }
    }

    std::cout << "Started drivers for can0..can3. Press Ctrl+C to stop." << std::endl;

    // Sender threads: each interface sends at 1500 Hz
    const double hz = 1500.0;
    const std::chrono::microseconds period_us(static_cast<int>(1e6 / hz)); // ~666us

    std::vector<std::thread> senders;
    senders.reserve(ifs.size());

    for (size_t idx = 0; idx < ifs.size(); ++idx) {
        auto ifname = ifs[idx];
        SocketCanDriver *driver = drivers[idx].get();
        auto st = stats.at(ifname);

        senders.emplace_back([driver, st, ifname, period_us, idx]() {
            uint32_t seq = 0;
            // Try to set realtime scheduling and CPU affinity for this sender thread.
            // This requires root (or CAP_SYS_NICE). Failure is non-fatal and will be reported.
            int rc;
            int prio = 50; // realtime priority
            struct sched_param param;
            param.sched_priority = prio;
            rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
            if (rc != 0) {
                std::cerr << "Warning: pthread_setschedparam failed for " << ifname << ": " << strerror(rc) << "\n";
            } else {
                std::cerr << "Sender thread for " << ifname << " set to SCHED_FIFO prio=" << prio << "\n";
            }

            // Set CPU affinity to prefer a core based on idx (mod available cores)
            unsigned int ncores = std::thread::hardware_concurrency();
            if (ncores == 0) ncores = 1;
            int core = static_cast<int>(idx % ncores);
            cpu_set_t cpuset;
            CPU_ZERO(&cpuset);
            CPU_SET(core, &cpuset);
            rc = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
            if (rc != 0) {
                std::cerr << "Warning: pthread_setaffinity_np failed for " << ifname << ": " << strerror(rc) << "\n";
            } else {
                std::cerr << "Sender thread for " << ifname << " pinned to CPU " << core << "\n";
            }

            auto next = std::chrono::steady_clock::now();
            while (!shutdown_flag) {
                next += period_us;
                struct can_frame frame;
                memset(&frame, 0, sizeof(frame));
                // Use CAN ID to encode source interface index for easier tracing
                frame.can_id = 0x100 + static_cast<uint32_t>(ifname.back()); // weak but unique-ish
                frame.can_dlc = 8;

                // payload: 4-byte seq, 4-byte timestamp (ms low)
                uint32_t seq_le = seq;
                uint32_t ts = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count() & 0xffffffff);
                memcpy(frame.data + 0, &seq_le, 4);
                memcpy(frame.data + 4, &ts, 4);

                st->tx_attempt.fetch_add(1, std::memory_order_relaxed);
                bool ok = driver->send(frame);
                if (ok) {
                    st->tx_sent.fetch_add(1, std::memory_order_relaxed);
                } else {
                    st->tx_failed.fetch_add(1, std::memory_order_relaxed);
                }

                ++seq;
                std::this_thread::sleep_until(next);
            }
        });
    }

    // Stats printer thread
    std::thread stats_thread([&stats]() {
        using namespace std::chrono;
        auto last = steady_clock::now();
        std::map<std::string, uint64_t> last_tx, last_rx, last_attempt, last_failed;
        for (auto &p : stats) {
            last_tx[p.first] = p.second->tx_sent.load();
            last_rx[p.first] = p.second->rx_recv.load();
            last_attempt[p.first] = p.second->tx_attempt.load();
            last_failed[p.first] = p.second->tx_failed.load();
        }

        while (!shutdown_flag) {
            std::this_thread::sleep_for(seconds(1));
            auto now = steady_clock::now();
            double sec = duration_cast<microseconds>(now - last).count() / 1e6;
            last = now;

            std::cout << "---- stats (interval=" << sec << "s) ----" << std::endl;
            for (auto &p : stats) {
                const std::string &ifn = p.first;
                uint64_t tx = p.second->tx_sent.load();
                uint64_t rx = p.second->rx_recv.load();
                uint64_t attempt = p.second->tx_attempt.load();
                uint64_t failed = p.second->tx_failed.load();

                uint64_t dtx = tx - last_tx[ifn];
                uint64_t drx = rx - last_rx[ifn];
                uint64_t dattempt = attempt - last_attempt[ifn];
                uint64_t dfailed = failed - last_failed[ifn];

                double tx_hz = dtx / sec;
                double rx_hz = drx / sec;
                double fail_rate = dattempt ? (double)dfailed / (double)dattempt * 100.0 : 0.0;

                std::cout << "Iface " << ifn
                          << " TX=" << tx << " (" << tx_hz << " Hz)"
                          << " RX=" << rx << " (" << rx_hz << " Hz)"
                          << " Attempts=" << attempt << " Fail=" << failed
                          << " (" << fail_rate << "% over interval)" << std::endl;

                last_tx[ifn] = tx;
                last_rx[ifn] = rx;
                last_attempt[ifn] = attempt;
                last_failed[ifn] = failed;
            }
        }
    });

    // Wait for shutdown
    while (!shutdown_flag) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "Shutting down..." << std::endl;

    // join sender threads
    for (auto &t : senders) {
        if (t.joinable()) t.join();
    }

    if (stats_thread.joinable()) stats_thread.join();

    // stop drivers
    for (auto &d : drivers) d->stop();

    std::cout << "Stopped." << std::endl;
    return 0;
}