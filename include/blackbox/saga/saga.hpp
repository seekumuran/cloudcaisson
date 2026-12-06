#pragma once

// bb-saga core vocabulary: saga definitions (multi-step state machines with per-step retry
// policies and compensating transactions), the events a running saga produces, and the pure
// reducer that folds those events into a SagaInstance.
//
// Event sourcing: the only way a SagaInstance changes is apply_event(). The engine
// (engine.hpp) decides what happens next, records it as an event in the durable SagaLog
// (saga_log.hpp), and only then applies it, so replaying the log rebuilds exactly the state
// the engine had. Events are self-contained: replay never consults a definition or a clock
// (the retry time, the next step and the compensation queue are all recorded in the events).
//
// Execution model (at-least-once):
//   - A step attempt is recorded (step_started) and synced BEFORE the action runs, and its
//     result after. An attempt interrupted by a crash is recorded as an interrupted failure on
//     recovery and retried with backoff. Interruptions have their own budget
//     (SagaStep::max_interruptions), separate from retry.max_attempts: a crash does not use up
//     a step's business retries, yet a step that crashes the process every time still fails.
//   - Actions and compensations may therefore run more than once per logical execution and
//     must be idempotent; StepContext::key (an HMAC-SHA256 idempotency key) is stable across
//     those re-runs, and receivers that commit it atomically with the effect (IdempotencyStore)
//     turn at-least-once execution into exactly-once effects.
//
// State machine: by default step i is followed by step i + 1 and the saga completes after the
// last step. A successful action may instead name the next step (StepOutcome::go_to), or end
// the saga early (StepOutcome::finish); loops are allowed and bounded by max_transitions.
//
// Suspension: an action may return StepOutcome::suspend(reason, recheck_at) when it cannot
// proceed yet for a reason outside the saga (a human approval, an external signal). The step
// is parked (step_suspended) without using up its retry budget: the attempt is not counted.
// It is re-run at `recheck_at`, or earlier when SagaEngine::signal() records a saga_signalled
// event; the re-run decides again (succeed, fail, or suspend once more). Suspension is for
// forward actions only: a compensation that returns it is treated as a transient failure.
//
// Compensation: when a step fails permanently (fatal outcome, retries exhausted, or the
// transition limit), or the saga is cancelled, every step that completed is compensated in
// reverse order of completion (a step that ran twice in a loop is compensated twice). Steps
// without a compensation are skipped. With compensate_on_failure the failed step itself is
// compensated first (for actions that may have partially applied). A compensation that fails
// fatally or exhausts its retries leaves the saga `stuck` until resume() is called.

#include "blackbox/saga/idempotency.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace blackbox::saga {

enum class SagaErrc {
    invalid_argument = 1,  ///< Bad id, empty name, or other malformed argument.
    invalid_definition,    ///< SagaDefinition::validate() failed.
    duplicate_definition,  ///< A definition with this name is already registered.
    unknown_definition,    ///< No definition with this name (also on recovery).
    definition_mismatch,   ///< A recovered saga's step count differs from its definition.
    duplicate_saga,        ///< A saga with this id already exists.
    saga_not_found,        ///< No saga with this id.
    invalid_state,         ///< The saga's status does not allow the call, or an event does not follow.
    log_corrupt,           ///< The saga log has a bad header or a checksummed record that does not apply.
    busy,                  ///< The engine was re-entered from inside a step action or compensation.
    nondeterministic,      ///< Replaying a saga's history against its definition diverged.
    idempotency_conflict,  ///< An idempotency key was reused with a different request.
};

[[nodiscard]] const std::error_category& saga_category() noexcept;
[[nodiscard]] std::error_code make_error_code(SagaErrc code) noexcept;

/// The saga's working data: string keys to opaque values. Step results merge into it.
using SagaData = std::map<std::string, std::string, std::less<>>;

/// "No step": the end of the state machine, or a cancellation without a failed step.
inline constexpr std::uint32_t kNoStep = 0xFFFF'FFFFu;

// --- Time ---------------------------------------------------------------------------------

