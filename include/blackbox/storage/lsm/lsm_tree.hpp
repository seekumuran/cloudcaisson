#pragma once

// LsmTree: a log-structured merge-tree key-value engine. It is the write-optimised companion
// to the page-based heap (SlottedPage + BufferPoolManager + ARIES WAL) and shares its
// LogStorage I/O layer.
//
// Write path: each put/erase gets a sequence number, is appended to the write-ahead log of
// the current memtable (synced if `sync_writes`), and is inserted into the memtable skip
// list. A full memtable becomes immutable and a fresh one with a new log takes over. The
// background thread flushes the immutable one into a level-0 SSTable and then deletes its log.
//
// Leveled compaction: level 0 holds flushed tables, which may overlap. When it reaches
// `l0_compaction_trigger` files, all of them and every overlapping level-1 file are merged into
// new level-1 files. Levels 1 and up are sorted runs of non-overlapping files, each with a
// size budget (level1_bytes × level_multiplier^(i-1)). Over budget, one file (round-robin
// through the key space) is merged with the overlapping files one level down. A merge keeps
// only the newest version of each key, and drops tombstones once no deeper level overlaps.
// Writers stall while an immutable memtable is waiting, or while level 0 has
// `l0_stop_writes` files.
//
// Read path: memtable → immutable memtable → level-0 tables, newest first → one table per
// deeper level, found by binary search on key ranges. Bloom filters skip tables that cannot
// hold the key. Reads and scans run on a snapshot (memtables + an immutable Version + the
// sequence number) taken under a short lock. The files a snapshot uses stay alive (and on
// disk) until the last reader lets go, even if compaction has replaced them.
//
// Durability and recovery: the manifest (levels, files, next file number, last sequence,
// oldest live log) is rewritten whole to MANIFEST.tmp, synced, and renamed over MANIFEST.
// That makes each flush or compaction an atomic switch. Opening reads the manifest, deletes
// files a crash left behind, replays the live logs (a torn last record is ignored), flushes
// what it replayed to level 0, and starts a fresh log.
//
// Thread safety: every public member may be called from any thread.

#include "blackbox/storage/lsm/file_system.hpp"
#include "blackbox/storage/lsm/format.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <system_error>
#include <vector>

namespace blackbox::storage::lsm {

struct LsmOptions {
    std::size_t memtable_bytes{4 << 20};
    std::size_t block_size{4096};
    int bloom_bits_per_key{10};
    std::size_t l0_compaction_trigger{4};
    std::size_t l0_stop_writes{12};
    std::uint64_t level1_bytes{10 << 20};
    std::uint64_t level_multiplier{10};
    std::uint64_t target_file_bytes{2 << 20};
    std::size_t max_levels{7};
    bool sync_writes{false};
    /// false: flushes and compactions run on the writing thread (deterministic, for tests).
    bool background{true};
};

struct LsmStats {
    std::uint64_t flushes{0};
    std::uint64_t compactions{0};
    std::uint64_t user_bytes{0};        ///< Key + value bytes accepted by put/erase.
    std::uint64_t flush_bytes{0};       ///< SSTable bytes written by flushes.
    std::uint64_t compaction_bytes{0};  ///< SSTable bytes written by compactions.
    std::uint64_t write_stalls{0};
    std::uint64_t bloom_rejections{0};  ///< Table probes skipped by Bloom filters.
    std::uint64_t block_reads{0};
    std::uint64_t recovered_records{0};  ///< Log records replayed by open().
    std::uint64_t orphans_removed{0};    ///< Unfinished flush/compaction outputs open() deleted.
    std::vector<std::size_t> files_per_level;
    std::vector<std::uint64_t> bytes_per_level;
};

class LsmTree {
public:
    static std::error_code open(FileSystem& fs, const LsmOptions& options, std::unique_ptr<LsmTree>& out);
    /// Stops background work. Nothing is lost: unflushed data is in the log.
    ~LsmTree();
    LsmTree(const LsmTree&) = delete;
    LsmTree& operator=(const LsmTree&) = delete;

    std::error_code put(Bytes key, Bytes value);
    std::error_code erase(Bytes key);
    /// key_not_found if absent or deleted.
    std::error_code get(Bytes key, std::vector<std::byte>& value);
    /// Visits live keys in [from, to] in order, on a consistent snapshot, until `visit`
    /// returns false.
    std::error_code scan(Bytes from, Bytes to, const std::function<bool(Bytes key, Bytes value)>& visit);

    /// Flushes the memtable to level 0 and waits for it.
    std::error_code flush();
    /// Runs flushes and compactions until no level is over its trigger or budget.
    std::error_code wait_for_compactions();

    [[nodiscard]] LsmStats stats();

    /// Test hook: the engine "loses power". Background work stops before installing anything
    /// further and the destructor writes nothing. Reopening shows what a killed process leaves.
    void simulate_crash();

    class Impl;

private:
    explicit LsmTree(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::storage::lsm
