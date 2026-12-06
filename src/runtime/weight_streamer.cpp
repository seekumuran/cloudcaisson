// WeightStreamer: layer planning, slot reservation, the loader thread and the consumer side.

#include "blackbox/runtime/weight_streamer.hpp"

#include <algorithm>
#include <numeric>
#include <stdexcept>

namespace blackbox::runtime {

namespace {

using Clock = std::chrono::steady_clock;

std::uint64_t align_down(std::uint64_t v, std::uint64_t a) noexcept { return v / a * a; }
std::uint64_t align_up(std::uint64_t v, std::uint64_t a) noexcept { return (v + a - 1) / a * a; }

}  // namespace

double StreamingStats::overlap_efficiency() const noexcept {
    const auto io = io_time - first_io;
    const auto stall = stall_time - first_stall;
    if (io.count() <= 0) {
        return 1.0;
    }
    const double hidden = 1.0 - static_cast<double>(stall.count()) / static_cast<double>(io.count());
    return std::clamp(hidden, 0.0, 1.0);
}

// ---------------------------------------------------------------------------------- LayerLease

LayerLease::LayerLease(LayerLease&& other) noexcept
    : streamer_(std::exchange(other.streamer_, nullptr)),
      slot_(other.slot_),
      layer_(other.layer_),
      sequence_(other.sequence_),
      name_(other.name_),
      tensors_(std::exchange(other.tensors_, {})) {}

LayerLease& LayerLease::operator=(LayerLease&& other) noexcept {
    if (this != &other) {
        release();
        streamer_ = std::exchange(other.streamer_, nullptr);
        slot_ = other.slot_;
        layer_ = other.layer_;
        sequence_ = other.sequence_;
        name_ = other.name_;
        tensors_ = std::exchange(other.tensors_, {});
    }
    return *this;
}

const StreamedTensor* LayerLease::find(std::string_view tensor) const noexcept {
    for (const StreamedTensor& t : tensors_) {
        if (t.name() == tensor) {
            return &t;
        }
    }
    return nullptr;
}

void LayerLease::release() noexcept {
    if (streamer_ != nullptr) {
        streamer_->release_slot(slot_);
        streamer_ = nullptr;
        tensors_ = {};
    }
}

// -------------------------------------------------------------------------------- construction

WeightStreamer::WeightStreamer(const SafetensorsFile& file, std::span<const LayerSpec> layers, BlockReader& reader,
                               const StreamingConfig& config)
    : reader_(reader), config_(config) {
    if (config.buffers == 0 || config.buffers > 16) {
        throw std::invalid_argument("WeightStreamer: buffers must be in [1, 16]");
    }
    if (layers.empty()) {
        throw std::invalid_argument("WeightStreamer: no layers");
    }
    const std::uint64_t page = PinnedRegion::page_size();
    const std::uint64_t alignment = std::max<std::uint64_t>(reader.alignment(), 64);
    if (alignment > page || page % alignment != 0) {
        throw std::invalid_argument("WeightStreamer: reader alignment must divide the page size");
    }
    const std::uint64_t file_size = file.mapping().size();

    std::size_t max_tensors = 0;
    std::size_t max_extents = 0;
    layers_.reserve(layers.size());
    for (const LayerSpec& spec : layers) {
        Layer layer;
        layer.name = spec.name;
        for (const std::string& name : spec.tensors) {
            const TensorDescriptor* d = file->find(name);
            if (d == nullptr) {
                throw std::invalid_argument("WeightStreamer: layer '" + spec.name + "' names unknown tensor '" + name + "'");
            }
            layer.tensors.push_back({d, 0});
            layer.payload += d->nbytes();
        }
        // Order by file position, widen to the alignment, merge neighbours.
        std::vector<std::size_t> order(layer.tensors.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return layer.tensors[a].source->file_offset < layer.tensors[b].source->file_offset;
        });
        std::vector<std::size_t> extent_of(layer.tensors.size(), 0);
        for (const std::size_t i : order) {
            const TensorDescriptor& d = *layer.tensors[i].source;
            if (d.nbytes() == 0) {
                continue;  // Empty tensors need no bytes; they get an empty span.
            }
            const std::uint64_t begin = align_down(d.file_offset, alignment);
            const std::uint64_t end = align_up(d.file_offset + d.nbytes(), alignment);
            if (!layer.extents.empty()) {
                Extent& last = layer.extents.back();
                const std::uint64_t last_end = last.file_offset + last.length;
                if (begin <= last_end + config.merge_gap_bytes) {
                    last.length = std::max(last_end, end) - last.file_offset;
                    extent_of[i] = layer.extents.size() - 1;
                    continue;
                }
            }
            layer.extents.push_back({begin, end - begin, 0, 0});
            extent_of[i] = layer.extents.size() - 1;
        }
        for (Extent& e : layer.extents) {
            e.slot_offset = layer.footprint;
            e.required = std::min(e.file_offset + e.length, file_size) - e.file_offset;
            layer.footprint += e.length;
        }
        for (std::size_t i = 0; i < layer.tensors.size(); ++i) {
            PlannedTensor& t = layer.tensors[i];
            if (t.source->nbytes() != 0) {
                const Extent& e = layer.extents[extent_of[i]];
                t.slot_offset = e.slot_offset + (t.source->file_offset - e.file_offset);
            }
        }
        slot_bytes_ = std::max(slot_bytes_, layer.footprint);
        max_tensors = std::max(max_tensors, layer.tensors.size());
        max_extents = std::max(max_extents, layer.extents.size());
        layers_.push_back(std::move(layer));
    }
    // Whole pages per slot: every slot starts page-aligned, as direct I/O and DMA want.
    slot_bytes_ = align_up(std::max<std::uint64_t>(slot_bytes_, 1), page);
    const std::uint64_t total = slot_bytes_ * config.buffers;
    if (config.max_staging_bytes != 0 && total > config.max_staging_bytes) {
        throw std::invalid_argument("WeightStreamer: " + std::to_string(config.buffers) + " buffers of " +
                                    std::to_string(slot_bytes_) + " bytes exceed the staging budget of " +
                                    std::to_string(config.max_staging_bytes));
    }

