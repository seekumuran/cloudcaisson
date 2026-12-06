#pragma once

// bb-agent: the Governed Agentic Runtime Bridge.
//
// Connects a bb-lm model running on bb-runtime to the enterprise: bb-policy decides, bb-storage
// holds the data, bb-nl2sql writes the queries, bb-hitl collects human sign-off. The model is
// treated as untrusted. It can only *propose* tool calls in the chat grammar, and every
// proposal goes through the same mediation pipeline before anything happens:
//
//   identity      both credentials (the human's and the agent's) re-verified now; a token that
//                 expired mid-session stops the next call
//   replay        a call id that already executed returns its recorded result (exactly once);
//                 the same id with different arguments is refused
//   registry      the tool exists in this bridge's registry
//   schema        arguments conform to the tool's strict schema (unknown keys, wrong types,
//                 unbounded strings and floats are refused)
//   budget        the session's tool-call budget is not spent
//   agent_policy  bb-policy permits the *agent* "tool.invoke" on "tool/<name>" (capability)
//   assessment    the tool reads the facts it will act on (price, supplier status) from the
//                 system of record, as the user; the model never supplies money amounts
//   user_policy   bb-policy permits the *user* the same call with the assessed amount: tenant,
//                 clearance, rules, approval limits. dual_control_required routes to approval
//   spend_cap     the session's committed spend per currency stays under its cap
//   approval      when a bb-hitl gate rule matches (or policy demanded dual control, in which
//                 case a matching rule is mandatory), the call waits for signed approval; an
//                 approver's authority is then re-checked by bb-policy as the dual-control
//                 co-signer, and the approval is consumed for exactly these arguments
//   execution     the tool runs in a bb-storage session guarded by bb-policy for the user
//                 (row-level security, row-write checks, financial limits enforced again by
//                 the database), with the approver as co-signer
//   output        the result is sanitized (UTF-8), truncated and fed back as plain text: it
//                 can never contain a control token
//
// The agent's authority is the intersection of its own and the user's: each must be permitted
// independently. Every mediation, refused or not, is appended to a hash-chained MediationLog.

#include "blackbox/agent/chat.hpp"
#include "blackbox/agent/model.hpp"
#include "blackbox/agent/tokenizer.hpp"
#include "blackbox/agent/tools.hpp"
#include "blackbox/hitl/gate.hpp"
#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/policy.hpp"
#include "blackbox/policy/sql_guard.hpp"
#include "blackbox/saga/idempotency.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace blackbox::finops {
class Collector;
}

namespace blackbox::agent {

enum class MediationStage : std::uint8_t {
    identity,
    replay,
    registry,
    schema,
    budget,
    agent_policy,
    assessment,
    user_policy,
    spend_cap,
    approval,
    execution,
};

enum class MediationVerdict : std::uint8_t { executed, failed, refused, awaiting_approval, replayed };

[[nodiscard]] std::string_view to_string(MediationStage stage) noexcept;
[[nodiscard]] std::string_view to_string(MediationVerdict verdict) noexcept;

struct MediationRecord {
    std::uint64_t sequence{0};
    std::int64_t time_ms{0};
    std::string session;
    std::string call_id;
    std::string agent;
    std::string user;
    std::string tenant;
    std::string tool;
    std::string arguments_digest;  ///< Hex SHA-256 of the canonical arguments ("" if unparsable).
    MediationStage stage{MediationStage::identity};  ///< Where it stopped (execution if it ran).
    MediationVerdict verdict{MediationVerdict::refused};
    std::string reason;
    std::optional<policy::DecisionCode> agent_decision;
    std::optional<policy::DecisionCode> user_decision;
    std::string policy_version;
    std::string amount;
    std::string currency;
    std::string approval_id;
    std::string approver;
    std::string output_digest;     ///< Hex SHA-256 of the output shown to the model.
    std::string output;            ///< What the model is shown (not chained).
    saga::Digest chain{};          ///< SHA-256(previous chain || encoding of every field above but output).
};

/// Append-only, hash-chained record of every mediation. Thread-safe.
class MediationLog {
public:
    MediationRecord append(MediationRecord record);
    [[nodiscard]] std::vector<MediationRecord> records() const;
    [[nodiscard]] saga::Digest head() const;
    /// nullopt when intact; otherwise the index of the first record whose chain does not verify.
    [[nodiscard]] std::optional<std::size_t> verify() const;
    [[nodiscard]] static saga::Digest chain_hash(const saga::Digest& previous, const MediationRecord& record);

