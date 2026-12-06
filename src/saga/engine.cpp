#include "blackbox/saga/engine.hpp"

#include "blackbox/chaos/fail_point.hpp"

#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

namespace blackbox::saga {

namespace {

std::uint64_t fnv1a64(std::string_view s) noexcept {
    std::uint64_t h = 0xCBF2'9CE4'8422'2325ull;
    for (const char c : s) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 0x0000'0100'0000'01B3ull;
    }
    return h;
}

/// Seeds the jitter of one (saga, step, phase): the same on every replay and every process.
std::uint64_t backoff_seed(std::string_view id, std::uint32_t step, bool compensating) noexcept {
    return fnv1a64(id) ^ (static_cast<std::uint64_t>(step) * 0x9E37'79B9'7F4A'7C15ull) ^
           (compensating ? 0xC0FF'EE00'C0FF'EE00ull : 0);
}

std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept {
    return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

class BusyGuard {
public:
    explicit BusyGuard(bool& flag) noexcept : flag_(flag) { flag_ = true; }
    ~BusyGuard() { flag_ = false; }
    BusyGuard(const BusyGuard&) = delete;
    BusyGuard& operator=(const BusyGuard&) = delete;

private:
    bool& flag_;
};

/// The human-readable reason compensation starts, derived only from recorded facts.
std::string compensation_reason(const SagaInstance& saga, const SagaDefinition& def, std::uint32_t failed_step,
                                FailureCause cause, const std::string& detail) {
    const std::string step = failed_step < def.steps.size() ? def.steps[failed_step].name : std::string();
    switch (cause) {
        case FailureCause::fatal: return "step '" + step + "' failed: " + detail;
        case FailureCause::retries_exhausted:
            return "step '" + step + "' failed after " + std::to_string(saga.attempt - saga.interruptions) +
                   " attempts: " + detail;
        case FailureCause::interruptions_exhausted:
            return "step '" + step + "' failed after " + std::to_string(saga.interruptions + 1) +
                   " interrupted attempts: " + detail;
        case FailureCause::transition_limit:
            return "transition limit of " + std::to_string(def.max_transitions) + " exceeded";
        case FailureCause::unknown_next_step: return "step '" + step + "' failed: unknown next step '" + detail + "'";
        case FailureCause::cancelled: return detail;
        case FailureCause::none: break;
    }
    return detail;
}

}  // namespace

SagaEngine::SagaEngine(const SagaRegistry& registry, Clock& clock, SagaEngineOptions options)
    : registry_(registry), clock_(clock), options_(std::move(options)) {}

SagaEngine::~SagaEngine() = default;

std::error_code SagaEngine::open(storage::lsm::FileSystem& fs, const SagaRegistry& registry, Clock& clock,
                                 SagaEngineOptions options, std::unique_ptr<SagaEngine>& out) {
    std::unique_ptr<SagaEngine> engine(new SagaEngine(registry, clock, std::move(options)));
    SagaHistories* const histories = engine->options_.keep_history ? &engine->histories_ : nullptr;
    if (std::error_code ec = SagaLog::open(fs, engine->options_.log, engine->log_, engine->sagas_, histories)) {
        return ec;
    }
    std::vector<std::string> interrupted;
    for (const auto& [id, saga] : engine->sagas_) {
        if (is_terminal(saga.status)) {
            continue;
        }
        const SagaDefinition* def = registry.find(saga.definition);
        if (def == nullptr) {
            return SagaErrc::unknown_definition;
        }
        if (def->steps.size() != saga.steps.size()) {
            return SagaErrc::definition_mismatch;
        }
        if (engine->options_.keep_history && engine->options_.verify_on_open) {
            const auto it = engine->histories_.find(id);
            if (it != engine->histories_.end() && !it->second.empty() &&
                it->second.front().type == EventType::saga_started) {
                // Resuming is only safe if this definition reproduces what already happened.
                ReplayReport report;
                if (std::error_code ec = verify_replay(*def, it->second, engine->options_.key_secret, report)) {
                    return ec;
                }
                ++engine->stats_.replays_verified;
            }
        }
        if (saga.in_flight) {
            interrupted.push_back(id);
        }
    }
    // The process died between recording an attempt and its result.
    for (const std::string& id : interrupted) {
        const SagaInstance saga = engine->sagas_.at(id);
        const SagaDefinition& def = *engine->definition_of(saga);
        ++engine->stats_.interrupted;
        const std::string error = "interrupted: the process stopped during attempt " + std::to_string(saga.attempt);
        const std::error_code ec = saga.status == SagaStatus::running
                                       ? engine->forward_failure(saga, def, error, Failure::interrupted)
                                       : engine->compensation_failure(saga, def, error, Failure::interrupted);
        if (ec) {
            return ec;
        }
    }
    if (std::error_code ec = engine->maybe_checkpoint()) {
        return ec;
    }
    out = std::move(engine);
    return {};
}

std::error_code SagaEngine::check_usable() const {
    if (busy_) {
        return SagaErrc::busy;
    }
    return failure_;
}

const SagaDefinition* SagaEngine::definition_of(const SagaInstance& saga) const {
    const SagaDefinition* def = registry_.find(saga.definition);
    return def != nullptr && def->steps.size() == saga.steps.size() ? def : nullptr;
}

const SagaInstance* SagaEngine::find(std::string_view id) const {
    const auto it = sagas_.find(id);
    return it == sagas_.end() ? nullptr : &it->second;
}

const std::vector<SagaEvent>* SagaEngine::history(std::string_view id) const {
    const auto it = histories_.find(id);
    return it == histories_.end() ? nullptr : &it->second;
}

std::error_code SagaEngine::verify(std::string_view id, ReplayReport& report) const {
    const auto saga = sagas_.find(id);
    if (saga == sagas_.end()) {
        return SagaErrc::saga_not_found;
    }
    const std::vector<SagaEvent>* events = history(id);
    if (events == nullptr || events->empty() || events->front().type != EventType::saga_started) {
        return SagaErrc::invalid_state;
    }
    const SagaDefinition* def = registry_.find(saga->second.definition);
    if (def == nullptr) {
        return SagaErrc::unknown_definition;
    }
    return verify_replay(*def, *events, options_.key_secret, report);
}

IdempotencyKey SagaEngine::key_for(const SagaInstance& saga, std::uint32_t step, bool compensating,
                                   std::uint32_t execution) const {
    const SagaDefinition* def = registry_.find(saga.definition);
    const std::string_view name =
        def != nullptr && step < def->steps.size() ? std::string_view(def->steps[step].name) : std::string_view();
    return derive_idempotency_key(options_.key_secret, KeyScope{
                                                           .saga_id = saga.id,
                                                           .definition = saga.definition,
                                                           .step_index = step,
                                                           .step = name,
                                                           .compensating = compensating,
                                                           .execution = execution,
                                                       });
}

std::optional<std::uint64_t> SagaEngine::next_wakeup() const {
    std::optional<std::uint64_t> earliest;
    for (const auto& [id, saga] : sagas_) {
        if (saga.status == SagaStatus::running || saga.status == SagaStatus::compensating) {
            earliest = earliest ? std::min(*earliest, saga.wake_at) : saga.wake_at;
        }
    }
    return earliest;
}

std::error_code SagaEngine::emit(SagaEvent event) {
    if (failure_) {
        return failure_;
    }
    const auto it = sagas_.find(event.saga_id);
    SagaInstance next = it == sagas_.end() ? SagaInstance{} : it->second;
    if (std::error_code ec = apply_event(next, event)) {
        return ec;  // the engine never builds such an event; refuse rather than persist it
    }
    if (std::error_code ec = log_->append(std::span<const SagaEvent>(&event, 1))) {
        failure_ = ec;
        return ec;
    }
    ++stats_.events;
    const SagaInstance& stored = sagas_.insert_or_assign(event.saga_id, std::move(next)).first->second;
    if (options_.keep_history) {
        histories_[event.saga_id].push_back(event);
    }
    if (options_.on_event) {
        const BusyGuard guard(busy_);
        options_.on_event(event, stored);
    }
    return {};
}

std::error_code SagaEngine::maybe_checkpoint() {
    if (failure_ || !log_->should_checkpoint()) {
        return failure_;
    }
    return checkpoint();
}

std::error_code SagaEngine::checkpoint() {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const SagaHistories* histories = options_.keep_history ? &histories_ : nullptr;
    if (options_.retain_terminal) {
        if (std::error_code ec = log_->checkpoint(sagas_, histories)) {
            failure_ = ec;
            return ec;
        }
        return {};
    }
    SagaMap live;
    for (const auto& [id, saga] : sagas_) {
        if (!is_terminal(saga.status)) {
            live.emplace(id, saga);
        }
    }
    if (std::error_code ec = log_->checkpoint(live, histories)) {  // drops histories not in `live`
        failure_ = ec;
        return ec;
    }
    std::erase_if(histories_, [&](const auto& entry) { return !live.contains(entry.first); });
    sagas_ = std::move(live);
    return {};
}

std::error_code SagaEngine::start(std::string_view id, std::string_view definition, SagaData input) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    if (id.empty()) {
        return SagaErrc::invalid_argument;
    }
    const SagaDefinition* def = registry_.find(definition);
    if (def == nullptr) {
        return SagaErrc::unknown_definition;
    }
    if (sagas_.contains(id)) {
        return SagaErrc::duplicate_saga;
    }
    SagaEvent e;
    e.type = EventType::saga_started;
    e.saga_id = std::string(id);
    e.time = clock_.now_ms();
    e.definition = def->name;
    e.step_count = static_cast<std::uint32_t>(def->steps.size());
    e.data = std::move(input);
    if (std::error_code ec = emit(std::move(e))) {
        return ec;
    }
    ++stats_.started;
    return maybe_checkpoint();
}

std::error_code SagaEngine::cancel(std::string_view id, std::string_view reason) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const auto it = sagas_.find(id);
    if (it == sagas_.end()) {
        return SagaErrc::saga_not_found;
    }
    if (it->second.status != SagaStatus::running) {
        return SagaErrc::invalid_state;
    }
    const SagaInstance saga = it->second;
    const SagaDefinition* def = definition_of(saga);
    if (def == nullptr) {
        return SagaErrc::unknown_definition;
    }
    if (std::error_code ec = begin_compensation(saga, *def, kNoStep, FailureCause::cancelled,
                                                reason.empty() ? "cancelled" : std::string(reason))) {
        return ec;
    }
    return maybe_checkpoint();
}

std::error_code SagaEngine::signal(std::string_view id) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const auto it = sagas_.find(id);
    if (it == sagas_.end()) {
        return SagaErrc::saga_not_found;
    }
    const SagaInstance& saga = it->second;
    if (saga.status != SagaStatus::running || saga.in_flight || saga.current >= saga.steps.size() ||
        saga.steps[saga.current].status != StepStatus::suspended) {
        return SagaErrc::invalid_state;
    }
    SagaEvent woken;
    woken.type = EventType::saga_signalled;
    woken.saga_id = std::string(id);
    woken.time = clock_.now_ms();
    if (std::error_code ec = emit(std::move(woken))) {
        return ec;
    }
    return maybe_checkpoint();
}

