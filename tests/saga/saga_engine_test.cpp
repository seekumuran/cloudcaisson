// bb-saga SagaEngine: execution, retries with backoff, compensation, state-machine branching,
// cancellation, stuck/resume, and durability across crashes at every write.

#include "saga/saga_test_util.hpp"

#include "blackbox/saga/engine.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace blackbox::saga {
namespace {

using storage::lsm::MemoryFileSystem;
using testing::Bank;
using testing::drive;
using testing::no_wait;

std::int64_t amount(const StepContext& c) { return std::stoll(c.data.at("amount")); }

/// debit(from) -> credit(to) -> notify. Each money step has a compensation.
/// Knobs: credit fails fatally when data["fail_credit"] == "fatal", or transiently for the
/// first `credit_flakes` attempts.
struct Transfer {
    Bank bank;
    int credit_flakes{0};
    int notify_calls{0};
    std::vector<std::string> trace;

    SagaDefinition definition() {
        SagaDefinition d;
        d.name = "transfer";
        d.steps.push_back(SagaStep{
            .name = "debit",
            .action =
                [this](const StepContext& c) {
                    trace.push_back("debit");
                    bank.apply(c.idempotency_key, c.data.at("from"), -amount(c));
                    return StepOutcome::ok({{"debited", "yes"}});
                },
            .compensation =
                [this](const StepContext& c) {
                    trace.push_back("undo-debit");
                    bank.apply(c.idempotency_key, c.data.at("from"), amount(c));
                    return StepOutcome::ok({{"debited", "refunded"}});
                },
            .retry = no_wait(3),
            .compensation_retry = no_wait(3),
            .compensate_on_failure = false,
        });
        d.steps.push_back(SagaStep{
            .name = "credit",
            .action =
                [this](const StepContext& c) {
                    trace.push_back("credit");
                    if (c.data.contains("fail_credit") && c.data.at("fail_credit") == "fatal") {
                        return StepOutcome::fatal("account closed");
                    }
                    if (credit_flakes > 0) {
                        --credit_flakes;
                        return StepOutcome::retryable("timeout");
                    }
                    bank.apply(c.idempotency_key, c.data.at("to"), amount(c));
                    return StepOutcome::ok();
                },
            .compensation =
                [this](const StepContext& c) {
                    trace.push_back("undo-credit");
                    bank.apply(c.idempotency_key, c.data.at("to"), -amount(c));
                    return StepOutcome::ok();
                },
            .retry = RetryPolicy{4, 100, 2.0, 10'000, 0.0},
            .compensation_retry = no_wait(3),
            .compensate_on_failure = false,
        });
        d.steps.push_back(SagaStep{
            .name = "notify",
            .action =
                [this](const StepContext&) {
                    trace.push_back("notify");
                    ++notify_calls;
                    return StepOutcome::ok({{"notified", "1"}});
                },
            .compensation = {},
            .retry = no_wait(1),
            .compensation_retry = no_wait(1),
            .compensate_on_failure = false,
        });
        return d;
    }
};

SagaData transfer_input(std::int64_t amt, bool fatal = false) {
    SagaData d{{"from", "alice"}, {"to", "bob"}, {"amount", std::to_string(amt)}};
    if (fatal) {
        d.emplace("fail_credit", "fatal");
    }
    return d;
}

struct Harness {
    MemoryFileSystem fs;
    ManualClock clock{1'000};
    Transfer transfer;
    SagaRegistry registry;
    std::unique_ptr<SagaEngine> engine;
    std::vector<SagaEvent> events;

    explicit Harness(SagaEngineOptions options = {}) {
        EXPECT_FALSE(registry.add(transfer.definition()));
        reopen(std::move(options));
    }
    void reopen(SagaEngineOptions options = {}) {
        engine.reset();
        options.on_event = [this](const SagaEvent& e, const SagaInstance&) { events.push_back(e); };
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, std::move(options), engine));
    }
};

TEST(SagaEngineTest, CompletesAllStepsInOrder) {
    Harness h;
    ASSERT_FALSE(h.engine->start("t1", "transfer", transfer_input(30)));
    EXPECT_EQ(h.engine->next_wakeup(), 1'000u);
    ASSERT_TRUE(drive(*h.engine, h.clock));
    const SagaInstance* s = h.engine->find("t1");
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->status, SagaStatus::completed);
    EXPECT_EQ(s->data.at("debited"), "yes");
    EXPECT_EQ(s->data.at("notified"), "1");
    EXPECT_EQ(s->completed, (std::vector<std::uint32_t>{0, 1, 2}));
    EXPECT_EQ(h.transfer.trace, (std::vector<std::string>{"debit", "credit", "notify"}));
    EXPECT_EQ(h.transfer.bank.balances.at("alice"), -30);
    EXPECT_EQ(h.transfer.bank.balances.at("bob"), 30);
    EXPECT_FALSE(h.engine->next_wakeup());
    EXPECT_EQ(h.engine->stats().completed, 1u);
    // started + 3 x (started, succeeded) + completed
    EXPECT_EQ(h.events.size(), 8u);
    EXPECT_EQ(h.events.back().type, EventType::saga_completed);
    // The observed event stream replays to the engine's state.
    SagaInstance replayed;
    ASSERT_FALSE(replay(h.events, replayed));
    EXPECT_EQ(replayed, *s);
    // Durable: a new engine on the same files sees the same thing.
    h.reopen();
    ASSERT_NE(h.engine->find("t1"), nullptr);
    EXPECT_EQ(*h.engine->find("t1"), replayed);
}

TEST(SagaEngineTest, ApiErrors) {
    Harness h;
    EXPECT_EQ(h.engine->start("", "transfer"), SagaErrc::invalid_argument);
    EXPECT_EQ(h.engine->start("x", "nope"), SagaErrc::unknown_definition);
    ASSERT_FALSE(h.engine->start("x", "transfer", transfer_input(1)));
    EXPECT_EQ(h.engine->start("x", "transfer"), SagaErrc::duplicate_saga);
    EXPECT_EQ(h.engine->cancel("missing"), SagaErrc::saga_not_found);
    EXPECT_EQ(h.engine->resume("x"), SagaErrc::invalid_state);
    ASSERT_TRUE(drive(*h.engine, h.clock));
    EXPECT_EQ(h.engine->cancel("x"), SagaErrc::invalid_state);  // already completed
    EXPECT_EQ(h.engine->start("x", "transfer"), SagaErrc::duplicate_saga);
}

TEST(SagaEngineTest, RetriesWithExponentialBackoff) {
    Harness h;
    h.transfer.credit_flakes = 3;  // attempts 1-3 fail, 4 (the last allowed) succeeds
    ASSERT_FALSE(h.engine->start("t", "transfer", transfer_input(5)));
    std::size_t n = 0;
    ASSERT_FALSE(h.engine->run_until_idle());
    const SagaInstance* s = h.engine->find("t");
    EXPECT_EQ(s->steps[1].status, StepStatus::waiting_retry);
    EXPECT_EQ(s->steps[1].last_error, "timeout");
    // Backoff: 100, 200, 400 ms after each failure.
    for (const std::uint64_t delay : {100u, 200u, 400u}) {
        const std::uint64_t now = h.clock.now_ms();
        ASSERT_EQ(h.engine->next_wakeup(), now + delay);
        h.clock.advance(delay - 1);
        ASSERT_FALSE(h.engine->poll(&n));
        EXPECT_EQ(n, 0u) << "retried before its backoff elapsed";
        h.clock.advance(1);
        ASSERT_FALSE(h.engine->run_until_idle());
    }
    EXPECT_EQ(s->status, SagaStatus::completed);
    EXPECT_EQ(s->steps[1].attempts, 4u);
    EXPECT_EQ(h.engine->stats().action_failures, 3u);
}

TEST(SagaEngineTest, ExhaustedRetriesCompensateInReverseOrder) {
    Harness h;
    h.transfer.credit_flakes = 100;
    ASSERT_FALSE(h.engine->start("t", "transfer", transfer_input(7)));
    ASSERT_TRUE(drive(*h.engine, h.clock));
    const SagaInstance* s = h.engine->find("t");
    EXPECT_EQ(s->status, SagaStatus::compensated);
    EXPECT_EQ(s->steps[1].attempts, 4u);
    EXPECT_EQ(s->steps[1].status, StepStatus::failed);
    EXPECT_EQ(s->steps[0].status, StepStatus::compensated);
    EXPECT_EQ(s->data.at("debited"), "refunded");
    EXPECT_NE(s->failure.find("after 4 attempts: timeout"), std::string::npos) << s->failure;
    EXPECT_EQ(h.transfer.bank.balances.at("alice"), 0);
    EXPECT_EQ(h.transfer.trace.back(), "undo-debit");
    EXPECT_EQ(h.engine->stats().compensated, 1u);
}

TEST(SagaEngineTest, FatalFailureSkipsRetriesAndCompensatesCompletedSteps) {
    Harness h;
    ASSERT_FALSE(h.engine->start("t", "transfer", transfer_input(9, true)));
    ASSERT_TRUE(drive(*h.engine, h.clock));
    const SagaInstance* s = h.engine->find("t");
    EXPECT_EQ(s->status, SagaStatus::compensated);
    EXPECT_EQ(s->steps[1].attempts, 1u);
    EXPECT_EQ(s->failure, "step 'credit' failed: account closed");
    // credit never succeeded, so it is not compensated (compensate_on_failure is off).
    EXPECT_EQ(h.transfer.trace, (std::vector<std::string>{"debit", "credit", "undo-debit"}));
    EXPECT_EQ(h.transfer.bank.total(), 0);
}

TEST(SagaEngineTest, FailureAfterSeveralStepsUndoesAllOfThemNewestFirst) {
    std::vector<std::string> trace;
    SagaDefinition d;
    d.name = "chain";
    for (int i = 0; i < 5; ++i) {
        const std::string name = "s" + std::to_string(i);
        d.steps.push_back(SagaStep{
            .name = name,
            .action =
                [&trace, name, i](const StepContext&) {
                    trace.push_back(name);
                    return i == 4 ? StepOutcome::fatal("no") : StepOutcome::ok();
                },
            .compensation = i == 2 ? StepFn{} :  // s2 has nothing to undo
                                StepFn([&trace, name](const StepContext& c) {
                                    EXPECT_TRUE(c.compensating);
                                    trace.push_back("undo-" + name);
                                    return StepOutcome::ok();
                                }),
            .retry = no_wait(1),
            .compensation_retry = no_wait(1),
            .compensate_on_failure = i == 4,
        });
    }
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(std::move(d)));
    MemoryFileSystem fs;
    ManualClock clock;
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
    ASSERT_FALSE(engine->start("c", "chain"));
    ASSERT_TRUE(drive(*engine, clock));
    EXPECT_EQ(trace, (std::vector<std::string>{"s0", "s1", "s2", "s3", "s4", "undo-s4", "undo-s3", "undo-s1",
                                               "undo-s0"}));
    EXPECT_EQ(engine->find("c")->status, SagaStatus::compensated);
    EXPECT_EQ(engine->find("c")->steps[2].status, StepStatus::succeeded);  // skipped: no compensation
}

