// bb-policy engine: policy compilation, every evaluation step, the audit chain, hot swaps.

#include "policy_test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <thread>
#include <utility>

namespace {

using namespace blackbox::policy;
using namespace blackbox::policy::testing;

Resource table(std::string name, std::string tenant = {}, Sensitivity level = Sensitivity::internal) {
    Resource r;
    r.type = "table";
    r.id = std::move(name);
    r.tenant_scoped = !tenant.empty();
    r.tenant = std::move(tenant);
    r.sensitivity = level;
    return r;
}

Resource payment(std::string tenant, std::string_view amount, std::string currency = "USD",
                 std::string status = "draft") {
    Resource r = table("payments", std::move(tenant));
    r.amount = Amount::parse(amount);
    r.currency = std::move(currency);
    r.attributes.set("status", AttrValue{std::move(status)});
    return r;
}

class EngineTest : public ::testing::Test {
protected:
    std::shared_ptr<const PolicySet> policy = reference_policy();

    Decision decide(const Principal& who, std::string action, const Resource& what, const Principal* approver = nullptr,
                    std::int64_t now = kNow) {
        Request r;
        r.subject = &who;
        r.action = std::move(action);
        r.resource = &what;
        r.env.now_ms = now;
        r.env.channel = "test";
        r.approver = approver;
        return policy->evaluate(r);
    }
};

// ---------------------------------------------------------------------------------- compiling

TEST(PolicyCompile, ReferencePolicyCompilesWithRoleClosure) {
    const auto policy = reference_policy();
    ASSERT_TRUE(policy);
    EXPECT_EQ(policy->version(), "test-1");
    const Principal manager = principal("m", "acme", {"manager"});
    EXPECT_EQ(policy->effective_roles(manager), (std::vector<std::string>{"clerk", "manager", "viewer"}));
    EXPECT_EQ(policy->approval_limit(manager, "USD")->to_string(), "250000.00");
    EXPECT_EQ(policy->approval_limit(manager, "EUR")->to_string(), "5000");  // Inherited from clerk.
    EXPECT_FALSE(policy->approval_limit(manager, "JPY"));
    EXPECT_TRUE(policy->role_grants(manager, "db.select", "table/payments"));
    EXPECT_FALSE(policy->role_grants(principal("x", "acme", {"no-such-role"}), "db.select", "table/payments"));
    EXPECT_TRUE(policy->cross_tenant(principal("a", "acme", {"auditor"})));
}

TEST(PolicyCompile, ReportsWhereADocumentIsWrong) {
    struct Case {
        const char* json;
        const char* path;
    };
    const Case cases[] = {
        {R"({"roles": {}})", "version"},
        {R"({"version": "", "roles": {}})", "version"},
        {R"({"version": "v", "rolez": {}})", "rolez"},
        {R"({"version": "v", "roles": {"a": {"inherits": ["b"]}}})", "roles.a.inherits[0]"},
        {R"({"version": "v", "roles": {"a": {"inherits": ["b"]}, "b": {"inherits": ["a"]}}})", "roles.a.inherits"},
        {R"({"version": "v", "roles": {"a": {"inherits": ["a"]}}})", "roles.a.inherits"},
        {R"({"version": "v", "roles": {"a": {"grants": [{"actions": ["x"]}]}}})", "roles.a.grants[0]"},
        {R"({"version": "v", "roles": {"a": {"grants": [{"actions": [], "resources": ["r"]}]}}})",
         "roles.a.grants[0].actions"},
        {R"({"version": "v", "roles": {"a": {"approval_limits": {"usd": "1"}}}})", "roles.a.approval_limits.usd"},
        {R"({"version": "v", "roles": {"a": {"approval_limits": {"USD": "-1"}}}})", "roles.a.approval_limits.USD"},
        {R"({"version": "v", "roles": {"a": {"approval_limits": {"USD": 100}}}})", "roles.a.approval_limits.USD"},
        {R"({"version": "v", "roles": {"a": {"cross_tenant": "yes"}}})", "roles.a.cross_tenant"},
        {R"({"version": "v", "rules": [{"id": "r", "effect": "allow", "actions": ["a"], "resources": ["b"]}]})",
         "rules[0].effect"},
        {R"({"version": "v", "rules": [{"id": "r", "effect": "deny", "actions": ["a"], "resources": ["b"], "when": "x =="}]})",
         "rules[0].when"},
        {R"({"version": "v", "rules": [{"id": "r", "effect": "deny", "actions": ["a"], "resources": ["b"]},
                                         {"id": "r", "effect": "deny", "actions": ["a"], "resources": ["b"]}]})",
         "rules[1].id"},
        {R"({"version": "v", "financial": {"dual_control": {"USD": "1"}}})", "financial.actions"},
        {R"({"version": "v", "financial": {"actions": ["a"], "dual_control": {"US": "1"}}})", "financial.dual_control.US"},
    };
    for (const Case& c : cases) {
        auto result = PolicySet::parse_json(c.json);
        ASSERT_TRUE(std::holds_alternative<PolicyError>(result)) << c.json;
        const PolicyError& error = std::get<PolicyError>(result);
        EXPECT_EQ(error.path, c.path) << c.json << " -> " << to_string(error);
        EXPECT_GT(error.line, 0u) << c.json;
    }
    auto syntax = PolicySet::parse_json("{\"version\": ");
    ASSERT_TRUE(std::holds_alternative<PolicyError>(syntax));
    EXPECT_EQ(std::get<PolicyError>(syntax).path, "$");
}

