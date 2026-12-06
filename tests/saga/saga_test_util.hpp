#pragma once

// Shared fixtures for the bb-saga tests: an idempotent "bank" the sagas act on, and a driver
// that runs an engine (advancing a ManualClock through backoff delays) until nothing is due.

#include "blackbox/saga/engine.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace blackbox::saga::testing {

/// External system with idempotent operations: an operation is applied once per key.
struct Bank {
    std::map<std::string, std::int64_t> balances;
    std::set<std::string> applied;
    std::vector<std::string> journal;  ///< Every invocation, including duplicates.

    void apply(const std::string& key, const std::string& account, std::int64_t delta) {
        journal.push_back(key);
        if (applied.insert(key).second) {
            balances[account] += delta;
        }
    }
    [[nodiscard]] std::int64_t total() const {
        std::int64_t sum = 0;
        for (const auto& [account, balance] : balances) {
            sum += balance;
        }
        return sum;
    }
};

/// Runs until no saga is due, jumping the clock to each next wakeup. Returns false on error.
inline bool drive(SagaEngine& engine, ManualClock& clock, int max_rounds = 100'000) {
    for (int i = 0; i < max_rounds; ++i) {
        if (const std::error_code ec = engine.run_until_idle()) {
            ADD_FAILURE() << "run_until_idle: " << ec.message();
            return false;
        }
        const std::optional<std::uint64_t> wake = engine.next_wakeup();
        if (!wake) {
            return true;
        }
        if (*wake > clock.now_ms()) {
            clock.set(*wake);
        }
    }
    ADD_FAILURE() << "engine did not settle";
    return false;
}

inline RetryPolicy no_wait(std::uint32_t attempts) { return RetryPolicy{attempts, 0, 1.0, 0, 0.0}; }

}  // namespace blackbox::saga::testing