    staging_ = PinnedRegion::reserve(static_cast<std::size_t>(total), config.pinning);
    slots_.resize(config.buffers);
    for (std::uint32_t i = 0; i < config.buffers; ++i) {
        Slot& slot = slots_[i];
        slot.host = staging_.data() + i * slot_bytes_;
        slot.views.resize(max_tensors);
        slot.requests.resize(max_extents);
    }
    // Device resources last: nothing after this point can throw, so they cannot leak.
    if (config.device != nullptr) {
        if (const std::error_code ec = config.device->reserve(total, device_base_)) {
            throw std::system_error(ec, "WeightStreamer: device staging reservation");
        }
        if (const std::error_code ec = config.device->register_host(staging_.data(), staging_.size())) {
            config.device->release(device_base_);
            throw std::system_error(ec, "WeightStreamer: registering staging buffers for DMA");
        }
        device_registered_ = true;
        for (std::uint32_t i = 0; i < config.buffers; ++i) {
            slots_[i].device = device_base_ + i * slot_bytes_;
        }
    }
    thread_ = std::thread([this] { loader(); });
}

WeightStreamer::~WeightStreamer() {
    stop();
    if (thread_.joinable()) {
        thread_.join();
    }
    if (config_.device != nullptr) {
        if (device_registered_) {
            config_.device->unregister_host(staging_.data());
        }
        config_.device->release(device_base_);
    }
}

// -------------------------------------------------------------------------------------- loader

