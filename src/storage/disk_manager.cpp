#include "blackbox/storage/disk_manager.hpp"

#include "block_file.hpp"
#include "checksum.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <utility>

namespace blackbox::storage {

namespace {

constexpr std::array<std::byte, 8> kMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'D'},
                                             std::byte{'I'}, std::byte{'S'}, std::byte{'K'}, std::byte{0}};
constexpr std::uint32_t kFormatVersion = 1;

// Header field offsets.
constexpr std::size_t kHeaderVersion = 8;
constexpr std::size_t kHeaderPageSize = 12;
constexpr std::size_t kHeaderPageCount = 16;
constexpr std::size_t kHeaderPagesPerGroup = 24;

// Bitmap page layout.
constexpr std::size_t kBitmapBytes = kPageSize - 8;
constexpr std::size_t kBitmapGroupIndex = kPageSize - 8;
constexpr std::size_t kWordsPerGroup = kBitmapBytes / 8;
static_assert(kWordsPerGroup * 64 == kMaxPagesPerGroup);

// Both metadata pages end in a CRC-32C of everything before it.
constexpr std::size_t kChecksumOffset = kPageSize - 4;

void seal(PageSpan page) noexcept {
    detail::store_le32(page.subspan(kChecksumOffset), detail::crc32c(page.first(kChecksumOffset)));
}

[[nodiscard]] bool checksum_ok(ConstPageSpan page) noexcept {
    return detail::load_le32(page.subspan(kChecksumOffset)) == detail::crc32c(page.first(kChecksumOffset));
}

[[nodiscard]] bool aligned(const std::byte* pointer) noexcept {
    return reinterpret_cast<std::uintptr_t>(pointer) % kPageAlignment == 0;
}

}  // namespace

struct DiskManager::Group {
    std::array<std::uint64_t, kWordsPerGroup> words{};
    std::uint32_t used{0};
    /// Every word before this index has no free bit among the pages present in the file.
    std::size_t search_from{0};
    bool dirty{false};
};

// ----------------------------------------------------------------------------------------------
// Open, format, load
// ----------------------------------------------------------------------------------------------

std::unique_ptr<DiskManager> DiskManager::open(const std::filesystem::path& path, const DiskManagerOptions& options,
                                               std::error_code& ec) {
    ec.clear();
    if (options.growth_pages == 0 || options.pages_per_group == 0 || options.pages_per_group > kMaxPagesPerGroup) {
        ec = StorageErrc::invalid_argument;
        return nullptr;
    }

    auto opened = detail::BlockFile::open(path, options.create_if_missing, options.error_if_exists,
                                          options.direct_io, ec);
    if (ec) {
        return nullptr;
    }

    std::uint64_t size = 0;
    if ((ec = opened.file->size(size))) {
        return nullptr;
    }
    if (size == 0 && !opened.created && !options.create_if_missing) {
        ec = StorageErrc::not_a_database;
        return nullptr;
    }

    std::unique_ptr<DiskManager> manager(new DiskManager(path, std::move(opened.file), options));
    // An empty file is treated as new: it is what a crash during creation leaves behind.
    ec = size == 0 ? manager->format(options.pages_per_group) : manager->load();
    if (ec) {
        manager->closed_ = true;  // do not let the destructor write to a file we failed to open
        return nullptr;
    }
    manager->set_fault_injector(options.fault_injector);
    return manager;
}

DiskManager::DiskManager(std::filesystem::path path, std::unique_ptr<detail::BlockFile> file,
                         const DiskManagerOptions& options)
    : path_(std::move(path)), file_(std::move(file)), growth_pages_(options.growth_pages) {}

DiskManager::~DiskManager() { static_cast<void>(close()); }

std::error_code DiskManager::format(std::uint32_t pages_per_group) {
    const std::lock_guard lock(mutex_);
    pages_per_group_ = pages_per_group;
    page_count_ = 2;  // header + group 0's bitmap
    if (std::error_code ec = file_->resize(page_count_ * kPageSize)) {
        return ec;
    }
    groups_.push_back(std::make_unique<Group>());
    groups_.back()->dirty = true;
    header_dirty_ = true;
    return flush_metadata();
}

