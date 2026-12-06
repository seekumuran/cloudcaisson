#pragma once

#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/policy.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::policy::testing {

/// 2026-12-04T10:00:00Z, a Friday.
inline constexpr std::int64_t kNow = 1'796'378'400'000;
inline constexpr std::int64_t kHour = 3'600'000;

inline std::vector<std::byte> secret(char fill) { return std::vector<std::byte>(32, static_cast<std::byte>(fill)); }

inline Principal principal(std::string subject, std::string tenant, std::initializer_list<std::string> roles,
                           Sensitivity clearance = Sensitivity::confidential, bool mfa = true) {
    Principal p;
    p.subject = std::move(subject);
    p.tenant = std::move(tenant);
    p.roles = roles;
    p.clearance = clearance;
    p.mfa = mfa;
    p.not_before_ms = kNow - kHour;
    p.expires_ms = kNow + kHour;
    return p;
}

/// The reference policy the engine, SQL and RPC tests share.
inline constexpr std::string_view kPolicyJson = R"json({
  "version": "test-1",
  "roles": {
    "viewer": {
      "grants": [
        {"actions": ["db.select"], "resources": ["table/payments", "table/customers", "table/accounts"]},
        {"actions": ["rpc.call"], "resources": ["rpc/ledger.Get*"]}
      ]
    },
    "clerk": {
      "inherits": ["viewer"],
      "grants": [
        {"actions": ["db.insert", "db.update"], "resources": ["table/payments"]},
        {"actions": ["rpc.call"], "resources": ["rpc/ledger.PostPayment"]}
      ],
      "approval_limits": {"USD": "10000.00", "EUR": "5000"}
    },
    "manager": {
      "inherits": ["clerk"],
      "grants": [{"actions": ["db.delete"], "resources": ["table/payments"]}],
      "approval_limits": {"USD": "250000.00"}
    },
    "auditor": {
      "grants": [{"actions": ["db.select"], "resources": ["table/*"]}],
      "cross_tenant": true
    },
    "dba": {"grants": [{"actions": ["db.create_*"], "resources": ["table/*"]}]},
    "member": {}
  },
  "rules": [
    {"id": "writes-need-mfa", "effect": "deny",
     "actions": ["db.insert", "db.update", "db.delete", "rpc.call"],
     "resources": ["table/payments", "rpc/ledger.PostPayment"], "when": "!subject.mfa"},
    {"id": "approved-is-final", "effect": "deny", "actions": ["db.update", "db.delete"],
     "resources": ["table/payments"], "when": "resource.status == 'approved' && !('manager' in subject.roles)"},
    {"id": "own-profile", "effect": "permit", "actions": ["db.select", "db.update"],
     "resources": ["table/profiles"], "when": "resource.owner == subject.id"}
  ],
  "financial": {"actions": ["db.insert", "db.update", "rpc.call"], "dual_control": {"USD": "50000.00"}}
})json";

inline std::shared_ptr<const PolicySet> compile(std::string_view json) {
    auto result = PolicySet::parse_json(json);
    if (const auto* error = std::get_if<PolicyError>(&result)) {
        ADD_FAILURE() << "policy does not compile: " << to_string(*error);
        return nullptr;
    }
    return std::get<std::shared_ptr<const PolicySet>>(result);
}

inline std::shared_ptr<const PolicySet> reference_policy() { return compile(kPolicyJson); }

/// Same as the reference policy with a different version label.
inline std::shared_ptr<const PolicySet> reference_policy(std::string_view version) {
    std::string json(kPolicyJson);
    json.replace(json.find("test-1"), 6, version);
    return compile(json);
}

inline std::string must_issue(const CredentialAuthority& authority, const Principal& p) {
    auto token = authority.issue(p);
    if (const auto* error = std::get_if<std::error_code>(&token)) {
        ADD_FAILURE() << "issue failed: " << error->message();
        return {};
    }
    return std::get<std::string>(token);
}

}  // namespace blackbox::policy::testing
