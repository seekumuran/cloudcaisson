// Approval gates in front of real bb-saga workflows and AI tool calls.

#include "blackbox/hitl/integrations.hpp"

#include "hitl_test_support.hpp"

#include <gtest/gtest.h>
#include <utility>

namespace {

using namespace blackbox;
using namespace blackbox::hitl;
using namespace blackbox::hitl::testing;
namespace lsm = blackbox::storage::lsm;

saga::RetryPolicy quick(std::uint32_t attempts) { return saga::RetryPolicy{attempts, 1, 1.0, 1, 0.0}; }

// ------------------------------------------------------------------------------- workflows

class WorkflowGateTest : public ::testing::Test {
protected:
    lsm::MemoryFileSystem fs;
    saga::ManualClock clock{static_cast<std::uint64_t>(kStart)};
    ApproverDirectory directory;
    Person treasurer, cfo;
    std::unique_ptr<ApprovalGate> gate;
    std::shared_ptr<WorkflowWaker> waker;
    saga::SagaRegistry registry;
    std::unique_ptr<saga::SagaEngine> engine;

    int reserved{0};
    int released{0};
    int transfers{0};
    int transfer_failures_left{0};
    std::set<std::string> transfer_keys;

    void SetUp() override {
        treasurer = enroll(directory, "user:tara", "acme", {"treasury"}, 0x10);
        cfo = enroll(directory, "user:carl", "acme", {"cfo"}, 0x30);
        saga::SagaDefinition d;
        d.name = "payout";
        d.steps.push_back(saga::SagaStep{
            .name = "reserve",
            .action = [this](const saga::StepContext&) {
                ++reserved;
                return saga::StepOutcome::ok();
            },
            .compensation = [this](const saga::StepContext&) {
                ++released;
                return saga::StepOutcome::ok();
            },
            .retry = quick(3),
        });
        GatedStep spec;
        spec.action = "saga:payout.transfer";
        spec.describe = [](const saga::StepContext& c) {
            StepApproval a;
            a.tenant = c.data.at("tenant");
            a.requester = c.data.at("requester");
            a.summary = "Pay " + c.data.at("amount") + " USD to " + c.data.at("iban");
            a.attributes = {{"amount", c.data.at("amount")}, {"currency", "USD"}, {"iban", c.data.at("iban")}};
            const std::string body = c.data.at("amount") + "|" + c.data.at("iban");
            for (const char ch : body) {
                a.payload.push_back(static_cast<std::byte>(ch));
            }
            return a;
        };
        d.steps.push_back(saga::SagaStep{
            .name = "transfer",
            .action = gated_step(*gate_ref(), spec,
                                 [this](const saga::StepContext& c) {
                                     if (transfer_failures_left > 0) {
                                         --transfer_failures_left;
                                         return saga::StepOutcome::retryable("bank timeout");
                                     }
                                     ++transfers;
                                     transfer_keys.insert(c.idempotency_key);
                                     return saga::StepOutcome::ok();
                                 }),
            .compensation = {},
            .retry = quick(3),
        });
        d.steps.push_back(saga::SagaStep{
            .name = "notify",
            .action = [](const saga::StepContext&) { return saga::StepOutcome::ok(); },
            .compensation = {},
        });
        ASSERT_FALSE(registry.add(std::move(d)));
        restart();
    }

    /// The step closures hold a reference to the gate, so it is opened once, before the steps.
    ApprovalGate* gate_ref() {
        if (!gate) {
            open_gate();
        }
        return gate.get();
    }

    void open_gate() {
        ASSERT_FALSE(ApprovalGate::open(&fs, directory, standard_policy(),
                                        [this] { return static_cast<std::int64_t>(clock.now_ms()); }, {}, gate));
    }

    void restart() {
        engine.reset();
        // The gate object stays (closures reference it); reopening it from the log is tested in
        // RestartWhileSuspended through a second gate over the same files.
        waker = std::make_shared<WorkflowWaker>(*gate);
        saga::SagaEngineOptions options;
        options.key_secret.assign(32, std::byte{0x5a});
        ASSERT_FALSE(saga::SagaEngine::open(fs, registry, clock, options, engine));
    }

    void start(const std::string& id, const std::string& amount) {
        ASSERT_FALSE(engine->start(id, "payout",
                                   {{"tenant", "acme"}, {"requester", "user:rita"}, {"amount", amount},
                                    {"iban", "DE89370400440532013000"}}));
        ASSERT_FALSE(engine->run_until_idle());
    }

    ApprovalRequest pending_request() {
        const auto pending = gate->pending("acme");
        EXPECT_EQ(pending.size(), 1u);
        return pending.empty() ? ApprovalRequest{} : pending.front().request;
    }