TEST(SagaEngineTest, StateMachineBranchesLoopsAndFinishes) {
    // validate -> (big ? approve : auto) ; approve loops on itself until approved; auto finishes.
    SagaDefinition d;
    d.name = "workflow";
    int approvals = 0;
    std::vector<std::string> keys;
    d.steps.push_back(SagaStep{
        .name = "validate",
        .action =
            [](const StepContext& c) {
                return std::stoi(c.data.at("amount")) > 100 ? StepOutcome::go_to("approve")
                                                             : StepOutcome::go_to("auto");
            },
        .compensation = {},
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    d.steps.push_back(SagaStep{
        .name = "auto",
        .action = [](const StepContext&) { return StepOutcome::finish({{"path", "auto"}}); },
        .compensation = {},
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    d.steps.push_back(SagaStep{
        .name = "approve",
        .action =
            [&](const StepContext& c) {
                keys.push_back(c.idempotency_key);
                ++approvals;
                return approvals < 3 ? StepOutcome::go_to("approve", {{"round", std::to_string(approvals)}})
                                     : StepOutcome::go_to("book", {{"path", "manual"}});
            },
        .compensation = {},
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    d.steps.push_back(SagaStep{
        .name = "book",
        .action = [](const StepContext&) { return StepOutcome::ok(); },
        .compensation = {},
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(std::move(d)));
    MemoryFileSystem fs;
    ManualClock clock;
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
    ASSERT_FALSE(engine->start("small", "workflow", {{"amount", "5"}}));
    ASSERT_FALSE(engine->start("big", "workflow", {{"amount", "500"}}));
    ASSERT_TRUE(drive(*engine, clock));

    const SagaInstance* small = engine->find("small");
    EXPECT_EQ(small->status, SagaStatus::completed);
    EXPECT_EQ(small->data.at("path"), "auto");
    EXPECT_EQ(small->completed, (std::vector<std::uint32_t>{0, 1}));

    const SagaInstance* big = engine->find("big");
    EXPECT_EQ(big->status, SagaStatus::completed);
    EXPECT_EQ(big->data.at("path"), "manual");
    EXPECT_EQ(big->data.at("round"), "2");
    EXPECT_EQ(big->completed, (std::vector<std::uint32_t>{0, 2, 2, 2, 3}));
    EXPECT_EQ(big->steps[2].executions, 3u);
    // Each loop iteration is its own logical execution, keyed by HMAC over its scope.
    ASSERT_EQ(keys.size(), 3u);
    for (std::uint32_t execution = 1; execution <= 3; ++execution) {
        EXPECT_EQ(keys[execution - 1], engine->key_for(*big, 2, false, execution).hex());
    }
    EXPECT_NE(keys[0], keys[1]);
    EXPECT_NE(keys[1], keys[2]);
}

TEST(SagaEngineTest, TransitionLimitAndUnknownNextStepFailTheSaga) {
    SagaDefinition d;
    d.name = "spin";
    d.max_transitions = 5;
    int undo = 0;
    d.steps.push_back(SagaStep{
        .name = "loop",
        .action =
            [](const StepContext& c) {
                return c.data.contains("bad") ? StepOutcome::go_to("nowhere") : StepOutcome::go_to("loop");
            },
        .compensation =
            [&](const StepContext&) {
                ++undo;
                return StepOutcome::ok();
            },
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(std::move(d)));
    MemoryFileSystem fs;
    ManualClock clock;
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
    ASSERT_FALSE(engine->start("a", "spin"));
    ASSERT_FALSE(engine->start("b", "spin", {{"bad", "1"}}));
    ASSERT_TRUE(drive(*engine, clock));
    EXPECT_EQ(engine->find("a")->status, SagaStatus::compensated);
    EXPECT_EQ(engine->find("a")->failure, "transition limit of 5 exceeded");
    EXPECT_EQ(undo, 5);  // each of the 5 executions is undone
    EXPECT_EQ(engine->find("b")->status, SagaStatus::compensated);
    EXPECT_EQ(engine->find("b")->failure, "step 'loop' failed: unknown next step 'nowhere'");
}

TEST(SagaEngineTest, CancelCompensatesWhatRan) {
    Harness h;
    ASSERT_FALSE(h.engine->start("t", "transfer", transfer_input(4)));
    std::size_t n = 0;
    ASSERT_FALSE(h.engine->poll(&n));  // debit
    ASSERT_EQ(n, 1u);
    ASSERT_FALSE(h.engine->cancel("t", "user abort"));
    EXPECT_EQ(h.engine->find("t")->status, SagaStatus::compensating);
    EXPECT_EQ(h.engine->cancel("t"), SagaErrc::invalid_state);
    ASSERT_TRUE(drive(*h.engine, h.clock));
    const SagaInstance* s = h.engine->find("t");
    EXPECT_EQ(s->status, SagaStatus::compensated);
    EXPECT_EQ(s->failure, "user abort");
    EXPECT_EQ(h.transfer.trace, (std::vector<std::string>{"debit", "undo-debit"}));

    // Cancelling before anything ran compensates nothing and ends immediately.
    ASSERT_FALSE(h.engine->start("u", "transfer", transfer_input(1)));
    ASSERT_FALSE(h.engine->cancel("u"));
    EXPECT_EQ(h.engine->find("u")->status, SagaStatus::compensated);
    EXPECT_EQ(h.engine->find("u")->failure, "cancelled");
}

TEST(SagaEngineTest, FailedCompensationIsStuckUntilResumed) {
    bool refunds_work = false;
    SagaDefinition d;
    d.name = "pay";
    d.steps.push_back(SagaStep{
        .name = "charge",
        .action = [](const StepContext&) { return StepOutcome::ok(); },
        .compensation =
            [&](const StepContext& c) {
                if (!refunds_work) {
                    return StepOutcome::retryable("gateway down (attempt " + std::to_string(c.attempt) + ")");
                }
                return StepOutcome::ok({{"refund", "ok"}});
            },
        .retry = no_wait(1),
        .compensation_retry = RetryPolicy{3, 1'000, 3.0, 60'000, 0.0},
        .compensate_on_failure = false,
    });
    d.steps.push_back(SagaStep{
        .name = "ship",
        .action = [](const StepContext&) { return StepOutcome::fatal("out of stock"); },
        .compensation = {},
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(std::move(d)));
    MemoryFileSystem fs;
    ManualClock clock;
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
    ASSERT_FALSE(engine->start("p", "pay"));
    ASSERT_FALSE(engine->run_until_idle());
    // Compensation retries back off 1 s, then 3 s.
    EXPECT_EQ(engine->next_wakeup(), 1'000u);
    clock.set(1'000);
    ASSERT_FALSE(engine->run_until_idle());
    EXPECT_EQ(engine->next_wakeup(), 4'000u);
    clock.set(4'000);
    ASSERT_FALSE(engine->run_until_idle());

    const SagaInstance* s = engine->find("p");
    EXPECT_EQ(s->status, SagaStatus::stuck);
    EXPECT_EQ(s->steps[0].status, StepStatus::compensation_failed);
    EXPECT_EQ(s->steps[0].last_error, "gateway down (attempt 3)");
    EXPECT_FALSE(engine->next_wakeup());  // stuck sagas wait for an operator
    EXPECT_EQ(engine->stats().stuck, 1u);

    // Stuck survives a restart, then resume() retries with a fresh budget.
    engine.reset();
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
    EXPECT_EQ(engine->find("p")->status, SagaStatus::stuck);
    refunds_work = true;
    ASSERT_FALSE(engine->resume("p"));
    ASSERT_TRUE(drive(*engine, clock));
    EXPECT_EQ(engine->find("p")->status, SagaStatus::compensated);
    EXPECT_EQ(engine->find("p")->data.at("refund"), "ok");
    EXPECT_EQ(engine->find("p")->steps[0].compensation_attempts, 4u);
}

TEST(SagaEngineTest, ExceptionsAreRetryableAndReentryIsRefused) {
    SagaEngine* self = nullptr;
    int calls = 0;
    std::error_code reentry;
    SagaDefinition d;
    d.name = "throwy";
    d.steps.push_back(SagaStep{
        .name = "x",
        .action =
            [&](const StepContext&) -> StepOutcome {
                reentry = self->start("other", "throwy");
                if (++calls < 3) {
                    throw std::runtime_error("flaky dependency");
                }
                return StepOutcome::ok();
            },
        .compensation = {},
        .retry = no_wait(3),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(std::move(d)));
    MemoryFileSystem fs;
    ManualClock clock;
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
    self = engine.get();
    ASSERT_FALSE(engine->start("t", "throwy"));
    ASSERT_TRUE(drive(*engine, clock));
    EXPECT_EQ(reentry, SagaErrc::busy);
    EXPECT_EQ(engine->find("other"), nullptr);
    EXPECT_EQ(engine->find("t")->status, SagaStatus::completed);
    EXPECT_EQ(calls, 3);
}

TEST(SagaEngineTest, BackoffScheduleSurvivesRestart) {
    Harness h;
    h.transfer.credit_flakes = 1;
    ASSERT_FALSE(h.engine->start("t", "transfer", transfer_input(2)));
    ASSERT_FALSE(h.engine->run_until_idle());
    const std::uint64_t due = *h.engine->next_wakeup();
    EXPECT_EQ(due, 1'100u);
    h.reopen();
    EXPECT_EQ(h.engine->next_wakeup(), due);  // persisted, not recomputed
    std::size_t n = 0;
    ASSERT_FALSE(h.engine->poll(&n));
    EXPECT_EQ(n, 0u);
    h.clock.set(due);
    ASSERT_TRUE(drive(*h.engine, h.clock));
    EXPECT_EQ(h.engine->find("t")->status, SagaStatus::completed);
}

TEST(SagaEngineTest, InterruptedAttemptCountsAsFailedOnRecovery) {
    // Kill the "process" inside the credit action: the attempt is durable, its result is not.
    MemoryFileSystem fs;
    ManualClock clock{0};
    Transfer transfer;
    SagaRegistry registry;
    SagaDefinition def = transfer.definition();
    std::unique_ptr<MemoryFileSystem> crashed;
    const StepFn real_credit = def.steps[1].action;
    def.steps[1].action = [&](const StepContext& c) {
        if (!crashed) {
            crashed = fs.snapshot();  // what the disk holds at this instant
        }
        return real_credit(c);
    };
    ASSERT_FALSE(registry.add(std::move(def)));
    {
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
        ASSERT_FALSE(engine->start("t", "transfer", transfer_input(3)));
        ASSERT_TRUE(drive(*engine, clock));
    }
    ASSERT_TRUE(crashed);
    std::vector<SagaEvent> events;
    SagaEngineOptions options;
    options.on_event = [&](const SagaEvent& e, const SagaInstance&) { events.push_back(e); };
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(*crashed, registry, clock, options, engine));
    EXPECT_EQ(engine->stats().interrupted, 1u);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].type, EventType::step_attempt_failed);
    EXPECT_EQ(events[0].attempt, 1u);
    EXPECT_EQ(events[0].text, "interrupted: the process stopped during attempt 1");
    EXPECT_TRUE(events[0].interrupted);
    EXPECT_EQ(engine->find("t")->interruptions, 1u);
    const SagaInstance* s = engine->find("t");
    EXPECT_EQ(s->steps[1].status, StepStatus::waiting_retry);
    EXPECT_EQ(s->wake_at, 100u);  // regular backoff after attempt 1
    ASSERT_TRUE(drive(*engine, clock));
    EXPECT_EQ(s->status, SagaStatus::completed);
    EXPECT_EQ(s->steps[1].attempts, 2u);
}

TEST(SagaEngineTest, RepeatedCrashesInAStepExhaustItsRetries) {
    // A step that kills the process every time must not wedge the saga forever.
    MemoryFileSystem fs;
    ManualClock clock{0};
    bool undone = false;
    std::unique_ptr<MemoryFileSystem> disk;
    SagaDefinition d;
    d.name = "poison";
    d.steps.push_back(SagaStep{
        .name = "prep",
        .action = [](const StepContext&) { return StepOutcome::ok(); },
        .compensation =
            [&](const StepContext&) {
                undone = true;
                return StepOutcome::ok();
            },
        .retry = no_wait(1),
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
    });
    MemoryFileSystem* current = &fs;
    d.steps.push_back(SagaStep{
        .name = "crash",
        .action =
            [&](const StepContext&) -> StepOutcome {
                // A real crash leaves exactly this image; what this process does next is discarded.
                if (!disk) {  // the first attempt of this round is where the process dies
                    disk = current->snapshot();
                }
                throw std::runtime_error("process died");
            },
        .compensation = {},
        .retry = no_wait(1),  // crashes must not use this budget
        .compensation_retry = no_wait(1),
        .compensate_on_failure = false,
        .max_interruptions = 2,
    });
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(std::move(d)));
    std::unique_ptr<MemoryFileSystem> holder;
    {
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
        ASSERT_FALSE(engine->start("p", "poison"));
        ASSERT_FALSE(engine->poll());  // prep
        ASSERT_FALSE(engine->poll());  // crash attempt 1: "dies" inside
    }
    // Each recovery records the interrupted attempt and runs the next one, which dies again.
    // Recovering the third interrupted attempt exhausts the policy and starts compensation.
    for (int round = 0; round < 3; ++round) {
        ASSERT_TRUE(disk);
        holder = std::move(disk);
        current = holder.get();
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(*holder, registry, clock, {}, engine));
        if (engine->find("p")->status != SagaStatus::running) {
            EXPECT_EQ(round, 2);
            EXPECT_EQ(engine->find("p")->status, SagaStatus::compensating);
            EXPECT_EQ(engine->find("p")->steps[1].attempts, 3u);
            EXPECT_NE(engine->find("p")->failure.find("after 3 interrupted attempts: interrupted"), std::string::npos);
            undone = false;
            ASSERT_FALSE(engine->run_until_idle());
            EXPECT_TRUE(undone);
            EXPECT_EQ(engine->find("p")->status, SagaStatus::compensated);
            return;
        }
        ASSERT_FALSE(engine->run_until_idle());  // runs the next attempt, which "dies" again
    }
    FAIL() << "the saga never gave up on the crashing step";
}

// Kills the process after every possible number of completed writes, recovers, re-submits
// whatever start() was not durable, and runs to completion. Money must be conserved, every
// saga must end in its deterministic terminal state, and idempotency keys must make the
// at-least-once re-runs harmless.
TEST(SagaEngineTest, CrashAtEveryWriteRecoversConsistently) {
    const std::vector<std::pair<std::string, bool>> sagas{{"ok-1", false}, {"bad", true}, {"ok-2", false}};
    const auto run_all = [&](SagaEngine& engine, ManualClock& clock) {
        for (const auto& [id, fatal] : sagas) {
            if (engine.find(id) == nullptr) {
                if (engine.start(id, "transfer", transfer_input(10, fatal))) {
                    return false;
                }
            }
        }
        for (int i = 0; i < 1'000; ++i) {
            if (engine.run_until_idle()) {
                return false;
            }
            const auto wake = engine.next_wakeup();
            if (!wake) {
                return true;
            }
            clock.set(std::max(clock.now_ms(), *wake));
        }
        return false;
    };

    // Clean run: count the writes.
    std::uint64_t total_writes = 0;
    {
        MemoryFileSystem fs;
        ManualClock clock;
        Transfer transfer;
        transfer.credit_flakes = 2;
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(transfer.definition()));
        SagaEngineOptions options;
        options.log.checkpoint_bytes = 1'500;  // also crash inside checkpoints
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
        ASSERT_TRUE(run_all(*engine, clock));
        EXPECT_GT(engine->log_stats().checkpoints, 0u);
        // Writes = one per append, plus one per generation file created.
        total_writes = engine->log_stats().records + engine->log_stats().checkpoints + 1;
    }
    ASSERT_GT(total_writes, 20u);

    for (std::uint64_t budget = 0; budget <= total_writes; ++budget) {
        SCOPED_TRACE("crash after " + std::to_string(budget) + " writes");
        MemoryFileSystem fs;
        ManualClock clock;
        Transfer transfer;
        transfer.credit_flakes = 2;
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(transfer.definition()));
        SagaEngineOptions options;
        options.log.checkpoint_bytes = 1'500;
        fs.set_write_budget(static_cast<std::int64_t>(budget));
        {
            std::unique_ptr<SagaEngine> engine;
            if (!SagaEngine::open(fs, registry, clock, options, engine)) {
                static_cast<void>(run_all(*engine, clock));  // fails once the budget runs out
            }
        }
        fs.set_write_budget(-1);
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
        ASSERT_TRUE(run_all(*engine, clock));
        EXPECT_EQ(engine->find("ok-1")->status, SagaStatus::completed) << engine->find("ok-1")->failure;
        EXPECT_EQ(engine->find("ok-2")->status, SagaStatus::completed);
        EXPECT_EQ(engine->find("bad")->status, SagaStatus::compensated);
        EXPECT_EQ(transfer.bank.total(), 0);
        EXPECT_EQ(transfer.bank.balances["alice"], -20);
        EXPECT_EQ(transfer.bank.balances["bob"], 20);
    }
}

// Every event-boundary prefix of the log, recovered, converges to the clean run's outcome.
TEST(SagaEngineTest, RecoveryFromEveryEventPrefixConverges) {
    MemoryFileSystem fs;
    ManualClock clock;
    Transfer transfer;
    transfer.credit_flakes = 1;
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(transfer.definition()));
    std::vector<std::unique_ptr<MemoryFileSystem>> images;
    SagaEngineOptions options;
    options.on_event = [&](const SagaEvent&, const SagaInstance&) { images.push_back(fs.snapshot()); };
    SagaMap final_state;
    {
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
        ASSERT_FALSE(engine->start("a", "transfer", transfer_input(1)));
        ASSERT_FALSE(engine->start("b", "transfer", transfer_input(2, true)));
        ASSERT_TRUE(drive(*engine, clock));
        final_state = engine->sagas();
    }
    ASSERT_GT(images.size(), 15u);
    for (std::size_t i = 0; i < images.size(); ++i) {
        SCOPED_TRACE("image " + std::to_string(i));
        ManualClock c2{clock.now_ms()};
        Transfer t2;
        SagaRegistry r2;
        ASSERT_FALSE(r2.add(t2.definition()));
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(*images[i], r2, c2, {}, engine));
        if (engine->find("b") == nullptr) {
            ASSERT_FALSE(engine->start("b", "transfer", transfer_input(2, true)));
        }
        ASSERT_TRUE(drive(*engine, c2));
        for (const auto& [id, saga] : final_state) {
            ASSERT_NE(engine->find(id), nullptr);
            EXPECT_EQ(engine->find(id)->status, saga.status) << id;
            EXPECT_EQ(engine->find(id)->data, saga.data) << id;
        }
    }
}

TEST(SagaEngineTest, CheckpointsBoundTheLogAndCanForgetFinishedSagas) {
    SagaEngineOptions options;
    options.log.checkpoint_bytes = 4'096;
    options.retain_terminal = false;
    Harness h(options);
    for (int i = 0; i < 100; ++i) {
        ASSERT_FALSE(h.engine->start("t" + std::to_string(i), "transfer", transfer_input(1)));
        ASSERT_TRUE(drive(*h.engine, h.clock));
    }
    const SagaLogStats stats = h.engine->log_stats();
    EXPECT_GT(stats.checkpoints, 5u);
    EXPECT_LT(stats.file_bytes, 4'096u + 2'048u);
    EXPECT_LT(h.engine->sagas().size(), 100u);  // finished sagas were dropped at checkpoints
    EXPECT_EQ(h.transfer.bank.balances.at("bob"), 100);

    // A live saga is carried across checkpoints.
    h.transfer.credit_flakes = 1;
    ASSERT_FALSE(h.engine->start("live", "transfer", transfer_input(1)));
    ASSERT_FALSE(h.engine->run_until_idle());
    ASSERT_FALSE(h.engine->checkpoint());
    EXPECT_EQ(h.engine->sagas().size(), 1u);
    h.reopen(options);
    ASSERT_NE(h.engine->find("live"), nullptr);
    EXPECT_EQ(h.engine->find("live")->steps[1].status, StepStatus::waiting_retry);
    ASSERT_TRUE(drive(*h.engine, h.clock));
    EXPECT_EQ(h.engine->find("live")->status, SagaStatus::completed);
}

TEST(SagaEngineTest, RecoveryRequiresMatchingDefinitions) {
    MemoryFileSystem fs;
    ManualClock clock;
    Transfer transfer;
    {
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(transfer.definition()));
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
        ASSERT_FALSE(engine->start("t", "transfer", transfer_input(1)));
    }
    {
        SagaRegistry empty;
        std::unique_ptr<SagaEngine> engine;
        EXPECT_EQ(SagaEngine::open(fs, empty, clock, {}, engine), SagaErrc::unknown_definition);
    }
    {
        SagaRegistry shorter;
        SagaDefinition d = transfer.definition();
        d.steps.pop_back();
        ASSERT_FALSE(shorter.add(std::move(d)));
        std::unique_ptr<SagaEngine> engine;
        EXPECT_EQ(SagaEngine::open(fs, shorter, clock, {}, engine), SagaErrc::definition_mismatch);
    }
}

TEST(SagaEngineTest, StorageFailureStopsTheEngine) {
    Harness h;
    ASSERT_FALSE(h.engine->start("t", "transfer", transfer_input(1)));
    h.fs.set_write_budget(1);  // step_started is written, its result is not
    const std::error_code ec = h.engine->run_until_idle();
    ASSERT_TRUE(ec);
    EXPECT_EQ(h.transfer.trace.size(), 1u);
    h.fs.set_write_budget(-1);
    EXPECT_EQ(h.engine->poll(), ec);
    EXPECT_EQ(h.engine->start("u", "transfer"), ec);
    // The in-memory state never ran ahead of the log.
    EXPECT_TRUE(h.engine->find("t")->in_flight);
    h.reopen();
    ASSERT_TRUE(drive(*h.engine, h.clock));
    EXPECT_EQ(h.engine->find("t")->status, SagaStatus::completed);
    EXPECT_EQ(h.transfer.bank.balances.at("alice"), -1);  // the re-run debit was idempotent
}

#if defined(BLACKBOX_SAGA_TEST_DIRECTORY_FS)
TEST(SagaEngineTest, PersistsAcrossEnginesOnDisk) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "blackbox_saga_engine_test";
    std::filesystem::remove_all(dir);
    ManualClock clock;
    Transfer transfer;
    transfer.credit_flakes = 1;
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(transfer.definition()));
    {
        storage::lsm::DirectoryFileSystem fs(dir);
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
        ASSERT_FALSE(engine->start("disk", "transfer", transfer_input(8)));
        ASSERT_FALSE(engine->run_until_idle());
        EXPECT_EQ(engine->find("disk")->steps[1].status, StepStatus::waiting_retry);
    }
    {
        storage::lsm::DirectoryFileSystem fs(dir);
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
        ASSERT_TRUE(drive(*engine, clock));
        EXPECT_EQ(engine->find("disk")->status, SagaStatus::completed);
        ASSERT_FALSE(engine->checkpoint());
    }
    {
        storage::lsm::DirectoryFileSystem fs(dir);
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, {}, engine));
        EXPECT_EQ(engine->find("disk")->status, SagaStatus::completed);
        EXPECT_EQ(engine->log_stats().generation, 2u);
    }
    std::filesystem::remove_all(dir);
    EXPECT_EQ(transfer.bank.balances.at("bob"), 8);
}
#endif

}  // namespace
}  // namespace blackbox::saga
