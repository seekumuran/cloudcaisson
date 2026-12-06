#pragma once

// Deterministic workflow replay.
//
// A saga's history (every event it produced, in order) is the complete record of what the
// engine decided. verify_replay() re-drives the real SagaEngine decision code against that
// history WITHOUT running any action or compensation: each step's outcome is reconstructed
// from the recorded result event, the clock reports each recorded event's time, process
// crashes recorded in the history (interrupted attempts) are re-enacted by failing the replay
// engine's storage and reopening it, and every event the engine emits must equal the recorded
// one field for field — including retry times (backoff), compensation queues, failure causes
// and the HMAC idempotency key of every attempt.
//
// Equality proves the definition (step order, names, retry and interruption budgets,
// compensations, transition limit) and the key secret still produce exactly this history.
// That is what makes recovery safe after a deploy: an incompatible change to a definition is
// caught as a divergence instead of silently re-running or skipping side effects. SagaEngine
// runs it for every unfinished saga on open() (SagaEngineOptions::verify_on_open).
//
// A history may end anywhere (an unfinished saga): replay succeeds once every recorded event
// has been reproduced. Replay suspends the calling thread's fail points (chaos/fail_point.hpp):
// faults armed for the real process never fire inside the verifier.

#include "blackbox/saga/saga.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <system_error>

namespace blackbox::saga {

struct ReplayDivergence {
    std::size_t index{0};               ///< Position in the history where replay diverged.
    std::optional<SagaEvent> expected;  ///< The recorded event (none: history had ended).
    std::optional<SagaEvent> actual;    ///< What the engine produced (none: it produced nothing).
    std::string reason;
};

struct ReplayReport {
    bool deterministic{false};
    std::size_t matched{0};          ///< Recorded events reproduced exactly.
    std::uint32_t crashes_replayed{0};  ///< Interrupted attempts re-enacted by a restart.
    SagaInstance state;              ///< The replayed saga's state after the last matched event.
    std::optional<ReplayDivergence> divergence;
};

/// Replays `history` (one saga's events, starting with saga_started) against `definition`
/// using `key_secret` for idempotency keys. Returns nondeterministic (with the report saying
/// where and why) on divergence, invalid_argument for an empty history or one that does not
/// start with saga_started, and definition_mismatch if it names another definition.
std::error_code verify_replay(const SagaDefinition& definition, std::span<const SagaEvent> history,
                              std::span<const std::byte> key_secret, ReplayReport& report);

}  // namespace blackbox::saga