std::error_code SagaEngine::resume(std::string_view id) {
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const auto it = sagas_.find(id);
    if (it == sagas_.end()) {
        return SagaErrc::saga_not_found;
    }
    if (it->second.status != SagaStatus::stuck) {
        return SagaErrc::invalid_state;
    }
    if (definition_of(it->second) == nullptr) {
        return SagaErrc::unknown_definition;
    }
    SagaEvent e;
    e.type = EventType::saga_resumed;
    e.saga_id = it->first;
    e.time = clock_.now_ms();
    if (std::error_code ec = emit(std::move(e))) {
        return ec;
    }
    return maybe_checkpoint();
}

std::error_code SagaEngine::poll(std::size_t* advanced) {
    if (advanced != nullptr) {
        *advanced = 0;
    }
    if (std::error_code ec = check_usable()) {
        return ec;
    }
    const std::uint64_t now = clock_.now_ms();
    std::vector<std::pair<std::uint64_t, std::string>> due;
    for (const auto& [id, saga] : sagas_) {
        if ((saga.status == SagaStatus::running || saga.status == SagaStatus::compensating) && !saga.in_flight &&
            saga.wake_at <= now) {
            due.emplace_back(saga.wake_at, id);
        }
    }
    std::sort(due.begin(), due.end());
    for (const auto& [wake_at, id] : due) {
        if (std::error_code ec = advance(id)) {
            return ec;
        }
        if (advanced != nullptr) {
            ++*advanced;
        }
    }
    return maybe_checkpoint();
}

