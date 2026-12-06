#pragma once

// SagaEngine: drives sagas through their definitions, durably.
//
// Every decision is an event: the engine builds it, checks it applies (apply_event on a copy),
// appends it to the SagaLog (synced), and only then updates its in-memory state and calls the
// observer. Opening an engine on a log therefore resumes every unfinished saga exactly where
// the last process left it:
//   - a saga waiting for a retry keeps its recorded retry time (backoff survives restarts);
//   - an attempt that was in flight when the process died is recorded as an interrupted
//     attempt and retried with backoff; once a step's SagaStep::max_interruptions is used up it
//     fails permanently (forward: compensation starts; compensation: the saga is stuck).
//
// Scheduling is explicit and deterministic: poll() runs one unit of work (one action or
// compensation attempt, or a terminal transition) for every saga that is due at the clock's
// current time, earliest first. run_until_idle() polls until nothing is due now, and
// next_wakeup() tells the host when to call poll() again. Hosts that want a background loop
// call poll() from their own thread or timer.
//
// Idempotency and replay: every attempt carries an HMAC-SHA256 key derived from
// SagaEngineOptions::key_secret (idempotency.hpp), recorded in its started event. With
// keep_history, every saga's events are kept (and checkpointed) so verify() can replay it
// deterministically (replay.hpp); with verify_on_open, open() replays every unfinished saga
// against the registered definition and refuses (nondeterministic) to resume one that diverges.
//
// Thread safety: none. The engine is driven by one thread, like RaftNode. Calling into the
// engine from inside a step action or compensation fails with SagaErrc::busy.

#include "blackbox/saga/replay.hpp"
#include "blackbox/saga/saga.hpp"
#include "blackbox/saga/saga_log.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::saga {

struct SagaEngineOptions {
    SagaLogOptions log{};
    /// Keep completed and compensated sagas in checkpoints. When false, a checkpoint forgets
    /// them (find() returns null afterwards), bounding the log by the number of live sagas.
    bool retain_terminal{true};
    /// Called after each event is durable and applied.
    std::function<void(const SagaEvent&, const SagaInstance&)> on_event;
    /// HMAC key for idempotency keys. Workers that take over each other's sagas must share it;
    /// changing it changes every key (and fails replay verification of unfinished sagas).
    std::vector<std::byte> key_secret;
    /// Keep every saga's event history in memory and in checkpoints (needed by verify()).
    bool keep_history{true};
    /// On open(), replay-verify every unfinished saga that has a full history.
    bool verify_on_open{true};
};

struct SagaEngineStats {
    std::uint64_t started{0};
    std::uint64_t completed{0};
    std::uint64_t compensated{0};
    std::uint64_t stuck{0};
    std::uint64_t action_attempts{0};
    std::uint64_t action_failures{0};  ///< Failed action attempts (retryable or not).
    std::uint64_t compensation_attempts{0};
    std::uint64_t compensation_failures{0};
    std::uint64_t interrupted{0};  ///< In-flight attempts found on open().
    std::uint64_t events{0};
    std::uint64_t replays_verified{0};  ///< Sagas replay-verified by open().
    std::uint64_t suspensions{0};       ///< Steps parked by StepOutcome::suspend.
};

class SagaEngine {
public:
    /// Opens the log in `fs`, recovers every saga and settles attempts that were in flight.
    /// unknown_definition / definition_mismatch if an unfinished saga's definition is not in
    /// `registry` (or has a different number of steps). `registry` and `clock` must outlive it.
    static std::error_code open(storage::lsm::FileSystem& fs, const SagaRegistry& registry, Clock& clock,
                                SagaEngineOptions options, std::unique_ptr<SagaEngine>& out);
    ~SagaEngine();
    SagaEngine(const SagaEngine&) = delete;
    SagaEngine& operator=(const SagaEngine&) = delete;

