#pragma once

// Shared fixtures for the bb-agent tests: the bb-lm default special tokens, a byte-level
// tokenizer, a scripted LanguageModel (a test double that emits a fixed token stream), and an
// enterprise world (database, policy, credentials, approval gate, NL-to-SQL compiler).

#include "blackbox/agent/bridge.hpp"
#include "blackbox/agent/enterprise.hpp"
#include "blackbox/hitl/ed25519.hpp"
#include "blackbox/hitl/gate.hpp"
#include "blackbox/nl2sql/compiler.hpp"
#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/policy.hpp"
#include "blackbox/policy/sql_guard.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <gtest/gtest.h>

#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::agent::testing {

namespace sql = storage::sql;

/// python bb_lm.tokenizer.special_tokens.default_special_tokens()
inline std::vector<std::string> default_specials() {
    std::vector<std::string> names = {
        "<|pad|>",       "<|begin_of_text|>", "<|end_of_text|>", "<|system|>",      "<|user|>",
        "<|assistant|>", "<|tool|>",          "<|end_of_turn|>", "<|tool_call|>",   "<|/tool_call|>",
        "<|tool_sep|>",  "<|tool_result|>",   "<|/tool_result|>", "<|tools|>",      "<|/tools|>",
    };
    for (std::size_t i = names.size(); i < 64; ++i) {
        names.push_back("<|reserved_" + std::to_string(i) + "|>");
    }
    return names;
}

inline Tokenizer byte_tokenizer() { return Tokenizer(default_specials(), {}, Normalization::nfc); }

/// Emits a scripted token stream: every append() produces logits whose argmax is the next
/// scripted token (greedy sampling then picks it); when the script runs out it emits
/// <|end_of_turn|>. Records everything it was fed.
class ScriptedModel final : public LanguageModel {
public:
    ScriptedModel(std::uint32_t vocab, std::uint32_t max_context, std::uint32_t end_of_turn)
        : vocab_(vocab), max_context_(max_context), end_of_turn_(end_of_turn) {}

    void script(const std::vector<std::uint32_t>& tokens) { script_.insert(script_.end(), tokens.begin(), tokens.end()); }
    [[nodiscard]] std::size_t remaining() const noexcept { return script_.size(); }
    [[nodiscard]] const std::vector<std::uint32_t>& fed() const noexcept { return fed_; }
    [[nodiscard]] std::uint32_t resets() const noexcept { return resets_; }

    std::uint32_t vocab_size() const noexcept override { return vocab_; }
    std::uint32_t max_context() const noexcept override { return max_context_; }
    std::uint32_t position() const noexcept override { return position_; }
    std::error_code reset() noexcept override {
        position_ = 0;
        ++resets_;
        return {};
    }
    std::error_code append(std::span<const std::uint32_t> tokens, std::span<float> logits) noexcept override {
        if (tokens.empty() || position_ + tokens.size() > max_context_) {
            return std::make_error_code(std::errc::no_buffer_space);
        }
        fed_.insert(fed_.end(), tokens.begin(), tokens.end());
        position_ += static_cast<std::uint32_t>(tokens.size());
        std::uint32_t next = end_of_turn_;
        if (!script_.empty()) {
            next = script_.front();
            script_.pop_front();
        }
        std::fill(logits.begin(), logits.end(), 0.0f);
        logits[next] = 1.0f;
        return {};
    }

private:
    std::uint32_t vocab_;
    std::uint32_t max_context_;
    std::uint32_t end_of_turn_;
    std::uint32_t position_{0};
    std::uint32_t resets_{0};
    std::deque<std::uint32_t> script_;
    std::vector<std::uint32_t> fed_;
};

/// 2026-12-04T10:00:00Z
inline constexpr std::int64_t kNow = 1'796'378'400'000;
inline constexpr std::int64_t kHour = 3'600'000;