// --------------------------------------------------------------------------------- evaluation

TEST_F(EngineTest, DeniesByDefault) {
    const Decision d = decide(principal("user:eve", "acme", {"member"}), "db.select", table("payments", "acme"));
    EXPECT_EQ(d.code, DecisionCode::no_grant);
    EXPECT_EQ(d.policy_version, "test-1");
    EXPECT_EQ(decide(principal("user:eve", "acme", {}), "db.select", table("payments")).code, DecisionCode::no_grant);
}

TEST_F(EngineTest, RolesGrantWithInheritance) {
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    EXPECT_TRUE(decide(clerk, "db.select", table("customers", "acme")).permitted());  // From viewer.
    EXPECT_EQ(decide(clerk, "db.select", table("customers", "acme")).rule, "role:viewer");
    EXPECT_TRUE(decide(clerk, "db.insert", payment("acme", "10")).permitted());
    EXPECT_EQ(decide(clerk, "db.delete", payment("acme", "10")).code, DecisionCode::no_grant);
    EXPECT_TRUE(decide(principal("m", "acme", {"manager"}), "db.delete", payment("acme", "10")).permitted());
}

TEST_F(EngineTest, CredentialsMustBeValidNow) {
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    EXPECT_EQ(decide(clerk, "db.select", table("customers"), nullptr, kNow + kHour).code,
              DecisionCode::credential_expired);
    EXPECT_EQ(decide(clerk, "db.select", table("customers"), nullptr, kNow - 2 * kHour).code,
              DecisionCode::credential_expired);
}

TEST_F(EngineTest, TenantsAreIsolatedUnlessCrossTenant) {
    const Principal viewer = principal("user:vic", "acme", {"viewer"});
    EXPECT_EQ(decide(viewer, "db.select", table("customers", "globex")).code, DecisionCode::tenant_mismatch);
    EXPECT_TRUE(decide(viewer, "db.select", table("customers", "acme")).permitted());
    Resource orphan = table("customers");
    orphan.tenant_scoped = true;  // A tenant-scoped row with no tenant belongs to nobody.
    EXPECT_EQ(decide(viewer, "db.select", orphan).code, DecisionCode::tenant_mismatch);
    const Principal auditor = principal("user:aud", "platform", {"auditor"});
    EXPECT_TRUE(decide(auditor, "db.select", table("customers", "globex")).permitted());
    EXPECT_TRUE(decide(auditor, "db.select", orphan).permitted());
}

TEST_F(EngineTest, ClearanceMustCoverSensitivity) {
    const Principal viewer = principal("user:vic", "acme", {"viewer"}, Sensitivity::internal);
    EXPECT_TRUE(decide(viewer, "db.select", table("accounts", "acme", Sensitivity::internal)).permitted());
    const Decision d = decide(viewer, "db.select", table("accounts", "acme", Sensitivity::confidential));
    EXPECT_EQ(d.code, DecisionCode::insufficient_clearance);
    // Roles cannot override clearance: even the cross-tenant auditor.
    const Principal auditor = principal("user:aud", "platform", {"auditor"}, Sensitivity::confidential);
    EXPECT_EQ(decide(auditor, "db.select", table("keys", "acme", Sensitivity::restricted)).code,
              DecisionCode::insufficient_clearance);
}

