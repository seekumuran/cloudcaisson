// Zero duplicate side effects under worker and receiver crashes.
//
// A "bank" node (its own disk, an IdempotencyStore) receives money movements from saga steps,
// each tagged with the step's HMAC idempotency key. Worker nodes (SagaEngine on the worker
// disk) are killed after every possible number of durable writes — including the window after
// the bank committed a movement but before the worker recorded the step's result — and the
// bank node is killed after each of its commits. A fresh worker node takes over from the
// surviving disk image every time. Afterwards the bank's durable records are audited:
//   - every logical effect (saga x step x execution, forward or compensating) is committed
//     exactly once, and nothing else is committed;
//   - balances are conserved;
//   - every saga's history replays deterministically against the definition.
// A control receiver that ignores keys is run through the same crashes to show the harness
// does detect duplicates when they happen.

#include "saga/saga_test_util.hpp"

#include "blackbox/saga/engine.hpp"
#include "blackbox/saga/idempotency.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace blackbox::saga {
namespace {

using storage::lsm::MemoryFileSystem;

std::vector<std::byte> secret(std::string_view s) {
    const auto b = std::as_bytes(std::span(s.data(), s.size()));
    return {b.begin(), b.end()};
}

std::span<const std::byte> bytes_of(const std::string& s) { return std::as_bytes(std::span(s.data(), s.size())); }

/// Request/payload: "<key hex>|<account>=<delta>".
struct Movement {
    std::string key;
    std::string account;
    long long delta{0};

    static Movement parse(std::span<const std::byte> payload) {
        const std::string text(reinterpret_cast<const char*>(payload.data()), payload.size());
        const std::size_t bar = text.find('|');
        const std::size_t eq = text.find('=');
        return Movement{text.substr(0, bar), text.substr(bar + 1, eq - bar - 1), std::stoll(text.substr(eq + 1))};
    }
};

/// The receiving service. Its state exists only as committed IdempotencyStore records.
class BankNode {
public:
    MemoryFileSystem disk;
    bool idempotent{true};  ///< false: the control receiver that applies every delivery
    std::uint64_t deliveries{0};
    std::uint64_t replayed{0};
    std::uint64_t crashes{0};
    std::int64_t crash_after_commits{-1};  ///< Kill the node when this many commits are done.

    std::error_code request(const IdempotencyKey& key, const std::string& account, long long delta) {
        ++deliveries;
        const std::string body = key.hex() + "|" + account + "=" + std::to_string(delta);
        if (!idempotent) {
            naive_applied_.push_back(body);
            return {};
        }
        if (!store_) {
            balance_.clear();  // restart: state is rebuilt from the disk
            if (std::error_code ec = IdempotencyStore::open(disk, applier(), store_)) {
                return ec;
            }
        }
        if (crash_after_commits >= 0 && commits_ == static_cast<std::uint64_t>(crash_after_commits)) {
            disk.set_write_budget(0);  // the next commit dies mid-write
        }
        std::string response;
        Disposition disposition{};
        const IdempotencyStore::Decide decide = [](std::span<const std::byte> request, IdempotentCommit& out) {
            out.payload.assign(request.begin(), request.end());
            out.response = "applied";
            return std::error_code{};
        };
        if (std::error_code ec = store_->submit(key, bytes_of(body), decide, response, disposition)) {
            store_.reset();  // the node died; it restarts on the next request
            ++crashes;
            crash_after_commits = -1;
            disk.set_write_budget(-1);
            return ec;
        }
        if (disposition == Disposition::executed) {
            ++commits_;
        } else {
            ++replayed;
        }
        return {};
    }

    /// Reads the bank's durable records from scratch: per-key commit counts and balances.
    struct Audit {
        std::map<std::string, int> commits_per_key;
        std::map<std::string, long long> balance;
    };
    [[nodiscard]] Audit audit() {
        Audit a;
        if (!idempotent) {
            for (const std::string& body : naive_applied_) {
                const Movement m = Movement::parse(bytes_of(body));
                ++a.commits_per_key[m.key];
                a.balance[m.account] += m.delta;
            }
            return a;
        }
        auto image = disk.snapshot();
        std::unique_ptr<IdempotencyStore> reader;
        EXPECT_FALSE(IdempotencyStore::open(*image, [&](std::span<const std::byte> payload) {
            const Movement m = Movement::parse(payload);
            ++a.commits_per_key[m.key];
            a.balance[m.account] += m.delta;
        }, reader));
        return a;
    }

private:
    IdempotencyStore::Apply applier() {
        return [this](std::span<const std::byte> payload) {
            const Movement m = Movement::parse(payload);
            balance_[m.account] += m.delta;
        };
    }