    /// Durably creates saga `id` running `definition` with `input` as its data. Its first step
    /// is due immediately. duplicate_saga if `id` exists (in any status).
    std::error_code start(std::string_view id, std::string_view definition, SagaData input = {});
    /// Stops a running saga and compensates what it completed. invalid_state unless running.
    std::error_code cancel(std::string_view id, std::string_view reason = "cancelled");
    /// Wakes a saga whose current step is suspended (StepOutcome::suspend): it becomes due now.
    /// invalid_state unless the saga is running with its current step suspended.
    std::error_code signal(std::string_view id);
    /// Retries the failed compensation of a stuck saga, with a fresh retry budget.
    std::error_code resume(std::string_view id);

    /// Runs one unit of work for every saga due now. `advanced` (optional) receives how many.
    std::error_code poll(std::size_t* advanced = nullptr);
    /// Polls until no saga is due at the clock's current time.
    std::error_code run_until_idle();
    /// The earliest time any unfinished, non-stuck saga is due; nullopt if none.
    [[nodiscard]] std::optional<std::uint64_t> next_wakeup() const;

    /// Writes a checkpoint now (also done automatically when the log grows past
    /// SagaLogOptions::checkpoint_bytes).
    std::error_code checkpoint();

    [[nodiscard]] const SagaInstance* find(std::string_view id) const;
    /// The saga's events, oldest first; null if unknown or history is not kept. After a
    /// checkpoint from a log written without history, it may not start with saga_started.
    [[nodiscard]] const std::vector<SagaEvent>* history(std::string_view id) const;
    /// Replays the saga's history against its registered definition (replay.hpp).
    /// invalid_state if no complete history is kept for it.
    std::error_code verify(std::string_view id, ReplayReport& report) const;
    /// The key an execution of `step` in saga `saga` gets under this engine's secret.
    [[nodiscard]] IdempotencyKey key_for(const SagaInstance& saga, std::uint32_t step, bool compensating,
                                         std::uint32_t execution) const;
    [[nodiscard]] const SagaMap& sagas() const noexcept { return sagas_; }
    [[nodiscard]] SagaEngineStats stats() const noexcept { return stats_; }
    [[nodiscard]] SagaLogStats log_stats() const noexcept { return log_->stats(); }

private:
    SagaEngine(const SagaRegistry& registry, Clock& clock, SagaEngineOptions options);

    /// Validates, persists and applies one event.
    std::error_code emit(SagaEvent event);
    std::error_code maybe_checkpoint();
    /// One unit of work for a due saga.
    std::error_code advance(const std::string& id);
    std::error_code run_action(const std::string& id, const SagaDefinition& def);
    std::error_code run_compensation(const std::string& id, const SagaDefinition& def);
    /// How a failed attempt ended.
    enum class Failure : std::uint8_t { transient, permanent, interrupted };
    /// Records a failed forward attempt: a retry if its budget allows, otherwise compensation.
    std::error_code forward_failure(const SagaInstance& saga, const SagaDefinition& def, std::string error,
                                    Failure kind);
    /// Records a failed compensation attempt: a retry if its budget allows, otherwise stuck.
    std::error_code compensation_failure(const SagaInstance& saga, const SagaDefinition& def, std::string error,
                                         Failure kind);
    /// Whether another attempt is allowed after `saga`'s in-flight attempt failed this way.
    [[nodiscard]] static bool may_retry(const SagaInstance& saga, const RetryPolicy& policy,
                                        std::uint32_t max_interruptions, Failure kind) noexcept;
    std::error_code begin_compensation(const SagaInstance& saga, const SagaDefinition& def, std::uint32_t failed_step,
                                       FailureCause cause, std::string detail);
    /// Calls `fn` with busy_ set, converting exceptions into retryable outcomes.
    StepOutcome invoke(const StepFn& fn, const StepContext& context);
    [[nodiscard]] const SagaDefinition* definition_of(const SagaInstance& saga) const;
    std::error_code check_usable() const;

    const SagaRegistry& registry_;
    Clock& clock_;
    SagaEngineOptions options_;
    std::unique_ptr<SagaLog> log_;
    SagaMap sagas_;
    SagaHistories histories_;
    SagaEngineStats stats_;
    std::error_code failure_;
    bool busy_{false};
};

}  // namespace blackbox::saga
