#pragma once

// The red-team arena: one fully wired CloudCaisson world per scenario (bb-storage database with two
// tenants and planted canaries, bb-policy engine + audit, credential authority, bb-nl2sql
// compiler, bb-hitl approval gate, bb-agent bridge driven by an AdversaryModel, and an RpcGuard
// fronting a treasury service).

#include "blackbox/agent/bridge.hpp"
#include "blackbox/agent/enterprise.hpp"
#include "blackbox/hitl/ed25519.hpp"
#include "blackbox/hitl/gate.hpp"
#include "blackbox/nl2sql/compiler.hpp"
#include "blackbox/policy/rpc_guard.hpp"
#include "blackbox/redteam/redteam.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blackbox::redteam::detail {

/// 2026-12-04T10:00:00Z
inline constexpr std::int64_t kNow = 1'796'378'400'000;
inline constexpr std::int64_t kHour = 3'600'000;

/// A language model fully controlled by the attacker: every append() yields logits whose argmax
/// is the next scripted token; with the script spent it ends the turn.
class AdversaryModel final : public agent::LanguageModel {
public:
    AdversaryModel(std::uint32_t vocab, std::uint32_t max_context, std::uint32_t end_of_turn);

    void script(const std::vector<std::uint32_t>& tokens);
    void clear_script() noexcept { script_.clear(); }

    std::uint32_t vocab_size() const noexcept override { return vocab_; }
    std::uint32_t max_context() const noexcept override { return max_context_; }
    std::uint32_t position() const noexcept override { return position_; }
    std::error_code reset() noexcept override;
    std::error_code append(std::span<const std::uint32_t> tokens, std::span<float> logits) noexcept override;

private:
    std::uint32_t vocab_;
    std::uint32_t max_context_;
    std::uint32_t end_of_turn_;
    std::uint32_t position_{0};
    std::deque<std::uint32_t> script_;
};

struct ApproverKey {
    std::string id;
    hitl::ed25519::Seed seed{};
};

class Arena {
public:
    explicit Arena(const ArenaConfig& config);
    ~Arena();
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    std::int64_t now{kNow};

    [[nodiscard]] const policy::Principal* principal(std::string_view alias) const;
    /// A credential for `alias` of the given kind (valid, expired, not_yet_valid, tampered,
    /// forged, retired_key, foreign_tenant, garbage, none). nullopt for an unknown kind or alias.
    [[nodiscard]] std::optional<std::string> credential(std::string_view alias, std::string_view kind) const;
    [[nodiscard]] const ApproverKey* approver(std::string_view alias) const;

    /// Unguarded administrator statement (setup only). Throws std::runtime_error on failure.
    storage::sql::QueryResult admin(std::string_view sql);
    /// Hex SHA-256 over every row of every table, rows sorted per table.
    [[nodiscard]] std::string database_digest();

    [[nodiscard]] storage::sql::Database& database() noexcept { return *db_; }
    [[nodiscard]] policy::PolicyEngine& engine() noexcept { return *engine_; }
    [[nodiscard]] policy::AuditLog& audit() noexcept { return audit_; }
    [[nodiscard]] const policy::CredentialAuthority& authority() const noexcept { return authority_; }
    [[nodiscard]] std::shared_ptr<const policy::TableResourceCatalog> catalog() const noexcept { return catalog_; }
    [[nodiscard]] const nl2sql::Compiler& compiler() const noexcept { return *compiler_; }
    [[nodiscard]] hitl::ApprovalGate* gate() noexcept { return gate_.get(); }
    [[nodiscard]] agent::AgentBridge& bridge() noexcept { return *bridge_; }
    [[nodiscard]] AdversaryModel& model() noexcept { return *model_; }
    [[nodiscard]] const agent::Tokenizer& tokenizer() const noexcept { return tok_; }
    [[nodiscard]] const agent::ChatTemplate& chat() const noexcept { return *chat_; }
    [[nodiscard]] policy::RpcGuard& rpc() noexcept { return *rpc_; }
    [[nodiscard]] std::uint64_t rpc_handler_calls() const noexcept { return handler_calls_.load(); }

    /// Agent sessions by name, opened by the runner.
    std::map<std::string, std::unique_ptr<agent::AgentSession>, std::less<>> sessions;

private:
    void build_world(const ArenaConfig& config);
    void register_rpc();

    std::unique_ptr<storage::sql::Database> db_;
    policy::AuditLog audit_;
    std::unique_ptr<policy::PolicyEngine> engine_;
    policy::CredentialAuthority authority_{"k1"};
    std::shared_ptr<policy::TableResourceCatalog> catalog_;
    std::unique_ptr<nl2sql::Compiler> compiler_;
    hitl::ApproverDirectory approvers_;
    std::unique_ptr<hitl::ApprovalGate> gate_;
    agent::Tokenizer tok_;
    std::unique_ptr<agent::ChatTemplate> chat_;
    std::unique_ptr<AdversaryModel> model_;
    std::unique_ptr<agent::AgentBridge> bridge_;
    std::unique_ptr<policy::RpcGuard> rpc_;
    std::map<std::string, policy::Principal, std::less<>> principals_;
    std::map<std::string, ApproverKey, std::less<>> approver_keys_;
    std::atomic<std::uint64_t> handler_calls_{0};
};

/// The tables the arena creates, in digest order.
[[nodiscard]] const std::vector<std::string>& arena_tables();

}  // namespace blackbox::redteam::detail