/// Wall-clock milliseconds. Persisted retry times must survive a restart, so this is not a
/// steady clock; tests use ManualClock.
class Clock {
public:
    Clock() = default;
    virtual ~Clock() = default;
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;
    [[nodiscard]] virtual std::uint64_t now_ms() = 0;
};

/// Milliseconds since the Unix epoch from std::chrono::system_clock.
class SystemClock final : public Clock {
public:
    [[nodiscard]] std::uint64_t now_ms() override;
};

/// A clock that moves only when told to.
class ManualClock final : public Clock {
public:
    explicit ManualClock(std::uint64_t start_ms = 0) noexcept : now_(start_ms) {}
    [[nodiscard]] std::uint64_t now_ms() override { return now_; }
    void set(std::uint64_t ms) noexcept { now_ = ms; }
    void advance(std::uint64_t ms) noexcept { now_ += ms; }

private:
    std::uint64_t now_;
};

// --- Retry --------------------------------------------------------------------------------

/// Exponential backoff: after failed attempt k (1-based), the next attempt waits
///   min(max_backoff_ms, initial_backoff_ms * multiplier^(k-1)) * (1 - jitter * u)
/// where u in [0, 1) is derived deterministically from the saga id, step and attempt.
struct RetryPolicy {
    std::uint32_t max_attempts{3};  ///< Total attempts, including the first (>= 1).
    std::uint64_t initial_backoff_ms{100};
    double multiplier{2.0};  ///< >= 1.
    std::uint64_t max_backoff_ms{30'000};  ///< >= initial_backoff_ms.
    double jitter{0.0};  ///< In [0, 1]: the fraction of the delay that may be shaved off.

    [[nodiscard]] bool valid() const noexcept;
};

/// The delay before the attempt after `failed_attempt` (>= 1) failed. Deterministic in `seed`.
[[nodiscard]] std::uint64_t backoff_delay(const RetryPolicy& policy, std::uint32_t failed_attempt,
                                          std::uint64_t seed) noexcept;

// --- Definitions --------------------------------------------------------------------------

/// What a step action or compensation returns.
struct StepOutcome {
    enum class Kind : std::uint8_t {
        success,  ///< Done; `writes` are merged into the saga data.
        retry,    ///< Transient failure: retried with backoff until the policy is exhausted.
        fail,     ///< Permanent failure: no more attempts.
        suspend,  ///< Not yet: park the step until `resume_at` or a signal (not an attempt).
    };
    /// Where a successful action continues. Unset: the next step in order.
    enum class Next : std::uint8_t { sequential, named, end };

    Kind kind{Kind::success};
    SagaData writes;
    Next next{Next::sequential};
    std::string next_step;  ///< For Next::named.
    std::string error;      ///< For retry / fail; the reason for suspend.
    std::uint64_t resume_at{0};  ///< For suspend: when to re-run at the latest (ms).

