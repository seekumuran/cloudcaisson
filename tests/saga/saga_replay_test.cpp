// bb-saga deterministic replay: every kind of history replays to the identical event stream
// without running a single action, every prefix of a history replays, and incompatible
// definition changes (retry budgets, step order, compensations, key secret) are caught.

#include "saga/saga_test_util.hpp"

#include "blackbox/saga/engine.hpp"
#include "blackbox/saga/replay.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace blackbox::saga {
namespace {

using storage::lsm::MemoryFileSystem;
using testing::drive;
using testing::no_wait;

std::vector<std::byte> secret(std::string_view s) {
    const auto b = std::as_bytes(std::span(s.data(), s.size()));
    return {b.begin(), b.end()};
}

/// A workflow touching every engine decision: branching, a loop, flaky retries with jittered
/// backoff, a fatal failure, compensations (one skipped) and compensate_on_failure.
struct Workflow {
    int real_calls{0};  ///< Every invocation of a real action or compensation.
    int flakes{0};

    SagaDefinition definition(std::uint32_t reserve_attempts = 4) {
        SagaDefinition d;
        d.name = "order";
        d.max_transitions = 50;
        const auto step = [&](std::string name, StepFn action, StepFn comp, RetryPolicy retry) {
            d.steps.push_back(SagaStep{
                .name = std::move(name),
                .action = std::move(action),
                .compensation = std::move(comp),
                .retry = retry,
                .compensation_retry = RetryPolicy{3, 50, 2.0, 1'000, 0.25},
                .compensate_on_failure = false,
                .max_interruptions = 3,
            });
        };
        const StepFn undo = [this](const StepContext&) {
            ++real_calls;
            return StepOutcome::ok({{"undone", "1"}});
        };
        step(
            "validate",
            [this](const StepContext& c) {
                ++real_calls;
                return c.data.contains("express") ? StepOutcome::go_to("reserve") : StepOutcome::ok({{"checked", "1"}});
            },
            {}, no_wait(1));
        step(
            "fraud",
            [this](const StepContext& c) {
                ++real_calls;
                const int round = c.data.contains("round") ? std::stoi(c.data.at("round")) : 0;
                return round < 2 ? StepOutcome::go_to("fraud", {{"round", std::to_string(round + 1)}})
                                 : StepOutcome::ok();
            },
            undo, no_wait(1));
        step(
            "reserve",
            [this](const StepContext&) {
                ++real_calls;
                if (flakes > 0) {
                    --flakes;
                    return StepOutcome::retryable("inventory busy");
                }
                return StepOutcome::ok({{"reserved", "yes"}});
            },
            undo, RetryPolicy{reserve_attempts, 100, 2.0, 5'000, 0.5});
        step(
            "charge",
            [this](const StepContext& c) {
                ++real_calls;
                if (c.data.contains("card_declined")) {
                    return StepOutcome::fatal("card declined");
                }
                return StepOutcome::ok({{"charged", "yes"}});
            },
            undo, RetryPolicy{3, 10, 3.0, 1'000, 0.0});
        d.steps.back().compensate_on_failure = true;
        step(
            "ship", [this](const StepContext&) {
                ++real_calls;
                return StepOutcome::finish({{"shipped", "yes"}});
            },
            {}, no_wait(2));
        return d;
    }
};

struct Recorded {
    std::vector<SagaEvent> history;
    SagaInstance state;
};

/// Runs one saga to its end with the real actions and returns its history.
Recorded record(Workflow& wf, const SagaData& input, std::vector<std::byte> key = secret("k1"),
                bool cancel_after_first = false) {
    SagaRegistry registry;
    EXPECT_FALSE(registry.add(wf.definition()));
    MemoryFileSystem fs;
    ManualClock clock{5'000};
    SagaEngineOptions options;
    options.key_secret = std::move(key);
    std::unique_ptr<SagaEngine> engine;
    EXPECT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
    EXPECT_FALSE(engine->start("o-1", "order", input));
    if (cancel_after_first) {
        EXPECT_FALSE(engine->poll());
        EXPECT_FALSE(engine->poll());
        EXPECT_FALSE(engine->cancel("o-1", "customer changed their mind"));
    }
    EXPECT_TRUE(drive(*engine, clock));
    return Recorded{*engine->history("o-1"), *engine->find("o-1")};
}

void expect_replays(const SagaDefinition& def, const Recorded& rec, std::span<const std::byte> key) {
    ReplayReport report;
    const std::error_code ec = verify_replay(def, rec.history, key, report);
    ASSERT_FALSE(ec) << ec.message() << " at " << (report.divergence ? report.divergence->index : 0) << ": "
                     << (report.divergence ? report.divergence->reason : "");
    EXPECT_TRUE(report.deterministic);
    EXPECT_EQ(report.matched, rec.history.size());
    EXPECT_EQ(report.state, rec.state);
}

TEST(SagaReplayTest, EveryOutcomeReplaysWithoutRunningActions) {
    const std::vector<std::pair<std::string, SagaData>> cases{
        {"happy", {}},
        {"express", {{"express", "1"}}},
        {"declined", {{"card_declined", "1"}}},
    };
    for (const auto& [name, input] : cases) {
        SCOPED_TRACE(name);
        Workflow wf;
        wf.flakes = 2;
        const Recorded rec = record(wf, input);
        EXPECT_TRUE(is_terminal(rec.state.status));
        Workflow replayer;
        expect_replays(replayer.definition(), rec, secret("k1"));
        EXPECT_EQ(replayer.real_calls, 0);  // replay never runs a real action
    }
    // The declined path undid charge (compensate_on_failure), reserve and fraud x3.
    Workflow wf;
    const Recorded declined = record(wf, {{"card_declined", "1"}});
    EXPECT_EQ(declined.state.status, SagaStatus::compensated);
    EXPECT_EQ(declined.state.steps[1].compensations, 3u);
}

TEST(SagaReplayTest, CancellationAndExhaustedRetriesReplay) {
    {
        Workflow wf;
        const Recorded rec = record(wf, {}, secret("k1"), true);
        EXPECT_EQ(rec.state.failure, "customer changed their mind");
        Workflow replayer;
        expect_replays(replayer.definition(), rec, secret("k1"));
    }
    {
        Workflow wf;
        wf.flakes = 100;
        const Recorded rec = record(wf, {});
        EXPECT_EQ(rec.state.status, SagaStatus::compensated);
        Workflow replayer;
        expect_replays(replayer.definition(), rec, secret("k1"));
    }
}

TEST(SagaReplayTest, EveryPrefixOfAHistoryReplays) {
    Workflow wf;
    wf.flakes = 2;
    const Recorded full = record(wf, {{"card_declined", "1"}});
    ASSERT_GT(full.history.size(), 20u);
    Workflow replayer;
    const SagaDefinition def = replayer.definition();
    for (std::size_t n = 1; n <= full.history.size(); ++n) {
        SCOPED_TRACE(n);
        const std::span<const SagaEvent> prefix(full.history.data(), n);
        ReplayReport report;
        ASSERT_FALSE(verify_replay(def, prefix, secret("k1"), report));
        EXPECT_EQ(report.matched, n);
        SagaInstance folded;
        ASSERT_FALSE(replay(prefix, folded));
        EXPECT_EQ(report.state, folded);
    }
}

TEST(SagaReplayTest, CrashesInTheHistoryAreReenacted) {
    // Record a history in which the process dies inside "reserve" twice and inside a
    // compensation once; replay must re-enact each crash (restart) to reproduce it.
    Workflow wf;
    SagaRegistry registry;
    SagaDefinition def = wf.definition();
    int reserve_runs = 0;
    int undo_runs = 0;
    MemoryFileSystem* disk = nullptr;
    std::unique_ptr<MemoryFileSystem> crashed;
    // After the crash image is taken this process is dead: whatever it still does is discarded.
    const auto doomed = [&] { return crashed != nullptr; };
    def.steps[2].action = [&](const StepContext&) -> StepOutcome {
        if (!doomed() && ++reserve_runs <= 2) {
            crashed = disk->snapshot();  // power loss while the attempt is in flight
        }
        return StepOutcome::ok();
    };
    def.steps[2].compensation = [&](const StepContext&) -> StepOutcome {
        if (!doomed() && ++undo_runs == 1) {
            crashed = disk->snapshot();
        }
        return StepOutcome::ok();
    };
    ASSERT_FALSE(registry.add(std::move(def)));
    ManualClock clock{1'000};
    SagaEngineOptions options;
    options.key_secret = secret("k1");

    auto fs = std::make_unique<MemoryFileSystem>();
    disk = fs.get();
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(*fs, registry, clock, options, engine));
    ASSERT_FALSE(engine->start("o-1", "order", {{"card_declined", "1"}}));
    for (int restarts = 0; restarts < 10; ++restarts) {
        crashed.reset();
        static_cast<void>(drive(*engine, clock));
        if (!crashed) {
            break;
        }
        // The process "died" at the snapshot: continue from exactly that disk image.
        engine.reset();
        fs = std::move(crashed);
        disk = fs.get();
        ASSERT_FALSE(SagaEngine::open(*fs, registry, clock, options, engine));
    }
    const SagaInstance* s = engine->find("o-1");
    ASSERT_EQ(s->status, SagaStatus::compensated);
    EXPECT_EQ(engine->stats().interrupted, 1u);  // this incarnation saw the last crash
    const Recorded rec{*engine->history("o-1"), *s};
    int interrupted_events = 0;
    for (const SagaEvent& e : rec.history) {
        interrupted_events += e.interrupted ? 1 : 0;
    }
    EXPECT_EQ(interrupted_events, 3);

    Workflow replayer;
    ReplayReport report;
    ASSERT_FALSE(verify_replay(replayer.definition(), rec.history, secret("k1"), report));
    EXPECT_EQ(report.crashes_replayed, 3u);
    EXPECT_EQ(report.state, rec.state);
    EXPECT_EQ(replayer.real_calls, 0);
}

TEST(SagaReplayTest, IncompatibleChangesAreDetected) {
    Workflow wf;
    wf.flakes = 3;  // reserve: three retries, success on the 4th and last allowed attempt
    const Recorded rec = record(wf, {});
    ASSERT_EQ(rec.state.status, SagaStatus::completed);

    const auto diverges = [&](const SagaDefinition& def, std::span<const std::byte> key, EventType at) {
        ReplayReport report;
        EXPECT_EQ(verify_replay(def, rec.history, key, report), SagaErrc::nondeterministic);
        EXPECT_FALSE(report.deterministic);
        ASSERT_TRUE(report.divergence.has_value());
        ASSERT_TRUE(report.divergence->expected.has_value());
        EXPECT_EQ(report.divergence->expected->type, at) << report.divergence->reason;
        EXPECT_LT(report.matched, rec.history.size());
    };
    Workflow other;
    // Fewer retries: the 3rd failure now exhausts the budget instead of scheduling a retry.
    diverges(other.definition(3), secret("k1"), EventType::step_attempt_failed);
    // A slower backoff changes the recorded retry time.
    {
        SagaDefinition d = other.definition();
        d.steps[2].retry.initial_backoff_ms = 200;
        diverges(d, secret("k1"), EventType::step_attempt_failed);
    }
    // Another key secret changes the idempotency key of the very first attempt.
    diverges(other.definition(), secret("k2"), EventType::step_started);
    // Swapping two steps changes which step runs.
    {
        SagaDefinition d = other.definition();
        std::swap(d.steps[3], d.steps[4]);
        diverges(d, secret("k1"), EventType::step_started);
    }
    // Renaming a step changes its keys.
    {
        SagaDefinition d = other.definition();
        d.steps[0].name = "validate-v2";
        diverges(d, secret("k1"), EventType::step_started);
    }
    // A different definition name is refused outright.
    {
        SagaDefinition d = other.definition();
        d.name = "order-v2";
        ReplayReport report;
        EXPECT_EQ(verify_replay(d, rec.history, secret("k1"), report), SagaErrc::definition_mismatch);
    }
    // Changing only an action's implementation (not the decisions it recorded) is compatible.
    {
        SagaDefinition d = other.definition();
        d.steps[4].action = [](const StepContext&) { return StepOutcome::fatal("never called during replay"); };
        ReplayReport report;
        EXPECT_FALSE(verify_replay(d, rec.history, secret("k1"), report));
    }
}

TEST(SagaReplayTest, RemovingACompensationIsDetected) {
    Workflow wf;
    const Recorded rec = record(wf, {{"card_declined", "1"}});
    Workflow other;
    SagaDefinition d = other.definition();
    d.steps[2].compensation = {};  // reserve can no longer be undone
    ReplayReport report;
    EXPECT_EQ(verify_replay(d, rec.history, secret("k1"), report), SagaErrc::nondeterministic);
    ASSERT_TRUE(report.divergence);
    EXPECT_EQ(report.divergence->expected->type, EventType::compensation_started);
    EXPECT_NE(report.divergence->actual->queue, report.divergence->expected->queue);
}

TEST(SagaReplayTest, TamperedHistoryIsDetected) {
    Workflow wf;
    wf.flakes = 1;
    const Recorded rec = record(wf, {});
    Workflow other;
    const SagaDefinition def = other.definition();
    for (std::size_t i = 1; i < rec.history.size(); ++i) {
        std::vector<SagaEvent> tampered = rec.history;
        if (!tampered[i].idempotency_key.empty()) {
            tampered[i].idempotency_key[0] = tampered[i].idempotency_key[0] == '0' ? '1' : '0';
        } else if (tampered[i].retry_at != 0) {
            ++tampered[i].retry_at;
        } else {
            tampered[i].step ^= 1;
        }
        ReplayReport report;
        EXPECT_EQ(verify_replay(def, tampered, secret("k1"), report), SagaErrc::nondeterministic) << i;
        EXPECT_EQ(report.matched, i) << i;
    }
}

TEST(SagaReplayTest, EngineRefusesToResumeWithAnIncompatibleDefinition) {
    MemoryFileSystem fs;
    ManualClock clock;
    Workflow wf;
    wf.flakes = 100;
    SagaEngineOptions options;
    options.key_secret = secret("k1");
    {
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(wf.definition()));
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
        ASSERT_FALSE(engine->start("o-1", "order"));
        ASSERT_FALSE(engine->run_until_idle());  // reserve fails once, waits for a retry
        ASSERT_EQ(engine->find("o-1")->status, SagaStatus::running);
        ASSERT_FALSE(engine->checkpoint());     // history must survive checkpoints too
    }
    {
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(wf.definition(1)));  // reserve may no longer retry
        std::unique_ptr<SagaEngine> engine;
        EXPECT_EQ(SagaEngine::open(fs, registry, clock, options, engine), SagaErrc::nondeterministic);
    }
    {
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(wf.definition()));
        SagaEngineOptions wrong_key = options;
        wrong_key.key_secret = secret("rotated");
        std::unique_ptr<SagaEngine> engine;
        EXPECT_EQ(SagaEngine::open(fs, registry, clock, wrong_key, engine), SagaErrc::nondeterministic);
    }
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(wf.definition()));
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
    EXPECT_EQ(engine->stats().replays_verified, 1u);
    ASSERT_TRUE(drive(*engine, clock));
    ReplayReport report;
    ASSERT_FALSE(engine->verify("o-1", report));
    EXPECT_EQ(report.matched, engine->history("o-1")->size());
}

TEST(SagaReplayTest, HistoryRoundTripsThroughCheckpoints) {
    MemoryFileSystem fs;
    ManualClock clock;
    Workflow wf;
    wf.flakes = 1;
    SagaRegistry registry;
    ASSERT_FALSE(registry.add(wf.definition()));
    SagaEngineOptions options;
    options.log.checkpoint_bytes = 1'024;  // checkpoint many times mid-saga
    std::vector<SagaEvent> before;
    {
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
        ASSERT_FALSE(engine->start("a", "order"));
        ASSERT_FALSE(engine->start("b", "order", {{"card_declined", "1"}}));
        ASSERT_TRUE(drive(*engine, clock));
        EXPECT_GT(engine->log_stats().checkpoints, 3u);
        before = *engine->history("b");
    }
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(fs, registry, clock, options, engine));
    ASSERT_NE(engine->history("b"), nullptr);
    EXPECT_EQ(*engine->history("b"), before);
    for (const char* id : {"a", "b"}) {
        ReplayReport report;
        EXPECT_FALSE(engine->verify(id, report)) << id;
        SagaInstance folded;
        ASSERT_FALSE(replay(*engine->history(id), folded));
        EXPECT_EQ(folded, *engine->find(id));  // the history alone rebuilds the state
    }
}

TEST(SagaReplayTest, RejectsMalformedInput) {
    Workflow wf;
    const SagaDefinition def = wf.definition();
    ReplayReport report;
    EXPECT_EQ(verify_replay(def, {}, {}, report), SagaErrc::invalid_argument);
    SagaEvent not_a_start;
    not_a_start.type = EventType::step_started;
    EXPECT_EQ(verify_replay(def, std::span(&not_a_start, 1), {}, report), SagaErrc::invalid_argument);
}

}  // namespace
}  // namespace blackbox::saga
