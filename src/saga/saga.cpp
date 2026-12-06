#include "blackbox/saga/saga.hpp"

#include "codec.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <utility>

namespace blackbox::saga {

namespace {

class SagaCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override { return "blackbox.saga"; }
    [[nodiscard]] std::string message(int value) const override {
        switch (static_cast<SagaErrc>(value)) {
            case SagaErrc::invalid_argument: return "invalid argument";
            case SagaErrc::invalid_definition: return "invalid saga definition";
            case SagaErrc::duplicate_definition: return "a saga definition with this name is already registered";
            case SagaErrc::unknown_definition: return "no saga definition with this name";
            case SagaErrc::definition_mismatch: return "the saga definition does not match the recorded saga";
            case SagaErrc::duplicate_saga: return "a saga with this id already exists";
            case SagaErrc::saga_not_found: return "no saga with this id";
            case SagaErrc::invalid_state: return "the saga's state does not allow this";
            case SagaErrc::log_corrupt: return "the saga log is corrupt";
            case SagaErrc::busy: return "the saga engine was re-entered from a step";
            case SagaErrc::nondeterministic: return "replaying the saga history against its definition diverged";
            case SagaErrc::idempotency_conflict: return "the idempotency key was reused with a different request";
        }
        return "unknown saga error";
    }
};

std::uint64_t splitmix64(std::uint64_t x) noexcept {
    x += 0x9E37'79B9'7F4A'7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58'476D'1CE4'E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D0'49BB'1331'11EBull;
    return x ^ (x >> 31);
}

void merge(SagaData& data, const SagaData& writes) {
    for (const auto& [key, value] : writes) {
        data.insert_or_assign(key, value);
    }
}

bool valid_step(const SagaInstance& s, std::uint32_t step) noexcept { return step < s.steps.size(); }

}  // namespace

const std::error_category& saga_category() noexcept {
    static const SagaCategory category;
    return category;
}

std::error_code make_error_code(SagaErrc code) noexcept { return {static_cast<int>(code), saga_category()}; }

std::uint64_t SystemClock::now_ms() {
    const auto since = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(since).count());
}

// --- Retry --------------------------------------------------------------------------------

bool RetryPolicy::valid() const noexcept {
    return max_attempts >= 1 && std::isfinite(multiplier) && multiplier >= 1.0 && initial_backoff_ms <= max_backoff_ms &&
           std::isfinite(jitter) && jitter >= 0.0 && jitter <= 1.0;
}

std::uint64_t backoff_delay(const RetryPolicy& policy, std::uint32_t failed_attempt, std::uint64_t seed) noexcept {
    const std::uint32_t k = std::max<std::uint32_t>(failed_attempt, 1);
    const double cap = static_cast<double>(policy.max_backoff_ms);
    double delay = static_cast<double>(policy.initial_backoff_ms) * std::pow(policy.multiplier, static_cast<double>(k - 1));
    if (!(delay < cap)) {  // also catches overflow to infinity
        delay = cap;
    }
    if (policy.jitter > 0.0) {
        const std::uint64_t r = splitmix64(seed ^ splitmix64(k));
        const double u = static_cast<double>(r >> 11) * 0x1.0p-53;  // [0, 1)
        delay *= 1.0 - policy.jitter * u;
    }
    return delay <= 0.0 ? 0 : static_cast<std::uint64_t>(delay);
}

// --- Outcomes and definitions ---------------------------------------------------------------

StepOutcome StepOutcome::ok(SagaData writes) {
    StepOutcome o;
    o.writes = std::move(writes);
    return o;
}

StepOutcome StepOutcome::go_to(std::string step, SagaData writes) {
    StepOutcome o;
    o.writes = std::move(writes);
    o.next = Next::named;
    o.next_step = std::move(step);
    return o;
}

StepOutcome StepOutcome::finish(SagaData writes) {
    StepOutcome o;
    o.writes = std::move(writes);
    o.next = Next::end;
    return o;
}

StepOutcome StepOutcome::retryable(std::string error) {
    StepOutcome o;
    o.kind = Kind::retry;
    o.error = std::move(error);
    return o;
}

