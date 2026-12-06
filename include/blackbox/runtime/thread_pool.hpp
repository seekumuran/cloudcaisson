#pragma once

// bb-runtime ThreadPool: a fixed set of workers for data-parallel kernels.
//
// parallel_for(count, grain, f) splits [0, count) into chunks of `grain` and runs f(begin, end)
// on every chunk, with the calling thread participating. Chunks are claimed dynamically from an
// atomic cursor, so fast cores (Intel P-cores) naturally take more chunks than slow ones
// (E-cores) — no static partition leaves a core idle while another lags.
//
// No allocation per call: the callable is passed by reference through a (function pointer,
// context) pair, and workers wait on a condition variable. One parallel_for runs at a time
// (concurrent callers are serialized); f must not call parallel_for on the same pool.
//
// FinOps attribution: the caller's current bb-finops transaction (if any) is handed to the
// workers, which charge the CPU they spend on its chunks to it (finops::AttachScope), so a
// transaction's cpu_ns covers every core it kept busy.

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace blackbox::runtime {

class ThreadPool {
public:
    /// `threads` participants including the caller (0 = hardware concurrency). 1 = run inline.
    explicit ThreadPool(unsigned threads = 0);
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ~ThreadPool();

    [[nodiscard]] unsigned size() const noexcept { return static_cast<unsigned>(workers_.size()) + 1; }

    template <typename F>
    void parallel_for(std::size_t count, std::size_t grain, F&& f) {
        using Fn = std::remove_reference_t<F>;
        run(
            [](void* ctx, std::size_t begin, std::size_t end) { (*static_cast<Fn*>(ctx))(begin, end); },
            const_cast<void*>(static_cast<const void*>(&f)), count, grain == 0 ? 1 : grain);
    }

private:
    using Thunk = void (*)(void*, std::size_t, std::size_t);

    void run(Thunk fn, void* ctx, std::size_t count, std::size_t grain);
    void work() noexcept;
    void worker_loop() noexcept;

    std::vector<std::thread> workers_;
    std::mutex call_mutex_;               ///< Serializes parallel_for callers.
    std::mutex mutex_;
    std::condition_variable start_;
    std::condition_variable done_;
    std::uint64_t generation_ = 0;
    unsigned pending_ = 0;
    bool stopping_ = false;
    Thunk fn_ = nullptr;
    void* ctx_ = nullptr;
    std::size_t count_ = 0;
    std::size_t grain_ = 1;
    std::atomic<std::size_t> next_{0};
    void* owner_ = nullptr;               ///< finops transaction of the current call (opaque).
};

/// Runs f(0, count) inline when pool is null, else pool->parallel_for.
template <typename F>
void parallel_for(ThreadPool* pool, std::size_t count, std::size_t grain, F&& f) {
    if (pool == nullptr || pool->size() == 1 || count <= grain) {
        if (count != 0) {
            f(std::size_t{0}, count);
        }
        return;
    }
    pool->parallel_for(count, grain, f);
}

}  // namespace blackbox::runtime