std::error_code DiskManager::load() {
    const std::lock_guard lock(mutex_);
    std::uint64_t file_size = 0;
    if (std::error_code ec = file_->size(file_size)) {
        return ec;
    }
    if (file_size < kPageSize) {
        return StorageErrc::not_a_database;
    }

    PageBuffer buffer;
    if (std::error_code ec = read_physical(0, buffer.bytes())) {
        return ec;
    }
    const ConstPageSpan header = std::as_const(buffer).bytes();
    if (!std::equal(kMagic.begin(), kMagic.end(), header.begin())) {
        return StorageErrc::not_a_database;
    }
    if (!checksum_ok(header)) {
        return StorageErrc::metadata_corrupt;
    }
    const std::uint32_t version = detail::load_le32(header.subspan(kHeaderVersion));
    const std::uint32_t page_size = detail::load_le32(header.subspan(kHeaderPageSize));
    const std::uint64_t page_count = detail::load_le64(header.subspan(kHeaderPageCount));
    const std::uint32_t pages_per_group = detail::load_le32(header.subspan(kHeaderPagesPerGroup));
    if (version != kFormatVersion || page_size != kPageSize || pages_per_group == 0 ||
        pages_per_group > kMaxPagesPerGroup) {
        return StorageErrc::unsupported_format;
    }
    if (page_count < 2 || page_count > kMaxPageCount) {
        return StorageErrc::metadata_corrupt;
    }
    if (file_size / kPageSize < page_count) {
        return StorageErrc::file_truncated;
    }

    pages_per_group_ = pages_per_group;
    page_count_ = page_count;
    const std::uint64_t group_count = (page_count - 1 + group_stride() - 1) / group_stride();
    groups_.clear();
    groups_.reserve(group_count);
    allocated_ = 0;

    for (std::uint64_t g = 0; g < group_count; ++g) {
        if (std::error_code ec = read_physical(bitmap_page(g), buffer.bytes())) {
            return ec;
        }
        const ConstPageSpan page = std::as_const(buffer).bytes();
        if (!checksum_ok(page) || detail::load_le32(page.subspan(kBitmapGroupIndex)) != static_cast<std::uint32_t>(g)) {
            return StorageErrc::metadata_corrupt;
        }
        auto group = std::make_unique<Group>();
        for (std::size_t w = 0; w < kWordsPerGroup; ++w) {
            group->words[w] = detail::load_le64(page.subspan(w * 8));
        }
        groups_.push_back(std::move(group));

        // Bits for pages the header does not cover come from a sync that crashed between the
        // bitmap and header writes. Those allocations were never made durable: drop them.
        Group& current = *groups_.back();
        const std::uint32_t present = data_pages_in_group(g);
        for (std::size_t w = 0; w < kWordsPerGroup; ++w) {
            const std::uint64_t first_bit = std::uint64_t{w} * 64;
            std::uint64_t valid = 0;
            if (first_bit + 64 <= present) {
                valid = ~std::uint64_t{0};
            } else if (first_bit < present) {
                valid = (std::uint64_t{1} << (present - first_bit)) - 1;
            }
            if ((current.words[w] & ~valid) != 0) {
                current.words[w] &= valid;
                current.dirty = true;
            }
            current.used += static_cast<std::uint32_t>(std::popcount(current.words[w]));
        }
        allocated_ += current.used;
    }
    return {};
}

// ----------------------------------------------------------------------------------------------
// Close and sync
// ----------------------------------------------------------------------------------------------

std::error_code DiskManager::close() {
    {
        const std::lock_guard lock(mutex_);
        if (closed_ || !file_) {
            closed_ = true;
            file_.reset();
            return {};
        }
    }
    std::error_code ec = crashed() ? make_error_code(StorageErrc::simulated_crash) : sync();
    const std::lock_guard lock(mutex_);
    closed_ = true;
    file_.reset();
    return ec;
}