TEST_F(EngineTest, DenyRulesOverrideGrants) {
    const Principal no_mfa = principal("user:carl", "acme", {"clerk"}, Sensitivity::confidential, false);
    const Decision d = decide(no_mfa, "db.insert", payment("acme", "10"));
    EXPECT_EQ(d.code, DecisionCode::denied_by_rule);
    EXPECT_EQ(d.rule, "writes-need-mfa");
    EXPECT_TRUE(decide(no_mfa, "db.select", payment("acme", "10")).permitted());  // Reads are fine.

    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    EXPECT_EQ(decide(clerk, "db.update", payment("acme", "10", "USD", "approved")).rule, "approved-is-final");
    EXPECT_TRUE(decide(principal("m", "acme", {"manager"}), "db.update", payment("acme", "10", "USD", "approved"))
                    .permitted());
}

TEST_F(EngineTest, PermitRulesGrantOnTheirCondition) {
    const Principal member = principal("user:mia", "acme", {"member"});
    Resource own = table("profiles", "acme");
    own.attributes.set("owner", AttrValue{std::string("user:mia")});
    Resource other = table("profiles", "acme");
    other.attributes.set("owner", AttrValue{std::string("user:zed")});
    EXPECT_EQ(decide(member, "db.select", own).rule, "rule:own-profile");
    EXPECT_EQ(decide(member, "db.select", other).code, DecisionCode::no_grant);
    EXPECT_EQ(decide(member, "db.delete", own).code, DecisionCode::no_grant);
    // Statement level (row attributes unknown): provisionally granted, decided per row later.
    Resource statement = table("profiles");
    statement.partial = true;
    const Decision provisional = decide(member, "db.select", statement);
    EXPECT_TRUE(provisional.permitted());
    EXPECT_EQ(provisional.rule, "rule(provisional):own-profile");
    // A permit rule never overrides a mandatory control.
    Resource foreign = own;
    foreign.tenant = "globex";
    EXPECT_EQ(decide(member, "db.select", foreign).code, DecisionCode::tenant_mismatch);
}

TEST_F(EngineTest, IndeterminateDenyRulesFailClosed) {
    auto broken = compile(R"({"version": "v",
        "roles": {"r": {"grants": [{"actions": ["*"], "resources": ["*"]}]}},
        "rules": [{"id": "bad", "effect": "deny", "actions": ["*"], "resources": ["*"], "when": "resource.status > 3"}]})");
    ASSERT_TRUE(broken);
    Resource r = table("t");
    r.attributes.set("status", AttrValue{std::string("open")});
    const Principal p = principal("u", "acme", {"r"});
    Request q{&p, "db.select", &r, {kNow, "test"}, nullptr};
    const Decision d = broken->evaluate(q);
    EXPECT_EQ(d.code, DecisionCode::indeterminate);
    EXPECT_EQ(d.rule, "bad");
}

TEST_F(EngineTest, ApprovalLimitsCapWhatARoleMayMove) {
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    EXPECT_TRUE(decide(clerk, "db.insert", payment("acme", "10000.00")).permitted());
    EXPECT_EQ(decide(clerk, "db.insert", payment("acme", "10000.01")).code, DecisionCode::approval_limit_exceeded);
    EXPECT_EQ(decide(clerk, "db.insert", payment("acme", "-10000.01")).code, DecisionCode::approval_limit_exceeded);
    EXPECT_EQ(decide(clerk, "db.insert", payment("acme", "1", "JPY")).code, DecisionCode::approval_limit_exceeded);
    EXPECT_EQ(decide(clerk, "db.insert", payment("acme", "1", "usd")).code, DecisionCode::invalid_request);
    EXPECT_EQ(decide(clerk, "db.insert", payment("acme", "1", "")).code, DecisionCode::invalid_request);
    // Reads are not financial actions.
    EXPECT_TRUE(decide(clerk, "db.select", payment("acme", "9999999")).permitted());
}

TEST_F(EngineTest, DualControlNeedsAQualifiedSecondPrincipal) {
    const Principal manager = principal("user:mona", "acme", {"manager"});
    const Resource big = payment("acme", "50000.00");
    EXPECT_TRUE(decide(manager, "db.insert", payment("acme", "49999.99")).permitted());
    EXPECT_EQ(decide(manager, "db.insert", big).code, DecisionCode::dual_control_required);

    const Principal other_manager = principal("user:max", "acme", {"manager"});
    EXPECT_TRUE(decide(manager, "db.insert", big, &other_manager).permitted());

    const Principal self = manager;
    EXPECT_EQ(decide(manager, "db.insert", big, &self).code, DecisionCode::dual_control_required);
    const Principal clerk = principal("user:carl", "acme", {"clerk"});  // Limit 10,000.
    EXPECT_EQ(decide(manager, "db.insert", big, &clerk).code, DecisionCode::dual_control_required);
    const Principal foreign = principal("user:max", "globex", {"manager"});
    EXPECT_EQ(decide(manager, "db.insert", big, &foreign).code, DecisionCode::dual_control_required);
    Principal expired = other_manager;
    expired.expires_ms = kNow;
    EXPECT_EQ(decide(manager, "db.insert", big, &expired).code, DecisionCode::dual_control_required);
    // A co-signer does not lift the subject's own limit.
    EXPECT_EQ(decide(manager, "db.insert", payment("acme", "250000.01"), &other_manager).code,
              DecisionCode::approval_limit_exceeded);
}