    using Observer = std::function<void(const MediationRecord&)>;
    std::uint64_t add_observer(Observer observer);
    void remove_observer(std::uint64_t id);

    template <typename F>
    void mutate_for_test(F&& f) {
        const std::lock_guard lock(mutex_);
        f(records_);
    }

private:
    mutable std::mutex mutex_;
    std::vector<MediationRecord> records_;
    saga::Digest head_{};
    std::map<std::uint64_t, Observer> observers_;
    std::uint64_t next_observer_{1};
};

struct BridgeLimits {
    std::uint32_t max_turns{6};             ///< Model turns per send()/resume().
    std::uint32_t max_new_tokens{256};      ///< Per model turn.
    std::uint32_t max_tool_calls{16};       ///< Per session.
    std::uint32_t max_calls_per_turn{4};
    std::size_t max_tool_output_bytes{4096};
    std::size_t max_user_message_bytes{8192};
    /// Per session, per currency, for mutating tools. A currency without a cap is unlimited.
    std::map<std::string, policy::Amount, std::less<>> spend_caps;
};

struct BridgeServices {
    policy::PolicyEngine& engine;
    const policy::CredentialAuthority& authority;
    storage::sql::Database& database;
    std::shared_ptr<const policy::TableResourceCatalog> catalog;
    hitl::ApprovalGate* gate{nullptr};
    const hitl::ApproverDirectory* approvers{nullptr};
    policy::Clock clock{policy::system_now_ms};
    /// bb-finops: when set, every send()/resume() is an "agent.turn" transaction (prompt and
    /// completion tokens, CPU of the model and of its thread-pool workers) and every mediated
    /// call a child "agent.tool" transaction (CPU, database I/O through metered storage).
    finops::Collector* finops{nullptr};
};

enum class TurnStatus : std::uint8_t {
    completed,          ///< The model answered without (further) tool calls.
    awaiting_approval,  ///< A tool call waits for human sign-off; call resume() after deciding.
    malformed_output,   ///< The model left the chat grammar; nothing it proposed in that turn ran.
    context_exhausted,  ///< The conversation no longer fits the model's context.
    turn_limit,         ///< max_turns model turns without a final answer.
    rejected_input,     ///< The user message was refused (size, UTF-8).
    model_error,        ///< The runtime failed.
};

[[nodiscard]] std::string_view to_string(TurnStatus status) noexcept;

struct TurnResult {
    TurnStatus status{TurnStatus::model_error};
    std::string reply;
    std::vector<MediationRecord> mediations;
    std::vector<std::string> pending_approvals;  ///< HITL request ids.
    std::string detail;
    std::uint32_t generated_tokens{0};
    std::uint32_t model_turns{0};
};

class AgentBridge;

class AgentSession {
public:
    AgentSession(const AgentSession&) = delete;
    AgentSession& operator=(const AgentSession&) = delete;
    ~AgentSession();

    /// One user message: the model runs until it answers, waits for approval, or a limit hits.
    [[nodiscard]] TurnResult send(std::string_view user_message);
    /// Re-mediates calls that were awaiting approval, then lets the model continue.
    [[nodiscard]] TurnResult resume();
    /// The mediation pipeline for one proposed call (send() uses it; exposed for callers that
    /// drive their own decoding loop). Every call is logged.
    [[nodiscard]] MediationRecord mediate(const ChatToolCall& call, const std::string& call_id);

