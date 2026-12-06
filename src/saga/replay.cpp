#include "blackbox/saga/replay.hpp"

#include "blackbox/chaos/fail_point.hpp"
#include "blackbox/saga/engine.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <limits>
#include <memory>
#include <utility>

namespace blackbox::saga {

namespace {

/// Everything the scripted steps, the clock and the observer share during one replay.
struct ReplayState {
    std::span<const SagaEvent> history;
    std::size_t cursor{0};
    bool crash{false};  ///< A step asked to re-enact the recorded crash.
    bool ended{false};  ///< The engine went past the end of the history.
    std::optional<ReplayDivergence> divergence;
    SagaInstance state;
    storage::lsm::MemoryFileSystem fs;

    [[nodiscard]] const SagaEvent* next() const { return cursor < history.size() ? &history[cursor] : nullptr; }
    /// Stops the replay engine: every later write fails, as if the process had died.
    void halt() { fs.set_write_budget(0); }
    void diverge(std::optional<SagaEvent> actual, std::string reason) {
        if (divergence) {
            return;
        }
        ReplayDivergence d;
        d.index = cursor;
        if (const SagaEvent* expected = next()) {
            d.expected = *expected;
        }
        d.actual = std::move(actual);
        d.reason = std::move(reason);
        divergence = std::move(d);
        halt();
    }
};

/// Reports each recorded event's time, so every event the engine builds carries the time the
/// original engine gave it (and retry times computed from it match too).
class ReplayClock final : public Clock {
public:
    explicit ReplayClock(const ReplayState& state) noexcept : state_(state) {}
    [[nodiscard]] std::uint64_t now_ms() override {
        if (const SagaEvent* e = state_.next()) {
            return e->time;
        }
        return state_.history.empty() ? 0 : state_.history.back().time;
    }

private:
    const ReplayState& state_;
};

StepOutcome crash(ReplayState& st) {
    st.crash = true;
    st.halt();
    return StepOutcome::ok();  // never recorded: the halted engine cannot write it
}

StepOutcome from_cause(ReplayState& st, const SagaEvent& e) {
    switch (e.cause) {
        case FailureCause::retries_exhausted: return StepOutcome::retryable(e.detail);
        case FailureCause::interruptions_exhausted: return crash(st);
        case FailureCause::unknown_next_step: return StepOutcome::go_to(e.detail);
        case FailureCause::fatal:
        case FailureCause::transition_limit:
        case FailureCause::cancelled:
        case FailureCause::none: break;
    }
    return StepOutcome::fatal(e.detail);  // a cause a step cannot produce shows up as a mismatch
}

/// What the action must have returned for the engine to record the next event.
StepOutcome scripted_action(ReplayState& st, const SagaDefinition& def) {
    const SagaEvent* e = st.next();
    if (e == nullptr) {
        st.ended = true;  // the history ends with this attempt in flight
        st.halt();
        return StepOutcome::ok();
    }
    switch (e->type) {
        case EventType::step_succeeded:
            if (e->next == kNoStep) {
                return StepOutcome::finish(e->data);
            }
            // An index the definition does not have becomes an unknown step: a mismatch.
            return StepOutcome::go_to(e->next < def.steps.size() ? def.steps[e->next].name : std::string(), e->data);
        case EventType::step_attempt_failed:
            return e->interrupted ? crash(st) : StepOutcome::retryable(e->text);
        case EventType::step_suspended: return StepOutcome::suspend(e->text, e->retry_at);
        case EventType::compensation_started: return from_cause(st, *e);
        default: return StepOutcome::ok();  // anything else cannot follow an attempt: a mismatch
    }
}

StepOutcome scripted_compensation(ReplayState& st) {
    const SagaEvent* e = st.next();
    if (e == nullptr) {
        st.ended = true;
        st.halt();
        return StepOutcome::ok();
    }
    switch (e->type) {
        case EventType::step_compensated: return StepOutcome::ok(e->data);
        case EventType::compensation_attempt_failed:
            return e->interrupted ? crash(st) : StepOutcome::retryable(e->text);
        case EventType::saga_stuck: return from_cause(st, *e);
        default: return StepOutcome::ok();
    }
}

}  // namespace

std::error_code verify_replay(const SagaDefinition& definition, std::span<const SagaEvent> history,
                              std::span<const std::byte> key_secret, ReplayReport& report) {
    report = ReplayReport{};
    // Replay is a pure check on a private in-memory engine: the calling process's armed fail
    // points must neither fire inside it nor count its hits.
    const chaos::FailPointScope no_fail_points(nullptr);
    if (history.empty() || history.front().type != EventType::saga_started) {
        return SagaErrc::invalid_argument;
    }
    if (history.front().definition != definition.name) {
        return SagaErrc::definition_mismatch;
    }
    if (std::error_code ec = definition.validate()) {
        return ec;
    }

    ReplayState st;
    st.history = history;

    // The same definition, with every action and compensation replaced by the recorded outcome.
    SagaDefinition scripted = definition;
    for (SagaStep& step : scripted.steps) {
        step.action = [&st, &definition](const StepContext&) { return scripted_action(st, definition); };
        if (step.compensation) {
            step.compensation = [&st](const StepContext&) { return scripted_compensation(st); };
        }
    }
    SagaRegistry registry;
    if (std::error_code ec = registry.add(std::move(scripted))) {
        return ec;
    }

    ReplayClock clock(st);
    SagaEngineOptions options;
    options.log.checkpoint_bytes = std::numeric_limits<std::uint64_t>::max();
    options.key_secret.assign(key_secret.begin(), key_secret.end());
    options.keep_history = false;
    options.verify_on_open = false;
    options.on_event = [&st](const SagaEvent& actual, const SagaInstance& instance) {
        if (st.divergence || st.ended) {
            return;
        }
        const SagaEvent* expected = st.next();
        if (expected == nullptr) {
            st.ended = true;  // the original simply had not got this far
            st.halt();
            return;
        }
        if (actual != *expected) {
            st.diverge(actual, "the engine produced a different event");
            return;
        }
        st.state = instance;
        ++st.cursor;
    };

    std::unique_ptr<SagaEngine> engine;
    if (std::error_code ec = SagaEngine::open(st.fs, registry, clock, options, engine)) {
        return ec;
    }
    const std::string& id = history.front().saga_id;
    while (st.next() != nullptr && !st.divergence && !st.ended) {
        const std::size_t before = st.cursor;
        const SagaEvent& next = *st.next();
        std::error_code ec;
        if (next.type == EventType::saga_started) {
            ec = engine->start(id, next.definition, next.data);
        } else if (next.type == EventType::compensation_started && next.cause == FailureCause::cancelled) {
            ec = engine->cancel(id, next.detail);
        } else if (next.type == EventType::saga_resumed) {
            ec = engine->resume(id);
        } else if (next.type == EventType::saga_signalled) {
            ec = engine->signal(id);
        } else {
            ec = engine->poll();
        }
        if (st.crash) {
            // Re-enact the recorded crash: restart on what the halted engine made durable.
            st.crash = false;
            ++report.crashes_replayed;
            st.fs.set_write_budget(-1);
            engine.reset();
            if (std::error_code restart = SagaEngine::open(st.fs, registry, clock, options, engine)) {
                if (!st.divergence && !st.ended) {
                    st.diverge(std::nullopt, "the replay engine could not restart: " + restart.message());
                }
                break;
            }
            continue;
        }
        if (st.divergence || st.ended) {
            break;
        }
        if (ec) {
            st.diverge(std::nullopt, "the engine refused to continue: " + ec.message());
            break;
        }
        if (st.cursor == before) {
            st.diverge(std::nullopt, "the engine produced no event where the history has one");
            break;
        }
    }

    report.matched = st.cursor;
    report.state = std::move(st.state);
    if (st.divergence) {
        report.divergence = std::move(st.divergence);
        return SagaErrc::nondeterministic;
    }
    report.deterministic = true;
    return {};
}

}  // namespace blackbox::saga
