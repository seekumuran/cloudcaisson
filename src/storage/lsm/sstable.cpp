#include "blackbox/storage/lsm/sstable.hpp"

#include "blackbox/storage/storage_error.hpp"

#include "checksum.hpp"

#include <algorithm>
#include <utility>

namespace blackbox::storage::lsm {

namespace {

constexpr std::uint64_t kTableMagic = 0x3130'5453'5358'4242u;  // "BBXSST01" little-endian

void put_u32(std::vector<std::byte>& out, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}

void put_u64(std::vector<std::byte>& out, std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFFu));
    }
}

void append_entry(std::vector<std::byte>& block, std::vector<std::uint32_t>& offsets, Bytes key, Bytes value) {
    offsets.push_back(static_cast<std::uint32_t>(block.size()));
    put_varint32(block, static_cast<std::uint32_t>(key.size()));
    put_varint32(block, static_cast<std::uint32_t>(value.size()));
    block.insert(block.end(), key.begin(), key.end());
    block.insert(block.end(), value.begin(), value.end());
}

void seal_block(std::vector<std::byte>& block, const std::vector<std::uint32_t>& offsets) {
    for (const std::uint32_t offset : offsets) {
        put_u32(block, offset);
    }
    put_u32(block, static_cast<std::uint32_t>(offsets.size()));
}

std::error_code read_exact(LogStorage& file, std::uint64_t offset, std::span<std::byte> out) {
    std::size_t read = 0;
    if (std::error_code ec = file.read_at(offset, out, read)) {
        return ec;
    }
    return read == out.size() ? std::error_code{} : make_error_code(StorageErrc::short_read);
}

/// Reads `size` bytes of block contents plus the CRC that follows, and checks it.
std::error_code read_checked(LogStorage& file, std::uint64_t offset, std::uint32_t size, std::vector<std::byte>& out) {
    out.resize(std::size_t{size} + 4);
    if (std::error_code ec = read_exact(file, offset, out)) {
        return ec;
    }
    const Bytes contents = Bytes(out).first(size);
    if (detail::load_le32(Bytes(out).subspan(size)) != detail::crc32c(contents)) {
        return StorageErrc::page_corrupt;
    }
    out.resize(size);
    return {};
}

}  // namespace

// ----------------------------------------------------------------------------------------------
// Block
// ----------------------------------------------------------------------------------------------

