#pragma once

// LogStorage: the byte-addressed, append-mostly device under the write-ahead log.
//
// MemoryLogStorage is portable and outlives LogManager instances, so tests can "restart" on
// the same bytes. FileLogStorage (file_log_storage.hpp) is the persistent implementation.
// Implementations must allow concurrent reads alongside a single writer.

#include "blackbox/storage/storage_error.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <system_error>
#include <vector>

namespace blackbox::storage {

class LogStorage {
public:
    LogStorage() = default;
    virtual ~LogStorage() = default;
    LogStorage(const LogStorage&) = delete;
    LogStorage& operator=(const LogStorage&) = delete;

    /// Reads up to `out.size()` bytes at `offset`; `read` is less only at end of storage.
    virtual std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) = 0;
    /// Writes at `offset`, extending the storage if needed (never leaving a gap).
    virtual std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) = 0;
    virtual std::error_code size(std::uint64_t& out) = 0;
    virtual std::error_code truncate(std::uint64_t size) = 0;
    /// Makes completed writes durable.
    virtual std::error_code sync() = 0;
};

class MemoryLogStorage final : public LogStorage {
public:
    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override;
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override;
    std::error_code size(std::uint64_t& out) override;
    std::error_code truncate(std::uint64_t size) override;
    std::error_code sync() override;

    // --- test hooks ---------------------------------------------------------------------
    [[nodiscard]] std::vector<std::byte> contents() const;
    void set_byte(std::uint64_t offset, std::byte value);
    /// While set, write_at fails with injected_io_error.
    void set_write_failure(bool fail) noexcept { fail_writes_.store(fail, std::memory_order_relaxed); }
    /// Makes every sync() sleep this long, modelling fsync latency (group-commit tests).
    void set_sync_delay(std::chrono::microseconds delay) noexcept {
        sync_delay_us_.store(delay.count(), std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t writes() const noexcept { return writes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t syncs() const noexcept { return syncs_.load(std::memory_order_relaxed); }

private:
    mutable std::mutex mutex_;
    std::vector<std::byte> bytes_;
    std::atomic<bool> fail_writes_{false};
    std::atomic<std::chrono::microseconds::rep> sync_delay_us_{0};
    std::atomic<std::uint64_t> writes_{0};
    std::atomic<std::uint64_t> syncs_{0};
};

}  // namespace blackbox::storage