    [[nodiscard]] static StepOutcome ok(SagaData writes = {});
    /// Success, continuing at the step called `step` (actions only).
    [[nodiscard]] static StepOutcome go_to(std::string step, SagaData writes = {});
    /// Success, completing the saga now (actions only).
    [[nodiscard]] static StepOutcome finish(SagaData writes = {});
    [[nodiscard]] static StepOutcome retryable(std::string error);
    [[nodiscard]] static StepOutcome fatal(std::string error);
    /// Parks the step until `resume_at` (ms) or SagaEngine::signal(), whichever comes first.
    [[nodiscard]] static StepOutcome suspend(std::string reason, std::uint64_t resume_at);
};

/// What an action or compensation sees.
struct StepContext {
    std::string_view saga_id;
    std::string_view step;
    std::uint32_t step_index{0};
    std::uint32_t attempt{1};  ///< 1-based, counting attempts interrupted by crashes.
    bool compensating{false};
    const SagaData& data;
    /// HMAC-SHA256 key (idempotency.hpp) of this logical execution: the same across retries,
    /// crash re-runs, replays and workers sharing the engine's key secret; distinct for each
    /// loop iteration and for the compensation of each execution. Also recorded in the
    /// step_started / compensation_attempt_started event.
    IdempotencyKey key;
    std::string idempotency_key;  ///< key.hex()
};

/// An action or compensation. Exceptions are caught and treated as StepOutcome::retryable.
using StepFn = std::function<StepOutcome(const StepContext&)>;

struct SagaStep {
    std::string name;
    StepFn action;
    StepFn compensation;  ///< Empty: nothing to undo.
    RetryPolicy retry{};
    RetryPolicy compensation_retry{10, 100, 2.0, 60'000, 0.0};
    /// Also compensate this step when it fails permanently (its action may have partially applied).
    bool compensate_on_failure{false};
    /// Attempts (of the action, or of the compensation) interrupted by a process crash that are
    /// tolerated per execution, on top of retry / compensation_retry. One more fails the step.
    std::uint32_t max_interruptions{3};
};

struct SagaDefinition {
    std::string name;
    std::vector<SagaStep> steps;
    std::uint64_t max_transitions{10'000};  ///< Successful forward steps before the saga is failed.

    /// invalid_definition unless: a non-empty name, at least one step, unique non-empty step
    /// names, every step has an action, valid retry policies, max_transitions >= 1.
    [[nodiscard]] std::error_code validate() const;
    [[nodiscard]] std::optional<std::uint32_t> index_of(std::string_view step) const;
};

/// Definitions by name. Must outlive any engine that uses it, and must hold the definition of
/// every unfinished saga in a log before the engine is opened on it.
class SagaRegistry {
public:
    std::error_code add(SagaDefinition definition);
    [[nodiscard]] const SagaDefinition* find(std::string_view name) const;
    [[nodiscard]] std::size_t size() const noexcept { return definitions_.size(); }

private:
    std::map<std::string, SagaDefinition, std::less<>> definitions_;
};

// --- State --------------------------------------------------------------------------------

enum class SagaStatus : std::uint8_t {
    running = 0,       ///< Executing forward steps.
    compensating = 1,  ///< Undoing completed steps in reverse order.
    completed = 2,     ///< Terminal: every step it took succeeded.
    compensated = 3,   ///< Terminal: failed or cancelled, and fully rolled back.
    stuck = 4,         ///< A compensation failed permanently; needs resume().
};
[[nodiscard]] bool is_terminal(SagaStatus status) noexcept;
[[nodiscard]] std::string_view to_string(SagaStatus status) noexcept;

enum class StepStatus : std::uint8_t {
    pending = 0,
    running = 1,              ///< An attempt is in flight.
    waiting_retry = 2,        ///< The last attempt failed; another is scheduled.
    succeeded = 3,
    failed = 4,               ///< Failed permanently (triggered compensation).
    compensating = 5,
    compensated = 6,
    compensation_failed = 7,  ///< The compensation failed permanently (saga is stuck).
    suspended = 8,            ///< Parked by StepOutcome::suspend until its recheck time or a signal.
};
[[nodiscard]] std::string_view to_string(StepStatus status) noexcept;

struct StepState {
    StepStatus status{StepStatus::pending};
    std::uint32_t attempts{0};               ///< Action attempts, all executions.
    std::uint32_t compensation_attempts{0};  ///< Compensation attempts, all executions.
    std::uint32_t executions{0};             ///< Successful action executions.
    std::uint32_t compensations{0};          ///< Successful compensations.
    std::string last_error;

    bool operator==(const StepState&) const = default;
};

struct SagaInstance {
    std::string id;
    std::string definition;
    SagaStatus status{SagaStatus::running};
    SagaData data;
    std::uint32_t current{0};  ///< running: the step to run next (kNoStep once finished).
    std::uint32_t attempt{0};  ///< Attempts made on the current step or compensation.
    std::uint32_t interruptions{0};  ///< Of those, attempts interrupted by a crash.
    bool in_flight{false};     ///< An attempt was started and has no recorded result.
    std::uint64_t wake_at{0};  ///< When the next attempt is due (ms); 0 once terminal.
    std::uint64_t transitions{0};
    std::vector<std::uint32_t> completed;           ///< Forward steps in completion order.
    std::vector<std::uint32_t> compensation_queue;  ///< Remaining compensations, front first.
    std::vector<StepState> steps;
    std::string failure;  ///< Why compensation started.
    std::uint64_t created_at{0};
    std::uint64_t updated_at{0};
    std::uint64_t version{0};  ///< Events applied.

