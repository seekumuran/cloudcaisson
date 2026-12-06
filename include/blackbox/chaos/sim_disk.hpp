#pragma once

// SimDisk: an in-memory bb-storage FileSystem with an honest power-loss model and injectable
// device faults, for deterministic crash testing.
//
// Unlike lsm::MemoryFileSystem (which, like an OS page cache under kill -9, keeps every
// completed write), SimDisk tracks two images per file:
//   * current — what reads see: every completed write_at / truncate;
//   * durable — the image as of the file's last successful sync().
// power_loss() is a machine losing power: every file reverts to its durable image, plus — in
// PowerLoss::torn mode — a random-length prefix of the unsynced bytes appended after it (the
// device wrote some sectors of the pending tail before dying), whose last byte may be garbage
// (a sector torn mid-write). Overwrites inside the durable region are never partially kept.
// Every handle opened before the power loss is dead afterwards (simulated_crash).
//
// Directory operations (create, rename, remove) are durable at once, as on a journalling file
// system whose directory is synced by every metadata call; rename carries both images.
//
// Device faults, drawn from the disk's own SplitMix64 stream:
//   * write_error_ppm — write_at fails with injected_io_error; with torn_write_ppm of those
//     failures a random prefix of the data still lands in `current` (a short write);
//   * sync_error_ppm  — sync() fails with injected_io_error and makes nothing durable (the
//     fsync-error lesson: the caller must treat everything unsynced as lost);
//   * lying_fsync     — a BUG model: sync() reports success but makes nothing durable.
// Each write_at / sync also passes the fail points "disk.write" / "disk.sync" of the thread's
// active FailPointSet (fail_point.hpp), so a plan can fail or crash the n-th one exactly.

#include "blackbox/chaos/rng.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace blackbox::chaos {

struct SimDiskFaults {
    std::uint32_t write_error_ppm{0};
    std::uint32_t sync_error_ppm{0};
    std::uint32_t torn_write_ppm{0};  ///< Of failed writes: how many still land a prefix.
    bool lying_fsync{false};
    friend bool operator==(const SimDiskFaults&, const SimDiskFaults&) = default;
};

enum class PowerLoss : std::uint8_t {
    clean,  ///< Revert every file to its durable image.
    torn,   ///< Also keep a random prefix of each file's unsynced appended tail.
};

struct SimDiskStats {
    std::uint64_t writes{0};
    std::uint64_t syncs{0};
    std::uint64_t write_errors{0};  ///< Injected write_at failures (device faults + fail points).
    std::uint64_t sync_errors{0};   ///< Injected sync failures (device faults + fail points).
    std::uint64_t short_writes{0};  ///< Failed writes that still landed a prefix.
    std::uint64_t power_losses{0};
    std::uint64_t lost_bytes{0};       ///< Unsynced bytes discarded by power losses.
    std::uint64_t torn_tail_bytes{0};  ///< Unsynced bytes that survived power losses.
};

class SimDisk final : public storage::lsm::FileSystem {
public:
    explicit SimDisk(std::uint64_t seed) noexcept : rng_(seed) {}
    ~SimDisk() override;

    std::error_code open(const std::string& name, bool create, std::shared_ptr<storage::LogStorage>& out) override;
    std::error_code remove(const std::string& name) override;
    std::error_code rename(const std::string& from, const std::string& to) override;
    std::error_code list(std::vector<std::string>& names) override;
    [[nodiscard]] bool exists(const std::string& name) override;

    void set_faults(const SimDiskFaults& faults) noexcept { faults_ = faults; }
    [[nodiscard]] const SimDiskFaults& faults() const noexcept { return faults_; }

    /// The machine loses power: see the file comment. Invalidates every open handle.
    void power_loss(PowerLoss mode);

    [[nodiscard]] SimDiskStats stats() const noexcept { return stats_; }
    /// Bytes in `name` not yet durable (0 for unknown files).
    [[nodiscard]] std::uint64_t unsynced_bytes(const std::string& name) const;
    /// The current / durable image of `name` (empty for unknown files).
    [[nodiscard]] std::vector<std::byte> current_image(const std::string& name) const;
    [[nodiscard]] std::vector<std::byte> durable_image(const std::string& name) const;

private:
    class Handle;
    struct File {
        std::vector<std::byte> current;
        std::vector<std::byte> durable;
        bool open{false};
    };

    std::error_code write(File& file, std::uint64_t offset, std::span<const std::byte> data);
    std::error_code sync(File& file);

    std::map<std::string, std::shared_ptr<File>> files_;
    SimDiskFaults faults_;
    Rng rng_;
    std::uint64_t epoch_{0};  ///< Bumped by power_loss(); handles from older epochs are dead.
    SimDiskStats stats_;
};

}  // namespace blackbox::chaos