    std::unique_ptr<IdempotencyStore> store_;
    std::map<std::string, long long> balance_;
    std::uint64_t commits_{0};
    std::vector<std::string> naive_applied_;
};

long long amount_of(const StepContext& c) { return std::stoll(c.data.at("amount")); }

/// debit(from) -> credit(to) -> notify, every money movement through the bank with the
/// step's idempotency key. A fresh instance plays a fresh worker process.
SagaDefinition transfer_definition(BankNode& bank) {
    const auto move = [&bank](const StepContext& c, const char* who, long long sign) {
        if (bank.request(c.key, c.data.at(who), sign * amount_of(c))) {
            return StepOutcome::retryable("bank unavailable");
        }
        return StepOutcome::ok();
    };
    const RetryPolicy retry{20, 0, 1.0, 0, 0.0};
    SagaDefinition d;
    d.name = "transfer";
    d.steps.push_back(SagaStep{
        .name = "debit",
        .action = [move](const StepContext& c) { return move(c, "from", -1); },
        .compensation = [move](const StepContext& c) { return move(c, "from", +1); },
        .retry = retry,
        .compensation_retry = retry,
        .compensate_on_failure = false,
        .max_interruptions = 10,
    });
    d.steps.push_back(SagaStep{
        .name = "credit",
        .action =
            [move](const StepContext& c) {
                if (c.data.contains("closed")) {
                    return StepOutcome::fatal("destination account closed");
                }
                return move(c, "to", +1);
            },
        .compensation = [move](const StepContext& c) { return move(c, "to", -1); },
        .retry = retry,
        .compensation_retry = retry,
        .compensate_on_failure = false,
        .max_interruptions = 10,
    });
    d.steps.push_back(SagaStep{
        .name = "notify",
        .action = [](const StepContext&) { return StepOutcome::ok(); },
        .compensation = {},
        .retry = RetryPolicy{1, 0, 1.0, 0, 0.0},
        .compensation_retry = RetryPolicy{1, 0, 1.0, 0, 0.0},
        .compensate_on_failure = false,
        .max_interruptions = 10,
    });
    return d;
}

struct Order {
    std::string id;
    bool closed;
};
const std::vector<Order> kOrders{{"t-1", false}, {"t-bad", true}, {"t-2", false}};

/// One worker process: submits whatever is not yet durable, then drives until idle.
/// False once its storage fails (the process is dead).
bool run_worker(SagaEngine& engine, ManualClock& clock) {
    for (const Order& o : kOrders) {
        if (engine.find(o.id) == nullptr) {
            SagaData input{{"from", "alice"}, {"to", "bob"}, {"amount", "10"}};
            if (o.closed) {
                input.emplace("closed", "1");
            }
            if (engine.start(o.id, "transfer", input)) {
                return false;
            }
        }
    }
    for (int i = 0; i < 10'000; ++i) {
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
}

SagaEngineOptions worker_options() {
    SagaEngineOptions options;
    options.key_secret = secret("fleet-secret");
    options.log.checkpoint_bytes = 2'048;  // crash inside checkpoints too
    return options;
}

/// The logical effects the three orders must have, exactly once each:
/// t-1 and t-2 debit + credit; t-bad debit + the debit's compensation.
constexpr std::size_t kExpectedEffects = 6;

struct Outcome {
    BankNode::Audit audit;
    std::uint64_t replayed{0};
    bool worker_crashed{false};
};

/// Kills the first worker after `worker_writes` writes (-1: never) and the bank after
/// `bank_commits` commits (-1: never); a second worker node finishes the job.
Outcome run_scenario(std::int64_t worker_writes, std::int64_t bank_commits, bool idempotent_bank) {
    BankNode bank;
    bank.idempotent = idempotent_bank;
    bank.crash_after_commits = bank_commits;
    MemoryFileSystem worker_disk;
    ManualClock clock{1'000};
    Outcome out;
    {
        SagaRegistry registry;  // worker node A
        EXPECT_FALSE(registry.add(transfer_definition(bank)));
        worker_disk.set_write_budget(worker_writes);
        std::unique_ptr<SagaEngine> engine;
        if (!SagaEngine::open(worker_disk, registry, clock, worker_options(), engine)) {
            out.worker_crashed = !run_worker(*engine, clock);
        } else {
            out.worker_crashed = true;
        }
    }
    worker_disk.set_write_budget(-1);
    SagaRegistry registry;  // worker node B takes over the same storage
    EXPECT_FALSE(registry.add(transfer_definition(bank)));
    std::unique_ptr<SagaEngine> engine;
    const std::error_code ec = SagaEngine::open(worker_disk, registry, clock, worker_options(), engine);
    EXPECT_FALSE(ec) << ec.message();
    if (ec) {
        return out;
    }
    EXPECT_TRUE(run_worker(*engine, clock));
    EXPECT_EQ(engine->find("t-1")->status, SagaStatus::completed);
    EXPECT_EQ(engine->find("t-2")->status, SagaStatus::completed);
    EXPECT_EQ(engine->find("t-bad")->status, SagaStatus::compensated);
    for (const Order& o : kOrders) {
        ReplayReport report;
        EXPECT_FALSE(engine->verify(o.id, report)) << o.id << " is not replay-deterministic";
    }
    out.audit = bank.audit();
    out.replayed = bank.replayed;
    return out;
}

void expect_exactly_once(const BankNode::Audit& audit) {
    EXPECT_EQ(audit.commits_per_key.size(), kExpectedEffects);
    for (const auto& [key, count] : audit.commits_per_key) {
        EXPECT_EQ(count, 1) << "effect " << key << " committed " << count << " times";
    }
    EXPECT_EQ(audit.balance.at("alice"), -20);
    EXPECT_EQ(audit.balance.at("bob"), 20);
}

std::int64_t clean_run_writes() {
    BankNode bank;
    MemoryFileSystem disk;
    ManualClock clock{1'000};
    SagaRegistry registry;
    EXPECT_FALSE(registry.add(transfer_definition(bank)));
    std::unique_ptr<SagaEngine> engine;
    EXPECT_FALSE(SagaEngine::open(disk, registry, clock, worker_options(), engine));
    EXPECT_TRUE(run_worker(*engine, clock));
    EXPECT_GT(engine->log_stats().checkpoints, 0u);
    // One write per append, one per generation created.
    return static_cast<std::int64_t>(engine->log_stats().records + engine->log_stats().checkpoints + 1);
}

TEST(SagaExactlyOnceTest, NoDuplicateEffectsWhateverWriteTheWorkerDiesAfter) {
    const std::int64_t writes = clean_run_writes();
    ASSERT_GT(writes, 25);
    std::uint64_t replayed = 0;
    for (std::int64_t w = 0; w <= writes; ++w) {
        SCOPED_TRACE("worker dies after " + std::to_string(w) + " writes");
        const Outcome o = run_scenario(w, -1, true);
        expect_exactly_once(o.audit);
        replayed += o.replayed;
    }
    // Duplicates really were delivered (worker died between the bank commit and its own
    // record) and the bank answered them from its records instead of re-applying.
    EXPECT_GT(replayed, 0u);
}

TEST(SagaExactlyOnceTest, NoDuplicateEffectsWhenWorkerAndBankBothCrash) {
    const std::int64_t writes = clean_run_writes();
    for (std::int64_t bank_commits = 0; bank_commits <= 5; ++bank_commits) {
        for (std::int64_t w = 0; w <= writes; w += 3) {
            SCOPED_TRACE("bank dies after " + std::to_string(bank_commits) + " commits, worker after " +
                         std::to_string(w) + " writes");
            const Outcome o = run_scenario(w, bank_commits, true);
            expect_exactly_once(o.audit);
        }
    }
}

TEST(SagaExactlyOnceTest, ControlReceiverWithoutIdempotencyDoesDuplicate) {
    // The same crashes against a receiver that ignores keys: the audit must catch duplicates,
    // otherwise the tests above would prove nothing.
    const std::int64_t writes = clean_run_writes();
    int scenarios_with_duplicates = 0;
    for (std::int64_t w = 0; w <= writes; ++w) {
        const Outcome o = run_scenario(w, -1, false);
        for (const auto& [key, count] : o.audit.commits_per_key) {
            if (count > 1) {
                ++scenarios_with_duplicates;
                break;
            }
        }
    }
    EXPECT_GT(scenarios_with_duplicates, 0);
}

TEST(SagaExactlyOnceTest, WorkerDiesBetweenBankCommitAndStepResult) {
    // The precise dangerous window: the bank has committed the debit, the worker has not
    // recorded it. The next worker re-delivers under the same key and the bank replays it.
    BankNode bank;
    MemoryFileSystem worker_disk;
    ManualClock clock{1'000};
    std::unique_ptr<MemoryFileSystem> image;
    {
        SagaRegistry registry;
        SagaDefinition def = transfer_definition(bank);
        const StepFn real = def.steps[0].action;
        def.steps[0].action = [&](const StepContext& c) {
            StepOutcome o = real(c);
            if (!image) {
                image = worker_disk.snapshot();  // the worker dies right here
            }
            return o;
        };
        ASSERT_FALSE(registry.add(std::move(def)));
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(worker_disk, registry, clock, worker_options(), engine));
        ASSERT_FALSE(engine->start("t-1", "transfer", {{"from", "alice"}, {"to", "bob"}, {"amount", "10"}}));
        ASSERT_FALSE(engine->poll());
    }
    ASSERT_TRUE(image);
    EXPECT_EQ(bank.deliveries, 1u);

    SagaRegistry registry;  // worker node B, from the image the dead worker left
    ASSERT_FALSE(registry.add(transfer_definition(bank)));
    std::unique_ptr<SagaEngine> engine;
    ASSERT_FALSE(SagaEngine::open(*image, registry, clock, worker_options(), engine));
    EXPECT_EQ(engine->stats().interrupted, 1u);
    EXPECT_EQ(engine->stats().replays_verified, 1u);
    ASSERT_TRUE(testing::drive(*engine, clock));
    EXPECT_EQ(engine->find("t-1")->status, SagaStatus::completed);
    EXPECT_EQ(bank.deliveries, 3u);  // debit twice (same key), credit once
    EXPECT_EQ(bank.replayed, 1u);
    const BankNode::Audit audit = bank.audit();
    EXPECT_EQ(audit.commits_per_key.size(), 2u);
    EXPECT_EQ(audit.balance.at("alice"), -10);
    EXPECT_EQ(audit.balance.at("bob"), 10);

    // The re-delivered key is the one the history recorded for that execution.
    const std::vector<SagaEvent>& history = *engine->history("t-1");
    std::vector<std::string> debit_keys;
    for (const SagaEvent& e : history) {
        if (e.type == EventType::step_started && e.step == 0) {
            debit_keys.push_back(e.idempotency_key);
        }
    }
    ASSERT_EQ(debit_keys.size(), 2u);
    EXPECT_EQ(debit_keys[0], debit_keys[1]);
    EXPECT_EQ(debit_keys[0], engine->key_for(*engine->find("t-1"), 0, false, 1).hex());
}

TEST(SagaExactlyOnceTest, ReplayVerificationStopsAWorkerWithTheWrongSecret) {
    // A worker that derives different keys would re-execute effects the bank already has. The
    // replay check on open() refuses to resume rather than let that happen.
    const auto crash_mid_debit = [](BankNode& bank, MemoryFileSystem& disk, ManualClock& clock) {
        SagaRegistry registry;
        SagaDefinition def = transfer_definition(bank);
        bool dead = false;
        const StepFn real = def.steps[0].action;
        def.steps[0].action = [&](const StepContext& c) {
            StepOutcome o = real(c);
            disk.set_write_budget(0);  // dies before recording the result
            dead = true;
            return o;
        };
        EXPECT_FALSE(registry.add(std::move(def)));
        std::unique_ptr<SagaEngine> engine;
        EXPECT_FALSE(SagaEngine::open(disk, registry, clock, worker_options(), engine));
        EXPECT_FALSE(engine->start("t-1", "transfer", {{"from", "alice"}, {"to", "bob"}, {"amount", "10"}}));
        EXPECT_TRUE(engine->poll());
        EXPECT_TRUE(dead);
        disk.set_write_budget(-1);
    };
    {
        BankNode bank;
        MemoryFileSystem disk;
        ManualClock clock;
        crash_mid_debit(bank, disk, clock);
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(transfer_definition(bank)));
        SagaEngineOptions rotated = worker_options();
        rotated.key_secret = secret("rotated-secret");
        std::unique_ptr<SagaEngine> engine;
        EXPECT_EQ(SagaEngine::open(disk, registry, clock, rotated, engine), SagaErrc::nondeterministic);
        EXPECT_EQ(bank.audit().commits_per_key.size(), 1u);
    }
    {
        // Without the check, the same mistake double-debits: this is what it prevents.
        BankNode bank;
        MemoryFileSystem disk;
        ManualClock clock;
        crash_mid_debit(bank, disk, clock);
        SagaRegistry registry;
        ASSERT_FALSE(registry.add(transfer_definition(bank)));
        SagaEngineOptions rotated = worker_options();
        rotated.key_secret = secret("rotated-secret");
        rotated.verify_on_open = false;
        std::unique_ptr<SagaEngine> engine;
        ASSERT_FALSE(SagaEngine::open(disk, registry, clock, rotated, engine));
        ASSERT_TRUE(testing::drive(*engine, clock));
        EXPECT_EQ(bank.audit().balance.at("alice"), -20);  // debited twice
    }
}

}  // namespace
}  // namespace blackbox::saga
