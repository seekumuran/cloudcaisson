#pragma once

// bb-hitl integrations: approval gates in front of saga steps and AI tool calls.
//
// Workflows (bb-saga)
//   gated_step() wraps a step action. On each attempt it asks the gate whether this execution
//   needs approval; the correlation is the step's HMAC idempotency key, so retries, crash
//   re-runs and replays all find the same request.
//     not gated -> run the action
//     pending   -> StepOutcome::suspend until the request's expiry: the saga parks without
//                  spending retries; WorkflowWaker::pump() signals it as soon as a decision
//                  lands, so it re-checks immediately (and at expiry it re-checks anyway)
//     approved  -> consume (bound to this execution's key and the exact payload), then run.
//                  A crash after consuming re-runs with the same key and may consume again;
//                  any other execution may not.
//     rejected / expired / cancelled -> StepOutcome::fatal: the saga compensates.
//
// AI tool calls
//   ToolGateway::invoke() canonicalizes the call's JSON arguments (sorted keys, no
//   whitespace), so the digest an approver signs is independent of formatting; gated calls
//   return awaiting_approval with the request id. The agent re-invokes the same call (same
//   call_id and arguments) once approved and the tool runs exactly once: the approval is
//   consumed by that call, a changed argument is a different request, and a repeat of an
//   executed call returns the recorded output instead of running the tool again.

#include "blackbox/hitl/gate.hpp"
#include "blackbox/saga/engine.hpp"
#include "blackbox/saga/saga.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace blackbox::hitl {

// ------------------------------------------------------------------------------- workflows

/// What a gated step asks approval for, derived from the step's context.
struct StepApproval {
    std::string tenant;
    std::string requester;
    std::string summary;
    std::map<std::string, std::string> attributes;
    std::vector<std::byte> payload;  ///< The exact data the action will act on.
};

/// Wakes suspended sagas when their approvals are decided. The saga to wake is read from the
/// request itself (gated steps record it), so nothing is lost across a restart. Gate listeners
/// may fire on any thread; the engine is single-threaded, so wakes are queued and delivered by
/// pump() on the engine's thread.
class WorkflowWaker {
public:
    explicit WorkflowWaker(ApprovalGate& gate);
    ~WorkflowWaker();
    WorkflowWaker(const WorkflowWaker&) = delete;
    WorkflowWaker& operator=(const WorkflowWaker&) = delete;

    /// Signals every saga whose approval was decided since the last pump; returns how many.
    std::size_t pump(saga::SagaEngine& engine);

private:
    struct Shared {
        std::mutex mutex;
        std::set<std::string> ready;  ///< saga ids to signal
    };
    ApprovalGate& gate_;
    std::shared_ptr<Shared> shared_;  ///< Outlives the waker while a notification is in flight.
    std::uint64_t listener_{0};
};

struct GatedStep {
    std::string action;  ///< "saga:<definition>.<step>"
    std::function<StepApproval(const saga::StepContext&)> describe;
};

[[nodiscard]] saga::StepFn gated_step(ApprovalGate& gate, GatedStep spec, saga::StepFn action);

// ------------------------------------------------------------------------------- tool calls

struct ToolCall {
    std::string call_id;         ///< Stable across re-invocations of the same call.
    std::string tool;
    std::string arguments_json;  ///< A JSON object.
    std::string agent;           ///< The AI agent (the requester).
    std::string on_behalf_of;    ///< The human the agent acts for.
    std::string tenant;
};

struct ToolOutput {
    bool ok{true};
    std::string text;
};

struct Tool {
    std::string name;
    /// Top-level argument names copied into the request's attributes (for risk thresholds and
    /// for the approver to see).
    std::vector<std::string> attributes;
    std::function<ToolOutput(const ToolCall& call, const std::string& canonical_arguments)> run;
};

struct ToolResult {
    enum class Status : std::uint8_t { executed, awaiting_approval, refused, failed };
    Status status{Status::failed};
    std::string output;
    std::string request_id;
    std::string message;
    std::string arguments_digest;  ///< Hex SHA-256 of the canonical arguments.
};

[[nodiscard]] std::string_view to_string(ToolResult::Status status) noexcept;

/// Canonical JSON: object keys sorted bytewise, no insignificant whitespace, strings escaped
/// minimally, integers in decimal, other numbers with 17 significant digits. nullopt if `json`
/// is not valid JSON.
[[nodiscard]] std::optional<std::string> canonical_json(std::string_view json);

class ToolGateway {
public:
    explicit ToolGateway(ApprovalGate& gate) : gate_(gate) {}

    bool register_tool(Tool tool);
    [[nodiscard]] ToolResult invoke(const ToolCall& call);

    struct Stats {
        std::uint64_t executed{0};
        std::uint64_t ungated{0};
        std::uint64_t suspended{0};
        std::uint64_t refused{0};
        std::uint64_t replayed{0};  ///< Repeats answered from the recorded output.
    };
    [[nodiscard]] Stats stats() const;

private:
    ApprovalGate& gate_;
    mutable std::mutex mutex_;
    std::map<std::string, Tool, std::less<>> tools_;
    std::map<std::string, ToolResult> executed_;  ///< request id -> result
    std::set<std::string> running_;               ///< request ids being executed now
    Stats stats_;
};

}  // namespace blackbox::hitl
