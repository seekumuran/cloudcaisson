#include "blackbox/ledger/sinks.hpp"

#include "blackbox/saga/idempotency.hpp"

namespace blackbox::ledger {

namespace {

std::string digest_hex(std::span<const std::byte> bytes) { return saga::to_hex(saga::sha256(bytes)); }

}  // namespace

std::uint64_t record_policy_decisions(policy::PolicyEngine& engine, AuditLedger& ledger) {
    return engine.add_observer([&ledger](const policy::Request& request, const policy::Decision& decision) {
        Entry e;
        e.kind = EntryKind::policy_decision;
        e.source = "bb-policy";
        e.action = request.action;
        if (request.subject != nullptr) {
            e.actor = request.subject->subject;
            e.details["tenant"] = request.subject->tenant;
        }
        if (request.resource != nullptr) {
            const policy::Resource& r = *request.resource;
            e.target = r.name();
            if (r.tenant_scoped) {
                e.details["resource_tenant"] = r.tenant;
            }
            e.details["sensitivity"] = std::string(policy::to_string(r.sensitivity));
            if (r.amount) {
                e.details["amount"] = r.amount->to_string();
                e.details["currency"] = r.currency;
            }
        }
        if (request.approver != nullptr) {
            e.details["approver"] = request.approver->subject;
        }
        e.outcome = std::string(policy::to_string(decision.code));
        e.details["rule"] = decision.rule;
        e.details["reason"] = decision.reason;
        e.details["policy_version"] = decision.policy_version;
        e.details["channel"] = request.env.channel;
        (void)ledger.append(std::move(e));
    });
}

void record_rpc_calls(policy::RpcGuard& guard, AuditLedger& ledger) {
    guard.set_observer([&ledger](const policy::RpcAudit& call) {
        Entry e;
        e.kind = EntryKind::request;
        e.source = "bb-rpc";
        e.actor = call.caller.empty() ? "(unauthenticated)" : call.caller;
        e.action = "rpc.call";
        e.target = call.method;
        e.outcome = std::string(policy::to_string(call.status));
        if (call.status == policy::RpcStatus::denied) {
            e.outcome += ":" + std::string(policy::to_string(call.decision));
        }
        e.details["tenant"] = call.tenant;
        if (!call.approver.empty()) {
            e.details["approver"] = call.approver;
        }
        e.details["message"] = call.message;
        e.details["body_sha256"] = digest_hex(call.body);
        e.details["body_bytes"] = std::to_string(call.body.size());
        (void)ledger.append(std::move(e));
    });
}

std::function<void(const storage::sql::StatementEvent&)> sql_observer(AuditLedger& ledger, std::string name) {
    return [&ledger, name = std::move(name)](const storage::sql::StatementEvent& s) {
        Entry e;
        e.kind = EntryKind::sql_query;
        e.source = "bb-sql:" + name;
        e.actor = std::string(s.actor);
        e.action = s.ok ? std::string(s.tag) : "error";
        e.target = name;
        e.outcome = s.ok ? "ok" : "error:" + std::string(storage::sql::to_string(*s.error));
        e.details["sql"] = std::string(s.sql);
        // The values can be personal data: commit to them without disclosing them.
        saga::Sha256 h;
        for (const storage::sql::Value& v : s.parameters) {
            h.update(storage::sql::format_value(v));
            h.update(std::string_view("\x1f", 1));
        }
        e.details["parameters"] = std::to_string(s.parameters.size());
        e.details["parameters_sha256"] = saga::to_hex(h.finish());
        e.details["rows_affected"] = std::to_string(s.rows_affected);
        e.details["rows_returned"] = std::to_string(s.rows_returned);
        e.details["in_transaction"] = s.in_transaction ? "true" : "false";
        if (!s.ok) {
            e.details["error"] = std::string(s.error_message);
        }
        (void)ledger.append(std::move(e));
    };
}

std::function<void(const saga::SagaEvent&, const saga::SagaInstance&)> saga_observer(
    AuditLedger& ledger, std::function<void(const saga::SagaEvent&, const saga::SagaInstance&)> next) {
    return [&ledger, next = std::move(next)](const saga::SagaEvent& event, const saga::SagaInstance& saga) {
        Entry e;
        e.kind = EntryKind::workflow_transition;
        e.source = "bb-saga";
        e.actor = event.saga_id;
        e.action = std::string(saga::to_string(event.type));
        e.target = saga.definition;
        e.outcome = std::string(saga::to_string(saga.status));
        if (event.step != saga::kNoStep) {
            e.details["step"] = std::to_string(event.step);
        }
        if (event.attempt != 0) {
            e.details["attempt"] = std::to_string(event.attempt);
        }
        if (!event.idempotency_key.empty()) {
            e.details["idempotency_key"] = event.idempotency_key;
        }
        if (!event.text.empty()) {
            e.details["text"] = event.text;
        }
        if (event.cause != saga::FailureCause::none) {
            e.details["cause"] = std::string(saga::to_string(event.cause));
        }
        if (event.retry_at != 0) {
            e.details["retry_at"] = std::to_string(event.retry_at);
        }
        e.details["version"] = std::to_string(saga.version);
        (void)ledger.append(std::move(e));
        if (next) {
            next(event, saga);
        }
    };
}

std::uint64_t record_approvals(hitl::ApprovalGate& gate, AuditLedger& ledger) {
    return gate.add_listener([&ledger](const hitl::ApprovalRecord& r) {
        Entry e;
        e.kind = EntryKind::approval;
        e.source = "bb-hitl";
        e.actor = r.request.requester;
        e.action = r.request.action;
        e.target = r.request.id;
        e.outcome = std::string(hitl::to_string(r.state));
        e.details["tenant"] = r.request.tenant;
        e.details["rule"] = r.request.rule;
        e.details["risk"] = std::string(hitl::to_string(r.request.risk));
        e.details["request_digest"] = hitl::hex(r.request.digest);
        e.details["payload_digest"] = hitl::hex(r.request.payload_digest);
        std::string approvers;
        for (const hitl::SignedDecision& d : r.decisions) {
            approvers += (approvers.empty() ? "" : ",") + d.approver +
                         (d.verdict == hitl::Verdict::approve ? "+" : "-");
        }
        e.details["decisions"] = approvers;
        if (!r.closed_reason.empty()) {
            e.details["reason"] = r.closed_reason;
        }
        if (!r.consumer.empty()) {
            e.details["consumer"] = r.consumer;
        }
        (void)ledger.append(std::move(e));
    });
}

}  // namespace blackbox::ledger