class TableReader::Block {
public:
    static std::error_code parse(std::vector<std::byte> data, std::unique_ptr<Block>& out) {
        if (data.size() < 4) {
            return StorageErrc::page_corrupt;
        }
        const std::size_t count = detail::load_le32(Bytes(data).subspan(data.size() - 4));
        if (count > (data.size() - 4) / 4) {
            return StorageErrc::page_corrupt;
        }
        auto block = std::unique_ptr<Block>(new Block());
        const std::size_t limit = data.size() - 4 - count * 4;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t offset = detail::load_le32(Bytes(data).subspan(limit + i * 4));
            std::size_t pos = offset;
            std::uint32_t key_size = 0;
            std::uint32_t value_size = 0;
            if (offset >= limit || !get_varint32(Bytes(data).first(limit), pos, key_size) ||
                !get_varint32(Bytes(data).first(limit), pos, value_size) ||
                pos + std::size_t{key_size} + value_size > limit || key_size < kTrailerSize) {
                return StorageErrc::page_corrupt;
            }
            block->entries_.push_back(Entry{static_cast<std::uint32_t>(pos), key_size, value_size});
        }
        block->data_ = std::move(data);
        out = std::move(block);
        return {};
    }

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] Bytes key(std::size_t i) const noexcept {
        return Bytes(data_).subspan(entries_[i].key_at, entries_[i].key_size);
    }
    [[nodiscard]] Bytes value(std::size_t i) const noexcept {
        return Bytes(data_).subspan(std::size_t{entries_[i].key_at} + entries_[i].key_size, entries_[i].value_size);
    }
    /// First entry >= `target` (internal-key order).
    [[nodiscard]] std::size_t lower_bound(Bytes target) const noexcept {
        std::size_t lo = 0;
        std::size_t hi = size();
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            if (compare_internal_keys(key(mid), target) < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

private:
    struct Entry {
        std::uint32_t key_at;
        std::uint32_t key_size;
        std::uint32_t value_size;
    };
    Block() = default;
    std::vector<std::byte> data_;
    std::vector<Entry> entries_;
};

// ----------------------------------------------------------------------------------------------
// Builder
// ----------------------------------------------------------------------------------------------

TableBuilder::TableBuilder(LogStorage& file, const TableOptions& options)
    : file_(file), options_(options), filter_(options.bloom_bits_per_key) {}

std::error_code TableBuilder::add(Bytes internal_key, Bytes value) {
    if (!last_key_.empty() && compare_internal_keys(last_key_, internal_key) >= 0) {
        return StorageErrc::invalid_argument;
    }
    if (first_key_.empty()) {
        first_key_.assign(internal_key.begin(), internal_key.end());
    }
    const Bytes user_key = user_key_of(internal_key);
    if (last_user_key_.empty() || compare_user_keys(last_user_key_, user_key) != 0 || entries_ == 0) {
        filter_.add(user_key);
        last_user_key_.assign(user_key.begin(), user_key.end());
    }
    append_entry(block_, block_offsets_, internal_key, value);
    last_key_.assign(internal_key.begin(), internal_key.end());
    ++entries_;
    if (block_.size() >= options_.block_size) {
        return flush_block();
    }
    return {};
}

std::error_code TableBuilder::write_block(std::vector<std::byte> contents, std::uint64_t& offset, std::uint32_t& size) {
    offset = offset_;
    size = static_cast<std::uint32_t>(contents.size());
    put_u32(contents, detail::crc32c(contents));
    if (std::error_code ec = file_.write_at(offset_, contents)) {
        return ec;
    }
    offset_ += contents.size();
    return {};
}

std::error_code TableBuilder::flush_block() {
    if (block_offsets_.empty()) {
        return {};
    }
    seal_block(block_, block_offsets_);
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
    if (std::error_code ec = write_block(std::move(block_), offset, size)) {
        return ec;
    }
    block_.clear();
    block_offsets_.clear();
    std::vector<std::byte> handle;
    put_u64(handle, offset);
    put_u32(handle, size);
    append_entry(index_, index_offsets_, last_key_, handle);
    return {};
}

std::error_code TableBuilder::finish(TableInfo& info) {
    if (std::error_code ec = flush_block()) {
        return ec;
    }
    std::uint64_t filter_offset = 0;
    std::uint32_t filter_size = 0;
    if (std::error_code ec = write_block(filter_.finish(), filter_offset, filter_size)) {
        return ec;
    }
    seal_block(index_, index_offsets_);
    std::uint64_t index_offset = 0;
    std::uint32_t index_size = 0;
    if (std::error_code ec = write_block(std::move(index_), index_offset, index_size)) {
        return ec;
    }
    std::vector<std::byte> footer;
    put_u64(footer, index_offset);
    put_u32(footer, index_size);
    put_u64(footer, filter_offset);
    put_u32(footer, filter_size);
    put_u64(footer, entries_);
    put_u64(footer, kTableMagic);
    if (std::error_code ec = file_.write_at(offset_, footer)) {
        return ec;
    }
    offset_ += footer.size();
    if (std::error_code ec = file_.sync()) {
        return ec;
    }
    info.file_size = offset_;
    info.entries = entries_;
    info.smallest = first_key_;
    info.largest = last_key_;
    return {};
}

// ----------------------------------------------------------------------------------------------
// Reader
// ----------------------------------------------------------------------------------------------

TableReader::~TableReader() = default;

std::error_code TableReader::open(std::shared_ptr<LogStorage> file, std::unique_ptr<TableReader>& out) {
    std::uint64_t size = 0;
    if (std::error_code ec = file->size(size)) {
        return ec;
    }
    if (size < kTableFooterSize) {
        return StorageErrc::page_corrupt;
    }
    std::vector<std::byte> footer(kTableFooterSize);
    if (std::error_code ec = read_exact(*file, size - kTableFooterSize, footer)) {
        return ec;
    }
    const Bytes f(footer);
    const std::uint64_t index_offset = detail::load_le64(f.subspan(0, 8));
    const std::uint32_t index_size = detail::load_le32(f.subspan(8, 4));
    const std::uint64_t filter_offset = detail::load_le64(f.subspan(12, 8));
    const std::uint32_t filter_size = detail::load_le32(f.subspan(20, 4));
    const std::uint64_t entries = detail::load_le64(f.subspan(24, 8));
    if (detail::load_le64(f.subspan(32, 8)) != kTableMagic || index_offset + index_size + 4 > size ||
        filter_offset + filter_size + 4 > size) {
        return StorageErrc::page_corrupt;
    }
    auto reader = std::unique_ptr<TableReader>(new TableReader());
    std::vector<std::byte> index;
    if (std::error_code ec = read_checked(*file, index_offset, index_size, index)) {
        return ec;
    }
    if (std::error_code ec = Block::parse(std::move(index), reader->index_)) {
        return ec;
    }
    if (std::error_code ec = read_checked(*file, filter_offset, filter_size, reader->filter_)) {
        return ec;
    }
    reader->file_ = std::move(file);
    reader->entries_ = entries;
    out = std::move(reader);
    return {};
}

std::uint64_t TableReader::data_blocks() const noexcept { return index_->size(); }

bool TableReader::may_contain(Bytes user_key) const noexcept { return bloom_may_contain(filter_, user_key); }

std::error_code TableReader::read_data_block(std::size_t index_entry, std::shared_ptr<const Block>& out) const {
    const Bytes handle = index_->value(index_entry);
    if (handle.size() != 12) {
        return StorageErrc::page_corrupt;
    }
    std::vector<std::byte> contents;
    if (std::error_code ec = read_checked(*file_, detail::load_le64(handle.first(8)),
                                          detail::load_le32(handle.subspan(8, 4)), contents)) {
        return ec;
    }
    block_reads_.fetch_add(1, std::memory_order_relaxed);
    std::unique_ptr<Block> block;
    if (std::error_code ec = Block::parse(std::move(contents), block)) {
        return ec;
    }
    out = std::move(block);
    return {};
}

std::error_code TableReader::get(Bytes user_key, SequenceNumber snapshot, MemTable::Lookup& result,
                                 std::vector<std::byte>& value) const {
    result = MemTable::Lookup::not_found;
    if (!may_contain(user_key)) {
        bloom_rejections_.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    const auto target = lookup_key(user_key, snapshot);
    const std::size_t at = index_->lower_bound(target);  // first block whose last key >= target
    if (at == index_->size()) {
        return {};
    }
    std::shared_ptr<const Block> block;
    if (std::error_code ec = read_data_block(at, block)) {
        return ec;
    }
    const std::size_t i = block->lower_bound(target);
    if (i == block->size() || compare_user_keys(user_key_of(block->key(i)), user_key) != 0) {
        return {};
    }
    if (type_of(block->key(i)) == ValueType::deletion) {
        result = MemTable::Lookup::deleted;
        return {};
    }
    value.assign(block->value(i).begin(), block->value(i).end());
    result = MemTable::Lookup::found;
    return {};
}

// ----------------------------------------------------------------------------------------------
// Two-level iterator: index block → data blocks
// ----------------------------------------------------------------------------------------------

class TableReader::Iterator final : public InternalIterator {
public:
    explicit Iterator(const TableReader& table) : table_(table) {}

    [[nodiscard]] bool valid() const override { return block_ != nullptr && entry_ < block_->size(); }
    void seek_to_first() override {
        load(0);
        settle();
    }
    void seek(Bytes target) override {
        const std::size_t at = table_.index_->lower_bound(target);
        load(at);
        if (block_ != nullptr) {
            entry_ = block_->lower_bound(target);
        }
        settle();
    }
    void next() override {
        ++entry_;
        settle();
    }
    [[nodiscard]] Bytes key() const override { return block_->key(entry_); }
    [[nodiscard]] Bytes value() const override { return block_->value(entry_); }
    [[nodiscard]] std::error_code status() const override { return status_; }

private:
    void load(std::size_t index_entry) {
        block_.reset();
        entry_ = 0;
        index_entry_ = index_entry;
        if (index_entry >= table_.index_->size() || status_) {
            return;
        }
        if (std::error_code ec = table_.read_data_block(index_entry, block_)) {
            status_ = ec;
            block_.reset();
        }
    }
    /// Moves past exhausted blocks.
    void settle() {
        while (block_ != nullptr && entry_ >= block_->size()) {
            load(index_entry_ + 1);
        }
    }

    const TableReader& table_;
    std::shared_ptr<const Block> block_;
    std::size_t index_entry_{0};
    std::size_t entry_{0};
    std::error_code status_;
};

std::unique_ptr<InternalIterator> TableReader::iterator() const { return std::make_unique<Iterator>(*this); }

}  // namespace blackbox::storage::lsm
