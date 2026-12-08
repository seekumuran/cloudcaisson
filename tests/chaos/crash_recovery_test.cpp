// The production hooks under SimDisk's power-loss model: RaftWal and the saga engine are
// killed at every fail point and every device write/sync, and must recover exactly what they
// acknowledged. Also regression tests for two bugs the chaos harness found.

#include "blackbox/chaos/fail_point.hpp"
#include "blackbox/chaos/sim_disk.hpp"
#include "blackbox/control/raft.hpp"
#include "blackbox/control/raft_wal.hpp"
#include "blackbox/saga/engine.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace blackbox::chaos {
namespace {

using control::HardState;
using control::LogEntry;
using control::PersistentState;
using control::RaftWal;
using control::Ready;

std::vector<std::byte> bytes(const std::string& s) {
    std::vector<std::byte> out;
    for (const char c : s) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

bool same(const PersistentState& a, const PersistentState& b) {
    return a.hard_state == b.hard_state && a.snapshot == b.snapshot && a.entries == b.entries;
}

/// The i-th Ready of a log being written: a term bump every few entries, a commit trailing.
Ready make_ready(std::uint64_t i) {
    Ready r;
    r.hard_state = HardState{1 + i / 4, 1 + i % 3, i > 2 ? i - 2 : 0};
    LogEntry e;
    e.index = i + 1;
    e.term = 1 + i / 4;
    e.data = bytes("entry-" + std::to_string(i) + std::string(i * 37 % 200, 'x'));
    r.entries.push_back(std::move(e));
    return r;
}

struct WalCase {
    const char* point;
    FailAction action;
};

class RaftWalCrash : public ::testing::TestWithParam<WalCase> {};

TEST_P(RaftWalCrash, RecoversEverythingAcknowledgedAtEveryCrashPoint) {
    constexpr std::uint64_t kReadies = 40;
    const WalCase param = GetParam();
    for (std::uint64_t skip = 0; skip < 60; ++skip) {
        SimDisk disk(skip + 1);
        FailPointSet points;
        points.arm(param.point, {param.action, skip, 1, 1'000'000});
        std::vector<PersistentState> states{PersistentState{}};  // states[j]: after j saves
        std::uint64_t acked = 0;
        bool died = false;
        {
            const FailPointScope scope(&points);
            std::unique_ptr<RaftWal> wal;
            PersistentState recovered;
            control::RaftWalOptions options;
            options.rewrite_bytes = 2048;  // force rewrites, and their crash windows
            try {
                if (RaftWal::open(disk, options, wal, recovered)) {
                    died = true;
                }
                for (std::uint64_t i = 0; !died && i < kReadies; ++i) {
                    const Ready r = make_ready(i);
                    PersistentState next = states.back();
                    next.hard_state = *r.hard_state;
                    next.entries.push_back(r.entries.front());
                    states.push_back(next);
                    if (wal->save(r)) {
                        died = true;  // an injected I/O error: the host fail-stops
                        break;
                    }
                    ++acked;
                    ASSERT_TRUE(same(wal->state(), states.back()));
                }
            } catch (const SimulatedCrash&) {
                died = true;
            }
        }
        disk.power_loss(PowerLoss::torn);
        std::unique_ptr<RaftWal> wal;
        PersistentState recovered;
        ASSERT_FALSE(RaftWal::open(disk, {}, wal, recovered)) << param.point << " skip " << skip;
        // Everything acknowledged survives; the one in-flight save may or may not.
        const bool ok = same(recovered, states[acked]) ||
                        (acked + 1 < states.size() && same(recovered, states[acked + 1]));
        EXPECT_TRUE(ok) << param.point << " skip " << skip << ": recovered " << recovered.entries.size()
                        << " entries, acknowledged " << acked;
        if (skip == 0) {
            EXPECT_TRUE(died) << param.point << " was never reached: the hook is missing";
        }
        if (!died) {
            break;  // the point is never reached this often; later skips change nothing
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Points, RaftWalCrash,
                         ::testing::Values(WalCase{"disk.write", FailAction::crash},
                                           WalCase{"disk.sync", FailAction::crash},
                                           WalCase{"disk.write", FailAction::error},
                                           WalCase{"disk.sync", FailAction::error},
                                           WalCase{"raft.wal.before_write", FailAction::crash},
                                           WalCase{"raft.wal.before_sync", FailAction::crash},
                                           WalCase{"raft.wal.after_sync", FailAction::crash},
                                           WalCase{"raft.wal.before_sync", FailAction::error},
                                           WalCase{"raft.wal.rewrite.before_rename", FailAction::crash}),
                         [](const ::testing::TestParamInfo<WalCase>& param_info) {
                             std::string name = std::string(param_info.param.point) + "_" + to_string(param_info.param.action);
                             for (char& c : name) {
                                 c = (c == '.') ? '_' : c;
                             }
                             return name;
                         });

TEST(RaftWalCrash, LyingFsyncLosesAcknowledgedState) {
    // The control experiment: with a disk that lies about fsync, acknowledged state is lost.
    SimDisk disk(1);
    disk.set_faults({.write_error_ppm = 0, .sync_error_ppm = 0, .torn_write_ppm = 0, .lying_fsync = true});
    std::unique_ptr<RaftWal> wal;
    PersistentState recovered;
    ASSERT_FALSE(RaftWal::open(disk, {}, wal, recovered));
    for (std::uint64_t i = 0; i < 5; ++i) {
        ASSERT_FALSE(wal->save(make_ready(i)));
    }
    wal.reset();
    disk.power_loss(PowerLoss::clean);
    // Even the generation header was never durable: the WAL is unreadable or empty.
    const std::error_code ec = RaftWal::open(disk, {}, wal, recovered);
    EXPECT_TRUE(ec || recovered.entries.empty()) << recovered.entries.size() << " entries survived";
}

// --- saga engine -------------------------------------------------------------------------------

/// A saga whose three steps each apply an idempotent effect, keyed by the step's HMAC key.
struct SagaWorld {
    saga::SagaRegistry registry;
    saga::ManualClock clock{1000};
    std::map<std::string, int> effects;  // key -> times the receiver saw it
    std::map<std::string, int> applied;  // key -> applied (deduplicated)

    SagaWorld() {
        saga::SagaDefinition def;
        def.name = "three";
        for (const char* name : {"a", "b", "c"}) {
            saga::SagaStep step;
            step.name = name;
            step.action = [this](const saga::StepContext& ctx) {
                ++effects[ctx.idempotency_key];
                applied[ctx.idempotency_key] = 1;
                return saga::StepOutcome::ok();
            };
            step.retry = saga::RetryPolicy{100, 10, 1.0, 10, 0.0};
            step.max_interruptions = 100;
            def.steps.push_back(std::move(step));
        }
        EXPECT_FALSE(registry.add(std::move(def)));
    }

    saga::SagaEngineOptions options() const {
        saga::SagaEngineOptions o;
        o.key_secret = bytes("secret");
        o.log.checkpoint_bytes = 1024;  // checkpoints (and their rename window) happen often
        return o;
    }
};

class SagaCrash : public ::testing::TestWithParam<const char*> {};

TEST_P(SagaCrash, EverySagaCompletesWithEachEffectAppliedOnce) {
    for (std::uint64_t skip = 0; skip < 40; skip += 3) {
        SagaWorld world;
        SimDisk disk(skip + 7);
        FailPointSet points;
        points.arm(GetParam(), {FailAction::crash, skip, 2, 1'000'000});
        std::unique_ptr<saga::SagaEngine> engine;
        int crashes = 0;
        bool started = false;
        for (int round = 0; round < 200; ++round) {
            const FailPointScope scope(&points);
            try {
                if (!engine) {
                    ASSERT_FALSE(saga::SagaEngine::open(disk, world.registry, world.clock, world.options(), engine));
                }
                if (!started) {
                    for (int i = 0; i < 6; ++i) {
                        const std::error_code ec = engine->start("s" + std::to_string(i), "three");
                        ASSERT_TRUE(!ec || ec == make_error_code(saga::SagaErrc::duplicate_saga)) << ec.message();
                    }
                    started = true;
                }
                ASSERT_FALSE(engine->run_until_idle());
                world.clock.advance(50);
                ASSERT_FALSE(engine->run_until_idle());
                bool done = true;
                for (int i = 0; i < 6; ++i) {
                    const saga::SagaInstance* s = engine->find("s" + std::to_string(i));
                    done = done && s != nullptr && s->status == saga::SagaStatus::completed;
                }
                if (done) {
                    break;
                }
            } catch (const SimulatedCrash&) {
                ++crashes;
                engine.reset();
                started = false;  // a start may have been lost with the power
                disk.power_loss(PowerLoss::torn);
            }
        }
        ASSERT_TRUE(engine) << GetParam() << " skip " << skip;
        for (int i = 0; i < 6; ++i) {
            const saga::SagaInstance* s = engine->find("s" + std::to_string(i));
            ASSERT_NE(s, nullptr);
            EXPECT_EQ(s->status, saga::SagaStatus::completed) << GetParam() << " skip " << skip;
        }
        EXPECT_EQ(world.applied.size(), 18u) << "every step's effect key applied exactly once";
        for (const auto& [key, times] : world.effects) {
            EXPECT_LE(times, 3) << "at-least-once, but bounded by the crashes";
        }
        if (skip == 0) {
            EXPECT_GT(crashes, 0) << GetParam() << " was never reached: the hook is missing";
        }
        if (crashes == 0) {
            break;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Points, SagaCrash,
                         ::testing::Values("saga.action.before", "saga.action.after", "saga.log.before_write",
                                           "saga.log.before_sync", "saga.log.after_sync",
                                           "saga.log.checkpoint.before_rename", "disk.write", "disk.sync"),
                         [](const ::testing::TestParamInfo<const char*>& param_info) {
                             std::string name = param_info.param;
                             for (char& c : name) {
                                 c = (c == '.') ? '_' : c;
                             }
                             return name;
                         });

TEST(SagaCrash, ReplayVerificationDoesNotFireTheProcessFailPoints) {
    // Regression: SagaEngine::open replay-verifies unfinished sagas by re-driving a private
    // engine; that engine used to hit the process's armed fail points, so a crash armed for
    // the next real action fired inside open() and the worker could never restart.
    SagaWorld world;
    SimDisk disk(1);
    {
        FailPointSet setup;
        const FailPointScope scope(&setup);
        std::unique_ptr<saga::SagaEngine> engine;
        ASSERT_FALSE(saga::SagaEngine::open(disk, world.registry, world.clock, world.options(), engine));
        ASSERT_FALSE(engine->start("s", "three"));
        ASSERT_FALSE(engine->poll());  // step a done; the saga is unfinished
        ASSERT_EQ(engine->find("s")->status, saga::SagaStatus::running);
        ASSERT_EQ(engine->find("s")->completed.size(), 1u);
    }
    FailPointSet points;
    points.arm("saga.action.after", {FailAction::crash, 0, 1, 1'000'000});
    points.arm("saga.log.before_sync", {FailAction::crash, 0, 1, 1'000'000});
    const FailPointScope scope(&points);
    std::unique_ptr<saga::SagaEngine> engine;
    EXPECT_NO_THROW({ ASSERT_FALSE(saga::SagaEngine::open(disk, world.registry, world.clock, world.options(), engine)); });
    ASSERT_TRUE(engine);
    EXPECT_EQ(engine->stats().replays_verified, 1u);
    EXPECT_EQ(points.fired(), 0u);
    EXPECT_EQ(points.hits("saga.action.after"), 0u) << "replay's hits must not count either";
}

TEST(SagaCrash, ACrashInsideAnActionKillsTheProcessInsteadOfFailingTheStep) {
    // SagaEngine::invoke turns exceptions from user code into retryable failures; a simulated
    // crash must instead unwind out of the engine, like a real process death.
    saga::SagaRegistry registry;
    saga::SagaDefinition def;
    def.name = "one";
    saga::SagaStep step;
    step.name = "s";
    step.action = [](const saga::StepContext&) {
        static_cast<void>(fail_point("test.inside_action"));
        return saga::StepOutcome::ok();
    };
    def.steps.push_back(std::move(step));
    ASSERT_FALSE(registry.add(std::move(def)));
    saga::ManualClock clock(10);
    SimDisk disk(1);
    FailPointSet points;
    points.arm("test.inside_action", {FailAction::crash, 0, 1, 1'000'000});
    const FailPointScope scope(&points);
    saga::SagaEngineOptions options;
    options.key_secret = bytes("k");
    std::unique_ptr<saga::SagaEngine> engine;
    ASSERT_FALSE(saga::SagaEngine::open(disk, registry, clock, options, engine));
    ASSERT_FALSE(engine->start("x", "one"));
    EXPECT_THROW(static_cast<void>(engine->poll()), SimulatedCrash);
    engine.reset();
    disk.power_loss(PowerLoss::clean);
    ASSERT_FALSE(saga::SagaEngine::open(disk, registry, clock, options, engine));
    EXPECT_EQ(engine->stats().interrupted, 1u) << "the attempt is recorded as interrupted, not failed";
    clock.advance(60'000);  // past the retry backoff of the interrupted attempt
    ASSERT_FALSE(engine->run_until_idle());
    EXPECT_EQ(engine->find("x")->status, saga::SagaStatus::completed);
}

// --- raft ---------------------------------------------------------------------------------------

TEST(RaftSnapshotReorder, SnapshotCoveringAPrefixOfTheLogKeepsTheSuffix) {
    // Regression (found by bb-chaos storm seed 9): a follower whose log already contains the
    // snapshot's last entry must keep the entries after it (Raft Figure 13, step 6). It used
    // to discard its whole log, falling below what it had acknowledged; the leader then
    // ignored its rejections as stale and never replicated to it again.
    control::RaftConfig config;
    config.id = 2;
    config.voters = {1, 2, 3};
    config.seed = 7;
    std::unique_ptr<control::RaftNode> node;
    ASSERT_FALSE(control::RaftNode::create(config, node));

    control::Message append;
    append.type = control::MessageType::append_entries;
    append.from = 1;
    append.to = 2;
    append.term = 1;
    for (control::Index i = 1; i <= 5; ++i) {
        append.entries.push_back(LogEntry{1, i, control::EntryType::normal, bytes("e" + std::to_string(i))});
    }
    ASSERT_FALSE(node->step(append));
    control::Ready ready = node->take_ready();
    ASSERT_EQ(ready.messages.size(), 1u);
    EXPECT_EQ(ready.messages.front().match_index, 5u);  // acknowledged through 5

    control::Message snap;
    snap.type = control::MessageType::install_snapshot;
    snap.from = 1;
    snap.to = 2;
    snap.term = 1;
    snap.snapshot = control::Snapshot{control::SnapshotMeta{3, 1, {{1, {}}, {2, {}}, {3, {}}}}, bytes("image@3")};
    ASSERT_FALSE(node->step(snap));
    ready = node->take_ready();
    EXPECT_FALSE(ready.snapshot) << "nothing to install: the log already holds it";
    ASSERT_EQ(ready.messages.size(), 1u);
    EXPECT_TRUE(ready.messages.front().success);
    EXPECT_EQ(ready.messages.front().match_index, 3u);
    const control::RaftStatus st = node->status();
    EXPECT_EQ(st.last_index, 5u) << "entries 4..5 were acknowledged and must be kept";
    EXPECT_EQ(st.commit, 3u);
    ASSERT_EQ(ready.committed_entries.size(), 3u);
    EXPECT_EQ(ready.committed_entries.back().index, 3u);
}

TEST(RaftSnapshotReorder, ConflictingSnapshotStillReplacesTheLog) {
    control::RaftConfig config;
    config.id = 2;
    config.voters = {1, 2, 3};
    config.seed = 7;
    std::unique_ptr<control::RaftNode> node;
    ASSERT_FALSE(control::RaftNode::create(config, node));
    control::Message append;
    append.type = control::MessageType::append_entries;
    append.from = 1;
    append.to = 2;
    append.term = 1;
    for (control::Index i = 1; i <= 5; ++i) {
        append.entries.push_back(LogEntry{1, i, control::EntryType::normal, bytes("old")});
    }
    ASSERT_FALSE(node->step(append));
    static_cast<void>(node->take_ready());
    control::Message snap;
    snap.type = control::MessageType::install_snapshot;
    snap.from = 3;
    snap.to = 2;
    snap.term = 2;
    snap.snapshot = control::Snapshot{control::SnapshotMeta{4, 2, {{1, {}}, {2, {}}, {3, {}}}}, bytes("image@4")};
    ASSERT_FALSE(node->step(snap));
    const control::Ready ready = node->take_ready();
    ASSERT_TRUE(ready.snapshot);
    EXPECT_EQ(node->status().last_index, 4u);
    EXPECT_EQ(node->status().snapshot_index, 4u);
}

}  // namespace
}  // namespace blackbox::chaos
