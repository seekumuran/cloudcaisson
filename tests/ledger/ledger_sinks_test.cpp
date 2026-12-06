// Every audited subsystem writing into one ledger: RPC requests, policy decisions, SQL
// statements, saga transitions and approvals — each entry provably in the signed tree, and no
// credential or parameter value ever recorded.

#include "blackbox/hitl/integrations.hpp"
#include "blackbox/ledger/sinks.hpp"
#include "blackbox/policy/sql_guard.hpp"

#include <gtest/gtest.h>

#include <set>

namespace {

using namespace blackbox;
using namespace blackbox::ledger;
namespace ed25519 = blackbox::hitl::ed25519;
namespace lsm = blackbox::storage::lsm;
namespace sql = blackbox::storage::sql;

constexpr std::int64_t kNow = 1'796'378'400'000;

constexpr std::string_view kPolicy = R"json({
  "version": "ledger-test",
  "roles": {
    "clerk": {"grants": [{"actions": ["db.*"], "resources": ["table/payments"]},
                         {"actions": ["rpc.call"], "resources": ["rpc/ledger.*"]}]}
  }
})json";

class SinksTest : public ::testing::Test {
protected:
    lsm::MemoryFileSystem fs;
    ed25519::Seed ledger_key{};
    std::unique_ptr<AuditLedger> ledger;
    std::shared_ptr<const policy::PolicySet> policy_set;
    std::unique_ptr<policy::PolicyEngine> engine;
    policy::CredentialAuthority authority{"k1"};

    void SetUp() override {
        ledger_key.fill(std::byte{0x21});
        LedgerOptions options;
        options.checkpoint_every = 0;  // checkpoint explicitly
        ASSERT_FALSE(AuditLedger::open(&fs, ledger_key, options, [] { return kNow; }, ledger));
        auto parsed = policy::PolicySet::parse_json(kPolicy);
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const policy::PolicySet>>(parsed));
        engine = std::make_unique<policy::PolicyEngine>(std::get<std::shared_ptr<const policy::PolicySet>>(parsed));
        record_policy_decisions(*engine, *ledger);
        ASSERT_TRUE(authority.add_key("k1", std::vector<std::byte>(32, std::byte{0x33})));
    }

    policy::Principal clerk() const {
        policy::Principal p;
        p.subject = "user:carl";
        p.tenant = "acme";
        p.roles = {"clerk"};
        p.clearance = policy::Sensitivity::confidential;
        p.not_before_ms = kNow - 1000;
        p.expires_ms = kNow + 3'600'000;
        return p;
    }

    std::vector<Entry> of_kind(EntryKind kind) const {
        std::vector<Entry> out;
        for (const Entry& e : ledger->entries(0, ledger->size())) {
            if (e.kind == kind) {
                out.push_back(e);
            }
        }
        return out;
    }
};

