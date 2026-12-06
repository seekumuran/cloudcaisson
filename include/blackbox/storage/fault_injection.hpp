#pragma once

// Deterministic fault injection for DiskManager.
//
// A FaultInjector sees every physical page write and every sync() a DiskManager performs,
// in order, and decides what the "device" does with it:
//
//   proceed  the write reaches the file intact.
//   tear     only the 512-byte sectors selected by `persisted_sectors` reach the file; the
//            other sectors keep their previous on-disk contents (a torn write).
//   fail     nothing reaches the file and the call returns StorageErrc::injected_io_error.
//
// Any decision can also set `crash`: after the action is applied the DiskManager behaves
// as if power was lost. Every later call returns StorageErrc::simulated_crash, and nothing
// else is written, including on close and destruction. Reopening the file shows exactly what
// a real crash would have left behind.
//
// Determinism: a DiskManager calls its injector in the order in which operations are issued,
// and the injectors here are pure functions of their script or seed and of that order. A
// single-threaded workload therefore produces the same faults and the same file bytes every
// time. With concurrent writers the order is whatever the threads produce.

#include "blackbox/storage/page.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace blackbox::storage {

enum class WriteKind : std::uint8_t {
    data,    ///< write_page()
    bitmap,  ///< a free-page bitmap page, written by sync()
    header,  ///< the file header (page 0), written by sync()
};

struct WriteEvent {
    std::uint64_t sequence{0};  ///< 0, 1, 2, … over this DiskManager's injected writes.
    PageId page{kInvalidPageId};
    WriteKind kind{WriteKind::data};

    friend bool operator==(const WriteEvent&, const WriteEvent&) = default;
};

enum class FaultAction : std::uint8_t { proceed, tear, fail };

struct FaultDecision {
    FaultAction action{FaultAction::proceed};
    /// For `tear`: bit i set ⇒ sector i (bytes [512 i, 512 i + 512)) is persisted.
    std::uint16_t persisted_sectors{0};
    /// Simulate power loss after applying `action`.
    bool crash{false};

    [[nodiscard]] static constexpr FaultDecision proceed() noexcept { return {}; }
    [[nodiscard]] static constexpr FaultDecision torn(std::uint16_t sectors, bool crash_after = true) noexcept {
        return {FaultAction::tear, sectors, crash_after};
    }
    /// Torn write in which only the first `sectors` sectors reach the file (0..16).
    [[nodiscard]] static constexpr FaultDecision torn_prefix(unsigned sectors, bool crash_after = true) noexcept {
        const unsigned clamped = sectors > kSectorsPerPage ? static_cast<unsigned>(kSectorsPerPage) : sectors;
        return {FaultAction::tear, static_cast<std::uint16_t>((1u << clamped) - 1u), crash_after};
    }
    [[nodiscard]] static constexpr FaultDecision fail(bool crash_after = false) noexcept {
        return {FaultAction::fail, 0, crash_after};
    }
    /// The write completes and then power is lost.
    [[nodiscard]] static constexpr FaultDecision crash_after_write() noexcept {
        return {FaultAction::proceed, 0, true};
    }

    friend bool operator==(const FaultDecision&, const FaultDecision&) = default;
};

enum class SyncFault : std::uint8_t {
    proceed,
    fail,   ///< sync() returns injected_io_error before writing anything.
    crash,  ///< Power is lost at the start of sync(): no metadata is written.
};

/// Hook interface. Implementations must be thread-safe if the DiskManager is shared
/// between threads.
class FaultInjector {
public:
    FaultInjector() = default;
    virtual ~FaultInjector() = default;
    FaultInjector(const FaultInjector&) = delete;
    FaultInjector& operator=(const FaultInjector&) = delete;

    [[nodiscard]] virtual FaultDecision on_write(const WriteEvent& event) = 0;
    /// `sequence` counts sync() calls made while this injector was installed: 0, 1, 2, …
    [[nodiscard]] virtual SyncFault on_sync(std::uint64_t sequence);
};

/// Fires scripted faults on writes that match a rule. Rules are tried in insertion order and
/// the first live match fires; a rule fires at most `times` times. Unmatched writes proceed.
class ScriptedFaultInjector final : public FaultInjector {
public:
    struct Rule {
        std::optional<std::uint64_t> sequence;  ///< Match this write sequence number only.
        std::optional<PageId> page;             ///< Match writes of this page only.
        std::optional<WriteKind> kind;          ///< Match writes of this kind only.
        FaultDecision decision;
        std::uint32_t times{1};
    };

    struct Record {
        WriteEvent event;
        FaultDecision decision;
        friend bool operator==(const Record&, const Record&) = default;
    };

    void add_rule(const Rule& rule);
    /// Shorthand: fire `decision` on the write with this sequence number.
    void at_write(std::uint64_t sequence, FaultDecision decision);
    /// Shorthand: fire `decision` on the next `times` writes of `page`.
    void on_page(PageId page, FaultDecision decision, std::uint32_t times = 1);
    /// Shorthand: fire `decision` on the next `times` writes of this kind.
    void on_kind(WriteKind kind, FaultDecision decision, std::uint32_t times = 1);
    /// Makes the sync with this sequence number fail or crash.
    void at_sync(std::uint64_t sequence, SyncFault fault);

    [[nodiscard]] FaultDecision on_write(const WriteEvent& event) override;
    [[nodiscard]] SyncFault on_sync(std::uint64_t sequence) override;

    /// Every write seen so far, with the decision taken.
    [[nodiscard]] std::vector<Record> history() const;
    /// Number of writes that matched a rule.
    [[nodiscard]] std::uint64_t fired() const;

private:
    mutable std::mutex mutex_;
    std::vector<Rule> rules_;
    std::vector<std::pair<std::uint64_t, SyncFault>> sync_faults_;
    std::vector<Record> history_;
    std::uint64_t fired_{0};
};

/// Pseudo-random faults from a 64-bit seed (SplitMix64). Each write independently becomes a
/// torn write with probability `tear_per_million` / 1'000'000, and otherwise fails with
/// probability `fail_per_million` / 1'000'000. The same seed and the same write order give the
/// same decisions on every platform.
class SeededFaultInjector final : public FaultInjector {
public:
    enum class TearPattern : std::uint8_t {
        prefix,  ///< A random-length prefix of sectors persists (in-order device).
        random,  ///< A random subset of sectors persists (reordering device).
    };

    struct Config {
        std::uint64_t seed{0};
        std::uint32_t tear_per_million{0};
        std::uint32_t fail_per_million{0};
        TearPattern pattern{TearPattern::prefix};
        bool crash_on_tear{false};  ///< Torn writes simulate power loss (else they are silent).
        bool data_pages_only{false};  ///< Never fault header or bitmap writes.
    };

    explicit SeededFaultInjector(const Config& config) noexcept;

    [[nodiscard]] FaultDecision on_write(const WriteEvent& event) override;

    [[nodiscard]] std::uint64_t tears() const;
    [[nodiscard]] std::uint64_t failures() const;

private:
    std::uint64_t next() noexcept;

    mutable std::mutex mutex_;
    Config config_;
    std::uint64_t state_;
    std::uint64_t tears_{0};
    std::uint64_t failures_{0};
};

}  // namespace blackbox::storage