void WeightStreamer::loader() noexcept {
    std::unique_lock lock(mutex_);
    const auto free_slot = [&]() noexcept -> Slot* {
        for (Slot& s : slots_) {
            if (s.state == SlotState::free) {
                return &s;
            }
        }
        return nullptr;
    };
    while (true) {
        freed_.wait(lock, [&] { return stopping_ || finite_end(next_load_) || free_slot() != nullptr; });
        if (stopping_ || finite_end(next_load_)) {
            return;
        }
        Slot& slot = *free_slot();
        const std::uint64_t sequence = next_load_++;
        slot.state = SlotState::loading;
        slot.sequence = sequence;
        const Layer& layer = layers_[static_cast<std::size_t>(sequence % layers_.size())];
        lock.unlock();

        const auto start = Clock::now();
        for (std::size_t i = 0; i < layer.extents.size(); ++i) {
            const Extent& e = layer.extents[i];
            slot.requests[i] = {e.file_offset, e.length, e.required, slot.host + e.slot_offset};
        }
        std::error_code ec = reader_.read(std::span<const ReadRequest>(slot.requests.data(), layer.extents.size()));
        if (!ec && config_.device != nullptr && layer.footprint != 0) {
            ec = config_.device->copy_to_device(slot.device, slot.host, layer.footprint);
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);

        lock.lock();
        stats_.io_time += elapsed;
        if (sequence == 0) {
            stats_.first_io = elapsed;
        }
        if (ec) {
            // Everything before `sequence` stays consumable; `sequence` and later report ec.
            poisoned_ = ec;
            failed_sequence_ = sequence;
            slot.state = SlotState::free;
            loaded_.notify_all();
            return;
        }
        ++stats_.layers_loaded;
        stats_.bytes_read += layer.footprint;
        slot.result = ec;
        slot.state = SlotState::ready;
        loaded_.notify_all();
    }
}

// ------------------------------------------------------------------------------------ consumer

std::error_code WeightStreamer::next(LayerLease& out) noexcept {
    out.release();
    std::unique_lock lock(mutex_);
    const std::uint64_t sequence = next_consume_;
    if (stopping_) {
        return StreamErrc::stopped;
    }
    if (finite_end(sequence)) {
        return StreamErrc::end_of_stream;
    }
    if (poisoned_ && sequence >= failed_sequence_) {
        return poisoned_;
    }
    if (held_ == slots_.size()) {
        return StreamErrc::all_buffers_held;
    }
    const auto ready_slot = [&]() noexcept -> std::uint32_t {
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].state == SlotState::ready && slots_[i].sequence == sequence) {
                return i;
            }
        }
        return static_cast<std::uint32_t>(slots_.size());
    };
    const auto start = Clock::now();
    loaded_.wait(lock, [&] {
        return stopping_ || (poisoned_ && sequence >= failed_sequence_) || ready_slot() != slots_.size();
    });
    const auto stall = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
    if (stopping_) {
        return StreamErrc::stopped;
    }
    if (poisoned_ && sequence >= failed_sequence_) {
        return poisoned_;
    }
    const std::uint32_t index = ready_slot();
    Slot& slot = slots_[index];
    slot.state = SlotState::held;
    ++held_;
    ++next_consume_;

    const std::uint32_t layer_index = static_cast<std::uint32_t>(sequence % layers_.size());
    const Layer& layer = layers_[layer_index];
    for (std::size_t i = 0; i < layer.tensors.size(); ++i) {
        const PlannedTensor& t = layer.tensors[i];
        StreamedTensor& view = slot.views[i];
        view.source = t.source;
        view.bytes = {slot.host + t.slot_offset, static_cast<std::size_t>(t.source->nbytes())};
        view.device = config_.device != nullptr ? slot.device + t.slot_offset : DevicePtr{};
    }
    if (stats_.layers_consumed == 0) {
        stats_.first_stall = stall;
    }
    ++stats_.layers_consumed;
    stats_.payload_bytes += layer.payload;
    stats_.stall_time += stall;
    stats_.max_stall = std::max(stats_.max_stall, stall);

    out.streamer_ = this;
    out.slot_ = index;
    out.layer_ = layer_index;
    out.sequence_ = sequence;
    out.name_ = layer.name;
    out.tensors_ = std::span<const StreamedTensor>(slot.views.data(), layer.tensors.size());
    return {};
}

void WeightStreamer::release_slot(std::uint32_t slot) noexcept {
    {
        const std::lock_guard lock(mutex_);
        slots_[slot].state = SlotState::free;
        --held_;
    }
    freed_.notify_all();
}

void WeightStreamer::stop() noexcept {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    freed_.notify_all();
    loaded_.notify_all();
}

StreamingStats WeightStreamer::stats() const noexcept {
    const std::lock_guard lock(mutex_);
    return stats_;
}

}  // namespace blackbox::runtime
