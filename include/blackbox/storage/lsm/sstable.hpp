#pragma once

// SSTable: an immutable, sorted file of (internal key, value) entries.
//
// Layout (little-endian):
//   data block 0 | crc | data block 1 | crc | … | filter | crc | index block | crc | footer
//
// Block (data and index): entries, each varint32 key length, varint32 value length, key,
//   value; then a u32 offset per entry (the restart array, for binary search); then a
//   u32 entry count. A u32 CRC-32C of the block follows every block.
// Index block: one entry per data block. Its key is the block's last internal key; its value
//   is u64 offset + u32 size of the block (without its CRC).
// Filter: a Bloom filter (bloom_filter.hpp) over every user key in the table.
// Footer (40 bytes): u64 index offset, u32 index size, u64 filter offset, u32 filter size,
//   u64 entry count, u64 magic "BBXSST01".
//
// A point lookup reads at most one data block, and none if the Bloom filter rules the key
// out. Readers keep the index and filter in memory and are safe to share between threads.

#include "blackbox/storage/log_storage.hpp"
#include "blackbox/storage/lsm/bloom_filter.hpp"
#include "blackbox/storage/lsm/format.hpp"
#include "blackbox/storage/lsm/memtable.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <system_error>
#include <vector>

namespace blackbox::storage::lsm {

inline constexpr std::size_t kTableFooterSize = 40;

struct TableOptions {
    std::size_t block_size{4096};
    int bloom_bits_per_key{10};
};

struct TableInfo {
    std::uint64_t file_size{0};
    std::uint64_t entries{0};
    std::vector<std::byte> smallest;  // internal keys
    std::vector<std::byte> largest;
};

class TableBuilder {
public:
    TableBuilder(LogStorage& file, const TableOptions& options);

    /// Keys must arrive in strictly increasing internal-key order.
    std::error_code add(Bytes internal_key, Bytes value);
    /// Writes filter, index and footer, and syncs.
    std::error_code finish(TableInfo& info);
    [[nodiscard]] std::uint64_t estimated_size() const noexcept { return offset_ + block_.size(); }
    [[nodiscard]] std::uint64_t entries() const noexcept { return entries_; }

private:
    std::error_code flush_block();
    std::error_code write_block(std::vector<std::byte> contents, std::uint64_t& offset, std::uint32_t& size);

    LogStorage& file_;
    TableOptions options_;
    std::uint64_t offset_{0};
    std::uint64_t entries_{0};
    std::vector<std::byte> block_;
    std::vector<std::uint32_t> block_offsets_;
    std::vector<std::byte> first_key_;
    std::vector<std::byte> last_key_;
    std::vector<std::byte> index_;
    std::vector<std::uint32_t> index_offsets_;
    BloomFilterBuilder filter_;
    std::vector<std::byte> last_user_key_;
};

class TableReader {
public:
    /// Reads and checks footer, filter and index.
    static std::error_code open(std::shared_ptr<LogStorage> file, std::unique_ptr<TableReader>& out);

    /// The newest version of `user_key` with sequence <= `snapshot`.
    std::error_code get(Bytes user_key, SequenceNumber snapshot, MemTable::Lookup& result,
                        std::vector<std::byte>& value) const;
    [[nodiscard]] bool may_contain(Bytes user_key) const noexcept;
    /// The reader must outlive the iterator.
    [[nodiscard]] std::unique_ptr<InternalIterator> iterator() const;

    [[nodiscard]] std::uint64_t entries() const noexcept { return entries_; }
    [[nodiscard]] std::uint64_t data_blocks() const noexcept;
    /// Point lookups answered by the Bloom filter alone, and data blocks read from storage.
    [[nodiscard]] std::uint64_t bloom_rejections() const noexcept { return bloom_rejections_.load(); }
    [[nodiscard]] std::uint64_t block_reads() const noexcept { return block_reads_.load(); }

    class Block;
    ~TableReader();
    TableReader(const TableReader&) = delete;
    TableReader& operator=(const TableReader&) = delete;

private:
    class Iterator;
    TableReader() = default;
    /// Reads block `index_entry` (an index-block position).
    std::error_code read_data_block(std::size_t index_entry, std::shared_ptr<const Block>& out) const;

    std::shared_ptr<LogStorage> file_;
    std::unique_ptr<Block> index_;
    std::vector<std::byte> filter_;
    std::uint64_t entries_{0};
    mutable std::atomic<std::uint64_t> bloom_rejections_{0};
    mutable std::atomic<std::uint64_t> block_reads_{0};
};

}  // namespace blackbox::storage::lsm