StepOutcome StepOutcome::fatal(std::string error) {
    StepOutcome o;
    o.kind = Kind::fail;
    o.error = std::move(error);
    return o;
}

StepOutcome StepOutcome::suspend(std::string reason, std::uint64_t resume_at) {
    StepOutcome o;
    o.kind = Kind::suspend;
    o.error = std::move(reason);
    o.resume_at = resume_at;
    return o;
}

std::error_code SagaDefinition::validate() const {
    if (name.empty() || steps.empty() || steps.size() >= kNoStep || max_transitions == 0) {
        return SagaErrc::invalid_definition;
    }
    std::set<std::string_view> names;
    for (const SagaStep& step : steps) {
        if (step.name.empty() || !step.action || !step.retry.valid() || !step.compensation_retry.valid() ||
            !names.insert(step.name).second) {
            return SagaErrc::invalid_definition;
        }
    }
    return {};
}

std::optional<std::uint32_t> SagaDefinition::index_of(std::string_view step) const {
    for (std::size_t i = 0; i < steps.size(); ++i) {
        if (steps[i].name == step) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return std::nullopt;
}

std::error_code SagaRegistry::add(SagaDefinition definition) {
    if (std::error_code ec = definition.validate()) {
        return ec;
    }
    if (definitions_.contains(definition.name)) {
        return SagaErrc::duplicate_definition;
    }
    std::string name = definition.name;
    definitions_.emplace(std::move(name), std::move(definition));
    return {};
}

const SagaDefinition* SagaRegistry::find(std::string_view name) const {
    const auto it = definitions_.find(name);
    return it == definitions_.end() ? nullptr : &it->second;
}

// --- Names --------------------------------------------------------------------------------

bool is_terminal(SagaStatus status) noexcept {
    return status == SagaStatus::completed || status == SagaStatus::compensated;
}

std::string_view to_string(SagaStatus status) noexcept {
    switch (status) {
        case SagaStatus::running: return "running";
        case SagaStatus::compensating: return "compensating";
        case SagaStatus::completed: return "completed";
        case SagaStatus::compensated: return "compensated";
        case SagaStatus::stuck: return "stuck";
    }
    return "unknown";
}

std::string_view to_string(StepStatus status) noexcept {
    switch (status) {
        case StepStatus::pending: return "pending";
        case StepStatus::running: return "running";
        case StepStatus::waiting_retry: return "waiting_retry";
        case StepStatus::succeeded: return "succeeded";
        case StepStatus::failed: return "failed";
        case StepStatus::compensating: return "compensating";
        case StepStatus::compensated: return "compensated";
        case StepStatus::compensation_failed: return "compensation_failed";
        case StepStatus::suspended: return "suspended";
    }
    return "unknown";
}

std::string_view to_string(FailureCause cause) noexcept {
    switch (cause) {
        case FailureCause::none: return "none";
        case FailureCause::fatal: return "fatal";
        case FailureCause::retries_exhausted: return "retries_exhausted";
        case FailureCause::interruptions_exhausted: return "interruptions_exhausted";
        case FailureCause::transition_limit: return "transition_limit";
        case FailureCause::unknown_next_step: return "unknown_next_step";
        case FailureCause::cancelled: return "cancelled";
    }
    return "unknown";
}

std::string_view to_string(EventType type) noexcept {
    switch (type) {
        case EventType::saga_started: return "saga_started";
        case EventType::step_started: return "step_started";
        case EventType::step_succeeded: return "step_succeeded";
        case EventType::step_attempt_failed: return "step_attempt_failed";
        case EventType::compensation_started: return "compensation_started";
        case EventType::compensation_attempt_started: return "compensation_attempt_started";
        case EventType::step_compensated: return "step_compensated";
        case EventType::compensation_attempt_failed: return "compensation_attempt_failed";
        case EventType::saga_completed: return "saga_completed";
        case EventType::saga_compensated: return "saga_compensated";
        case EventType::saga_stuck: return "saga_stuck";
        case EventType::saga_resumed: return "saga_resumed";
        case EventType::step_suspended: return "step_suspended";
        case EventType::saga_signalled: return "saga_signalled";
    }
    return "unknown";
}

// --- Reducer ------------------------------------------------------------------------------

std::error_code apply_event(SagaInstance& s, const SagaEvent& e) {
    const std::error_code bad = SagaErrc::invalid_state;
    if (e.type == EventType::saga_started) {
        if (s.version != 0 || e.saga_id.empty() || e.definition.empty() || e.step_count == 0 ||
            e.step_count >= kNoStep) {
            return bad;
        }
        s.id = e.saga_id;
        s.definition = e.definition;
        s.status = SagaStatus::running;
        s.data = e.data;
        s.current = 0;
        s.attempt = 0;
        s.interruptions = 0;
        s.in_flight = false;
        s.wake_at = e.time;
        s.steps.assign(e.step_count, StepState{});
        s.created_at = e.time;
    } else {
        if (s.version == 0 || e.saga_id != s.id) {
            return bad;
        }
        const bool front_ok = !s.compensation_queue.empty() && e.step == s.compensation_queue.front();
        switch (e.type) {
            case EventType::saga_started: return bad;  // handled above
            case EventType::step_started: {
                if (s.status != SagaStatus::running || s.in_flight || e.step != s.current || !valid_step(s, e.step) ||
                    e.attempt != s.attempt + 1) {
                    return bad;
                }
                s.in_flight = true;
                s.attempt = e.attempt;
                StepState& st = s.steps[e.step];
                st.status = StepStatus::running;
                ++st.attempts;
                break;
            }
            case EventType::step_succeeded: {
                if (s.status != SagaStatus::running || !s.in_flight || e.step != s.current ||
                    (e.next != kNoStep && !valid_step(s, e.next))) {
                    return bad;
                }
                merge(s.data, e.data);
                StepState& st = s.steps[e.step];
                st.status = StepStatus::succeeded;
                st.last_error.clear();
                ++st.executions;
                s.completed.push_back(e.step);
                ++s.transitions;
                s.attempt = 0;
                s.interruptions = 0;
                s.in_flight = false;
                s.current = e.next;
                s.wake_at = e.time;
                break;
            }
            case EventType::step_attempt_failed: {
                if (s.status != SagaStatus::running || !s.in_flight || e.step != s.current || e.attempt != s.attempt) {
                    return bad;
                }
                StepState& st = s.steps[e.step];
                st.status = StepStatus::waiting_retry;
                st.last_error = e.text;
                s.interruptions += e.interrupted ? 1 : 0;
                s.in_flight = false;
                s.wake_at = e.retry_at;
                break;
            }
            case EventType::compensation_started: {
                if (s.status != SagaStatus::running || (e.step != kNoStep && e.step != s.current)) {
                    return bad;
                }
                for (const std::uint32_t q : e.queue) {
                    if (!valid_step(s, q)) {
                        return bad;
                    }
                }
                if (e.step != kNoStep) {
                    StepState& st = s.steps[e.step];
                    st.status = StepStatus::failed;
                    st.last_error = e.text;
                }
                s.status = SagaStatus::compensating;
                s.failure = e.text;
                s.compensation_queue = e.queue;
                s.attempt = 0;
                s.interruptions = 0;
                s.in_flight = false;
                s.wake_at = e.time;
                break;
            }
            case EventType::compensation_attempt_started: {
                if (s.status != SagaStatus::compensating || s.in_flight || !front_ok || e.attempt != s.attempt + 1) {
                    return bad;
                }
                s.in_flight = true;
                s.attempt = e.attempt;
                StepState& st = s.steps[e.step];
                st.status = StepStatus::compensating;
                ++st.compensation_attempts;
                break;
            }
            case EventType::step_compensated: {
                if (s.status != SagaStatus::compensating || !s.in_flight || !front_ok) {
                    return bad;
                }
                merge(s.data, e.data);
                StepState& st = s.steps[e.step];
                st.status = StepStatus::compensated;
                st.last_error.clear();
                ++st.compensations;
                s.compensation_queue.erase(s.compensation_queue.begin());
                s.attempt = 0;
                s.interruptions = 0;
                s.in_flight = false;
                s.wake_at = e.time;
                break;
            }
            case EventType::compensation_attempt_failed: {
                if (s.status != SagaStatus::compensating || !s.in_flight || !front_ok || e.attempt != s.attempt) {
                    return bad;
                }
                s.steps[e.step].last_error = e.text;
                s.interruptions += e.interrupted ? 1 : 0;
                s.in_flight = false;
                s.wake_at = e.retry_at;
                break;
            }
            case EventType::saga_completed: {
                if (s.status != SagaStatus::running || s.in_flight || s.current != kNoStep) {
                    return bad;
                }
                s.status = SagaStatus::completed;
                s.wake_at = 0;
                break;
            }
            case EventType::saga_compensated: {
                if (s.status != SagaStatus::compensating || s.in_flight || !s.compensation_queue.empty()) {
                    return bad;
                }
                s.status = SagaStatus::compensated;
                s.wake_at = 0;
                break;
            }
            case EventType::saga_stuck: {
                if (s.status != SagaStatus::compensating || !s.in_flight || !front_ok || e.attempt != s.attempt) {
                    return bad;
                }
                StepState& st = s.steps[e.step];
                st.status = StepStatus::compensation_failed;
                st.last_error = e.text;
                s.status = SagaStatus::stuck;
                s.interruptions += e.interrupted ? 1 : 0;
                s.in_flight = false;
                s.wake_at = 0;
                break;
            }
            case EventType::step_suspended: {
                if (s.status != SagaStatus::running || !s.in_flight || e.step != s.current || e.attempt != s.attempt ||
                    e.attempt == 0) {
                    return bad;
                }
                // A suspension is not an attempt: give the attempt back to the retry budget.
                StepState& st = s.steps[e.step];
                st.status = StepStatus::suspended;
                st.last_error = e.text;
                --st.attempts;
                --s.attempt;
                s.in_flight = false;
                s.wake_at = e.retry_at;
                break;
            }
            case EventType::saga_signalled: {
                if (s.status != SagaStatus::running || s.in_flight || !valid_step(s, s.current) ||
                    s.steps[s.current].status != StepStatus::suspended) {
                    return bad;
                }
                s.wake_at = e.time;
                break;
            }
            case EventType::saga_resumed: {
                if (s.status != SagaStatus::stuck || s.compensation_queue.empty()) {
                    return bad;
                }
                s.steps[s.compensation_queue.front()].status = StepStatus::compensating;
                s.status = SagaStatus::compensating;
                s.attempt = 0;
                s.interruptions = 0;
                s.wake_at = e.time;
                break;
            }
            default: return bad;
        }
    }
    s.updated_at = e.time;
    ++s.version;
    return {};
}

std::error_code replay(std::span<const SagaEvent> events, SagaInstance& out) {
    SagaInstance s;
    for (const SagaEvent& e : events) {
        if (std::error_code ec = apply_event(s, e)) {
            return ec;
        }
    }
    out = std::move(s);
    return {};
}

// --- Codecs -------------------------------------------------------------------------------

void encode_event(const SagaEvent& e, std::vector<std::byte>& out) {
    detail::ByteWriter w(out);
    w.u8(static_cast<std::uint8_t>(e.type));
    w.str(e.saga_id);
    w.u64(e.time);
    w.u32(e.step);
    w.u32(e.attempt);
    w.u32(e.next);
    w.u32(e.step_count);
    w.u64(e.retry_at);
    w.u8(e.interrupted ? 1 : 0);
    w.u8(static_cast<std::uint8_t>(e.cause));
    w.str(e.definition);
    w.str(e.text);
    w.str(e.detail);
    w.str(e.idempotency_key);
    w.data(e.data);
    w.indices(e.queue);
}

bool decode_event(std::span<const std::byte>& in, SagaEvent& out) {
    detail::ByteReader r(in);
    SagaEvent e;
    const std::uint8_t type = r.u8();
    if (type == 0 || type > kMaxEventType) {
        return false;
    }
    e.type = static_cast<EventType>(type);
    if (!r.str(e.saga_id)) {
        return false;
    }
    e.time = r.u64();
    e.step = r.u32();
    e.attempt = r.u32();
    e.next = r.u32();
    e.step_count = r.u32();
    e.retry_at = r.u64();
    const std::uint8_t interrupted = r.u8();
    if (interrupted > 1) {
        return false;
    }
    e.interrupted = interrupted == 1;
    const std::uint8_t cause = r.u8();
    if (cause > kMaxFailureCause) {
        return false;
    }
    e.cause = static_cast<FailureCause>(cause);
    if (!r.str(e.definition) || !r.str(e.text) || !r.str(e.detail) || !r.str(e.idempotency_key) || !r.data(e.data) ||
        !r.indices(e.queue)) {
        return false;
    }
    in = in.subspan(r.position());
    out = std::move(e);
    return true;
}

void encode_instance(const SagaInstance& s, std::vector<std::byte>& out) {
    detail::ByteWriter w(out);
    w.str(s.id);
    w.str(s.definition);
    w.u8(static_cast<std::uint8_t>(s.status));
    w.data(s.data);
    w.u32(s.current);
    w.u32(s.attempt);
    w.u32(s.interruptions);
    w.u8(s.in_flight ? 1 : 0);
    w.u64(s.wake_at);
    w.u64(s.transitions);
    w.indices(s.completed);
    w.indices(s.compensation_queue);
    w.u32(static_cast<std::uint32_t>(s.steps.size()));
    for (const StepState& st : s.steps) {
        w.u8(static_cast<std::uint8_t>(st.status));
        w.u32(st.attempts);
        w.u32(st.compensation_attempts);
        w.u32(st.executions);
        w.u32(st.compensations);
        w.str(st.last_error);
    }
    w.str(s.failure);
    w.u64(s.created_at);
    w.u64(s.updated_at);
    w.u64(s.version);
}

bool decode_instance(std::span<const std::byte>& in, SagaInstance& out) {
    detail::ByteReader r(in);
    SagaInstance s;
    if (!r.str(s.id) || !r.str(s.definition)) {
        return false;
    }
    const std::uint8_t status = r.u8();
    if (status > static_cast<std::uint8_t>(SagaStatus::stuck) || !r.data(s.data)) {
        return false;
    }
    s.status = static_cast<SagaStatus>(status);
    s.current = r.u32();
    s.attempt = r.u32();
    s.interruptions = r.u32();
    const std::uint8_t in_flight = r.u8();
    if (in_flight > 1) {
        return false;
    }
    s.in_flight = in_flight == 1;
    s.wake_at = r.u64();
    s.transitions = r.u64();
    if (!r.indices(s.completed) || !r.indices(s.compensation_queue)) {
        return false;
    }
    const std::uint32_t count = r.u32();
    // Each encoded StepState takes at least 21 bytes.
    if (!r.ok() || count == 0 || count >= kNoStep || count > r.remaining() / 21) {
        return false;
    }
    s.steps.resize(count);
    for (StepState& st : s.steps) {
        const std::uint8_t step_status = r.u8();
        if (step_status > static_cast<std::uint8_t>(StepStatus::suspended)) {
            return false;
        }
        st.status = static_cast<StepStatus>(step_status);
        st.attempts = r.u32();
        st.compensation_attempts = r.u32();
        st.executions = r.u32();
        st.compensations = r.u32();
        if (!r.str(st.last_error)) {
            return false;
        }
    }
    if (!r.str(s.failure)) {
        return false;
    }
    s.created_at = r.u64();
    s.updated_at = r.u64();
    s.version = r.u64();
    if (!r.ok() || s.id.empty() || s.version == 0 || s.interruptions > s.attempt) {
        return false;
    }
    const auto in_range = [&](std::uint32_t i) { return i < count; };
    if ((s.current != kNoStep && !in_range(s.current)) || !std::all_of(s.completed.begin(), s.completed.end(), in_range) ||
        !std::all_of(s.compensation_queue.begin(), s.compensation_queue.end(), in_range)) {
        return false;
    }
    in = in.subspan(r.position());
    out = std::move(s);
    return true;
}

}  // namespace blackbox::saga