    [[nodiscard]] const std::string& id() const noexcept { return id_; }
    [[nodiscard]] const policy::Principal& user() const noexcept { return user_; }
    [[nodiscard]] const policy::Principal& agent() const noexcept { return agent_; }
    [[nodiscard]] const std::vector<std::uint32_t>& context() const noexcept { return context_; }
    [[nodiscard]] std::uint32_t tool_calls_used() const noexcept { return calls_used_; }
    [[nodiscard]] const std::map<std::string, policy::Amount, std::less<>>& committed_spend() const noexcept {
        return spend_;
    }
    [[nodiscard]] std::size_t pending_calls() const noexcept { return pending_.size(); }

private:
    friend class AgentBridge;
    AgentSession(AgentBridge& bridge, std::string id, std::string user_token, std::string agent_token,
                 policy::Principal user, policy::Principal agent);

    struct Pending {
        ChatToolCall call;
        std::string call_id;
        std::string request_id;
    };

    TurnResult send_turn(std::string_view user_message);
    TurnResult resume_turn();
    MediationRecord mediate_call(const ChatToolCall& call, const std::string& call_id);
    TurnResult run(TurnResult result);
    std::vector<std::uint32_t> generate(TurnResult& result, std::optional<TurnStatus>& stop);
    void append_tool_message(const std::string& tool, const MediationRecord& record);
    MediationRecord finish(MediationRecord record);

    AgentBridge& bridge_;
    std::string id_;
    std::string user_token_;
    std::string agent_token_;
    policy::Principal user_;
    policy::Principal agent_;
    std::vector<std::uint32_t> context_;
    std::uint32_t fed_{0};           ///< context_ tokens the model has consumed
    std::uint32_t turn_counter_{0};
    std::uint32_t calls_used_{0};
    std::set<std::string> counted_;  ///< call ids charged to the budget
    std::map<std::string, MediationRecord> executed_;  ///< call id -> record (exactly once)
    std::map<std::string, policy::Amount, std::less<>> spend_;
    std::vector<Pending> pending_;
    Sampler sampler_;
};

class AgentBridge {
public:
    /// Throws TokenizerError if the tokenizer lacks the chat special tokens, std::invalid_argument
    /// if the tokenizer's vocabulary exceeds the model's.
    AgentBridge(LanguageModel& model, const Tokenizer& tokenizer, ToolRegistry tools, BridgeServices services,
                BridgeLimits limits = {}, SamplingOptions sampling = {},
                std::string system_prompt = "You are the CloudCaisson enterprise agent. Use the tools to answer; "
                                            "never invent figures.");
    ~AgentBridge();
    AgentBridge(const AgentBridge&) = delete;
    AgentBridge& operator=(const AgentBridge&) = delete;

    /// Verifies both credentials; the agent must act within the user's tenant. The error string
    /// says why a session was refused. Sessions refer to the bridge: destroy them first.
    [[nodiscard]] std::variant<std::unique_ptr<AgentSession>, std::string> open_session(std::string user_token,
                                                                                        std::string agent_token,
                                                                                        std::string session_id);

    [[nodiscard]] MediationLog& log() noexcept { return log_; }
    [[nodiscard]] const ToolRegistry& tools() const noexcept { return tools_; }
    [[nodiscard]] const ChatTemplate& chat() const noexcept { return chat_; }
    [[nodiscard]] const BridgeLimits& limits() const noexcept { return limits_; }

private:
    friend class AgentSession;

    LanguageModel& model_;
    const Tokenizer& tokenizer_;
    ChatTemplate chat_;
    ToolRegistry tools_;
    BridgeServices services_;
    BridgeLimits limits_;
    SamplingOptions sampling_;
    std::string system_prompt_;
    MediationLog log_;
    std::mutex model_mutex_;                 ///< One session drives the model at a time.
    const AgentSession* model_owner_{nullptr};
};

}  // namespace blackbox::agent