std::error_code SagaEngine::run_until_idle() {
    for (;;) {
        std::size_t advanced = 0;
        if (std::error_code ec = poll(&advanced)) {
            return ec;
        }
        if (advanced == 0) {
            return {};
        }
    }
}

std::error_code SagaEngine::advance(const std::string& id) {
    const auto it = sagas_.find(id);
    if (it == sagas_.end()) {
        return SagaErrc::saga_not_found;
    }
    const SagaDefinition* def = definition_of(it->second);
    if (def == nullptr) {
        return SagaErrc::unknown_definition;
    }
    switch (it->second.status) {
        case SagaStatus::running: return run_action(id, *def);
        case SagaStatus::compensating: return run_compensation(id, *def);
        case SagaStatus::completed:
        case SagaStatus::compensated:
        case SagaStatus::stuck: return {};
    }
    return SagaErrc::invalid_state;
}

StepOutcome SagaEngine::invoke(const StepFn& fn, const StepContext& context) {
    const BusyGuard guard(busy_);
    try {
        return fn(context);
    } catch (const chaos::SimulatedCrash&) {
        throw;  // the simulated process dies here; never absorb it as a step failure
    } catch (const std::exception& ex) {
        return StepOutcome::retryable(std::string("exception: ") + ex.what());
    } catch (...) {
        return StepOutcome::retryable("exception: unknown");
    }
}

