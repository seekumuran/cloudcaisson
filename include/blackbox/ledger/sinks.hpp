#pragma once

// Feeds every audited subsystem into an AuditLedger.
//
//   request              RpcGuard: every call it answers (method, verified caller, status,
//                        decision, SHA-256 of the body). Credentials are never recorded.
//   policy_decision      PolicyEngine::authorize(): every decision (subject, action, resource,
//                        outcome code, deciding rule, reason, policy version).
//   sql_query            Session::execute(): every statement, including refused and failed
//                        ones (SQL text, a SHA-256 of the parameter values — never the values —,
//                        outcome, rows).
//   workflow_transition  SagaEngine: every durable saga event (saga, step, attempt, the
//                        idempotency key, status after the transition).
//   approval             ApprovalGate: every approval request state change (rule, risk,
//                        request digest, approvers, outcome).
//
// The ledger must outlive everything these hooks are installed on. An append that fails (the
// ledger's storage is down) is counted in LedgerStats::append_failures; the audited operation
// itself is not undone.

#include "blackbox/hitl/gate.hpp"
#include "blackbox/ledger/ledger.hpp"
#include "blackbox/policy/policy.hpp"
#include "blackbox/policy/rpc_guard.hpp"
#include "blackbox/saga/saga.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <functional>
#include <string>

namespace blackbox::ledger {

/// Records every authorize() decision of `engine`; returns the observer id.
std::uint64_t record_policy_decisions(policy::PolicyEngine& engine, AuditLedger& ledger);

/// Records every call `guard` answers. Install before serving.
void record_rpc_calls(policy::RpcGuard& guard, AuditLedger& ledger);

/// A DatabaseOptions::statement_observer recording every statement of database `name`.
[[nodiscard]] std::function<void(const storage::sql::StatementEvent&)> sql_observer(AuditLedger& ledger,
                                                                                   std::string name);

/// A SagaEngineOptions::on_event recording every transition; `next` (optional) is called after.
[[nodiscard]] std::function<void(const saga::SagaEvent&, const saga::SagaInstance&)> saga_observer(
    AuditLedger& ledger, std::function<void(const saga::SagaEvent&, const saga::SagaInstance&)> next = {});

/// Records every state change of `gate`'s approval requests; returns the listener id.
std::uint64_t record_approvals(hitl::ApprovalGate& gate, AuditLedger& ledger);

}  // namespace blackbox::ledger