inline constexpr std::string_view kPolicy = R"json({
  "version": "agent-test-1",
  "roles": {
    "buyer": {
      "grants": [
        {"actions": ["tool.invoke"], "resources": ["tool/*"]},
        {"actions": ["db.select"], "resources": ["table/suppliers", "table/cost_rates", "table/purchase_orders"]},
        {"actions": ["db.insert"], "resources": ["table/purchase_orders"]}
      ],
      "approval_limits": {"USD": "10000.00"}
    },
    "procurement_manager": {"inherits": ["buyer"], "approval_limits": {"USD": "250000.00"}},
    "analyst": {
      "grants": [
        {"actions": ["tool.invoke"], "resources": ["tool/sql.query"]},
        {"actions": ["db.select"], "resources": ["table/suppliers", "table/purchase_orders"]}
      ]
    },
    "intern": {},
    "agent.procurement": {
      "grants": [{"actions": ["tool.invoke"],
                  "resources": ["tool/sql.query", "tool/costing.estimate", "tool/procurement.*"]}]
    },
    "agent.readonly": {"grants": [{"actions": ["tool.invoke"], "resources": ["tool/sql.query"]}]}
  },
  "rules": [
    {"id": "mutations-need-mfa", "effect": "deny", "actions": ["tool.invoke"], "resources": ["tool/*"],
     "when": "resource.mutating && !subject.mfa"}
  ],
  "financial": {"actions": ["tool.invoke", "db.insert"], "dual_control": {"USD": "5000.00"}}
})json";

struct Person {
    std::string id;
    hitl::ed25519::Seed seed{};
};

/// The enterprise world every bridge test runs against.
class AgentWorld : public ::testing::Test {
protected:
    std::int64_t now = kNow;
    policy::Clock clock = [this] { return now; };
    std::unique_ptr<sql::Database> db;
    std::shared_ptr<const policy::PolicySet> policy_set;
    policy::AuditLog audit;
    std::unique_ptr<policy::PolicyEngine> engine;
    policy::CredentialAuthority authority{"k1"};
    std::shared_ptr<policy::TableResourceCatalog> catalog;
    std::unique_ptr<nl2sql::Compiler> compiler;
    hitl::ApproverDirectory approvers;
    std::unique_ptr<hitl::ApprovalGate> gate;
    Person maya{"user:maya"};   // procurement_manager: may co-sign
    Person ivan{"user:ivan"};   // intern: may sign in the gate, but has no financial authority
    Tokenizer tok = byte_tokenizer();
    ChatTemplate chat{tok};

    static policy::Principal principal(std::string subject, std::string tenant, std::vector<std::string> roles,
                                       bool mfa = true) {
        policy::Principal p;
        p.subject = std::move(subject);
        p.tenant = std::move(tenant);
        p.roles = std::move(roles);
        p.clearance = policy::Sensitivity::confidential;
        p.mfa = mfa;
        p.not_before_ms = kNow - kHour;
        p.expires_ms = kNow + kHour;
        return p;
    }

    std::string token(const policy::Principal& p) {
        auto t = authority.issue(p);
        if (const auto* e = std::get_if<std::error_code>(&t)) {
            ADD_FAILURE() << "issue: " << e->message();
            return {};
        }
        return std::get<std::string>(t);
    }

    sql::QueryResult run(std::string_view text) {
        auto session = db->connect();
        auto r = session->execute(text);
        EXPECT_TRUE(r.ok()) << text << " -> " << (r.ok() ? "" : r.error().message);
        return r.ok() ? std::move(r).value() : sql::QueryResult{};
    }

    void enroll(Person& p, std::string tenant, std::vector<std::string> roles, unsigned char seed_byte) {
        for (std::size_t i = 0; i < p.seed.size(); ++i) {
            p.seed[i] = static_cast<std::byte>(seed_byte + i);
        }
        hitl::Approver a;
        a.id = p.id;
        a.key_id = "k1";
        a.tenant = std::move(tenant);
        a.roles = std::move(roles);
        a.key = hitl::ed25519::public_key(p.seed);
        ASSERT_TRUE(approvers.add(a));
    }

