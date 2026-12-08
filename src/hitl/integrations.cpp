#include "blackbox/hitl/integrations.hpp"

#include "blackbox/contracts/document.hpp"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <utility>

namespace blackbox::hitl {

// ------------------------------------------------------------------------------- workflows

WorkflowWaker::WorkflowWaker(ApprovalGate& gate) : gate_(gate), shared_(std::make_shared<Shared>()) {
    listener_ = gate.add_listener([shared = shared_](const ApprovalRecord& record) {
        if (record.request.origin != Origin::workflow || record.state == RequestState::pending ||
            record.state == RequestState::consumed) {
            return;  // still waiting, or the saga itself just claimed it
        }
        const auto saga = record.request.attributes.find("saga");
        if (saga != record.request.attributes.end()) {
            const std::lock_guard lock(shared->mutex);
            shared->ready.insert(saga->second);
        }
    });
}

WorkflowWaker::~WorkflowWaker() { gate_.remove_listener(listener_); }

std::size_t WorkflowWaker::pump(saga::SagaEngine& engine) {
    std::set<std::string> ready;
    {
        const std::lock_guard lock(shared_->mutex);
        ready.swap(shared_->ready);
    }
    std::size_t woken = 0;
    for (const std::string& saga_id : ready) {
        // invalid_state: the saga already moved on (re-checked at its own recheck time).
        if (!engine.signal(saga_id)) {
            ++woken;
        }
    }
    return woken;
}

saga::StepFn gated_step(ApprovalGate& gate, GatedStep spec, saga::StepFn action) {
    return [&gate, spec = std::move(spec), action = std::move(action)](const saga::StepContext& ctx) -> saga::StepOutcome {
        const StepApproval approval = spec.describe(ctx);
        ApprovalDraft draft;
        draft.origin = Origin::workflow;
        draft.tenant = approval.tenant;
        draft.requester = approval.requester;
        draft.action = spec.action;
        draft.payload = approval.payload;
        draft.summary = approval.summary;
        draft.attributes = approval.attributes;
        draft.attributes["saga"] = std::string(ctx.saga_id);
        draft.attributes["step"] = std::string(ctx.step);
        // The execution's idempotency key: identical across retries, crash re-runs and replays.
        draft.correlation = std::string(ctx.saga_id) + "/" + std::string(ctx.step) + "/" + ctx.idempotency_key;

        Ticket ticket;
        if (std::error_code ec = gate.require(draft, ticket)) {
            return saga::StepOutcome::retryable("approval gate unavailable: " + ec.message());
        }
        if (!ticket.required) {
            return action(ctx);
        }
        switch (ticket.state) {
            case RequestState::pending:
                // Re-checked at expiry at the latest (so expiry is noticed), or when woken.
                return saga::StepOutcome::suspend("awaiting approval " + ticket.request_id,
                                                  static_cast<std::uint64_t>(ticket.expires_at_ms));
            case RequestState::approved:
            case RequestState::consumed: {
                if (std::error_code ec = gate.consume(ticket.request_id, ticket.payload_digest, ctx.idempotency_key)) {
                    return saga::StepOutcome::fatal("approval " + ticket.request_id + " cannot be used: " + ec.message());
                }
                return action(ctx);
            }
            case RequestState::rejected:
            case RequestState::expired:
            case RequestState::cancelled: {
                const std::optional<ApprovalRecord> record = gate.find(ticket.request_id);
                return saga::StepOutcome::fatal("approval " + ticket.request_id + " " +
                                                std::string(to_string(ticket.state)) +
                                                (record ? ": " + record->closed_reason : std::string()));
            }
        }
        return saga::StepOutcome::fatal("approval " + ticket.request_id + " is in an unknown state");
    };
}

// ------------------------------------------------------------------------------ tool calls

std::string_view to_string(ToolResult::Status status) noexcept {
    switch (status) {
        case ToolResult::Status::executed: return "executed";
        case ToolResult::Status::awaiting_approval: return "awaiting_approval";
        case ToolResult::Status::refused: return "refused";
        case ToolResult::Status::failed: return "failed";
    }
    return "unknown";
}

namespace {

void write_string(std::string& out, const std::string& s) {
    out.push_back('"');
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (u < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(u));
            out += buf;
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

void write_canonical(std::string& out, const contracts::Node& n) {
    switch (n.kind()) {
        case contracts::NodeKind::null: out += "null"; return;
        case contracts::NodeKind::boolean: out += n.as_bool() ? "true" : "false"; return;
        case contracts::NodeKind::integer: out += std::to_string(n.as_integer()); return;
        case contracts::NodeKind::floating: {
            char buf[40];
            std::snprintf(buf, sizeof buf, "%.17g", n.as_float());
            out += buf;
            return;
        }
        case contracts::NodeKind::string: write_string(out, n.as_string()); return;
        case contracts::NodeKind::sequence: {
            out.push_back('[');
            for (std::size_t i = 0; i < n.items().size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                write_canonical(out, n.items()[i]);
            }
            out.push_back(']');
            return;
        }
        case contracts::NodeKind::mapping: {
            std::vector<const contracts::Member*> members;
            for (const contracts::Member& m : n.members()) {
                members.push_back(&m);
            }
            std::sort(members.begin(), members.end(),
                      [](const contracts::Member* a, const contracts::Member* b) { return a->key < b->key; });
            out.push_back('{');
            for (std::size_t i = 0; i < members.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                write_string(out, members[i]->key);
                out.push_back(':');
                write_canonical(out, members[i]->value);
            }
            out.push_back('}');
            return;
        }
    }
}

std::string attribute_text(const contracts::Node& n) {
    switch (n.kind()) {
        case contracts::NodeKind::string: return n.as_string();
        default: {
            std::string out;
            write_canonical(out, n);
            return out;
        }
    }
}

std::vector<std::byte> bytes(const std::string& s) {
    std::vector<std::byte> out(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<std::byte>(s[i]);
    }
    return out;
}

}  // namespace

std::optional<std::string> canonical_json(std::string_view json) {
    contracts::DocumentResult doc = contracts::parse_json(json);
    if (!doc.root) {
        return std::nullopt;
    }
    std::string out;
    write_canonical(out, *doc.root);
    return out;
}

bool ToolGateway::register_tool(Tool tool) {
    if (tool.name.empty() || !tool.run) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    std::string name = tool.name;
    return tools_.emplace(std::move(name), std::move(tool)).second;
}

ToolGateway::Stats ToolGateway::stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}

ToolResult ToolGateway::invoke(const ToolCall& call) {
    ToolResult result;
    const auto refuse = [&](std::string message) {
        result.status = ToolResult::Status::refused;
        result.message = std::move(message);
        const std::lock_guard lock(mutex_);
        ++stats_.refused;
        return result;
    };
    Tool tool;
    {
        const std::lock_guard lock(mutex_);
        const auto it = tools_.find(call.tool);
        if (it == tools_.end()) {
            ++stats_.refused;
            result.status = ToolResult::Status::refused;
            result.message = "no tool named '" + call.tool + "'";
            return result;
        }
        tool = it->second;
    }
    if (call.call_id.empty() || call.agent.empty() || call.tenant.empty()) {
        return refuse("a tool call needs a call id, an agent and a tenant");
    }
    contracts::DocumentResult doc = contracts::parse_json(call.arguments_json);
    if (!doc.root || !doc.root->is(contracts::NodeKind::mapping)) {
        return refuse("tool arguments must be a JSON object");
    }
    std::string canonical;
    write_canonical(canonical, *doc.root);
    const std::vector<std::byte> payload = bytes(canonical);
    result.arguments_digest = hex(payload_digest(payload));

    ApprovalDraft draft;
    draft.origin = Origin::tool_call;
    draft.tenant = call.tenant;
    draft.requester = call.agent;
    draft.action = "tool:" + call.tool;
    draft.payload = payload;
    draft.correlation = call.call_id;
    draft.summary = call.agent + (call.on_behalf_of.empty() ? "" : " (for " + call.on_behalf_of + ")") + " calls " +
                    call.tool + " with " + (canonical.size() > 512 ? canonical.substr(0, 509) + "..." : canonical);
    if (!call.on_behalf_of.empty()) {
        draft.attributes["on_behalf_of"] = call.on_behalf_of;
    }
    for (const std::string& name : tool.attributes) {
        if (const contracts::Node* value = doc.root->find(name)) {
            draft.attributes[name] = attribute_text(*value);
        }
    }

    Ticket ticket;
    if (std::error_code ec = gate_.require(draft, ticket)) {
        result.status = ToolResult::Status::failed;
        result.message = "approval gate unavailable: " + ec.message();
        return result;
    }
    result.request_id = ticket.request_id;
    if (ticket.required) {
        switch (ticket.state) {
            case RequestState::pending: {
                result.status = ToolResult::Status::awaiting_approval;
                result.message = "this call needs human approval (request " + ticket.request_id + ")";
                const std::lock_guard lock(mutex_);
                ++stats_.suspended;
                return result;
            }
            case RequestState::rejected:
            case RequestState::expired:
            case RequestState::cancelled: {
                const std::optional<ApprovalRecord> record = gate_.find(ticket.request_id);
                return refuse("approval " + std::string(to_string(ticket.state)) +
                              (record ? ": " + record->closed_reason : std::string()));
            }
            case RequestState::approved:
            case RequestState::consumed: break;
        }
        {
            const std::lock_guard lock(mutex_);
            const auto done = executed_.find(ticket.request_id);
            if (done != executed_.end()) {
                ++stats_.replayed;
                return done->second;  // Already executed: answer, do not run the tool again.
            }
            if (!running_.insert(ticket.request_id).second) {
                result.status = ToolResult::Status::failed;
                result.message = "this call is already executing";
                return result;
            }
        }
        if (std::error_code ec = gate_.consume(ticket.request_id, ticket.payload_digest, call.call_id)) {
            const std::lock_guard lock(mutex_);
            running_.erase(ticket.request_id);
            ++stats_.refused;
            result.status = ToolResult::Status::refused;
            // Consumed but no recorded output: it ran before a restart. At most once: do not rerun.
            result.message = ec == HitlErrc::already_consumed || ec == std::error_code{}
                                 ? "this approved call was already executed"
                                 : "approval cannot be used: " + ec.message();
            return result;
        }
    }

    ToolOutput output;
    try {
        output = tool.run(call, canonical);
    } catch (const std::exception& e) {
        output = ToolOutput{false, std::string("tool threw: ") + e.what()};
    }
    result.status = output.ok ? ToolResult::Status::executed : ToolResult::Status::failed;
    result.output = std::move(output.text);
    const std::lock_guard lock(mutex_);
    if (ticket.required) {
        running_.erase(ticket.request_id);
        executed_[ticket.request_id] = result;
        ++stats_.executed;
    } else {
        ++stats_.ungated;
    }
    return result;
}

}  // namespace blackbox::hitl
