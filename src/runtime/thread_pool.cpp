#include "blackbox/runtime/thread_pool.hpp"

#include "blackbox/finops/meter.hpp"

#include <algorithm>

namespace blackbox::runtime {

ThreadPool::ThreadPool(unsigned threads) {
    if (threads == 0) {
        threads = std::max(1u, std::thread::hardware_concurrency());
    }
    workers_.reserve(threads - 1);
    for (unsigned i = 1; i < threads; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }
}

ThreadPool::~ThreadPool() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    start_.notify_all();
    for (std::thread& t : workers_) {
        t.join();
    }
}

void ThreadPool::work() noexcept {
    while (true) {
        const std::size_t begin = next_.fetch_add(grain_, std::memory_order_relaxed);
        if (begin >= count_) {
            return;
        }
        fn_(ctx_, begin, std::min(begin + grain_, count_));
    }
}

void ThreadPool::worker_loop() noexcept {
    std::uint64_t seen = 0;
    // This worker's CPU clock at the end of its last job: the CPU it burns from there until it
    // picks up the next job (waiting, being woken) is billed to that job's transaction.
    std::uint64_t idle_since = finops::thread_cpu_ns();
    std::unique_lock lock(mutex_);
    while (true) {
        start_.wait(lock, [&] { return stopping_ || generation_ != seen; });
        if (stopping_) {
            return;
        }
        seen = generation_;
        const finops::Handle owner{static_cast<finops::detail::Transaction*>(owner_)};
        lock.unlock();
        {
            const finops::AttachScope attribution(owner, idle_since);
            work();
        }
        idle_since = finops::thread_cpu_ns();
        lock.lock();
        if (--pending_ == 0) {
            done_.notify_one();
        }
    }
}

void ThreadPool::run(Thunk fn, void* ctx, std::size_t count, std::size_t grain) {
    if (count == 0) {
        return;
    }
    const std::lock_guard call(call_mutex_);
    {
        const std::lock_guard lock(mutex_);
        fn_ = fn;
        ctx_ = ctx;
        count_ = count;
        grain_ = grain;
        owner_ = finops::current().tx;
        next_.store(0, std::memory_order_relaxed);
        pending_ = static_cast<unsigned>(workers_.size());
        ++generation_;
    }
    start_.notify_all();
    work();
    std::unique_lock lock(mutex_);
    done_.wait(lock, [&] { return pending_ == 0; });
}

}  // namespace blackbox::runtime