std::error_code DiskManager::sync() {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    {
        const std::lock_guard fault_lock(fault_mutex_);
        if (injector_) {
            switch (injector_->on_sync(sync_sequence_++)) {
                case SyncFault::proceed:
                    break;
                case SyncFault::fail:
                    return StorageErrc::injected_io_error;
                case SyncFault::crash:
                    enter_crashed_state();
                    return StorageErrc::simulated_crash;
            }
        }
    }
    const std::lock_guard lock(mutex_);
    if (closed_) {
        return StorageErrc::closed;
    }
    std::error_code ec = flush_metadata();
    if (!ec) {
        syncs_.fetch_add(1, std::memory_order_relaxed);
    }
    return ec;
}

std::error_code DiskManager::flush_metadata() {
    PageBuffer buffer;
    for (std::uint64_t g = 0; g < groups_.size(); ++g) {
        Group& group = *groups_[g];
        if (!group.dirty) {
            continue;
        }
        encode_bitmap(g, buffer.bytes());
        if (std::error_code ec = write_physical(bitmap_page(g), std::as_const(buffer).bytes(), WriteKind::bitmap)) {
            return ec;
        }
        group.dirty = false;
    }
    if (header_dirty_) {
        // The header is what makes new groups and a larger page_count visible, so their
        // bitmap pages must be stable first.
        if (std::error_code ec = file_->sync()) {
            return ec;
        }
        encode_header(buffer.bytes());
        if (std::error_code ec = write_physical(0, std::as_const(buffer).bytes(), WriteKind::header)) {
            return ec;
        }
        header_dirty_ = false;
    }
    return file_->sync();
}

void DiskManager::encode_header(PageSpan out) const {
    std::fill(out.begin(), out.end(), std::byte{0});
    std::copy(kMagic.begin(), kMagic.end(), out.begin());
    detail::store_le32(out.subspan(kHeaderVersion), kFormatVersion);
    detail::store_le32(out.subspan(kHeaderPageSize), static_cast<std::uint32_t>(kPageSize));
    detail::store_le64(out.subspan(kHeaderPageCount), page_count_);
    detail::store_le32(out.subspan(kHeaderPagesPerGroup), pages_per_group_);
    seal(out);
}

void DiskManager::encode_bitmap(std::uint64_t group, PageSpan out) const {
    const Group& source = *groups_[group];
    for (std::size_t w = 0; w < kWordsPerGroup; ++w) {
        detail::store_le64(out.subspan(w * 8), source.words[w]);
    }
    detail::store_le32(out.subspan(kBitmapGroupIndex), static_cast<std::uint32_t>(group));
    seal(out);
}

// ----------------------------------------------------------------------------------------------
// Allocation
// ----------------------------------------------------------------------------------------------

bool DiskManager::is_metadata_page(PageId page) const noexcept {
    return page == 0 || (page != kInvalidPageId && (page - 1) % group_stride() == 0);
}

std::uint32_t DiskManager::data_pages_in_group(std::uint64_t group) const noexcept {
    const PageId first = first_data_page(group);
    if (page_count_ <= first) {
        return 0;
    }
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(pages_per_group_, page_count_ - first));
}

std::error_code DiskManager::check_data_page(PageId page) const {
    if (closed_) {
        return StorageErrc::closed;
    }
    if (page >= page_count_) {
        return StorageErrc::page_out_of_range;
    }
    if (is_metadata_page(page)) {
        return StorageErrc::reserved_page;
    }
    const std::uint64_t group = (page - 1) / group_stride();
    const std::uint64_t bit = (page - 1) % group_stride() - 1;
    if ((groups_[group]->words[bit / 64] & (std::uint64_t{1} << (bit % 64))) == 0) {
        return StorageErrc::page_not_allocated;
    }
    return {};
}