    const saga::SagaInstance& saga(const std::string& id) { return *engine->find(id); }

    void settle() {
        waker->pump(*engine);
        ASSERT_FALSE(engine->run_until_idle());
    }

    void expect_deterministic(const std::string& id) {
        saga::ReplayReport report;
        EXPECT_FALSE(engine->verify(id, report)) << (report.divergence ? report.divergence->reason : "");
        EXPECT_TRUE(report.deterministic);
    }
};

TEST_F(WorkflowGateTest, LowRiskStepsRunWithoutApproval) {
    start("p-small", "500.00");
    EXPECT_EQ(saga("p-small").status, saga::SagaStatus::completed);
    EXPECT_EQ(transfers, 1);
    EXPECT_EQ(gate->stats().requests, 0u);
}

TEST_F(WorkflowGateTest, HighRiskStepSuspendsUntilQuorumThenRunsOnce) {
    start("p-big", "250000.00");
    const saga::SagaInstance& s = saga("p-big");
    EXPECT_EQ(s.status, saga::SagaStatus::running);
    EXPECT_EQ(s.current, 1u);
    EXPECT_EQ(s.steps[1].status, saga::StepStatus::suspended);
    EXPECT_EQ(s.steps[1].attempts, 0u);  // waiting does not spend the retry budget
    EXPECT_EQ(transfers, 0);
    const ApprovalRequest q = pending_request();
    EXPECT_EQ(q.attributes.at("saga"), "p-big");
    EXPECT_EQ(q.rule, "large-payouts");
    EXPECT_EQ(engine->next_wakeup(), static_cast<std::uint64_t>(q.expires_at_ms));

    // Time passes; nothing runs while it waits.
    clock.advance(10 * 60 * 1000);
    ASSERT_FALSE(engine->run_until_idle());
    EXPECT_EQ(transfers, 0);

    ASSERT_FALSE(gate->decide(treasurer.sign(q, Verdict::approve, static_cast<std::int64_t>(clock.now_ms()))));
    settle();
    EXPECT_EQ(saga("p-big").steps[1].status, saga::StepStatus::suspended);  // 1 of 2: still waiting
    ASSERT_FALSE(gate->decide(cfo.sign(q, Verdict::approve, static_cast<std::int64_t>(clock.now_ms()))));
    settle();
    ASSERT_EQ(saga("p-big").status, saga::SagaStatus::completed);
    ASSERT_EQ(transfers, 1);
    ASSERT_EQ(transfer_keys.size(), 1u);
    const ApprovalRecord record = *gate->find(q.id);
    EXPECT_EQ(record.state, RequestState::consumed);
    EXPECT_EQ(record.consumer, *transfer_keys.begin());  // bound to that step execution's key
    expect_deterministic("p-big");
    EXPECT_EQ(engine->stats().suspensions, 1u);
}

TEST_F(WorkflowGateTest, RejectionCompensates) {
    start("p-rej", "50000.00");
    const ApprovalRequest q = pending_request();
    ASSERT_FALSE(gate->decide(cfo.sign(q, Verdict::reject, kStart + 1, "beneficiary not verified")));
    settle();
    EXPECT_EQ(saga("p-rej").status, saga::SagaStatus::compensated);
    EXPECT_EQ(transfers, 0);
    EXPECT_EQ(released, 1);
    EXPECT_NE(saga("p-rej").failure.find("beneficiary not verified"), std::string::npos) << saga("p-rej").failure;
    expect_deterministic("p-rej");
}

TEST_F(WorkflowGateTest, ExpiryCompensatesWithoutAnySignal) {
    start("p-exp", "50000.00");
    const ApprovalRequest q = pending_request();
    clock.set(static_cast<std::uint64_t>(q.expires_at_ms));
    ASSERT_FALSE(engine->run_until_idle());  // the saga wakes at expiry by itself
    EXPECT_EQ(saga("p-exp").status, saga::SagaStatus::compensated);
    EXPECT_EQ(gate->find(q.id)->state, RequestState::expired);
    EXPECT_EQ(transfers, 0);
    expect_deterministic("p-exp");
}

TEST_F(WorkflowGateTest, CancellingASuspendedSagaCompensates) {
    start("p-cancel", "50000.00");
    ASSERT_FALSE(engine->cancel("p-cancel", "customer withdrew"));
    ASSERT_FALSE(engine->run_until_idle());
    EXPECT_EQ(saga("p-cancel").status, saga::SagaStatus::compensated);
    EXPECT_EQ(released, 1);
    expect_deterministic("p-cancel");
}

TEST_F(WorkflowGateTest, RetriesAfterApprovalReuseItWithoutNewSignOff) {
    transfer_failures_left = 2;
    start("p-retry", "50000.00");
    const ApprovalRequest q = pending_request();
    ASSERT_FALSE(gate->decide(treasurer.sign(q, Verdict::approve, kStart)));
    ASSERT_FALSE(gate->decide(cfo.sign(q, Verdict::approve, kStart)));
    settle();
    for (int i = 0; i < 5 && saga("p-retry").status == saga::SagaStatus::running; ++i) {
        clock.advance(10);
        ASSERT_FALSE(engine->run_until_idle());
    }
    EXPECT_EQ(saga("p-retry").status, saga::SagaStatus::completed);
    EXPECT_EQ(transfers, 1);
    EXPECT_EQ(transfer_keys.size(), 1u);
    EXPECT_EQ(gate->stats().requests, 1u);
    expect_deterministic("p-retry");
}

TEST_F(WorkflowGateTest, RestartWhileSuspended) {
    start("p-restart", "50000.00");
    const ApprovalRequest q = pending_request();
    // The process dies: the engine reopens from its log, and the gate's log is re-read by a
    // second gate to prove it recovers the pending request.
    restart();
    std::unique_ptr<ApprovalGate> recovered;
    ASSERT_FALSE(ApprovalGate::open(&*fs.snapshot(), directory, standard_policy(), [] { return kStart; }, {}, recovered));
    EXPECT_EQ(recovered->find(q.id)->state, RequestState::pending);
    EXPECT_EQ(saga("p-restart").steps[1].status, saga::StepStatus::suspended);
    ASSERT_FALSE(gate->decide(treasurer.sign(q, Verdict::approve, kStart)));
    ASSERT_FALSE(gate->decide(cfo.sign(q, Verdict::approve, kStart)));
    settle();  // the new waker knows which saga to wake from the request itself
    EXPECT_EQ(saga("p-restart").status, saga::SagaStatus::completed);
    EXPECT_EQ(transfers, 1);
    expect_deterministic("p-restart");
}

TEST_F(WorkflowGateTest, SignalIsOnlyForSuspendedSteps) {
    start("p-small", "10.00");
    EXPECT_EQ(engine->signal("p-small"), saga::SagaErrc::invalid_state);
    EXPECT_EQ(engine->signal("nope"), saga::SagaErrc::saga_not_found);
}

// ------------------------------------------------------------------------------ tool calls

class ToolGateTest : public ::testing::Test {
protected:
    ApproverDirectory directory;
    std::int64_t now{kStart};
    std::unique_ptr<ApprovalGate> gate;
    std::unique_ptr<ToolGateway> tools;
    Person admin, agent_key;
    int deletes{0};
    int transfers{0};