std::error_code SagaEngine::run_action(const std::string& id, const SagaDefinition& def) {
    const SagaInstance before = sagas_.at(id);
    if (before.current == kNoStep) {
        // Only reachable if a completion was not recorded; finish it now.
        SagaEvent e;
        e.type = EventType::saga_completed;
        e.saga_id = id;
        e.time = clock_.now_ms();
        if (std::error_code ec = emit(std::move(e))) {
            return ec;
        }
        ++stats_.completed;
        return {};
    }
    if (before.transitions >= def.max_transitions) {
        return begin_compensation(before, def, before.current, FailureCause::transition_limit, "");
    }
    const std::uint32_t index = before.current;
    const SagaStep& step = def.steps[index];
    const IdempotencyKey key = key_for(before, index, false, before.steps[index].executions + 1);

    SagaEvent started;
    started.type = EventType::step_started;
    started.saga_id = id;
    started.time = clock_.now_ms();
    started.step = index;
    started.attempt = before.attempt + 1;
    started.idempotency_key = key.hex();
    if (std::error_code ec = emit(std::move(started))) {
        return ec;
    }
    ++stats_.action_attempts;

    const SagaInstance running = sagas_.at(id);
    const StepContext context{
        .saga_id = id,
        .step = step.name,
        .step_index = index,
        .attempt = running.attempt,
        .compensating = false,
        .data = running.data,
        .key = key,
        .idempotency_key = key.hex(),
    };
    // The attempt is durable; a crash here leaves an in-flight attempt that never ran.
    if (std::error_code ec = chaos::fail_point("saga.action.before")) {
        failure_ = ec;  // an injected error here fail-stops the engine like a lost log
        return ec;
    }
    StepOutcome outcome = invoke(step.action, context);
    // The effect happened (or not) but its result is not recorded: the at-least-once window.
    if (std::error_code ec = chaos::fail_point("saga.action.after")) {
        failure_ = ec;  // an injected error here fail-stops the engine like a lost log
        return ec;
    }

    switch (outcome.kind) {
        case StepOutcome::Kind::success: {
            std::uint32_t next = kNoStep;
            if (outcome.next == StepOutcome::Next::sequential) {
                next = index + 1 < def.steps.size() ? index + 1 : kNoStep;
            } else if (outcome.next == StepOutcome::Next::named) {
                const std::optional<std::uint32_t> target = def.index_of(outcome.next_step);
                if (!target) {
                    ++stats_.action_failures;
                    return begin_compensation(running, def, index, FailureCause::unknown_next_step,
                                              std::move(outcome.next_step));
                }
                next = *target;
            }
            SagaEvent done;
            done.type = EventType::step_succeeded;
            done.saga_id = id;
            done.time = clock_.now_ms();
            done.step = index;
            done.next = next;
            done.data = std::move(outcome.writes);
            if (std::error_code ec = emit(std::move(done))) {
                return ec;
            }
            if (next != kNoStep) {
                return {};
            }
            SagaEvent completed;
            completed.type = EventType::saga_completed;
            completed.saga_id = id;
            completed.time = clock_.now_ms();
            if (std::error_code ec = emit(std::move(completed))) {
                return ec;
            }
            ++stats_.completed;
            return {};
        }
        case StepOutcome::Kind::retry:
            return forward_failure(running, def, std::move(outcome.error), Failure::transient);
        case StepOutcome::Kind::fail:
            return forward_failure(running, def, std::move(outcome.error), Failure::permanent);
        case StepOutcome::Kind::suspend: {
            SagaEvent parked;
            parked.type = EventType::step_suspended;
            parked.saga_id = id;
            parked.time = clock_.now_ms();
            parked.step = index;
            parked.attempt = running.attempt;
            parked.text = std::move(outcome.error);
            // Never in the past, so a suspension cannot spin within one poll.
            parked.retry_at = std::max(outcome.resume_at, parked.time + 1);
            ++stats_.suspensions;
            return emit(std::move(parked));
        }
    }
    return SagaErrc::invalid_state;
}

