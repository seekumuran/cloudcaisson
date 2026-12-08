// bb-saga core: retry backoff math, definition validation, the event reducer and the codecs.

#include "blackbox/saga/saga.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <random>
#include <utility>
#include <vector>

namespace blackbox::saga {
namespace {

SagaEvent ev(EventType type, std::uint64_t time = 0) {
    SagaEvent e;
    e.type = type;
    e.saga_id = "s1";
    e.time = time;
    return e;
}

SagaEvent started(std::uint32_t steps = 3) {
    SagaEvent e = ev(EventType::saga_started, 10);
    e.definition = "def";
    e.step_count = steps;
    e.data = {{"in", "1"}};
    return e;
}

SagaEvent step_event(EventType type, std::uint32_t step, std::uint32_t attempt = 0, std::uint64_t time = 20) {
    SagaEvent e = ev(type, time);
    e.step = step;
    e.attempt = attempt;
    return e;
}

SagaEvent succeeded(std::uint32_t step, std::uint32_t next, SagaData writes = {}) {
    SagaEvent e = step_event(EventType::step_succeeded, step);
    e.next = next;
    e.data = std::move(writes);
    return e;
}

TEST(SagaBackoff, ExponentialAndCapped) {
    const RetryPolicy p{10, 100, 2.0, 1'000, 0.0};
    EXPECT_EQ(backoff_delay(p, 1, 0), 100u);
    EXPECT_EQ(backoff_delay(p, 2, 0), 200u);
    EXPECT_EQ(backoff_delay(p, 3, 0), 400u);
    EXPECT_EQ(backoff_delay(p, 4, 0), 800u);
    EXPECT_EQ(backoff_delay(p, 5, 0), 1'000u);  // capped
    EXPECT_EQ(backoff_delay(p, 4'000'000'000u, 0), 1'000u);  // pow overflows to infinity: still capped
    const RetryPolicy constant{5, 250, 1.0, 250, 0.0};
    EXPECT_EQ(backoff_delay(constant, 1, 0), 250u);
    EXPECT_EQ(backoff_delay(constant, 4, 0), 250u);
}

TEST(SagaBackoff, JitterIsBoundedAndDeterministic) {
    const RetryPolicy p{10, 1'000, 2.0, 100'000, 0.5};
    bool varied = false;
    for (std::uint64_t seed = 0; seed < 200; ++seed) {
        for (std::uint32_t k = 1; k <= 6; ++k) {
            const std::uint64_t base = std::min<std::uint64_t>(100'000, 1'000ull << (k - 1));
            const std::uint64_t d = backoff_delay(p, k, seed);
            EXPECT_LE(d, base);
            EXPECT_GE(d, base / 2);
            EXPECT_EQ(d, backoff_delay(p, k, seed));
            varied = varied || d != base;
        }
    }
    EXPECT_TRUE(varied);
}

TEST(SagaBackoff, PolicyValidation) {
    EXPECT_TRUE(RetryPolicy{}.valid());
    EXPECT_FALSE((RetryPolicy{0, 1, 2.0, 2, 0.0}.valid()));
    EXPECT_FALSE((RetryPolicy{1, 1, 0.5, 2, 0.0}.valid()));
    EXPECT_FALSE((RetryPolicy{1, 10, 2.0, 5, 0.0}.valid()));
    EXPECT_FALSE((RetryPolicy{1, 1, 2.0, 2, 1.5}.valid()));
    EXPECT_FALSE((RetryPolicy{1, 1, std::numeric_limits<double>::infinity(), 2, 0.0}.valid()));
}

TEST(SagaDefinitionTest, Validation) {
    const StepFn noop = [](const StepContext&) { return StepOutcome::ok(); };
    SagaDefinition d{"d", {{"a", noop, {}, {}, {}, false}, {"b", noop, {}, {}, {}, false}}, 10};
    EXPECT_FALSE(d.validate());
    EXPECT_EQ(d.index_of("b"), 1u);
    EXPECT_FALSE(d.index_of("z"));

    SagaDefinition dup = d;
    dup.steps[1].name = "a";
    EXPECT_EQ(dup.validate(), SagaErrc::invalid_definition);
    SagaDefinition no_action = d;
    no_action.steps[0].action = nullptr;
    EXPECT_EQ(no_action.validate(), SagaErrc::invalid_definition);
    SagaDefinition empty{"e", {}, 10};
    EXPECT_EQ(empty.validate(), SagaErrc::invalid_definition);
    SagaDefinition bad_policy = d;
    bad_policy.steps[0].retry.max_attempts = 0;
    EXPECT_EQ(bad_policy.validate(), SagaErrc::invalid_definition);

    SagaRegistry registry;
    EXPECT_FALSE(registry.add(d));
    EXPECT_EQ(registry.add(d), SagaErrc::duplicate_definition);
    EXPECT_EQ(registry.add(empty), SagaErrc::invalid_definition);
    ASSERT_NE(registry.find("d"), nullptr);
    EXPECT_EQ(registry.find("x"), nullptr);
    EXPECT_EQ(registry.size(), 1u);
}

TEST(SagaReducer, HappyPathWithBranchAndRetry) {
    std::vector<SagaEvent> events{
        started(),
        step_event(EventType::step_started, 0, 1),
        succeeded(0, 2, {{"a", "x"}}),  // jump over step 1
        step_event(EventType::step_started, 2, 1),
    };
    SagaEvent fail = step_event(EventType::step_attempt_failed, 2, 1, 30);
    fail.text = "boom";
    fail.retry_at = 500;
    events.push_back(fail);
    events.push_back(step_event(EventType::step_started, 2, 2, 500));
    events.push_back(succeeded(2, kNoStep, {{"a", "y"}, {"b", "z"}}));
    events.push_back(ev(EventType::saga_completed, 600));

    SagaInstance s;
    ASSERT_FALSE(replay(events, s));
    EXPECT_EQ(s.status, SagaStatus::completed);
    EXPECT_EQ(s.data, (SagaData{{"a", "y"}, {"b", "z"}, {"in", "1"}}));
    EXPECT_EQ(s.completed, (std::vector<std::uint32_t>{0, 2}));
    EXPECT_EQ(s.steps[1].status, StepStatus::pending);
    EXPECT_EQ(s.steps[2].attempts, 2u);
    EXPECT_EQ(s.steps[2].status, StepStatus::succeeded);
    EXPECT_TRUE(s.steps[2].last_error.empty());
    EXPECT_EQ(s.transitions, 2u);
    EXPECT_EQ(s.wake_at, 0u);
    EXPECT_EQ(s.version, events.size());
    EXPECT_EQ(s.created_at, 10u);
    EXPECT_EQ(s.updated_at, 600u);
}

TEST(SagaReducer, CompensationStuckResume) {
    std::vector<SagaEvent> events{started(), step_event(EventType::step_started, 0, 1), succeeded(0, 1),
                                  step_event(EventType::step_started, 1, 1)};
    SagaEvent comp = step_event(EventType::compensation_started, 1);
    comp.text = "fatal";
    comp.queue = {1, 0};
    events.push_back(comp);
    events.push_back(step_event(EventType::compensation_attempt_started, 1, 1));
    events.push_back(step_event(EventType::step_compensated, 1));
    events.push_back(step_event(EventType::compensation_attempt_started, 0, 1));
    SagaEvent stuck = step_event(EventType::saga_stuck, 0, 1);
    stuck.text = "cannot refund";
    events.push_back(stuck);

    SagaInstance s;
    ASSERT_FALSE(replay(events, s));
    EXPECT_EQ(s.status, SagaStatus::stuck);
    EXPECT_EQ(s.failure, "fatal");
    EXPECT_EQ(s.steps[1].status, StepStatus::compensated);
    EXPECT_EQ(s.steps[0].status, StepStatus::compensation_failed);
    EXPECT_EQ(s.steps[0].last_error, "cannot refund");
    EXPECT_EQ(s.compensation_queue, (std::vector<std::uint32_t>{0}));

    ASSERT_FALSE(apply_event(s, ev(EventType::saga_resumed, 900)));
    EXPECT_EQ(s.status, SagaStatus::compensating);
    EXPECT_EQ(s.attempt, 0u);
    EXPECT_EQ(s.wake_at, 900u);
    ASSERT_FALSE(apply_event(s, step_event(EventType::compensation_attempt_started, 0, 1)));
    ASSERT_FALSE(apply_event(s, step_event(EventType::step_compensated, 0)));
    ASSERT_FALSE(apply_event(s, ev(EventType::saga_compensated)));
    EXPECT_EQ(s.status, SagaStatus::compensated);
    EXPECT_EQ(s.steps[0].compensations, 1u);
}

TEST(SagaReducer, RejectsEventsThatDoNotFollow) {
    SagaInstance fresh;
    EXPECT_EQ(apply_event(fresh, step_event(EventType::step_started, 0, 1)), SagaErrc::invalid_state);

    SagaInstance s;
    ASSERT_FALSE(apply_event(s, started()));
    {
        SagaInstance t = s;
        EXPECT_TRUE(apply_event(t, started()));  // twice
    }
    {
        SagaInstance t = s;
        EXPECT_TRUE(apply_event(t, step_event(EventType::step_started, 1, 1)));  // wrong step
    }
    {
        SagaInstance t = s;
        EXPECT_TRUE(apply_event(t, step_event(EventType::step_started, 0, 2)));  // skipped attempt
    }
    {
        SagaInstance t = s;
        EXPECT_TRUE(apply_event(t, succeeded(0, 1)));  // no attempt in flight
    }
    {
        SagaInstance t = s;
        EXPECT_TRUE(apply_event(t, ev(EventType::saga_completed)));  // steps remain
    }
    {
        SagaInstance t = s;
        SagaEvent other = step_event(EventType::step_started, 0, 1);
        other.saga_id = "other";
        EXPECT_TRUE(apply_event(t, other));
    }
    {
        SagaInstance t = s;
        ASSERT_FALSE(apply_event(t, step_event(EventType::step_started, 0, 1)));
        EXPECT_TRUE(apply_event(t, succeeded(0, 7)));  // next out of range
    }
    {
        SagaInstance t = s;
        SagaEvent comp = step_event(EventType::compensation_started, kNoStep);
        comp.queue = {5};
        EXPECT_TRUE(apply_event(t, comp));  // queue entry out of range
    }
    {
        SagaInstance t = s;
        EXPECT_TRUE(apply_event(t, ev(EventType::saga_resumed)));  // not stuck
    }
}

TEST(SagaCodec, EventRoundTrip) {
    SagaEvent e = step_event(EventType::compensation_started, 2, 7, 123'456'789'012ull);
    e.next = 3;
    e.step_count = 9;
    e.retry_at = 0xFFFF'FFFF'FFFFull;
    e.definition = "def";
    e.text = std::string("bin\0ary", 7);
    e.data = {{"k1", "v1"}, {"", "empty key"}, {"k2", ""}};
    e.queue = {4, 3, 0};
    e.interrupted = true;
    std::vector<std::byte> bytes;
    encode_event(e, bytes);
    encode_event(started(), bytes);
    std::span<const std::byte> in(bytes);
    SagaEvent a;
    SagaEvent b;
    ASSERT_TRUE(decode_event(in, a));
    ASSERT_TRUE(decode_event(in, b));
    EXPECT_TRUE(in.empty());
    EXPECT_EQ(a, e);
    EXPECT_EQ(b, started());

    // Every truncation is rejected rather than misread.
    std::vector<std::byte> single;
    encode_event(e, single);
    for (std::size_t n = 0; n < single.size(); ++n) {
        std::span<const std::byte> cut(single.data(), n);
        SagaEvent x;
        EXPECT_FALSE(decode_event(cut, x)) << n;
    }
}

TEST(SagaCodec, InstanceRoundTripAndFuzz) {
    std::vector<SagaEvent> events{started(), step_event(EventType::step_started, 0, 1), succeeded(0, 1, {{"a", "b"}}),
                                  step_event(EventType::step_started, 1, 1)};
    SagaEvent f = step_event(EventType::step_attempt_failed, 1, 1);
    f.text = "err";
    f.retry_at = 77;
    events.push_back(f);
    SagaInstance s;
    ASSERT_FALSE(replay(events, s));
    std::vector<std::byte> bytes;
    encode_instance(s, bytes);
    std::span<const std::byte> in(bytes);
    SagaInstance back;
    ASSERT_TRUE(decode_instance(in, back));
    EXPECT_TRUE(in.empty());
    EXPECT_EQ(back, s);

    // Random corruption never crashes the decoder (ASan/UBSan check the reads).
    std::mt19937_64 rng(42);
    for (int i = 0; i < 2'000; ++i) {
        std::vector<std::byte> mutated = bytes;
        const int flips = 1 + static_cast<int>(rng() % 4);
        for (int j = 0; j < flips; ++j) {
            mutated[rng() % mutated.size()] = static_cast<std::byte>(rng() & 0xFFu);
        }
        mutated.resize(rng() % (mutated.size() + 1));
        std::span<const std::byte> m(mutated);
        SagaInstance x;
        static_cast<void>(decode_instance(m, x));
        std::span<const std::byte> m2(mutated);
        SagaEvent y;
        static_cast<void>(decode_event(m2, y));
    }
}

TEST(SagaNames, ToString) {
    EXPECT_EQ(to_string(SagaStatus::stuck), "stuck");
    EXPECT_EQ(to_string(StepStatus::waiting_retry), "waiting_retry");
    EXPECT_EQ(to_string(EventType::saga_resumed), "saga_resumed");
    EXPECT_TRUE(is_terminal(SagaStatus::completed));
    EXPECT_TRUE(is_terminal(SagaStatus::compensated));
    EXPECT_FALSE(is_terminal(SagaStatus::stuck));
    EXPECT_EQ(make_error_code(SagaErrc::busy).category().name(), std::string("blackbox.saga"));
    EXPECT_FALSE(make_error_code(SagaErrc::log_corrupt).message().empty());
}

}  // namespace
}  // namespace blackbox::saga
