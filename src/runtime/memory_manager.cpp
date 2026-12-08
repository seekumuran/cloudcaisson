// The heterogeneous memory manager. Every function after the constructor is noexcept and works
// only within memory reserved by the constructor (see memory_manager.hpp).

#include "blackbox/runtime/memory_manager.hpp"

#include <cstring>
#include <stdexcept>

namespace blackbox::runtime {

std::string_view tier_name(Tier tier) noexcept {
    switch (tier) {
        case Tier::nvme: return "nvme";
        case Tier::host: return "host";
        case Tier::device: return "device";
    }
    return "?";
}

// ----------------------------------------------------------------------------------------- Lease

Lease::Lease(Lease&& other) noexcept
    : manager_(std::exchange(other.manager_, nullptr)),
      id_(other.id_),
      tier_(other.tier_),
      access_(other.access_),
      host_(std::exchange(other.host_, nullptr)),
      host_mutable_(std::exchange(other.host_mutable_, nullptr)),
      device_(std::exchange(other.device_, DevicePtr{})),
      size_(std::exchange(other.size_, 0)) {}

Lease& Lease::operator=(Lease&& other) noexcept {
    if (this != &other) {
        release();
        manager_ = std::exchange(other.manager_, nullptr);
        id_ = other.id_;
        tier_ = other.tier_;
        access_ = other.access_;
        host_ = std::exchange(other.host_, nullptr);
        host_mutable_ = std::exchange(other.host_mutable_, nullptr);
        device_ = std::exchange(other.device_, DevicePtr{});
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

std::span<std::byte> Lease::mutable_bytes() const noexcept {
    return {host_mutable_, host_mutable_ != nullptr ? static_cast<std::size_t>(size_) : 0};
}

void Lease::release() noexcept {
    if (manager_ != nullptr) {
        manager_->release_lease(*this);
        manager_ = nullptr;
        host_ = nullptr;
        host_mutable_ = nullptr;
        device_ = {};
        size_ = 0;
    }
}

// -------------------------------------------------------------------------------- construction

namespace {

std::uint32_t pool_size(const MemoryManagerConfig& config) {
    if (config.max_tensors == 0 || config.max_tensors > 0x3FFF'FFFFu) {
        throw std::invalid_argument("MemoryManager: max_tensors must be in [1, 2^30)");
    }
    return 2 * config.max_tensors + 1;
}

}  // namespace

MemoryManager::MemoryManager(const MemoryManagerConfig& config, DeviceBackend* device)
    : config_(config),
      device_(config.device_budget_bytes != 0 ? device : nullptr),
      host_region_(PinnedRegion::reserve(static_cast<std::size_t>(config.host_budget_bytes), config.host_pinning)),
      host_alloc_(config.host_budget_bytes, config.alignment, pool_size(config)),
      device_alloc_(device_ != nullptr ? config.device_budget_bytes : 0, config.alignment, pool_size(config)) {
    if (device_ != nullptr) {
        if (host_alloc_.capacity() == 0) {
            throw std::invalid_argument("MemoryManager: a device tier needs a host staging tier");
        }
        if (device_alloc_.capacity() == 0) {
            throw std::invalid_argument("MemoryManager: device budget is below the alignment");
        }
        if (const std::error_code ec = device_->reserve(device_alloc_.capacity(), device_base_)) {
            throw std::system_error(ec, "MemoryManager: device reservation");
        }
        if (const std::error_code ec = device_->register_host(host_region_.data(), host_region_.size())) {
            device_->release(device_base_);
            throw std::system_error(ec, "MemoryManager: registering the host tier for DMA");
        }
        host_registered_ = true;
    }
    entries_.resize(config.max_tensors);
    for (std::uint32_t i = 0; i < config.max_tensors; ++i) {
        entries_[i].next_free = i + 1 < config.max_tensors ? i + 1 : kNone;
    }
    free_head_ = 0;
    stats_.host_locked = host_region_.locked();
}

MemoryManager::~MemoryManager() {
    if (device_ != nullptr) {
        if (host_registered_) {
            device_->unregister_host(host_region_.data());
        }
        device_->release(device_base_);
    }
}

// ------------------------------------------------------------------------------------ helpers

MemoryManager::Entry* MemoryManager::lookup(TensorId id) noexcept {
    if (id.index >= entries_.size()) {
        return nullptr;
    }
    Entry& e = entries_[id.index];
    return e.live && e.generation == id.generation ? &e : nullptr;
}

const MemoryManager::Entry* MemoryManager::lookup(TensorId id) const noexcept {
    if (id.index >= entries_.size()) {
        return nullptr;
    }
    const Entry& e = entries_[id.index];
    return e.live && e.generation == id.generation ? &e : nullptr;
}

std::error_code MemoryManager::take_entry(std::uint32_t& index) noexcept {
    if (free_head_ == kNone) {
        return MemoryErrc::table_full;
    }
    index = free_head_;
    Entry& e = entries_[index];
    free_head_ = e.next_free;
    const std::uint32_t generation = e.generation;
    e = Entry{};
    e.generation = generation;
    return {};
}

void MemoryManager::lru_unlink(Tier tier, std::uint32_t index) noexcept {
    Lru& list = lru_[slot(tier)];
    Copy& c = entries_[index].copies[slot(tier)];
    if (c.prev != kNone) {
        entries_[c.prev].copies[slot(tier)].next = c.next;
    } else {
        list.head = c.next;
    }
    if (c.next != kNone) {
        entries_[c.next].copies[slot(tier)].prev = c.prev;
    } else {
        list.tail = c.prev;
    }
    c.prev = kNone;
    c.next = kNone;
    --list.count;
}

void MemoryManager::lru_push_front(Tier tier, std::uint32_t index) noexcept {
    Lru& list = lru_[slot(tier)];
    Copy& c = entries_[index].copies[slot(tier)];
    c.prev = kNone;
    c.next = list.head;
    if (list.head != kNone) {
        entries_[list.head].copies[slot(tier)].prev = index;
    } else {
        list.tail = index;
    }
    list.head = index;
    ++list.count;
}

void MemoryManager::install(Tier tier, std::uint32_t index, const RangeAllocator::Block& block) noexcept {
    Copy& c = entries_[index].copies[slot(tier)];
    c.block = block;
    c.resident = true;
    lru_push_front(tier, index);
    ++tier_stats(tier).resident;
}

void MemoryManager::drop(Tier tier, std::uint32_t index) noexcept {
    Copy& c = entries_[index].copies[slot(tier)];
    allocator(tier).free(c.block);
    c.block = {};
    c.resident = false;
    lru_unlink(tier, index);
    --tier_stats(tier).resident;
}

bool MemoryManager::evictable(Tier tier, std::uint32_t index) const noexcept {
    const Entry& e = entries_[index];
    const Copy& c = e.copies[slot(tier)];
    if (!c.resident || c.pins != 0) {
        return false;
    }
    if (tier == Tier::host) {
        // A scratch tensor's only copy has nowhere lower to go.
        return e.weight || e.copies[slot(Tier::device)].resident;
    }
    return true;  // Device copies can always be written back (evict_copy may still fail).
}

std::error_code MemoryManager::evict_copy(Tier tier, std::uint32_t index, std::uint32_t requester) noexcept {
    Entry& e = entries_[index];
    Copy& c = e.copies[slot(tier)];
    if (tier == Tier::device && !e.weight && !e.copies[slot(Tier::host)].resident) {
        // Last copy of a scratch tensor: write it back to the host tier first.
        RangeAllocator::Block block;
        if (const std::error_code ec = make_room(Tier::host, e.size, requester, block)) {
            return ec;
        }
        if (const std::error_code ec =
                device_->copy_to_host(host_region_.data() + block.offset, device_address(c), e.size)) {
            host_alloc_.free(block);
            return ec;
        }
        install(Tier::host, index, block);
        ++stats_.writebacks;
        stats_.device_to_host_bytes += e.size;
    }
    if (tier == Tier::host && !e.weight && !e.copies[slot(Tier::device)].resident) {
        return MemoryErrc::no_valid_copy;
    }
    TierStats& s = tier_stats(tier);
    ++s.evictions;
    s.evicted_bytes += e.size;
    drop(tier, index);
    return {};
}

std::error_code MemoryManager::make_room(Tier tier, std::uint64_t bytes, std::uint32_t requester,
                                         RangeAllocator::Block& out) noexcept {
    RangeAllocator& alloc = allocator(tier);
    if (alloc.rounded(bytes) > alloc.capacity()) {
        return MemoryErrc::tensor_too_large;
    }
    while (true) {
        if (const auto block = alloc.allocate(bytes)) {
            out = *block;
            return {};
        }
        // Evict the least recently used copy that can go; if its eviction fails (a write-back
        // with no host room), try the next one.
        bool evicted = false;
        for (std::uint32_t i = lru_[slot(tier)].tail; i != kNone;) {
            const std::uint32_t towards_mru = entries_[i].copies[slot(tier)].prev;
            if (i != requester && evictable(tier, i) && !evict_copy(tier, i, requester)) {
                evicted = true;
                break;
            }
            i = towards_mru;
        }
        if (!evicted) {
            return MemoryErrc::budget_exhausted;
        }
    }
}

std::error_code MemoryManager::ensure_host(std::uint32_t index) noexcept {
    Entry& e = entries_[index];
    TierStats& s = tier_stats(Tier::host);
    if (e.copies[slot(Tier::host)].resident) {
        ++s.hits;
        lru_unlink(Tier::host, index);
        lru_push_front(Tier::host, index);
        return {};
    }
    ++s.misses;
    const Copy& d = e.copies[slot(Tier::device)];
    if (!e.weight && !d.resident) {
        return MemoryErrc::no_valid_copy;  // Unreachable while invariants hold.
    }
    RangeAllocator::Block block;
    if (const std::error_code ec = make_room(Tier::host, e.size, index, block)) {
        return ec;
    }
    std::byte* dst = host_region_.data() + block.offset;
    if (d.resident) {
        if (const std::error_code ec = device_->copy_to_host(dst, device_address(d), e.size)) {
            host_alloc_.free(block);
            return ec;
        }
        stats_.device_to_host_bytes += e.size;
    } else {
        if (e.size != 0) {
            std::memcpy(dst, e.source, static_cast<std::size_t>(e.size));
        }
        stats_.nvme_to_host_bytes += e.size;
        if (config_.release_source_pages && e.mapping != nullptr) {
            e.mapping->advise(MappedFile::Advice::dont_need,
                              static_cast<std::size_t>(e.source - e.mapping->data()),
                              static_cast<std::size_t>(e.size));
        }
    }
    install(Tier::host, index, block);
    return {};
}

std::error_code MemoryManager::ensure_device(std::uint32_t index) noexcept {
    if (device_ == nullptr) {
        return MemoryErrc::invalid_tier;
    }
    Entry& e = entries_[index];
    TierStats& s = tier_stats(Tier::device);
    if (e.copies[slot(Tier::device)].resident) {
        ++s.hits;
        lru_unlink(Tier::device, index);
        lru_push_front(Tier::device, index);
        return {};
    }
    ++s.misses;
    const bool had_host = e.copies[slot(Tier::host)].resident;
    if (const std::error_code ec = ensure_host(index)) {
        return ec;
    }
    // Pin the staging copy so making device room (which may write back into the host tier)
    // cannot evict it mid-transfer.
    Copy& h = e.copies[slot(Tier::host)];
    ++h.pins;
    RangeAllocator::Block block;
    std::error_code ec = make_room(Tier::device, e.size, index, block);
    if (!ec) {
        ec = device_->copy_to_device(device_base_ + block.offset, host_address(h), e.size);
        if (ec) {
            device_alloc_.free(block);
        }
    }
    --h.pins;
    if (ec) {
        return ec;
    }
    install(Tier::device, index, block);
    stats_.host_to_device_bytes += e.size;
    if (!config_.inclusive && !had_host) {
        drop(Tier::host, index);  // Staged only for the transfer.
    }
    return {};
}

std::error_code MemoryManager::ensure(Tier tier, std::uint32_t index) noexcept {
    switch (tier) {
        case Tier::nvme: {
            const Entry& e = entries_[index];
            ++tier_stats(Tier::nvme).hits;
            if (e.mapping != nullptr) {
                e.mapping->advise(MappedFile::Advice::will_need, static_cast<std::size_t>(e.source - e.mapping->data()),
                                  static_cast<std::size_t>(e.size));
            }
            return {};
        }
        case Tier::host: return ensure_host(index);
        case Tier::device: return ensure_device(index);
    }
    return MemoryErrc::invalid_tier;
}

// ----------------------------------------------------------------------------- registration

std::error_code MemoryManager::register_weight(const MappedFile& mapping, const TensorDescriptor& tensor,
                                               TensorId& out) noexcept {
    const std::byte* begin = mapping.data();
    const std::byte* data = tensor.bytes.data();
    if (!tensor.bytes.empty() &&
        (begin == nullptr || data < begin || static_cast<std::size_t>(data - begin) > mapping.size() ||
         tensor.bytes.size() > mapping.size() - static_cast<std::size_t>(data - begin))) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    const std::lock_guard lock(mutex_);
    std::uint32_t index = 0;
    if (const std::error_code ec = take_entry(index)) {
        return ec;
    }
    Entry& e = entries_[index];
    e.live = true;
    e.weight = true;
    e.size = tensor.bytes.size();
    e.source = tensor.bytes.empty() ? begin : data;
    e.mapping = tensor.bytes.empty() ? nullptr : &mapping;
    ++stats_.registered;
    out = {index, e.generation};
    return {};
}

std::error_code MemoryManager::register_weight(const SafetensorsFile& file, std::string_view name,
                                               TensorId& out) noexcept {
    const TensorDescriptor* tensor = file->find(name);
    if (tensor == nullptr) {
        return MemoryErrc::invalid_tensor;
    }
    return register_weight(file.mapping(), *tensor, out);
}

std::error_code MemoryManager::create_scratch(std::uint64_t bytes, Tier home, TensorId& out) noexcept {
    if (home == Tier::nvme || (home == Tier::device && device_ == nullptr)) {
        return MemoryErrc::invalid_tier;
    }
    const std::lock_guard lock(mutex_);
    std::uint32_t index = 0;
    if (const std::error_code ec = take_entry(index)) {
        return ec;
    }
    Entry& e = entries_[index];
    e.size = bytes;
    RangeAllocator::Block block;
    if (const std::error_code ec = make_room(home, bytes, index, block)) {
        e.next_free = free_head_;
        free_head_ = index;
        return ec;
    }
    e.live = true;
    if (home == Tier::host && bytes != 0) {
        std::memset(host_region_.data() + block.offset, 0, static_cast<std::size_t>(bytes));
    }
    install(home, index, block);
    ++stats_.registered;
    out = {index, e.generation};
    return {};
}

std::error_code MemoryManager::unregister(TensorId id) noexcept {
    const std::lock_guard lock(mutex_);
    Entry* e = lookup(id);
    if (e == nullptr) {
        return MemoryErrc::invalid_tensor;
    }
    if (e->nvme_pins != 0 || e->copies[0].pins != 0 || e->copies[1].pins != 0) {
        return MemoryErrc::busy;
    }
    for (const Tier tier : {Tier::host, Tier::device}) {
        if (e->copies[slot(tier)].resident) {
            drop(tier, id.index);
        }
    }
    e->live = false;
    ++e->generation;
    e->next_free = free_head_;
    free_head_ = id.index;
    --stats_.registered;
    return {};
}

// ---------------------------------------------------------------------------------- movement

std::error_code MemoryManager::acquire(TensorId id, Tier tier, Access access, Lease& out) noexcept {
    out.release();  // Before locking: releasing takes the lock too.
    const std::lock_guard lock(mutex_);
    Entry* e = lookup(id);
    if (e == nullptr) {
        return MemoryErrc::invalid_tensor;
    }
    if ((tier == Tier::device && device_ == nullptr) || (tier == Tier::nvme && !e->weight)) {
        return MemoryErrc::invalid_tier;
    }
    if (access == Access::write && e->weight) {
        return MemoryErrc::read_only;
    }
    if (e->writers != 0 && e->write_tier != tier) {
        return MemoryErrc::busy;  // The other tier's copy would be stale.
    }
    const Tier other = tier == Tier::host ? Tier::device : Tier::host;
    if (access == Access::write && e->copies[slot(other)].pins != 0) {
        return MemoryErrc::busy;  // Writing would invalidate a copy someone is reading.
    }
    if (const std::error_code ec = ensure(tier, id.index)) {
        return ec;
    }
    if (access == Access::write && e->copies[slot(other)].resident) {
        drop(other, id.index);
    }
    out.manager_ = this;
    out.id_ = id;
    out.tier_ = tier;
    out.access_ = access;
    out.size_ = e->size;
    switch (tier) {
        case Tier::nvme:
            ++e->nvme_pins;
            out.host_ = e->source;
            break;
        case Tier::host: {
            Copy& c = e->copies[slot(Tier::host)];
            ++c.pins;
            out.host_ = host_address(c);
            out.host_mutable_ = access == Access::write ? host_address(c) : nullptr;
            break;
        }
        case Tier::device: {
            Copy& c = e->copies[slot(Tier::device)];
            ++c.pins;
            out.device_ = device_address(c);
            break;
        }
    }
    if (access == Access::write) {
        ++e->writers;
        e->write_tier = tier;
    }
    return {};
}

void MemoryManager::release_lease(const Lease& lease) noexcept {
    const std::lock_guard lock(mutex_);
    Entry* e = lookup(lease.id_);
    if (e == nullptr) {
        return;
    }
    if (lease.tier_ == Tier::nvme) {
        --e->nvme_pins;
    } else {
        --e->copies[slot(lease.tier_)].pins;
    }
    if (lease.access_ == Access::write) {
        --e->writers;
    }
}

std::error_code MemoryManager::prefetch(TensorId id, Tier tier) noexcept {
    const std::lock_guard lock(mutex_);
    Entry* e = lookup(id);
    if (e == nullptr) {
        return MemoryErrc::invalid_tensor;
    }
    if ((tier == Tier::device && device_ == nullptr) || (tier == Tier::nvme && !e->weight)) {
        return MemoryErrc::invalid_tier;
    }
    if (e->writers != 0 && e->write_tier != tier) {
        return MemoryErrc::busy;
    }
    return ensure(tier, id.index);
}

std::error_code MemoryManager::evict(TensorId id, Tier tier) noexcept {
    const std::lock_guard lock(mutex_);
    Entry* e = lookup(id);
    if (e == nullptr) {
        return MemoryErrc::invalid_tensor;
    }
    if (tier == Tier::nvme || (tier == Tier::device && device_ == nullptr)) {
        return MemoryErrc::invalid_tier;
    }
    const Copy& c = e->copies[slot(tier)];
    if (!c.resident) {
        return {};
    }
    if (c.pins != 0) {
        return MemoryErrc::busy;
    }
    return evict_copy(tier, id.index, kNone);
}

std::error_code MemoryManager::trim(Tier tier, std::uint64_t max_used) noexcept {
    if (tier == Tier::nvme || (tier == Tier::device && device_ == nullptr)) {
        return MemoryErrc::invalid_tier;
    }
    const std::lock_guard lock(mutex_);
    RangeAllocator& alloc = allocator(tier);
    while (alloc.used() > max_used) {
        bool evicted = false;
        for (std::uint32_t i = lru_[slot(tier)].tail; i != kNone;) {
            const std::uint32_t towards_mru = entries_[i].copies[slot(tier)].prev;
            if (evictable(tier, i) && !evict_copy(tier, i, kNone)) {
                evicted = true;
                break;
            }
            i = towards_mru;
        }
        if (!evicted) {
            return MemoryErrc::budget_exhausted;
        }
    }
    return {};
}

// ------------------------------------------------------------------------------------ queries

bool MemoryManager::is_resident(TensorId id, Tier tier) const noexcept {
    const std::lock_guard lock(mutex_);
    const Entry* e = lookup(id);
    if (e == nullptr) {
        return false;
    }
    return tier == Tier::nvme ? e->weight : e->copies[slot(tier)].resident;
}

std::uint64_t MemoryManager::tensor_size(TensorId id) const noexcept {
    const std::lock_guard lock(mutex_);
    const Entry* e = lookup(id);
    return e != nullptr ? e->size : 0;
}

MemoryStats MemoryManager::stats() const noexcept {
    const std::lock_guard lock(mutex_);
    MemoryStats s = stats_;
    TierStats& host = s.tiers[static_cast<std::size_t>(Tier::host)];
    host.budget = host_alloc_.capacity();
    host.used = host_alloc_.used();
    host.peak = host_alloc_.peak_used();
    TierStats& device = s.tiers[static_cast<std::size_t>(Tier::device)];
    device.budget = device_alloc_.capacity();
    device.used = device_alloc_.used();
    device.peak = device_alloc_.peak_used();
    return s;
}

bool MemoryManager::check_invariants() const noexcept {
    const std::lock_guard lock(mutex_);
    const std::array<const RangeAllocator*, 2> allocators = {&host_alloc_, &device_alloc_};
    const std::array<std::uint64_t, 2> budgets = {config_.host_budget_bytes, device_ != nullptr ? config_.device_budget_bytes : 0};
    for (std::size_t t = 0; t < 2; ++t) {
        const RangeAllocator& a = *allocators[t];
        if (!a.check_invariants() || a.capacity() > budgets[t] || a.used() > a.capacity() || a.peak_used() > a.capacity()) {
            return false;
        }
        // The LRU list holds exactly the resident copies, and they account for every used byte.
        std::uint64_t listed = 0;
        std::uint64_t bytes = 0;
        std::uint32_t prev = kNone;
        for (std::uint32_t i = lru_[t].head; i != kNone; i = entries_[i].copies[t].next) {
            const Copy& c = entries_[i].copies[t];
            if (!entries_[i].live || !c.resident || c.prev != prev || ++listed > entries_.size()) {
                return false;
            }
            bytes += c.block.size;
            prev = i;
        }
        if (prev != lru_[t].tail || listed != lru_[t].count || bytes != a.used()) {
            return false;
        }
    }
    std::uint64_t resident[2] = {0, 0};
    for (const Entry& e : entries_) {
        if (!e.live) {
            if (e.copies[0].resident || e.copies[1].resident) {
                return false;
            }
            continue;
        }
        for (std::size_t t = 0; t < 2; ++t) {
            if (e.copies[t].resident) {
                ++resident[t];
            }
        }
        if (!e.weight && !e.copies[0].resident && !e.copies[1].resident) {
            return false;  // A scratch tensor lost its last copy.
        }
    }
    return resident[0] == lru_[0].count && resident[1] == lru_[1].count;
}

}  // namespace blackbox::runtime
