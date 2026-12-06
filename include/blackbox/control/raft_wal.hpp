#pragma once

// RaftWal: the durable home of a node's Raft state (hard state, snapshot, log entries), on a
// bb-storage FileSystem directory (DirectoryFileSystem on disk, MemoryFileSystem in tests).
//
// Files: raft-<generation, 20 digits>.wal. Each starts with a 24-byte header — magic
// "BBXRAFT1", u64 generation, u32 CRC-32C of those 16 bytes, u32 zero — followed by records:
//   u32 body length | u32 CRC-32C of body | body = u8 type + payload
//   1 batch:             one whole Ready — u8 flags (1 hard state, 2 snapshot), then
//                        [u64 term, u64 voted_for, u64 commit] [snapshot, replacing the log]
//                        u32 count + entries, replacing persisted entries from their first index
//   2 snapshot_compact:  a local compaction; drops entries up to its index, keeps the rest
//
// save(ready) appends the Ready as ONE batch record, in one write and one sync, so a Ready is
// the unit of durability: after a crash all of it or none of it is recovered. (Separate
// records could recover a hard state whose commit index points past entries that were torn
// off — and then the node could not even restart.)
// open() replays records up to the first one that is truncated or fails its checksum, and
// truncates the file there.
//
// Rewrite: once the file passes rewrite_bytes and the live state is under half of it, the
// state is written to generation N+1 as "raft-…wal.tmp", synced, atomically renamed into
// place, and the old generation removed. A crash leaves either the old generation (and a
// stray .tmp, deleted on open) or both (the older is deleted on open).

#include "blackbox/control/raft.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <system_error>

namespace blackbox::control {

struct RaftWalOptions {
    std::uint64_t rewrite_bytes{64u << 20};
};

struct RaftWalStats {
    std::uint64_t generation{0};
    std::uint64_t records{0};       ///< Records appended by this instance.
    std::uint64_t syncs{0};
    std::uint64_t file_bytes{0};
    std::uint64_t rewrites{0};
    std::uint64_t truncated_tail{0};  ///< Bytes of torn/corrupt tail dropped by open().
};

class RaftWal {
public:
    /// Opens (creating if empty) the WAL in `fs` and recovers the persisted state.
    /// invalid_state if the newest generation's header is corrupt.
    static std::error_code open(storage::lsm::FileSystem& fs, const RaftWalOptions& options,
                                std::unique_ptr<RaftWal>& out, PersistentState& recovered);
    ~RaftWal();
    RaftWal(const RaftWal&) = delete;
    RaftWal& operator=(const RaftWal&) = delete;

    /// Durably records a Ready's hard state, snapshot and entries (one write, one sync).
    /// After an I/O error every later call fails with it.
    std::error_code save(const Ready& ready);
    /// Durably records a local compaction (RaftNode::compact's snapshot).
    std::error_code save_snapshot(const Snapshot& snapshot);

    /// The state as persisted (what open() would recover now).
    [[nodiscard]] const PersistentState& state() const noexcept { return state_; }
    [[nodiscard]] RaftWalStats stats() const noexcept { return stats_; }

private:
    RaftWal(storage::lsm::FileSystem& fs, const RaftWalOptions& options) : fs_(fs), options_(options) {}
    std::error_code append(const std::vector<std::byte>& records);
    std::error_code maybe_rewrite();
    std::error_code create_generation(std::uint64_t generation, const std::vector<std::byte>& records);

    storage::lsm::FileSystem& fs_;
    RaftWalOptions options_;
    std::shared_ptr<storage::LogStorage> file_;
    std::uint64_t offset_{0};
    PersistentState state_;
    std::error_code failure_;
    RaftWalStats stats_;
};

}  // namespace blackbox::control
