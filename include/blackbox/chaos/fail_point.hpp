#pragma once

// bb-failpoints: named fault-injection hooks compiled into production code paths.
//
// Production code marks a dangerous instant with
//
//     if (std::error_code ec = chaos::fail_point("raft.wal.append.before_sync")) { return ec; }
//
// With nothing armed this is one thread-local pointer load and returns success. A test or the
// chaos simulator (bb-chaos) arms points in a FailPointSet and installs it on the current
// thread with a FailPointScope for as long as it drives one simulated process. An armed point
// can then:
//   * error — make the call return chaos::ChaosErrc::injected_fault (an I/O error, a refused
//             request: whatever failing at that instant means to the caller);
//   * crash — throw chaos::SimulatedCrash, i.e. kill the simulated process right there. The
//             host catches it at the process boundary, discards every in-memory object of that
//             process and restarts it from what its disk durably holds.
//
// SimulatedCrash deliberately does NOT derive from std::exception, so `catch (const
// std::exception&)` handlers in the code under test cannot swallow a crash. Handlers that use
// `catch (...)` to absorb user-code failures must rethrow it first (see SagaEngine::invoke).
//
// Determinism: a point fires as a pure function of its spec, its hit count and the set's seed
// (SplitMix64), so the same workload on one thread fires the same faults every run.
//
// Thread safety: a FailPointSet is internally locked and may be shared by threads; the active
// set is per thread.

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace blackbox::chaos {

enum class ChaosErrc {
    injected_fault = 1,  ///< An armed fail point (or a simulated device) failed this operation.
    invalid_plan,        ///< A fault plan could not be parsed or names unknown things.
};

[[nodiscard]] const std::error_category& chaos_category() noexcept;
[[nodiscard]] std::error_code make_error_code(ChaosErrc code) noexcept;

/// Thrown by a fail point armed with FailAction::crash: the simulated process dies here.
struct SimulatedCrash {
    std::string point;
};

enum class FailAction : std::uint8_t {
    off,
    error,  ///< The hit returns ChaosErrc::injected_fault.
    crash,  ///< The hit throws SimulatedCrash.
};

[[nodiscard]] const char* to_string(FailAction action) noexcept;
/// "off" / "error" / "crash"; false for anything else.
bool parse_fail_action(std::string_view text, FailAction& out) noexcept;

struct FailPointSpec {
    FailAction action{FailAction::crash};
    /// Hits that pass before the point becomes live.
    std::uint64_t skip{0};
    /// How many times it fires once live; 0 = every live hit.
    std::uint64_t times{1};
    /// Chance that a live hit fires, in parts per million (1'000'000 = always).
    std::uint32_t probability_ppm{1'000'000};
};

/// One firing, for traces.
struct FailPointFiring {
    std::string point;
    FailAction action{FailAction::off};
    std::uint64_t hit{0};  ///< 1-based hit number of that point.
};

class FailPointSet {
public:
    explicit FailPointSet(std::uint64_t seed = 0) noexcept : rng_(seed) {}

    void arm(std::string point, const FailPointSpec& spec);
    void disarm(std::string_view point);
    void clear();
    [[nodiscard]] bool armed(std::string_view point) const;

    /// Records a hit of `point` and decides what it does.
    [[nodiscard]] FailAction evaluate(std::string_view point);

    /// Hits of `point` so far (armed or not, while this set was active).
    [[nodiscard]] std::uint64_t hits(std::string_view point) const;
    [[nodiscard]] std::vector<FailPointFiring> firings() const;
    [[nodiscard]] std::uint64_t fired() const;

private:
    struct Armed {
        FailPointSpec spec;
        std::uint64_t live_hits{0};
        std::uint64_t fired{0};
    };

    mutable std::mutex mutex_;
    std::map<std::string, Armed, std::less<>> armed_;
    std::map<std::string, std::uint64_t, std::less<>> hits_;
    std::vector<FailPointFiring> firings_;
    std::uint64_t rng_;
};

/// Installs `set` as this thread's active fail points until destroyed (restoring the
/// previous one, so scopes nest).
class FailPointScope {
public:
    explicit FailPointScope(FailPointSet* set) noexcept;
    ~FailPointScope();
    FailPointScope(const FailPointScope&) = delete;
    FailPointScope& operator=(const FailPointScope&) = delete;

private:
    FailPointSet* previous_;
};

/// This thread's active set, or null.
[[nodiscard]] FailPointSet* active_fail_points() noexcept;

/// The hook. Success when no set is active or the point does not fire; injected_fault for an
/// `error` firing; throws SimulatedCrash for a `crash` firing.
[[nodiscard]] std::error_code fail_point(std::string_view point);

}  // namespace blackbox::chaos

template <>
struct std::is_error_code_enum<blackbox::chaos::ChaosErrc> : std::true_type {};
