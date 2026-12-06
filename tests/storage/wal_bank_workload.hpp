#pragma once

// A deterministic bank workload for the crash tests, shared by the child process that runs
// it (wal_crash_child.cpp) and the test that verifies the database after killing the child
// (wal_crash_test.cpp).
//
// Each worker thread owns kPagesPerThread pages holding kAccounts account records and one
// progress record. Its transaction number `seq` (0, 1, 2, …) is planned purely from
// (seed, thread, seq), so the verifier can recompute the exact balances after any number of
// commits:
//   * sometimes a decoy first: a transfer that is applied and then aborted;
//   * then the real transaction: transfer `amount` from one account to another, sometimes
//     move a third account to another page (delete + insert), and set the progress record
//     to seq + 1, all committed atomically.
// So after recovery, for every thread: the progress value P must be at least the last commit
// the child reported, and the balances must equal the plan replayed for P commits.

#include "blackbox/storage/page.hpp"

#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <vector>

namespace blackbox::storage::bank {

inline constexpr int kAccounts = 8;
inline constexpr int kPagesPerThread = 3;
inline constexpr std::int64_t kInitialBalance = 1000;
inline constexpr std::uint64_t kProgressId = 1'000'000;
inline constexpr std::size_t kRecordSize = 48;
/// DiskManager hands out data pages from page 2 on; setup creates them in thread order.
inline constexpr PageId kFirstPage = 2;

inline PageId thread_page(int thread, int index) {
    return kFirstPage + static_cast<PageId>(thread * kPagesPerThread + index);
}

inline std::uint64_t account_id(int thread, int index) {
    return static_cast<std::uint64_t>(thread) * 100 + static_cast<std::uint64_t>(index) + 1;
}

inline std::uint64_t progress_id(int thread) { return kProgressId + static_cast<std::uint64_t>(thread); }

struct Record {
    std::uint64_t id{0};
    std::int64_t value{0};
};

/// 8-byte id, 8-byte value, then 32 bytes derived from the id (catches mixed-up tuples).
inline std::vector<std::byte> encode(const Record& record) {
    std::vector<std::byte> out(kRecordSize);
    std::memcpy(out.data(), &record.id, 8);
    std::memcpy(out.data() + 8, &record.value, 8);
    for (std::size_t i = 16; i < kRecordSize; ++i) {
        out[i] = static_cast<std::byte>((record.id * 31 + i) & 0xFFu);
    }
    return out;
}

inline bool decode(std::span<const std::byte> bytes, Record& out) {
    if (bytes.size() != kRecordSize) {
        return false;
    }
    std::memcpy(&out.id, bytes.data(), 8);
    std::memcpy(&out.value, bytes.data() + 8, 8);
    for (std::size_t i = 16; i < kRecordSize; ++i) {
        if (bytes[i] != static_cast<std::byte>((out.id * 31 + i) & 0xFFu)) {
            return false;
        }
    }
    return true;
}

struct Plan {
    bool decoy{false};
    int decoy_from{0};
    int decoy_to{0};
    std::int64_t decoy_amount{0};
    int from{0};
    int to{0};
    std::int64_t amount{0};
    bool move{false};
    int move_account{0};
    int move_page{0};
};

inline Plan plan(std::uint64_t seed, int thread, std::uint64_t seq) {
    std::mt19937_64 rng(seed * 0x9E37'79B9'7F4A'7C15u ^ (static_cast<std::uint64_t>(thread) << 48) ^ seq);
    const auto pick = [&rng](int n) { return static_cast<int>(rng() % static_cast<std::uint64_t>(n)); };
    Plan p;
    p.decoy = rng() % 4 == 0;
    p.decoy_from = pick(kAccounts);
    p.decoy_to = (p.decoy_from + 1 + pick(kAccounts - 1)) % kAccounts;
    p.decoy_amount = 1 + pick(500);
    p.from = pick(kAccounts);
    p.to = (p.from + 1 + pick(kAccounts - 1)) % kAccounts;
    p.amount = 1 + pick(50);
    p.move = rng() % 3 == 0;
    p.move_account = pick(kAccounts);
    p.move_page = pick(kPagesPerThread);
    return p;
}

/// Balances after `commits` real transactions of `thread`.
inline std::vector<std::int64_t> expected_balances(std::uint64_t seed, int thread, std::uint64_t commits) {
    std::vector<std::int64_t> balances(kAccounts, kInitialBalance);
    for (std::uint64_t seq = 0; seq < commits; ++seq) {
        const Plan p = plan(seed, thread, seq);
        balances[static_cast<std::size_t>(p.from)] -= p.amount;
        balances[static_cast<std::size_t>(p.to)] += p.amount;
    }
    return balances;
}

}  // namespace blackbox::storage::bank
