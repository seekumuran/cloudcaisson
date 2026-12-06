#pragma once

// SagaLog: the durable, event-sourced home of every saga's state, on a bb-storage FileSystem
// directory (DirectoryFileSystem on disk, MemoryFileSystem in tests).
//
// Files: saga-<generation, 20 digits>.log. Each starts with a 24-byte header — magic
// "BBXSAGA1", u64 generation, u32 CRC-32C of those 16 bytes, u32 zero — followed by records:
//   u32 body length | u32 CRC-32C of body | body = u8 type + payload
//   1 events:      u32 count, then that many encoded SagaEvents (applied in order)
//   2 checkpoint:  u32 count, then that many encoded SagaInstances (replaces all state), then
//                  u32 count of histories, each str saga id + u32 count + encoded SagaEvents
//                  (every event of that saga so far, for deterministic replay; replay.hpp)
//
// append() writes a batch of events as ONE record with one write and one sync, so a batch is
// recovered whole or not at all. open() replays the newest generation: records up to the first
// truncated one or one that fails its checksum are applied and the file is truncated there.
// A record that passes its checksum but does not apply (an event that does not follow its
// saga's state) is not a torn write; open() fails with log_corrupt rather than guess.
//
// Checkpoint: the given state is written as a checkpoint record into generation N+1 as
// "saga-…log.tmp", synced, atomically renamed into place, and generation N removed. A crash
// leaves the old generation (and a stray .tmp, deleted on open) or both (the older is deleted
// on open). Replay therefore never reads more than one checkpoint plus the events after it.

#include "blackbox/saga/saga.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <system_error>

namespace blackbox::saga {

using SagaMap = std::map<std::string, SagaInstance, std::less<>>;
/// Per-saga event history, oldest first.
using SagaHistories = std::map<std::string, std::vector<SagaEvent>, std::less<>>;

struct SagaLogOptions {
    /// should_checkpoint() turns true once this many bytes were appended after the current
    /// generation's checkpoint record (which itself may be larger: it carries the histories).
    std::uint64_t checkpoint_bytes{16u << 20};
};

struct SagaLogStats {
    std::uint64_t generation{0};
    std::uint64_t records{0};       ///< Event records appended by this instance.
    std::uint64_t events{0};        ///< Events appended by this instance.
    std::uint64_t checkpoints{0};   ///< Checkpoints written by this instance.
    std::uint64_t syncs{0};
    std::uint64_t file_bytes{0};
    std::uint64_t replayed_events{0};  ///< Events open() applied after the checkpoint.
    std::uint64_t truncated_tail{0};   ///< Bytes of torn/corrupt tail dropped by open().
};

class SagaLog {
public:
    /// Opens (creating if empty) the log in `fs` and recovers every saga's state, and (if
    /// `histories` is set) every saga's event history: the checkpointed history plus the events
    /// after it. log_corrupt if the newest generation's header is bad or a checksummed record
    /// does not apply.
    static std::error_code open(storage::lsm::FileSystem& fs, const SagaLogOptions& options,
                                std::unique_ptr<SagaLog>& out, SagaMap& recovered, SagaHistories* histories = nullptr);
    ~SagaLog();
    SagaLog(const SagaLog&) = delete;
    SagaLog& operator=(const SagaLog&) = delete;

    /// Durably appends `events` as one record (one write, one sync). The caller must already
    /// have checked that they apply. After an I/O error every later call fails with it.
    std::error_code append(std::span<const SagaEvent> events);
    /// Durably replaces the log with a checkpoint of `sagas` (and their `histories`, if given)
    /// in a new generation.
    std::error_code checkpoint(const SagaMap& sagas, const SagaHistories* histories = nullptr);

    [[nodiscard]] bool should_checkpoint() const noexcept { return offset_ - base_ >= options_.checkpoint_bytes; }
    [[nodiscard]] SagaLogStats stats() const noexcept { return stats_; }

private:
    SagaLog(storage::lsm::FileSystem& fs, const SagaLogOptions& options) : fs_(fs), options_(options) {}
    std::error_code create_generation(std::uint64_t generation, const std::vector<std::byte>& records);

    storage::lsm::FileSystem& fs_;
    SagaLogOptions options_;
    std::shared_ptr<storage::LogStorage> file_;
    std::uint64_t offset_{0};
    std::uint64_t base_{0};  ///< End of the generation's checkpoint record.
    std::error_code failure_;
    SagaLogStats stats_;
};

}  // namespace blackbox::saga