bool SagaEngine::may_retry(const SagaInstance& saga, const RetryPolicy& policy, std::uint32_t max_interruptions,
                           Failure kind) noexcept {
    switch (kind) {
        case Failure::permanent: return false;
        // This interruption is not yet counted in saga.interruptions.
        case Failure::interrupted: return saga.interruptions < max_interruptions;
        // Interrupted attempts do not use up the business retry budget.
        case Failure::transient: return saga.attempt - saga.interruptions < policy.max_attempts;
    }
    return false;
}

std::error_code SagaEngine::forward_failure(const SagaInstance& saga, const SagaDefinition& def, std::string error,
                                            Failure kind) {
    ++stats_.action_failures;
    const std::uint32_t index = saga.current;
    const SagaStep& step = def.steps[index];
    if (may_retry(saga, step.retry, step.max_interruptions, kind)) {
        const std::uint64_t now = clock_.now_ms();
        SagaEvent e;
        e.type = EventType::step_attempt_failed;
        e.saga_id = saga.id;
        e.time = now;
        e.step = index;
        e.attempt = saga.attempt;
        e.interrupted = kind == Failure::interrupted;
        e.text = std::move(error);
        e.retry_at = saturating_add(now, backoff_delay(step.retry, saga.attempt, backoff_seed(saga.id, index, false)));
        return emit(std::move(e));
    }
    const FailureCause cause = kind == Failure::permanent     ? FailureCause::fatal
                               : kind == Failure::transient   ? FailureCause::retries_exhausted
                                                              : FailureCause::interruptions_exhausted;
    return begin_compensation(saga, def, index, cause, std::move(error));
}

std::error_code SagaEngine::begin_compensation(const SagaInstance& saga, const SagaDefinition& def,
                                               std::uint32_t failed_step, FailureCause cause, std::string detail) {
    std::vector<std::uint32_t> queue;
    if (failed_step != kNoStep && def.steps[failed_step].compensate_on_failure && def.steps[failed_step].compensation) {
        queue.push_back(failed_step);
    }
    for (auto it = saga.completed.rbegin(); it != saga.completed.rend(); ++it) {
        if (def.steps[*it].compensation) {
            queue.push_back(*it);
        }
    }
    const bool nothing_to_undo = queue.empty();
    SagaEvent e;
    e.type = EventType::compensation_started;
    e.saga_id = saga.id;
    e.time = clock_.now_ms();
    e.step = failed_step;
    e.text = compensation_reason(saga, def, failed_step, cause, detail);
    e.cause = cause;
    e.detail = std::move(detail);
    e.queue = std::move(queue);
    if (std::error_code ec = emit(std::move(e))) {
        return ec;
    }
    if (!nothing_to_undo) {
        return {};
    }
    SagaEvent done;
    done.type = EventType::saga_compensated;
    done.saga_id = saga.id;
    done.time = clock_.now_ms();
    if (std::error_code ec = emit(std::move(done))) {
        return ec;
    }
    ++stats_.compensated;
    return {};
}