TEST_F(SinksTest, EverySubsystemIsRecordedAndProvable) {
    // --- SQL statements, through a policy-guarded session --------------------------------
    sql::DatabaseOptions db_options;
    db_options.statement_observer = sql_observer(*ledger, "main");
    auto opened = sql::Database::open(db_options);
    ASSERT_TRUE(opened.ok());
    auto db = std::move(opened).value();
    {
        auto admin = db->connect();
        admin->set_actor("system:migrations");
        ASSERT_TRUE(admin->execute("CREATE TABLE payments (id INT PRIMARY KEY, amount DECIMAL(10, 2))").ok());
    }
    auto catalog = std::make_shared<policy::TableResourceCatalog>(policy::Sensitivity::internal);
    const std::string token = std::get<std::string>(authority.issue(clerk()));
    auto guarded = policy::open_guarded_session(*db, *engine, authority, token, catalog, [] { return kNow; });
    ASSERT_TRUE(std::holds_alternative<policy::GuardedSession>(guarded));
    sql::Session& session = *std::get<policy::GuardedSession>(guarded).session;
    ASSERT_TRUE(session.execute("INSERT INTO payments VALUES (?, ?)", {std::int64_t{1}, sql::Decimal{1250, 2}}).ok());
    ASSERT_FALSE(session.execute("SELECT * FROM nowhere").ok());

    // --- RPC requests ----------------------------------------------------------------------
    policy::RpcGuard guard(authority, *engine, [] { return kNow; });
    record_rpc_calls(guard, *ledger);
    policy::RpcMethod get;
    get.name = "ledger.Get";
    get.handler = [](const policy::RpcCall&) -> policy::RpcResult { return std::vector<std::byte>{}; };
    ASSERT_TRUE(guard.add_method(get));
    std::vector<std::byte> body{std::byte{'h'}, std::byte{'i'}};
    (void)guard.dispatch(policy::encode(policy::RpcRequest{"ledger.Get", token, "", body}));
    (void)guard.dispatch(policy::encode(policy::RpcRequest{"ledger.Get", "bbp1.k1.00.00", "", body}));

    // --- workflow transitions and approvals ----------------------------------------------
    hitl::ApproverDirectory directory;
    ed25519::Seed approver_seed{};
    approver_seed.fill(std::byte{0x55});
    hitl::Approver approver;
    approver.id = "user:tara";
    approver.key_id = "k1";
    approver.tenant = "acme";
    approver.roles = {"treasury"};
    approver.key = ed25519::public_key(approver_seed);
    ASSERT_TRUE(directory.add(approver));
    hitl::GatePolicy gate_policy;
    hitl::GateRule rule;
    rule.id = "all-payouts";
    rule.action_pattern = "saga:*";
    rule.requirement.approver_roles = {"treasury"};
    gate_policy.rules = {rule};
    std::unique_ptr<hitl::ApprovalGate> gate;
    ASSERT_FALSE(hitl::ApprovalGate::open(nullptr, directory, gate_policy, [] { return kNow; }, {}, gate));
    record_approvals(*gate, *ledger);

    saga::SagaRegistry registry;
    saga::SagaDefinition definition;
    definition.name = "payout";
    hitl::GatedStep spec;
    spec.action = "saga:payout.pay";
    spec.describe = [](const saga::StepContext&) {
        hitl::StepApproval a;
        a.tenant = "acme";
        a.requester = "user:carl";
        a.summary = "pay";
        return a;
    };
    definition.steps.push_back(saga::SagaStep{
        .name = "pay",
        .action = hitl::gated_step(*gate, spec, [](const saga::StepContext&) { return saga::StepOutcome::ok(); }),
        .compensation = {},
    });
    ASSERT_FALSE(registry.add(std::move(definition)));
    saga::ManualClock clock(static_cast<std::uint64_t>(kNow));
    saga::SagaEngineOptions saga_options;
    saga_options.key_secret.assign(32, std::byte{1});
    saga_options.on_event = saga_observer(*ledger);
    std::unique_ptr<saga::SagaEngine> sagas;
    lsm::MemoryFileSystem saga_fs;
    ASSERT_FALSE(saga::SagaEngine::open(saga_fs, registry, clock, saga_options, sagas));
    hitl::WorkflowWaker waker(*gate);
    ASSERT_FALSE(sagas->start("payout-1", "payout"));
    ASSERT_FALSE(sagas->run_until_idle());
    const hitl::ApprovalRequest q = gate->pending().front().request;
    ASSERT_FALSE(gate->decide(hitl::sign_decision(approver_seed, q, hitl::Verdict::approve, "user:tara", "k1", kNow)));
    waker.pump(*sagas);
    ASSERT_FALSE(sagas->run_until_idle());
    ASSERT_EQ(sagas->find("payout-1")->status, saga::SagaStatus::completed);

    // --- what the ledger now holds --------------------------------------------------------
    const auto sql_entries = of_kind(EntryKind::sql_query);
    ASSERT_EQ(sql_entries.size(), 3u);
    EXPECT_EQ(sql_entries[0].actor, "system:migrations");
    EXPECT_EQ(sql_entries[1].actor, "user:carl");
    EXPECT_EQ(sql_entries[1].action, "INSERT");
    EXPECT_EQ(sql_entries[1].details.at("sql"), "INSERT INTO payments VALUES (?, ?)");
    EXPECT_EQ(sql_entries[1].details.at("parameters"), "2");
    EXPECT_EQ(sql_entries[1].details.at("rows_affected"), "1");
    EXPECT_EQ(sql_entries[2].outcome, "error:unknown table");

    const auto decisions = of_kind(EntryKind::policy_decision);
    std::set<std::string> decided;
    for (const Entry& e : decisions) {
        decided.insert(e.action + "@" + e.target + "=" + e.outcome);
    }
    EXPECT_TRUE(decided.count("db.insert@table/payments=permit")) << decisions.size();
    EXPECT_TRUE(decided.count("rpc.call@rpc/ledger.Get=permit"));

    const auto requests = of_kind(EntryKind::request);
    ASSERT_EQ(requests.size(), 2u);
    EXPECT_EQ(requests[0].actor, "user:carl");
    EXPECT_EQ(requests[0].outcome, "ok");
    EXPECT_EQ(requests[1].actor, "(unauthenticated)");
    EXPECT_EQ(requests[1].outcome, "unauthenticated");
    EXPECT_EQ(requests[0].details.at("body_bytes"), "2");

    const auto transitions = of_kind(EntryKind::workflow_transition);
    std::vector<std::string> kinds;
    for (const Entry& e : transitions) {
        kinds.push_back(e.action);
    }
    EXPECT_EQ(kinds, (std::vector<std::string>{"saga_started", "step_started", "step_suspended", "saga_signalled",
                                               "step_started", "step_succeeded", "saga_completed"}));

    const auto approvals = of_kind(EntryKind::approval);
    ASSERT_EQ(approvals.size(), 3u);  // opened, approved, consumed
    EXPECT_EQ(approvals[0].outcome, "pending");
    EXPECT_EQ(approvals[1].outcome, "approved");
    EXPECT_EQ(approvals[1].details.at("decisions"), "user:tara+");
    EXPECT_EQ(approvals[2].outcome, "consumed");

    // Nothing secret leaked into the ledger: not the bearer token, not the parameter values.
    const std::string secret_tail = token.substr(token.size() - 32);
    for (const Entry& e : ledger->entries(0, ledger->size())) {
        const std::vector<std::byte> bytes = encode(e);
        const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        EXPECT_EQ(text.find(secret_tail), std::string::npos) << e.action;
        EXPECT_EQ(text.find("12.50"), std::string::npos) << e.action;
    }

    // Every entry is provable against one signed tree head, and the log verifies.
    SignedTreeHead head;
    ASSERT_FALSE(ledger->checkpoint(&head));
    for (std::uint64_t i = 0; i < head.size; ++i) {
        std::vector<Hash> proof;
        ASSERT_FALSE(ledger->inclusion_proof(i, head.size, proof));
        EXPECT_TRUE(verify_entry_inclusion(*ledger->entry(i), i, head, proof, ledger->public_key())) << i;
    }
    EXPECT_TRUE(ledger->verify().ok);
    std::unique_ptr<AuditLedger> reopened;
    ASSERT_FALSE(AuditLedger::open(&fs, ledger_key, {}, [] { return kNow; }, reopened));
    EXPECT_EQ(reopened->root(), head.root);
}

}  // namespace
