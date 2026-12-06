#pragma once

#include "blackbox/hitl/gate.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>

namespace blackbox::hitl::testing {

inline constexpr std::int64_t kStart = 1'796'378'400'000;  // 2026-12-04T10:00:00Z
inline constexpr std::int64_t kHour = 3'600'000;

/// An approver with a private seed (what their device holds) registered in the directory.
struct Person {
    std::string id;
    std::string key_id;
    ed25519::Seed seed{};

    SignedDecision sign(const ApprovalRequest& request, Verdict verdict, std::int64_t at, std::string comment = {}) const {
        return sign_decision(seed, request, verdict, id, key_id, at, std::move(comment));
    }
};

inline Person enroll(ApproverDirectory& directory, std::string id, std::string tenant, std::vector<std::string> roles,
                     unsigned char seed_byte, std::string key_id = "k1") {
    Person p{std::move(id), std::move(key_id), {}};
    for (std::size_t i = 0; i < 32; ++i) {
        p.seed[i] = static_cast<std::byte>(seed_byte + i);
    }
    Approver a;
    a.id = p.id;
    a.key_id = p.key_id;
    a.tenant = std::move(tenant);
    a.roles = std::move(roles);
    a.key = ed25519::public_key(p.seed);
    EXPECT_TRUE(directory.add(a));
    return p;
}

inline GatePolicy standard_policy() {
    GatePolicy policy;
    GateRule payouts;
    payouts.id = "large-payouts";
    payouts.action_pattern = "*transfer*";
    payouts.any_of = {{"amount", "10000"}};
    payouts.risk = RiskLevel::high;
    payouts.requirement.quorum = 2;
    payouts.requirement.approver_roles = {"treasury", "cfo"};
    payouts.ttl_ms = 2 * kHour;
    GateRule deletes;
    deletes.id = "destructive-tools";
    deletes.action_pattern = "tool:*.delete*";
    deletes.risk = RiskLevel::critical;
    deletes.requirement.quorum = 1;
    deletes.requirement.approver_roles = {"admin"};
    deletes.ttl_ms = kHour;
    policy.rules = {payouts, deletes};
    return policy;
}

inline std::vector<std::byte> payload(std::string_view text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

inline ApprovalDraft transfer_draft(std::string correlation, std::string amount, std::string tenant = "acme") {
    ApprovalDraft d;
    d.origin = Origin::other;
    d.tenant = std::move(tenant);
    d.requester = "user:requester";
    d.action = "bank.transfer";
    d.payload = payload("transfer " + amount + " USD to DE89");
    d.summary = "Transfer " + amount + " USD";
    d.attributes = {{"amount", amount}, {"currency", "USD"}};
    d.correlation = std::move(correlation);
    return d;
}

}  // namespace blackbox::hitl::testing