std::error_code SagaEngine::run_compensation(const std::string& id, const SagaDefinition& def) {
    const SagaInstance before = sagas_.at(id);
    if (before.compensation_queue.empty()) {
        SagaEvent done;
        done.type = EventType::saga_compensated;
        done.saga_id = id;
        done.time = clock_.now_ms();
        if (std::error_code ec = emit(std::move(done))) {
            return ec;
        }
        ++stats_.compensated;
        return {};
    }
    const std::uint32_t index = before.compensation_queue.front();
    const SagaStep& step = def.steps[index];
    const IdempotencyKey key = key_for(before, index, true, before.steps[index].compensations + 1);

    SagaEvent started;
    started.type = EventType::compensation_attempt_started;
    started.saga_id = id;
    started.time = clock_.now_ms();
    started.step = index;
    started.attempt = before.attempt + 1;
    started.idempotency_key = key.hex();
    if (std::error_code ec = emit(std::move(started))) {
        return ec;
    }
    ++stats_.compensation_attempts;

    const SagaInstance running = sagas_.at(id);
    StepOutcome outcome = StepOutcome::ok();
    if (std::error_code ec = chaos::fail_point("saga.compensation.before")) {
        failure_ = ec;  // an injected error here fail-stops the engine like a lost log
        return ec;
    }
    if (step.compensation) {
        const StepContext context{
            .saga_id = id,
            .step = step.name,
            .step_index = index,
            .attempt = running.attempt,
            .compensating = true,
            .data = running.data,
            .key = key,
            .idempotency_key = key.hex(),
        };
        outcome = invoke(step.compensation, context);
    }
    if (std::error_code ec = chaos::fail_point("saga.compensation.after")) {
        failure_ = ec;  // an injected error here fail-stops the engine like a lost log
        return ec;
    }

    switch (outcome.kind) {
        case StepOutcome::Kind::success: {
            SagaEvent done;
            done.type = EventType::step_compensated;
            done.saga_id = id;
            done.time = clock_.now_ms();
            done.step = index;
            done.data = std::move(outcome.writes);
            if (std::error_code ec = emit(std::move(done))) {
                return ec;
            }
            if (!sagas_.at(id).compensation_queue.empty()) {
                return {};
            }
            SagaEvent compensated;
            compensated.type = EventType::saga_compensated;
            compensated.saga_id = id;
            compensated.time = clock_.now_ms();
            if (std::error_code ec = emit(std::move(compensated))) {
                return ec;
            }
            ++stats_.compensated;
            return {};
        }
        case StepOutcome::Kind::retry:
            return compensation_failure(running, def, std::move(outcome.error), Failure::transient);
        case StepOutcome::Kind::fail:
            return compensation_failure(running, def, std::move(outcome.error), Failure::permanent);
        case StepOutcome::Kind::suspend:
            // Undo work cannot wait on outsiders: treat it as a transient failure.
            return compensation_failure(running, def, "compensation may not suspend: " + outcome.error,
                                        Failure::transient);
    }
    return SagaErrc::invalid_state;
}

std::error_code SagaEngine::compensation_failure(const SagaInstance& saga, const SagaDefinition& def, std::string error,
                                                 Failure kind) {
    ++stats_.compensation_failures;
    const std::uint32_t index = saga.compensation_queue.front();
    const SagaStep& step = def.steps[index];
    const RetryPolicy& policy = step.compensation_retry;
    const std::uint64_t now = clock_.now_ms();
    if (may_retry(saga, policy, step.max_interruptions, kind)) {
        SagaEvent e;
        e.type = EventType::compensation_attempt_failed;
        e.saga_id = saga.id;
        e.time = now;
        e.step = index;
        e.attempt = saga.attempt;
        e.interrupted = kind == Failure::interrupted;
        e.text = std::move(error);
        e.retry_at = saturating_add(now, backoff_delay(policy, saga.attempt, backoff_seed(saga.id, index, true)));
        return emit(std::move(e));
    }
    SagaEvent e;
    e.type = EventType::saga_stuck;
    e.saga_id = saga.id;
    e.time = now;
    e.step = index;
    e.attempt = saga.attempt;
    e.interrupted = kind == Failure::interrupted;
    e.cause = kind == Failure::permanent     ? FailureCause::fatal
              : kind == Failure::transient   ? FailureCause::retries_exhausted
                                             : FailureCause::interruptions_exhausted;
    e.detail = error;
    e.text = std::move(error);
    if (std::error_code ec = emit(std::move(e))) {
        return ec;
    }
    ++stats_.stuck;
    return {};
}

}  // namespace blackbox::saga