    void SetUp() override {
        admin = enroll(directory, "user:ada", "acme", {"admin"}, 0x50);
        // The agent also holds an approver key (e.g. a mis-provisioned service): it still may not
        // approve its own calls.
        agent_key = enroll(directory, "agent:copilot", "acme", {"admin"}, 0x70);
        ASSERT_FALSE(ApprovalGate::open(nullptr, directory, standard_policy(), [this] { return now; }, {}, gate));
        tools = std::make_unique<ToolGateway>(*gate);
        ASSERT_TRUE(tools->register_tool(Tool{"crm.delete_customer", {"customer_id"},
                                              [this](const ToolCall&, const std::string& args) {
                                                  ++deletes;
                                                  return ToolOutput{true, "deleted " + args};
                                              }}));
        ASSERT_TRUE(tools->register_tool(Tool{"bank.transfer", {"amount", "currency"},
                                              [this](const ToolCall&, const std::string&) {
                                                  ++transfers;
                                                  return ToolOutput{true, "sent"};
                                              }}));
        EXPECT_FALSE(tools->register_tool(Tool{"bank.transfer", {}, [](const ToolCall&, const std::string&) {
                                                   return ToolOutput{};
                                               }}));
    }

    ToolCall call(std::string id, std::string tool, std::string args) {
        return ToolCall{std::move(id), std::move(tool), std::move(args), "agent:copilot", "user:rita", "acme"};
    }
};

TEST_F(ToolGateTest, LowRiskCallsRunImmediately) {
    const ToolResult r = tools->invoke(call("t1", "bank.transfer", R"({"amount": "25.00", "currency": "USD"})"));
    EXPECT_EQ(r.status, ToolResult::Status::executed) << r.message;
    EXPECT_EQ(transfers, 1);
    EXPECT_TRUE(r.request_id.empty());
}

TEST_F(ToolGateTest, HighRiskCallsWaitForSignOffAndRunExactlyOnce) {
    const ToolCall c = call("t2", "crm.delete_customer", R"({"customer_id": 42, "reason": "gdpr"})");
    ToolResult r = tools->invoke(c);
    ASSERT_EQ(r.status, ToolResult::Status::awaiting_approval) << r.message;
    EXPECT_EQ(deletes, 0);
    EXPECT_EQ(tools->invoke(c).request_id, r.request_id);  // asking again: same request
    const ApprovalRequest q = gate->find(r.request_id)->request;
    EXPECT_EQ(q.origin, Origin::tool_call);
    EXPECT_EQ(q.requester, "agent:copilot");
    EXPECT_EQ(q.attributes.at("customer_id"), "42");
    EXPECT_EQ(q.attributes.at("on_behalf_of"), "user:rita");
    EXPECT_NE(q.summary.find(R"({"customer_id":42,"reason":"gdpr"})"), std::string::npos) << q.summary;

    // The agent cannot sign off its own call.
    EXPECT_EQ(gate->decide(agent_key.sign(q, Verdict::approve, now)), HitlErrc::self_approval);
    ASSERT_FALSE(gate->decide(admin.sign(q, Verdict::approve, now)));

    r = tools->invoke(c);
    EXPECT_EQ(r.status, ToolResult::Status::executed) << r.message;
    EXPECT_EQ(r.output, R"(deleted {"customer_id":42,"reason":"gdpr"})");
    const ToolResult again = tools->invoke(c);
    EXPECT_EQ(again.status, ToolResult::Status::executed);
    EXPECT_EQ(again.output, r.output);
    EXPECT_EQ(deletes, 1);  // the tool ran once
    EXPECT_EQ(tools->stats().replayed, 1u);
    EXPECT_EQ(gate->find(q.id)->state, RequestState::consumed);
}

TEST_F(ToolGateTest, ApprovalCoversExactlyTheApprovedArguments) {
    const ToolResult first = tools->invoke(call("t3", "crm.delete_customer", R"({"customer_id": 42})"));
    // Formatting and key order do not matter: the canonical form is what is signed.
    const ToolResult same = tools->invoke(call("t3", "crm.delete_customer", "{ \"customer_id\" :42 }"));
    EXPECT_EQ(same.request_id, first.request_id);
    EXPECT_EQ(same.arguments_digest, first.arguments_digest);
    ASSERT_FALSE(gate->decide(admin.sign(gate->find(first.request_id)->request, Verdict::approve, now)));
    // Swapping the arguments after approval needs a new approval.
    const ToolResult swapped = tools->invoke(call("t3", "crm.delete_customer", R"({"customer_id": 43})"));
    EXPECT_EQ(swapped.status, ToolResult::Status::awaiting_approval);
    EXPECT_NE(swapped.request_id, first.request_id);
    EXPECT_EQ(deletes, 0);
    EXPECT_EQ(tools->invoke(call("t3", "crm.delete_customer", R"({"customer_id": 42})")).status,
              ToolResult::Status::executed);
    EXPECT_EQ(deletes, 1);
}

TEST_F(ToolGateTest, ThresholdsReadArgumentsAndRejectionsRefuse) {
    const ToolResult big = tools->invoke(call("t4", "bank.transfer", R"({"amount": "75000.00", "currency": "USD"})"));
    EXPECT_EQ(big.status, ToolResult::Status::awaiting_approval);
    const ToolResult numeric = tools->invoke(call("t5", "bank.transfer", R"({"amount": 75000, "currency": "USD"})"));
    EXPECT_EQ(numeric.status, ToolResult::Status::awaiting_approval);

    const ToolResult del = tools->invoke(call("t6", "crm.delete_customer", R"({"customer_id": 7})"));
    ASSERT_FALSE(gate->decide(admin.sign(gate->find(del.request_id)->request, Verdict::reject, now, "not authorized by DPO")));
    const ToolResult refused = tools->invoke(call("t6", "crm.delete_customer", R"({"customer_id": 7})"));
    EXPECT_EQ(refused.status, ToolResult::Status::refused);
    EXPECT_NE(refused.message.find("not authorized by DPO"), std::string::npos) << refused.message;
    EXPECT_EQ(deletes, 0);
    EXPECT_EQ(transfers, 0);

    EXPECT_EQ(tools->invoke(call("t7", "shell.exec", "{}")).status, ToolResult::Status::refused);
    EXPECT_EQ(tools->invoke(call("t8", "bank.transfer", "[1, 2]")).status, ToolResult::Status::refused);
    EXPECT_EQ(tools->invoke(call("", "bank.transfer", "{}")).status, ToolResult::Status::refused);
}

TEST(CanonicalJson, IsIndependentOfFormatting) {
    EXPECT_EQ(canonical_json(R"({ "b": [1, 2.5, true, null], "a": {"y": "A\n", "x": -3} })"),
              R"({"a":{"x":-3,"y":"A\u000a"},"b":[1,2.5,true,null]})");
    EXPECT_FALSE(canonical_json("{bad"));
}

}  // namespace
