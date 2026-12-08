#include "blackbox/chaos/sim_disk.hpp"

#include "blackbox/chaos/fail_point.hpp"
#include "blackbox/storage/storage_error.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace blackbox::chaos {

using storage::StorageErrc;

class SimDisk::Handle final : public storage::LogStorage {
public:
    Handle(SimDisk& disk, std::shared_ptr<File> file) : disk_(disk), file_(std::move(file)), epoch_(disk.epoch_) {}
    ~Handle() override {
        if (alive()) {
            file_->open = false;
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    std::error_code read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) override {
        read = 0;
        if (!alive()) {
            return StorageErrc::simulated_crash;
        }
        const std::vector<std::byte>& bytes = file_->current;
        if (offset >= bytes.size()) {
            return {};
        }
        const std::size_t at = static_cast<std::size_t>(offset);
        read = std::min(out.size(), bytes.size() - at);
        std::memcpy(out.data(), bytes.data() + at, read);
        return {};
    }
    std::error_code write_at(std::uint64_t offset, std::span<const std::byte> data) override {
        if (!alive()) {
            return StorageErrc::simulated_crash;
        }
        return disk_.write(*file_, offset, data);
    }
    std::error_code size(std::uint64_t& out) override {
        if (!alive()) {
            return StorageErrc::simulated_crash;
        }
        out = file_->current.size();
        return {};
    }
    std::error_code truncate(std::uint64_t size) override {
        if (!alive()) {
            return StorageErrc::simulated_crash;
        }
        if (size < file_->current.size()) {
            file_->current.resize(static_cast<std::size_t>(size));
        }
        return {};
    }
    std::error_code sync() override {
        if (!alive()) {
            return StorageErrc::simulated_crash;
        }
        return disk_.sync(*file_);
    }

private:
    [[nodiscard]] bool alive() const noexcept { return epoch_ == disk_.epoch_; }

    SimDisk& disk_;
    std::shared_ptr<File> file_;
    std::uint64_t epoch_;
};

SimDisk::~SimDisk() = default;

std::error_code SimDisk::write(File& file, std::uint64_t offset, std::span<const std::byte> data) {
    ++stats_.writes;
    if (offset > file.current.size()) {
        return StorageErrc::invalid_argument;  // LogStorage never leaves a gap
    }
    bool fail = static_cast<bool>(fail_point("disk.write"));
    if (!fail && rng_.chance(faults_.write_error_ppm)) {
        fail = true;
    }
    std::size_t landed = data.size();
    if (fail) {
        ++stats_.write_errors;
        landed = 0;
        if (!data.empty() && rng_.chance(faults_.torn_write_ppm)) {
            landed = static_cast<std::size_t>(rng_.below(data.size()));
            ++stats_.short_writes;
        }
    }
    const std::size_t at = static_cast<std::size_t>(offset);
    if (at + landed > file.current.size()) {
        file.current.resize(at + landed);
    }
    if (landed != 0) {
        std::memcpy(file.current.data() + at, data.data(), landed);
    }
    return fail ? std::error_code(StorageErrc::injected_io_error) : std::error_code{};
}

std::error_code SimDisk::sync(File& file) {
    ++stats_.syncs;
    bool fail = static_cast<bool>(fail_point("disk.sync"));
    if (!fail && rng_.chance(faults_.sync_error_ppm)) {
        fail = true;
    }
    if (fail) {
        ++stats_.sync_errors;
        return StorageErrc::injected_io_error;
    }
    if (!faults_.lying_fsync) {
        file.durable = file.current;
    }
    return {};
}

std::error_code SimDisk::open(const std::string& name, bool create, std::shared_ptr<storage::LogStorage>& out) {
    auto it = files_.find(name);
    if (it == files_.end()) {
        if (!create) {
            return StorageErrc::not_found;
        }
        it = files_.emplace(name, std::make_shared<File>()).first;
    }
    if (it->second->open) {
        return StorageErrc::file_locked;
    }
    it->second->open = true;
    out = std::make_shared<Handle>(*this, it->second);
    return {};
}

std::error_code SimDisk::remove(const std::string& name) {
    const auto it = files_.find(name);
    if (it == files_.end()) {
        return StorageErrc::not_found;
    }
    if (it->second->open) {
        return StorageErrc::file_locked;
    }
    files_.erase(it);
    return {};
}

std::error_code SimDisk::rename(const std::string& from, const std::string& to) {
    const auto it = files_.find(from);
    if (it == files_.end()) {
        return StorageErrc::not_found;
    }
    if (it->second->open) {
        return StorageErrc::file_locked;
    }
    if (from == to) {
        return {};
    }
    if (const auto target = files_.find(to); target != files_.end()) {
        if (target->second->open) {
            return StorageErrc::file_locked;
        }
        files_.erase(target);
    }
    std::shared_ptr<File> file = it->second;
    files_.erase(from);
    files_.emplace(to, std::move(file));
    return {};
}

std::error_code SimDisk::list(std::vector<std::string>& names) {
    names.clear();
    for (const auto& [name, file] : files_) {
        names.push_back(name);
    }
    return {};
}

bool SimDisk::exists(const std::string& name) { return files_.find(name) != files_.end(); }

void SimDisk::power_loss(PowerLoss mode) {
    ++stats_.power_losses;
    ++epoch_;
    for (auto& [name, file] : files_) {
        file->open = false;
        std::vector<std::byte>& cur = file->current;
        const std::vector<std::byte>& dur = file->durable;
        const bool appended = cur.size() > dur.size() && std::equal(dur.begin(), dur.end(), cur.begin());
        std::vector<std::byte> next = dur;
        if (mode == PowerLoss::torn && appended) {
            const std::size_t tail = cur.size() - dur.size();
            const std::size_t keep = static_cast<std::size_t>(rng_.below(tail + 1));
            next.insert(next.end(), cur.begin() + static_cast<std::ptrdiff_t>(dur.size()),
                        cur.begin() + static_cast<std::ptrdiff_t>(dur.size() + keep));
            if (keep != 0 && rng_.below(2) == 0) {
                next.back() = static_cast<std::byte>(rng_.below(256));  // the sector tore mid-write
            }
            stats_.torn_tail_bytes += keep;
        }
        if (cur.size() > next.size()) {
            stats_.lost_bytes += cur.size() - next.size();
        }
        cur = next;
        file->durable = std::move(next);
    }
}

std::uint64_t SimDisk::unsynced_bytes(const std::string& name) const {
    const auto it = files_.find(name);
    if (it == files_.end()) {
        return 0;
    }
    const File& f = *it->second;
    const std::size_t common = std::min(f.current.size(), f.durable.size());
    std::size_t same = 0;
    while (same < common && f.current[same] == f.durable[same]) {
        ++same;
    }
    return std::max(f.current.size(), f.durable.size()) - same;
}

std::vector<std::byte> SimDisk::current_image(const std::string& name) const {
    const auto it = files_.find(name);
    return it == files_.end() ? std::vector<std::byte>{} : it->second->current;
}

std::vector<std::byte> SimDisk::durable_image(const std::string& name) const {
    const auto it = files_.find(name);
    return it == files_.end() ? std::vector<std::byte>{} : it->second->durable;
}

}  // namespace blackbox::chaos