std::error_code DiskManager::allocate_page(PageId& out) {
    out = kInvalidPageId;
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const std::lock_guard lock(mutex_);
    if (closed_) {
        return StorageErrc::closed;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        for (std::uint64_t g = 0; g < groups_.size(); ++g) {
            Group& group = *groups_[g];
            const std::uint32_t present = data_pages_in_group(g);
            if (group.used >= present) {
                continue;
            }
            const std::size_t words = (std::size_t{present} + 63) / 64;
            for (std::size_t w = group.search_from; w < words; ++w) {
                const std::uint64_t free_bits = ~group.words[w];
                if (free_bits == 0) {
                    continue;
                }
                const std::uint64_t bit = std::uint64_t{w} * 64 + static_cast<std::uint64_t>(std::countr_zero(free_bits));
                if (bit >= present) {
                    break;
                }
                group.words[w] |= std::uint64_t{1} << (bit % 64);
                group.search_from = w;
                ++group.used;
                group.dirty = true;
                ++allocated_;
                out = first_data_page(g) + bit;
                return {};
            }
        }
        if (attempt == 0) {
            if (std::error_code ec = grow()) {
                return ec;
            }
        }
    }
    // grow() always adds at least one data page, so the second pass cannot come up empty.
    return StorageErrc::metadata_corrupt;
}

std::error_code DiskManager::grow() {
    std::uint64_t new_count = page_count_ + growth_pages_;
    // Among any two consecutive pages at least one is a data page (groups hold >= 1 page).
    if (growth_pages_ == 1 && is_metadata_page(page_count_)) {
        ++new_count;
    }
    if (new_count > kMaxPageCount) {
        return StorageErrc::file_too_large;
    }

    std::vector<std::unique_ptr<Group>> added;
    for (std::uint64_t g = groups_.size(); bitmap_page(g) < new_count; ++g) {
        added.push_back(std::make_unique<Group>());
        added.back()->dirty = true;
    }
    if (std::error_code ec = file_->resize(new_count * kPageSize)) {
        return ec;
    }
    for (auto& group : added) {
        groups_.push_back(std::move(group));
    }
    page_count_ = new_count;
    header_dirty_ = true;
    file_extensions_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code DiskManager::deallocate_page(PageId page) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const std::lock_guard lock(mutex_);
    if (std::error_code ec = check_data_page(page)) {
        return ec;
    }
    const std::uint64_t g = (page - 1) / group_stride();
    const std::uint64_t bit = (page - 1) % group_stride() - 1;
    Group& group = *groups_[g];
    group.words[bit / 64] &= ~(std::uint64_t{1} << (bit % 64));
    group.search_from = std::min<std::size_t>(group.search_from, bit / 64);
    --group.used;
    group.dirty = true;
    --allocated_;
    return {};
}

bool DiskManager::is_allocated(PageId page) const {
    const std::lock_guard lock(mutex_);
    return page < page_count_ && !is_metadata_page(page) && !closed_ && !check_data_page(page);
}

std::uint64_t DiskManager::page_count() const {
    const std::lock_guard lock(mutex_);
    return page_count_;
}

std::uint64_t DiskManager::allocated_pages() const {
    const std::lock_guard lock(mutex_);
    return allocated_;
}

std::uint64_t DiskManager::free_pages() const {
    const std::lock_guard lock(mutex_);
    std::uint64_t free = 0;
    for (std::uint64_t g = 0; g < groups_.size(); ++g) {
        free += data_pages_in_group(g) - groups_[g]->used;
    }
    return free;
}

// ----------------------------------------------------------------------------------------------
// Page I/O
// ----------------------------------------------------------------------------------------------

std::error_code DiskManager::check_usable() const noexcept {
    return crashed() ? make_error_code(StorageErrc::simulated_crash) : std::error_code{};
}

std::error_code DiskManager::read_page(PageId page, PageSpan out) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    {
        const std::lock_guard lock(mutex_);
        if (std::error_code ec = check_data_page(page)) {
            return ec;
        }
    }
    if (std::error_code ec = read_physical(page, out)) {
        return ec;
    }
    page_reads_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code DiskManager::write_page(PageId page, ConstPageSpan data) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    {
        const std::lock_guard lock(mutex_);
        if (std::error_code ec = check_data_page(page)) {
            return ec;
        }
    }
    return write_physical(page, data, WriteKind::data);
}

