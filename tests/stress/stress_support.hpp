#pragma once

// Shared machinery for the multi-threaded stress suite (blackbox_stress_test).
//
// Everything here is portable, so the whole suite builds and runs under the `tsan` preset on
// Linux and under ASan/UBSan elsewhere. BLACKBOX_STRESS_SCALE (default 1) multiplies the
// iteration counts for long soak runs.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <span>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::stress {

inline int scale() {
    static const int value = [] {
        const char* env = std::getenv("BLACKBOX_STRESS_SCALE");
        const int parsed = env != nullptr ? std::atoi(env) : 1;
        return parsed > 0 ? parsed : 1;
    }();
    return value;
}

inline std::vector<std::byte> bytes(const std::string& text) {
    std::vector<std::byte> out(text.size());
    if (!text.empty()) {  // memcpy with the null data() of an empty vector is UB
        std::memcpy(out.data(), text.data(), text.size());
    }
    return out;
}

inline std::string text(std::span<const std::byte> data) {
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}

using Counters = std::vector<std::pair<const char*, const std::atomic<std::uint64_t>*>>;

/// "a=1 b=2 …" from a list of named atomic counters, for watchdog reports.
inline std::string describe(const Counters& counters) {
    std::string out;
    for (const auto& [name, counter] : counters) {
        out += std::string(name) + "=" + std::to_string(counter->load()) + " ";
    }
    return out;
}

/// Deadlock / livelock detector for a test phase. It samples the phase's progress counters
/// once a second. If none of them moves for `stall` (threads waiting on each other, or
/// spinning on retries that never succeed), it prints the phase and the counters, then
/// aborts. A deadlocked thread cannot be cancelled, so failing loudly beats a silent ctest
/// timeout. A phase that is merely slow keeps its counters moving and never trips it.
class Watchdog {
public:
    Watchdog(std::string phase, Counters counters, std::chrono::seconds stall = std::chrono::seconds(60))
        : phase_(std::move(phase)), counters_(std::move(counters)) {
        thread_ = std::thread([this, stall] {
            std::unique_lock lock(mutex_);
            std::uint64_t last = total();
            auto last_change = std::chrono::steady_clock::now();
            while (!done_cv_.wait_for(lock, std::chrono::seconds(1), [this] { return done_; })) {
                const std::uint64_t now_total = total();
                const auto now = std::chrono::steady_clock::now();
                if (now_total != last) {
                    last = now_total;
                    last_change = now;
                } else if (now - last_change >= stall) {
                    std::fprintf(stderr,
                                 "\n*** WATCHDOG: '%s' made no progress for %lld s: deadlock or livelock.\n"
                                 "*** counters: %s\n",
                                 phase_.c_str(), static_cast<long long>(stall.count()), describe(counters_).c_str());
                    std::fflush(stderr);
                    std::abort();
                }
            }
        });
    }
    ~Watchdog() {
        {
            const std::lock_guard lock(mutex_);
            done_ = true;
        }
        done_cv_.notify_all();
        thread_.join();
    }
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

private:
    [[nodiscard]] std::uint64_t total() const {
        std::uint64_t sum = 0;
        for (const auto& [name, counter] : counters_) {
            sum += counter->load();
        }
        return sum;
    }

    std::string phase_;
    Counters counters_;
    std::mutex mutex_;
    std::condition_variable done_cv_;
    bool done_{false};
    std::thread thread_;
};

/// Runs `body(thread_index)` on `threads` threads and joins them all.
inline void run_threads(int threads, const std::function<void(int)>& body) {
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&body, t] { body(t); });
    }
    for (auto& thread : pool) {
        thread.join();
    }
}


}  // namespace blackbox::stress