    bool operator==(const SagaInstance&) const = default;
};

// --- Events -------------------------------------------------------------------------------

enum class EventType : std::uint8_t {
    saga_started = 1,                  ///< definition, step_count, data (input)
    step_started = 2,                  ///< step, attempt, idempotency_key
    step_succeeded = 3,                ///< step, data (writes), next
    step_attempt_failed = 4,           ///< step, attempt, text (error), retry_at, interrupted
    compensation_started = 5,          ///< step (failed step or kNoStep), text (reason), queue, cause, detail
    compensation_attempt_started = 6,  ///< step, attempt, idempotency_key
    step_compensated = 7,              ///< step, data (writes)
    compensation_attempt_failed = 8,   ///< step, attempt, text, retry_at, interrupted
    saga_completed = 9,
    saga_compensated = 10,
    saga_stuck = 11,                   ///< step, attempt, text, interrupted, cause, detail
    saga_resumed = 12,
    step_suspended = 13,               ///< step, attempt, text (reason), retry_at (recheck time)
    saga_signalled = 14,               ///< (wakes a suspended step now)
};
inline constexpr std::uint8_t kMaxEventType = 14;
[[nodiscard]] std::string_view to_string(EventType type) noexcept;

/// Why compensation started (compensation_started) or a compensation gave up (saga_stuck).
/// Recorded with the raw error in `detail` so a replay can reconstruct the exact outcome the
/// step returned, not just the human-readable reason.
enum class FailureCause : std::uint8_t {
    none = 0,
    fatal = 1,                    ///< The step returned StepOutcome::fatal(detail).
    retries_exhausted = 2,        ///< retryable(detail) on the last allowed attempt.
    interruptions_exhausted = 3,  ///< The last tolerated crash-interrupted attempt; detail = its error.
    transition_limit = 4,         ///< max_transitions reached before starting a step.
    unknown_next_step = 5,        ///< go_to(detail) named no step.
    cancelled = 6,                ///< cancel(); detail = the reason.
};
inline constexpr std::uint8_t kMaxFailureCause = 6;
[[nodiscard]] std::string_view to_string(FailureCause cause) noexcept;

/// One fact about one saga. Fields not listed for a type stay at their defaults.
struct SagaEvent {
    EventType type{EventType::saga_started};
    std::string saga_id;
    std::uint64_t time{0};
    std::uint32_t step{kNoStep};
    std::uint32_t attempt{0};
    std::uint32_t next{kNoStep};
    std::uint32_t step_count{0};
    std::uint64_t retry_at{0};
    bool interrupted{false};  ///< The failed attempt was cut short by a process crash.
    FailureCause cause{FailureCause::none};
    std::string definition;
    std::string text;
    std::string detail;           ///< The raw error / target / reason behind `cause`.
    std::string idempotency_key;  ///< Hex HMAC key of the attempt (step_started, compensation_attempt_started).
    SagaData data;
    std::vector<std::uint32_t> queue;

    bool operator==(const SagaEvent&) const = default;
};

/// The reducer: applies `event` to `instance`, which must be default-constructed for
/// saga_started. Returns invalid_state (leaving `instance` unspecified) if the event does not
/// legally follow the instance's state; callers apply to a copy when they need atomicity.
std::error_code apply_event(SagaInstance& instance, const SagaEvent& event);

/// Folds `events` into a fresh instance.
std::error_code replay(std::span<const SagaEvent> events, SagaInstance& out);

// --- Binary codecs (little-endian, length-prefixed; used by the log) -----------------------

void encode_event(const SagaEvent& event, std::vector<std::byte>& out);
/// Decodes one event from the front of `in`, advancing it. False if malformed.
[[nodiscard]] bool decode_event(std::span<const std::byte>& in, SagaEvent& out);
void encode_instance(const SagaInstance& instance, std::vector<std::byte>& out);
[[nodiscard]] bool decode_instance(std::span<const std::byte>& in, SagaInstance& out);

}  // namespace blackbox::saga

template <>
struct std::is_error_code_enum<blackbox::saga::SagaErrc> : std::true_type {};