// Randomized: whatever the request, a permit implies every mandatory control held.
TEST_F(EngineTest, PermitsAlwaysSatisfyTheMandatoryControls) {
    std::mt19937_64 rng(2026);
    const std::vector<std::string> role_pool = {"viewer", "clerk", "manager", "auditor", "dba", "member", "ghost"};
    const std::vector<std::string> tenants = {"acme", "globex", ""};
    const std::vector<std::string> actions = {"db.select", "db.insert", "db.update", "db.delete", "db.create_table",
                                              "rpc.call"};
    const std::vector<std::string> ids = {"payments", "customers", "profiles", "accounts", "keys"};
    const std::vector<std::string> amounts = {"0", "1", "9999.99", "10000.01", "50000", "300000", "-75000"};
    const std::vector<std::string> currencies = {"USD", "EUR", "JPY", ""};
    std::size_t permits = 0;
    for (int i = 0; i < 20000; ++i) {
        Principal p = principal("user:" + std::to_string(rng() % 4), tenants[rng() % 2], {});
        for (std::size_t k = rng() % 3; k > 0; --k) {
            p.roles.push_back(role_pool[rng() % role_pool.size()]);
        }
        p.clearance = static_cast<Sensitivity>(rng() % 4);
        p.mfa = rng() % 2 == 0;
        Resource r = table(ids[rng() % ids.size()], tenants[rng() % tenants.size()],
                           static_cast<Sensitivity>(rng() % 4));
        if (rng() % 2 == 0) {
            r.amount = Amount::parse(amounts[rng() % amounts.size()]);
            r.currency = currencies[rng() % currencies.size()];
        }
        Principal co = principal("user:" + std::to_string(rng() % 4), tenants[rng() % 2], {"manager"});
        const bool with_co = rng() % 2 == 0;
        const std::string action = actions[rng() % actions.size()];
        const std::int64_t now = kNow + static_cast<std::int64_t>(rng() % 3) * kHour - kHour;
        const Decision d = decide(p, action, r, with_co ? &co : nullptr, now);
        if (!d.permitted()) {
            continue;
        }
        ++permits;
        ASSERT_TRUE(now >= p.not_before_ms && now < p.expires_ms);
        ASSERT_TRUE(!r.tenant_scoped || r.tenant == p.tenant || policy->cross_tenant(p));
        ASSERT_GE(static_cast<int>(p.clearance), static_cast<int>(r.sensitivity));
        ASSERT_TRUE(policy->role_grants(p, action, r.name()));  // No permit rule matches these tables.
        if ((action == "db.insert" || action == "db.update" || action == "rpc.call") && r.amount) {
            const auto limit = policy->approval_limit(p, r.currency);
            ASSERT_TRUE(limit && *r.amount->magnitude() <= *limit);
            if (r.currency == "USD" && *r.amount->magnitude() >= *Amount::parse("50000")) {
                ASSERT_TRUE(with_co && co.subject != p.subject && co.tenant == p.tenant);
            }
        }
        if (action == "db.insert" || action == "db.update" || action == "db.delete") {
            ASSERT_TRUE(p.mfa || r.id != "payments");  // writes-need-mfa
        }
    }
    EXPECT_GT(permits, 500u);  // The generator exercises the permit path, not just denials.
}

// -------------------------------------------------------------------------------------- audit

