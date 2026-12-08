// bb-hitl approval gate: policy, signatures, requirements, expiry, execution binding,
// certificates, durability and tamper evidence.

#include "hitl_test_support.hpp"

#include <gtest/gtest.h>

#include <thread>
#include <utility>

namespace {

using namespace blackbox::hitl;
using namespace blackbox::hitl::testing;
namespace lsm = blackbox::storage::lsm;

class GateTest : public ::testing::Test {
protected:
    ApproverDirectory directory;
    std::shared_ptr<std::atomic<std::int64_t>> now = std::make_shared<std::atomic<std::int64_t>>(kStart);
    lsm::MemoryFileSystem fs;
    std::unique_ptr<ApprovalGate> gate;
    Person treasurer, cfo, admin, intern, other_tenant, requester;

    void SetUp() override {
        treasurer = enroll(directory, "user:tara", "acme", {"treasury"}, 0x10);
        cfo = enroll(directory, "user:carl", "acme", {"cfo", "admin"}, 0x30);
        admin = enroll(directory, "user:ada", "acme", {"admin"}, 0x50);
        intern = enroll(directory, "user:ian", "acme", {"intern"}, 0x70);
        other_tenant = enroll(directory, "user:gil", "globex", {"treasury"}, 0x90);
        requester = enroll(directory, "user:requester", "acme", {"treasury"}, 0xb0);
        reopen();
    }

    void reopen(lsm::FileSystem* filesystem = nullptr) {
        gate.reset();
        ASSERT_FALSE(ApprovalGate::open(filesystem != nullptr ? filesystem : &fs, directory, standard_policy(),
                                        [n = now] { return n->load(); }, {}, gate));
    }

    ApprovalRequest open_request(std::string correlation = "c1", std::string amount = "250000.00") {
        Ticket t;
        EXPECT_FALSE(gate->require(transfer_draft(std::move(correlation), std::move(amount)), t));
        EXPECT_TRUE(t.required);
        return gate->find(t.request_id)->request;
    }