std::error_code DiskManager::read_physical(PageId page, PageSpan out) {
    if (!file_->direct() || aligned(out.data())) {
        return file_->read_at(page * kPageSize, out);
    }
    PageBuffer bounce;
    if (std::error_code ec = file_->read_at(page * kPageSize, bounce.bytes())) {
        return ec;
    }
    std::memcpy(out.data(), bounce.data(), kPageSize);
    bounced_ios_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::error_code DiskManager::write_raw(PageId page, ConstPageSpan data) {
    if (!file_->direct() || aligned(data.data())) {
        return file_->write_at(page * kPageSize, data);
    }
    PageBuffer bounce;
    std::memcpy(bounce.data(), data.data(), kPageSize);
    bounced_ios_.fetch_add(1, std::memory_order_relaxed);
    return file_->write_at(page * kPageSize, std::as_const(bounce).bytes());
}

std::error_code DiskManager::write_physical(PageId page, ConstPageSpan data, WriteKind kind) {
    const auto count_write = [this, kind] {
        (kind == WriteKind::data ? page_writes_ : metadata_writes_).fetch_add(1, std::memory_order_relaxed);
    };

    std::unique_lock fault_lock(fault_mutex_);
    if (crashed()) {
        return StorageErrc::simulated_crash;
    }
    if (!injector_) {
        fault_lock.unlock();
        std::error_code ec = write_raw(page, data);
        if (!ec) {
            count_write();
        }
        return ec;
    }

    // With an injector the write happens under fault_mutex_, so that injected faults apply in
    // sequence order and a simulated crash stops every write that comes after it.
    const FaultDecision decision = injector_->on_write(WriteEvent{write_sequence_++, page, kind});
    std::error_code ec;
    switch (decision.action) {
        case FaultAction::proceed:
            ec = write_raw(page, data);
            if (!ec) {
                count_write();
            }
            break;
        case FaultAction::tear: {
            PageBuffer merged;
            if ((ec = read_physical(page, merged.bytes()))) {
                break;
            }
            for (std::size_t sector = 0; sector < kSectorsPerPage; ++sector) {
                if ((decision.persisted_sectors & (1u << sector)) != 0) {
                    std::memcpy(merged.data() + sector * kSectorSize, data.data() + sector * kSectorSize, kSectorSize);
                }
            }
            ec = write_raw(page, std::as_const(merged).bytes());
            if (!ec) {
                torn_writes_.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        }
        case FaultAction::fail:
            failed_writes_.fetch_add(1, std::memory_order_relaxed);
            ec = StorageErrc::injected_io_error;
            break;
    }
    if (decision.crash) {
        enter_crashed_state();
        return StorageErrc::simulated_crash;
    }
    return ec;
}

void DiskManager::enter_crashed_state() noexcept { crashed_.store(true, std::memory_order_release); }

void DiskManager::set_fault_injector(std::shared_ptr<FaultInjector> injector) {
    const std::lock_guard lock(fault_mutex_);
    injector_ = std::move(injector);
    write_sequence_ = 0;
    sync_sequence_ = 0;
}

// ----------------------------------------------------------------------------------------------
// Introspection
// ----------------------------------------------------------------------------------------------

bool DiskManager::direct_io_active() const noexcept {
    const std::lock_guard lock(mutex_);
    return file_ && file_->direct();
}

DiskStats DiskManager::stats() const {
    DiskStats stats;
    stats.page_reads = page_reads_.load(std::memory_order_relaxed);
    stats.page_writes = page_writes_.load(std::memory_order_relaxed);
    stats.metadata_writes = metadata_writes_.load(std::memory_order_relaxed);
    stats.syncs = syncs_.load(std::memory_order_relaxed);
    stats.file_extensions = file_extensions_.load(std::memory_order_relaxed);
    stats.bounced_ios = bounced_ios_.load(std::memory_order_relaxed);
    stats.torn_writes = torn_writes_.load(std::memory_order_relaxed);
    stats.failed_writes = failed_writes_.load(std::memory_order_relaxed);
    return stats;
}

}  // namespace blackbox::storage