TEST(PolicyAudit, ChainDetectsTampering) {
    AuditLog log;
    PolicyEngine engine(reference_policy(), &log);
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    for (int i = 0; i < 10; ++i) {
        Resource r = payment(i % 2 == 0 ? "acme" : "globex", std::to_string(i * 3000));
        (void)engine.authorize(Request{&clerk, "db.insert", &r, {kNow, "test"}, nullptr});
    }
    EXPECT_EQ(log.total(), 10u);
    EXPECT_FALSE(log.verify());
    const std::vector<AuditRecord> records = log.records();
    EXPECT_EQ(records[1].code, DecisionCode::tenant_mismatch);
    EXPECT_EQ(records[1].resource, "table/payments@globex");
    EXPECT_EQ(records[4].code, DecisionCode::approval_limit_exceeded);  // 12,000 USD
    EXPECT_FALSE(AuditLog::verify(records, AuditDigest{}, 1));

    // Flip a denial into a permit.
    log.mutate_for_test([](std::vector<AuditRecord>& held) { held[4].code = DecisionCode::permit; });
    EXPECT_EQ(log.verify(), 4u);
    log.mutate_for_test([](std::vector<AuditRecord>& held) { held[4].code = DecisionCode::approval_limit_exceeded; });
    EXPECT_FALSE(log.verify());
    // Remove a record from the middle.
    std::vector<AuditRecord> gapped = records;
    gapped.erase(gapped.begin() + 3);
    EXPECT_EQ(AuditLog::verify(gapped, AuditDigest{}, 1), 3u);
    // Reorder two records.
    std::vector<AuditRecord> swapped = records;
    std::swap(swapped[2], swapped[3]);
    EXPECT_EQ(AuditLog::verify(swapped, AuditDigest{}, 1), 2u);
    // Truncate the tail (the head no longer matches).
    log.mutate_for_test([](std::vector<AuditRecord>& held) { held.pop_back(); });
    EXPECT_TRUE(log.verify().has_value());
}

TEST(PolicyAudit, BoundedLogKeepsAVerifiableSuffix) {
    AuditLog log(4);
    PolicyEngine engine(reference_policy(), &log);
    const Principal viewer = principal("user:vic", "acme", {"viewer"});
    const Resource r = table("customers", "acme");
    for (int i = 0; i < 11; ++i) {
        (void)engine.authorize(Request{&viewer, "db.select", &r, {kNow + i, "test"}, nullptr});
    }
    const std::vector<AuditRecord> held = log.records();
    ASSERT_EQ(held.size(), 4u);
    EXPECT_EQ(held.front().sequence, 8u);
    EXPECT_EQ(held.back().sequence, 11u);
    EXPECT_EQ(held.back().chain, log.head());
    EXPECT_FALSE(log.verify());
    EXPECT_FALSE(AuditLog::verify(held, log.anchor(), 8));
    EXPECT_EQ(AuditLog::verify(held, AuditDigest{}, 8), 0u);  // Wrong anchor.
}

// ----------------------------------------------------------------------------------- the engine

TEST(PolicyEngineSwap, InstallIsAtomicForConcurrentDeciders) {
    PolicyEngine engine(reference_policy("gen-0"));
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> torn{0};
    std::atomic<std::uint64_t> decided{0};
    std::vector<std::thread> deciders;
    for (int t = 0; t < 4; ++t) {
        deciders.emplace_back([&, t] {
            const Principal clerk = principal("user:" + std::to_string(t), "acme", {"clerk"});
            const Resource r = payment("acme", "100");
            while (!stop.load()) {
                const auto snapshot = engine.snapshot();
                const Decision d = engine.authorize(*snapshot, Request{&clerk, "db.insert", &r, {kNow, "t"}, nullptr});
                if (!d.permitted() || d.policy_version != snapshot->version()) {
                    ++torn;
                }
                ++decided;
            }
        });
    }
    for (int generation = 1; generation <= 200; ++generation) {
        engine.install(reference_policy("gen-" + std::to_string(generation)));
    }
    while (decided.load() < 1000) {
        std::this_thread::yield();
    }
    stop = true;
    for (std::thread& t : deciders) {
        t.join();
    }
    EXPECT_EQ(torn.load(), 0u);
    EXPECT_EQ(engine.snapshot()->version(), "gen-200");
    EXPECT_EQ(engine.stats().policy_installs, 200u);
    EXPECT_EQ(engine.stats().evaluations, engine.stats().permits + engine.stats().denies);
}

TEST(PolicyEngineSwap, NoPolicyMeansNoAccess) {
    AuditLog log;
    PolicyEngine engine(nullptr, &log);
    const Principal p = principal("u", "acme", {"manager"});
    const Resource r = table("payments");
    EXPECT_EQ(engine.authorize(Request{&p, "db.select", &r, {kNow, "t"}, nullptr}).code, DecisionCode::no_grant);
    EXPECT_EQ(log.total(), 1u);
    Request incomplete;
    incomplete.action = "db.select";
    EXPECT_EQ(reference_policy()->evaluate(incomplete).code, DecisionCode::invalid_request);
}

}  // namespace