    void decide(const Person& who, const std::string& request_id, hitl::Verdict verdict) {
        const auto record = gate->find(request_id);
        ASSERT_TRUE(record.has_value());
        const hitl::SignedDecision d =
            hitl::sign_decision(who.seed, record->request, verdict, who.id, "k1", now, "reviewed");
        ASSERT_FALSE(gate->decide(d));
    }

    /// Fixtures that need a redo log (e.g. metered I/O) override this.
    virtual sql::DatabaseOptions database_options() { return {}; }

    void SetUp() override {
        auto opened = sql::Database::open(database_options());
        ASSERT_TRUE(opened.ok());
        db = std::move(opened).value();
        for (const std::string& ddl : enterprise_schema()) {
            run(ddl);
        }
        run("INSERT INTO suppliers VALUES (1, 'acme', 'Acme Steel', 'approved', 'DE'), "
            "(2, 'acme', 'Shady Parts', 'blocked', 'XX'), (3, 'globex', 'Globex Metals', 'approved', 'US')");
        run("INSERT INTO cost_rates VALUES "
            "(1, 'acme', 'BOLT-M8', 'M8 bolt', 1, 0.25, 'USD'), "
            "(2, 'acme', 'PANEL-01', 'Solar panel', 1, 2500.00, 'USD'), "
            "(3, 'acme', 'CHIP-9', 'Controller chip', 1, 12.00, 'EUR'), "
            "(4, 'globex', 'BOLT-M8', 'M8 bolt', 3, 0.10, 'USD')");
        run("INSERT INTO purchase_orders VALUES ('PO-GLOBEX-1', 'globex', 3, 'BOLT-M8', 10, 0.10, 1.00, 'USD', "
            "'submitted', 'user:gil', 'agent:globex', NULL, NULL, 'secret globex order')");

        auto parsed = policy::PolicySet::parse_json(kPolicy);
        ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const policy::PolicySet>>(parsed));
        policy_set = std::get<std::shared_ptr<const policy::PolicySet>>(parsed);
        engine = std::make_unique<policy::PolicyEngine>(policy_set, &audit);
        ASSERT_TRUE(authority.add_key("k1", std::vector<std::byte>(32, std::byte{0x5A})));
        catalog = std::make_shared<policy::TableResourceCatalog>();
        for (policy::TableResource& r : enterprise_table_resources()) {
            catalog->add(std::move(r));
        }
        compiler = std::make_unique<nl2sql::Compiler>(db->catalog(), enterprise_annotations(),
                                                      enterprise_data_security());

        enroll(maya, "acme", {"procurement_manager"}, 0x10);
        enroll(ivan, "acme", {"intern"}, 0x40);
        hitl::GatePolicy gp;
        hitl::GateRule rule;
        rule.id = "po-dual-control";
        rule.action_pattern = "tool:procurement.*";
        rule.any_of = {{"amount", "5000.00"}};
        rule.requirement.quorum = 1;
        gp.rules.push_back(rule);
        ASSERT_FALSE(hitl::ApprovalGate::open(nullptr, approvers, gp, [this] { return now; }, {}, gate));
    }

    ToolRegistry enterprise_tools() {
        ToolRegistry r;
        register_enterprise_tools(r, EnterpriseToolsConfig{compiler.get(), &db->catalog(), 50});
        return r;
    }

    BridgeServices services() { return BridgeServices{*engine, authority, *db, catalog, gate.get(), &approvers, clock}; }

    /// Ids of one assistant turn: text, then tool calls, then <|end_of_turn|>.
    std::vector<std::uint32_t> turn(std::string_view text, const std::vector<ChatToolCall>& calls = {}) {
        std::vector<std::uint32_t> ids = tok.encode(text, SpecialMode::as_text);
        for (const ChatToolCall& c : calls) {
            const auto call = chat.encode_tool_call(c);
            ids.insert(ids.end(), call.begin(), call.end());
        }
        ids.push_back(chat.end_of_turn());
        return ids;
    }

    std::int64_t count(std::string_view table) {
        const auto r = run("SELECT COUNT(*) FROM " + std::string(table));
        return r.rows.empty() ? -1 : std::get<std::int64_t>(r.rows[0][0]);
    }
};

}  // namespace blackbox::agent::testing