    std::error_code decide(const SignedDecision& d) { return gate->decide(d); }
};

TEST_F(GateTest, PolicyDecidesWhatNeedsApproval) {
    Ticket small;
    ASSERT_FALSE(gate->require(transfer_draft("c-small", "9999.99"), small));
    EXPECT_FALSE(small.required);
    Ticket big;
    ASSERT_FALSE(gate->require(transfer_draft("c-big", "10000"), big));
    EXPECT_TRUE(big.required);
    EXPECT_EQ(big.state, RequestState::pending);
    Ticket refund;  // a negative amount moves money too: |amount| is compared
    ASSERT_FALSE(gate->require(transfer_draft("c-neg", "-50000"), refund));
    EXPECT_TRUE(refund.required);
    ApprovalDraft odd = transfer_draft("c-odd", "lots");
    Ticket fail_closed;
    ASSERT_FALSE(gate->require(odd, fail_closed));
    EXPECT_TRUE(fail_closed.required);

    const ApprovalRecord r = *gate->find(big.request_id);
    EXPECT_EQ(r.request.rule, "large-payouts");
    EXPECT_EQ(r.request.risk, RiskLevel::high);
    EXPECT_EQ(r.request.requirement.quorum, 2u);
    EXPECT_EQ(r.request.expires_at_ms, kStart + 2 * kHour);
    EXPECT_EQ(r.request.digest, request_digest(r.request));

    // The same draft again finds the same request (idempotent across retries and restarts).
    Ticket again;
    ASSERT_FALSE(gate->require(transfer_draft("c-big", "10000"), again));
    EXPECT_EQ(again.request_id, big.request_id);
    EXPECT_EQ(gate->stats().requests, 3u);

    GatePolicy bad = standard_policy();
    bad.rules[0].requirement.quorum = 0;
    std::unique_ptr<ApprovalGate> invalid;
    EXPECT_EQ(ApprovalGate::open(nullptr, directory, bad, [] { return kStart; }, {}, invalid), HitlErrc::invalid_argument);
    Ticket ignored;
    EXPECT_EQ(gate->require(ApprovalDraft{}, ignored), HitlErrc::invalid_argument);
}

TEST_F(GateTest, QuorumOfAuthorizedDistinctApprovers) {
    const ApprovalRequest q = open_request();
    RequestState state{};
    ASSERT_FALSE(gate->decide(treasurer.sign(q, Verdict::approve, kStart + 10), &state));
    EXPECT_EQ(state, RequestState::pending);  // 1 of 2
    EXPECT_EQ(decide(treasurer.sign(q, Verdict::approve, kStart + 20)), HitlErrc::already_voted);
    ASSERT_FALSE(gate->decide(cfo.sign(q, Verdict::approve, kStart + 30, "ok"), &state));
    EXPECT_EQ(state, RequestState::approved);
    EXPECT_EQ(decide(admin.sign(q, Verdict::approve, kStart + 40)), HitlErrc::request_closed);
    // Re-delivering an accepted decision is a no-op, not an error.
    EXPECT_FALSE(decide(cfo.sign(q, Verdict::approve, kStart + 30, "ok")));
    EXPECT_EQ(gate->find(q.id)->approvals(), 2u);
}

TEST_F(GateTest, RequirementsAreEnforced) {
    const ApprovalRequest q = open_request();
    EXPECT_EQ(decide(intern.sign(q, Verdict::approve, kStart)), HitlErrc::not_authorized);
    EXPECT_EQ(decide(other_tenant.sign(q, Verdict::approve, kStart)), HitlErrc::tenant_mismatch);
    EXPECT_EQ(decide(requester.sign(q, Verdict::approve, kStart)), HitlErrc::self_approval);
    // Signed by someone else's key, claimed to be the treasurer.
    SignedDecision impostor = cfo.sign(q, Verdict::approve, kStart);
    impostor.approver = treasurer.id;
    EXPECT_EQ(decide(impostor), HitlErrc::bad_signature);
    // A valid signature with an edited comment or verdict.
    SignedDecision edited = treasurer.sign(q, Verdict::reject, kStart, "no");
    edited.verdict = Verdict::approve;
    EXPECT_EQ(decide(edited), HitlErrc::bad_signature);
    // A decision signed over a different request's digest.
    const ApprovalRequest other = open_request("c2", "300000.00");
    SignedDecision crossed = treasurer.sign(other, Verdict::approve, kStart);
    crossed.request_id = q.id;
    EXPECT_EQ(decide(crossed), HitlErrc::digest_mismatch);
    // Unknown key id, revoked key.
    SignedDecision unknown = treasurer.sign(q, Verdict::approve, kStart);
    unknown.key_id = "k9";
    EXPECT_EQ(decide(unknown), HitlErrc::unknown_approver);
    directory.revoke(treasurer.id, treasurer.key_id);
    EXPECT_EQ(decide(treasurer.sign(q, Verdict::approve, kStart)), HitlErrc::approver_revoked);
    // Signed before the request existed, after it expires, or from the future.
    EXPECT_EQ(decide(cfo.sign(q, Verdict::approve, kStart - kHour)), HitlErrc::signature_window);
    EXPECT_EQ(decide(cfo.sign(q, Verdict::approve, q.expires_at_ms + 1)), HitlErrc::signature_window);
    EXPECT_EQ(gate->find(q.id)->state, RequestState::pending);
    EXPECT_EQ(gate->find(q.id)->decisions.size(), 0u);
    EXPECT_EQ(gate->stats().refused_decisions, 10u);
}

TEST_F(GateTest, OneRejectionVetoes) {
    const ApprovalRequest q = open_request();
    ASSERT_FALSE(decide(treasurer.sign(q, Verdict::approve, kStart)));
    RequestState state{};
    ASSERT_FALSE(gate->decide(cfo.sign(q, Verdict::reject, kStart + 5, "suspicious beneficiary"), &state));
    EXPECT_EQ(state, RequestState::rejected);
    EXPECT_EQ(gate->find(q.id)->closed_reason, "rejected by user:carl: suspicious beneficiary");
    EXPECT_EQ(gate->consume(q.id, q.payload_digest, "exec-1"), HitlErrc::request_closed);
}

TEST_F(GateTest, RequestsExpire) {
    const ApprovalRequest q = open_request();
    now->store(q.expires_at_ms);
    EXPECT_EQ(decide(treasurer.sign(q, Verdict::approve, q.expires_at_ms - 1)), HitlErrc::request_expired);
    EXPECT_EQ(gate->find(q.id)->state, RequestState::expired);
    const ApprovalRequest q2 = open_request("c2");
    now->store(q2.expires_at_ms + 1);
    EXPECT_EQ(gate->expire_due(), 1u);
    EXPECT_EQ(gate->pending().size(), 0u);
    const ApprovalRequest q3 = open_request("c3");
    ASSERT_FALSE(gate->cancel(q3.id, "requester withdrew"));
    EXPECT_EQ(gate->find(q3.id)->state, RequestState::cancelled);
    EXPECT_EQ(gate->cancel(q3.id, "again"), HitlErrc::request_closed);
}

TEST_F(GateTest, ApprovalsBindToTheExactPayloadAndOneConsumer) {
    const ApprovalRequest q = open_request();
    EXPECT_EQ(gate->consume(q.id, q.payload_digest, "exec-1"), HitlErrc::not_approved);
    ASSERT_FALSE(decide(treasurer.sign(q, Verdict::approve, kStart)));
    ASSERT_FALSE(decide(cfo.sign(q, Verdict::approve, kStart)));
    // Approve A, execute B: refused.
    EXPECT_EQ(gate->consume(q.id, payload_digest(payload("transfer 9999999 USD to attacker")), "exec-1"),
              HitlErrc::digest_mismatch);
    ASSERT_FALSE(gate->consume(q.id, q.payload_digest, "exec-1"));
    EXPECT_FALSE(gate->consume(q.id, q.payload_digest, "exec-1"));  // the same execution re-running
    EXPECT_EQ(gate->consume(q.id, q.payload_digest, "exec-2"), HitlErrc::already_consumed);
    EXPECT_EQ(gate->find(q.id)->state, RequestState::consumed);
    // An approval is only good during the request's lifetime.
    const ApprovalRequest late = open_request("c-late");
    ASSERT_FALSE(decide(treasurer.sign(late, Verdict::approve, kStart)));
    ASSERT_FALSE(decide(cfo.sign(late, Verdict::approve, kStart)));
    now->store(late.expires_at_ms);
    EXPECT_EQ(gate->consume(late.id, late.payload_digest, "exec-3"), HitlErrc::request_expired);
}

TEST_F(GateTest, CertificatesVerifyOfflineAndDetectTampering) {
    const ApprovalRequest q = open_request();
    ApprovalCertificate cert;
    EXPECT_EQ(gate->certificate(q.id, cert), HitlErrc::not_approved);
    ASSERT_FALSE(decide(treasurer.sign(q, Verdict::approve, kStart)));
    ASSERT_FALSE(decide(cfo.sign(q, Verdict::approve, kStart + 1)));
    ASSERT_FALSE(gate->certificate(q.id, cert));
    EXPECT_FALSE(verify_certificate(cert, directory));

    ApprovalCertificate inflated = cert;  // amount changed after approval
    inflated.request.attributes["amount"] = "2500000.00";
    EXPECT_EQ(verify_certificate(inflated, directory), HitlErrc::digest_mismatch);
    ApprovalCertificate redigested = inflated;  // ... even with the digest recomputed
    redigested.request.digest = request_digest(redigested.request);
    EXPECT_EQ(verify_certificate(redigested, directory), HitlErrc::digest_mismatch);
    ApprovalCertificate short_quorum = cert;
    short_quorum.approvals.pop_back();
    EXPECT_EQ(verify_certificate(short_quorum, directory), HitlErrc::not_approved);
    ApprovalCertificate doubled = short_quorum;
    doubled.approvals.push_back(doubled.approvals.front());
    EXPECT_EQ(verify_certificate(doubled, directory), HitlErrc::already_voted);
    ApproverDirectory strangers;  // a verifier that does not know these keys
    EXPECT_EQ(verify_certificate(cert, strangers), HitlErrc::unknown_approver);
}

// ---------------------------------------------------------------------------- durability

TEST_F(GateTest, StateSurvivesRestartAndSignaturesAreReverified) {
    const ApprovalRequest q = open_request();
    ASSERT_FALSE(decide(treasurer.sign(q, Verdict::approve, kStart)));
    const ApprovalRequest q2 = open_request("c2");
    ASSERT_FALSE(gate->cancel(q2.id, "withdrawn"));
    const Digest head = gate->chain_head();
    reopen();
    EXPECT_EQ(gate->chain_head(), head);
    EXPECT_EQ(gate->stats().records_replayed, 4u);
    EXPECT_EQ(gate->find(q.id)->decisions.size(), 1u);
    EXPECT_EQ(gate->find(q2.id)->state, RequestState::cancelled);
    ASSERT_FALSE(decide(cfo.sign(q, Verdict::approve, kStart + 5)));
    EXPECT_EQ(gate->find(q.id)->state, RequestState::approved);
    // A key revoked after the fact does not rewrite history: replay checks the key trusted then.
    directory.revoke(treasurer.id, treasurer.key_id);
    reopen();
    EXPECT_EQ(gate->find(q.id)->state, RequestState::approved);
}

TEST_F(GateTest, TamperedLogsAreRefused) {
    const ApprovalRequest q = open_request();
    ASSERT_FALSE(decide(treasurer.sign(q, Verdict::approve, kStart)));
    ASSERT_FALSE(decide(treasurer.sign(open_request("c2"), Verdict::approve, kStart)));
    gate.reset();
    std::shared_ptr<blackbox::storage::LogStorage> raw;
    ASSERT_FALSE(fs.open("hitl-approvals.log", false, raw));
    std::uint64_t size = 0;
    ASSERT_FALSE(raw->size(size));
    std::vector<std::byte> original(size);
    std::size_t read = 0;
    ASSERT_FALSE(raw->read_at(0, original, read));
    raw.reset();
    std::size_t refused = 0;
    for (std::size_t at = 0; at < original.size(); at += 13) {
        lsm::MemoryFileSystem copy;
        std::shared_ptr<blackbox::storage::LogStorage> file;
        ASSERT_FALSE(copy.open("hitl-approvals.log", true, file));
        std::vector<std::byte> bytes = original;
        bytes[at] ^= std::byte{0x01};
        ASSERT_FALSE(file->write_at(0, bytes));
        file.reset();
        std::unique_ptr<ApprovalGate> g;
        const std::error_code ec = ApprovalGate::open(&copy, directory, standard_policy(), [] { return kStart; }, {}, g);
        EXPECT_TRUE(ec == HitlErrc::log_corrupt) << "flip at byte " << at << " was accepted";
        if (ec) {
            ++refused;
        }
    }
    EXPECT_EQ(refused, (original.size() + 12) / 13);
}

TEST_F(GateTest, CrashAtAnyInstantRecoversAConsistentPrefix) {
    const ApprovalRequest q = open_request();
    auto snapshots = std::vector<std::unique_ptr<lsm::MemoryFileSystem>>{};
    snapshots.push_back(fs.snapshot());
    ASSERT_FALSE(decide(treasurer.sign(q, Verdict::approve, kStart)));
    snapshots.push_back(fs.snapshot());
    ASSERT_FALSE(decide(cfo.sign(q, Verdict::approve, kStart)));
    snapshots.push_back(fs.snapshot());
    ASSERT_FALSE(gate->consume(q.id, q.payload_digest, "exec"));
    snapshots.push_back(fs.snapshot());
    const RequestState expected[] = {RequestState::pending, RequestState::pending, RequestState::approved,
                                     RequestState::consumed};
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
        reopen(snapshots[i].get());
        EXPECT_EQ(gate->find(q.id)->state, expected[i]) << i;
    }
    // A torn final record (crash mid-append) is dropped; everything before it survives.
    std::shared_ptr<blackbox::storage::LogStorage> file;
    ASSERT_FALSE(snapshots[3]->open("hitl-approvals.log", false, file));
    std::uint64_t size = 0;
    ASSERT_FALSE(file->size(size));
    ASSERT_FALSE(file->truncate(size - 5));
    file.reset();
    reopen(snapshots[3].get());
    EXPECT_EQ(gate->find(q.id)->state, RequestState::approved);
    ASSERT_FALSE(gate->consume(q.id, q.payload_digest, "exec"));  // appends cleanly after the torn tail
    reopen(snapshots[3].get());
    EXPECT_EQ(gate->find(q.id)->state, RequestState::consumed);
}

TEST_F(GateTest, ConcurrentDecisionsAreSerialized) {
    std::vector<ApprovalRequest> requests;
    for (int i = 0; i < 5; ++i) {
        requests.push_back(open_request("c" + std::to_string(i)));
    }
    std::vector<std::thread> threads;
    for (const Person* p : {&treasurer, &cfo}) {
        threads.emplace_back([&, p] {
            for (const ApprovalRequest& q : requests) {
                EXPECT_FALSE(gate->decide(p->sign(q, Verdict::approve, kStart)));
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    for (const ApprovalRequest& q : requests) {
        EXPECT_EQ(gate->find(q.id)->state, RequestState::approved);
    }
    reopen();
    for (const ApprovalRequest& q : requests) {
        EXPECT_EQ(gate->find(q.id)->state, RequestState::approved);
    }
}

}  // namespace
