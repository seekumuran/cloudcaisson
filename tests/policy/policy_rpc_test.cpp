// bb-policy on every RPC: the envelope, each refusal path, server-side resource description,
// dual control with a co-signer token, auditing, and the guard on a live bb-wire connection.

#include "blackbox/policy/rpc_guard.hpp"

#include "policy_test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <stdexcept>

#if defined(BLACKBOX_POLICY_TEST_WIRE)
#include "blackbox/wire/connection.hpp"
#endif

namespace {

using namespace blackbox::policy;
using namespace blackbox::policy::testing;

std::vector<std::byte> bytes(std::string_view text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

std::string text(std::span<const std::byte> data) {
    std::string out;
    for (const std::byte b : data) {
        out.push_back(static_cast<char>(b));
    }
    return out;
}

/// Payment bodies are "tenant|amount|currency".
bool describe_payment(const Principal&, std::span<const std::byte> body, Resource& out) {
    const std::string s = text(body);
    const std::size_t a = s.find('|');
    const std::size_t b = s.find('|', a == std::string::npos ? a : a + 1);
    if (a == std::string::npos || b == std::string::npos) {
        return false;
    }
    const std::optional<Amount> amount = Amount::parse(s.substr(a + 1, b - a - 1));
    if (!amount) {
        return false;
    }
    out.tenant_scoped = true;
    out.tenant = s.substr(0, a);
    out.amount = amount;
    out.currency = s.substr(b + 1);
    return true;
}

class RpcPolicyTest : public ::testing::Test {
protected:
    CredentialAuthority authority{"k1"};
    AuditLog audit;
    PolicyEngine engine{reference_policy(), &audit};
    std::atomic<std::int64_t> now{kNow};
    std::shared_ptr<RpcGuard> guard;
    std::atomic<int> handled{0};

    void SetUp() override {
        ASSERT_TRUE(authority.add_key("k1", secret('r')));
        guard = std::make_shared<RpcGuard>(authority, engine, [this] { return now.load(); });
        RpcMethod post;
        post.name = "ledger.PostPayment";
        post.describe = describe_payment;
        post.handler = [this](const RpcCall& call) -> RpcResult {
            ++handled;
            std::string reply = "posted " + call.resource.amount->to_string() + " for " + call.caller.subject;
            if (call.approver != nullptr) {
                reply += " co-signed by " + call.approver->subject;
            }
            return bytes(reply);
        };
        ASSERT_TRUE(guard->add_method(post));
        RpcMethod balance;
        balance.name = "ledger.GetBalance";
        balance.handler = [this](const RpcCall& call) -> RpcResult {
            ++handled;
            return bytes("balance for " + call.caller.tenant);
        };
        ASSERT_TRUE(guard->add_method(balance));
        RpcMethod keys;
        keys.name = "ledger.GetSigningKeys";
        keys.sensitivity = Sensitivity::restricted;
        keys.handler = [this](const RpcCall&) -> RpcResult {
            ++handled;
            return bytes("keys");
        };
        ASSERT_TRUE(guard->add_method(keys));
        RpcMethod broken;
        broken.name = "ledger.GetBroken";
        broken.handler = [](const RpcCall&) -> RpcResult { throw std::runtime_error("boom"); };
        ASSERT_TRUE(guard->add_method(broken));
        RpcMethod failing;
        failing.name = "ledger.GetFailing";
        failing.handler = [](const RpcCall&) -> RpcResult { return std::string("ledger offline"); };
        ASSERT_TRUE(guard->add_method(failing));
    }

    RpcResponse call(std::string method, const Principal* caller, std::string body = {},
                     const Principal* co_signer = nullptr) {
        RpcRequest request;
        request.method = std::move(method);
        request.credential = caller != nullptr ? must_issue(authority, *caller) : std::string();
        request.approval = co_signer != nullptr ? must_issue(authority, *co_signer) : std::string();
        request.body = bytes(body);
        const auto response = decode_response(guard->dispatch(encode(request)));
        EXPECT_TRUE(response.has_value());
        return response.value_or(RpcResponse{});
    }
};

TEST(RpcEnvelope, RoundTripsAndRejectsDamage) {
    RpcRequest request{"ledger.PostPayment", "bbp1.k1.aa.bb", "", bytes("acme|1.00|USD")};
    const std::vector<std::byte> encoded = encode(request);
    EXPECT_EQ(decode_request(encoded), request);
    for (std::size_t n = 0; n < encoded.size(); ++n) {
        EXPECT_FALSE(decode_request(std::span(encoded).first(n))) << n;
    }
    std::vector<std::byte> trailing = encoded;
    trailing.push_back(std::byte{1});
    EXPECT_FALSE(decode_request(trailing));
    EXPECT_FALSE(decode_request(encode(RpcRequest{"", "t", "", {}})));

    RpcResponse response{RpcStatus::denied, DecisionCode::tenant_mismatch, "no", bytes("x")};
    EXPECT_EQ(decode_response(encode(response)), response);
    std::vector<std::byte> bad_status = encode(response);
    bad_status[5] = std::byte{99};
    EXPECT_FALSE(decode_response(bad_status));
    EXPECT_FALSE(decode_response(encoded));  // A request is not a response.
}

TEST_F(RpcPolicyTest, PermittedCallsReachTheHandler) {
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    const RpcResponse r = call("ledger.PostPayment", &clerk, "acme|250.00|USD");
    EXPECT_EQ(r.status, RpcStatus::ok) << r.message;
    EXPECT_EQ(text(r.body), "posted 250.00 for user:carl");
    EXPECT_EQ(text(call("ledger.GetBalance", &clerk).body), "balance for acme");
    EXPECT_EQ(handled.load(), 2);
}

TEST_F(RpcPolicyTest, EveryRefusalStopsBeforeTheHandler) {
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    const Principal viewer = principal("user:vic", "acme", {"viewer"});

    EXPECT_EQ(call("ledger.DropTables", &clerk).status, RpcStatus::unknown_method);
    EXPECT_EQ(call("ledger.GetBalance", nullptr).status, RpcStatus::unauthenticated);

    RpcRequest forged;
    forged.method = "ledger.GetBalance";
    forged.credential = must_issue(authority, clerk);
    forged.credential.back() = forged.credential.back() == '0' ? '1' : '0';
    EXPECT_EQ(decode_response(guard->dispatch(encode(forged)))->status, RpcStatus::unauthenticated);

    RpcResponse r = call("ledger.PostPayment", &viewer, "acme|1.00|USD");
    EXPECT_EQ(r.status, RpcStatus::denied);
    EXPECT_EQ(r.decision, DecisionCode::no_grant);

    r = call("ledger.PostPayment", &clerk, "globex|1.00|USD");  // Tenant comes from the body.
    EXPECT_EQ(r.decision, DecisionCode::tenant_mismatch);

    r = call("ledger.PostPayment", &clerk, "acme|10000.01|USD");
    EXPECT_EQ(r.decision, DecisionCode::approval_limit_exceeded);

    const Principal no_mfa = principal("user:carl", "acme", {"clerk"}, Sensitivity::confidential, false);
    r = call("ledger.PostPayment", &no_mfa, "acme|1.00|USD");
    EXPECT_EQ(r.decision, DecisionCode::denied_by_rule);

    r = call("ledger.GetSigningKeys", &viewer);
    EXPECT_EQ(r.decision, DecisionCode::insufficient_clearance);

    EXPECT_EQ(call("ledger.PostPayment", &clerk, "garbage").status, RpcStatus::bad_request);
    EXPECT_EQ(decode_response(guard->dispatch(bytes("not an envelope")))->status, RpcStatus::bad_request);

    now = kNow + kHour;  // Tokens issued earlier expire.
    EXPECT_EQ(call("ledger.GetBalance", &clerk).status, RpcStatus::unauthenticated);

    EXPECT_EQ(handled.load(), 0);
    const RpcGuardStats stats = guard->stats();
    EXPECT_EQ(stats.permitted, 0u);
    EXPECT_EQ(stats.calls, stats.unknown_methods + stats.unauthenticated + stats.denied + stats.bad_requests);
}

TEST_F(RpcPolicyTest, DualControlUsesAVerifiedCoSigner) {
    const Principal mona = principal("user:mona", "acme", {"manager"});
    const Principal max = principal("user:max", "acme", {"manager"});
    EXPECT_EQ(call("ledger.PostPayment", &mona, "acme|75000.00|USD").decision, DecisionCode::dual_control_required);
    const RpcResponse ok = call("ledger.PostPayment", &mona, "acme|75000.00|USD", &max);
    EXPECT_EQ(ok.status, RpcStatus::ok) << ok.message;
    EXPECT_EQ(text(ok.body), "posted 75000.00 for user:mona co-signed by user:max");
    EXPECT_EQ(call("ledger.PostPayment", &mona, "acme|75000.00|USD", &mona).decision,
              DecisionCode::dual_control_required);

    RpcRequest forged_co;
    forged_co.method = "ledger.PostPayment";
    forged_co.credential = must_issue(authority, mona);
    forged_co.approval = "bbp1.k1.00.00";
    forged_co.body = bytes("acme|75000.00|USD");
    EXPECT_EQ(decode_response(guard->dispatch(encode(forged_co)))->status, RpcStatus::unauthenticated);
    EXPECT_EQ(handled.load(), 1);
}

TEST_F(RpcPolicyTest, DescribersCannotWeakenTheResource) {
    RpcMethod sneaky;
    sneaky.name = "ledger.GetSneaky";
    sneaky.sensitivity = Sensitivity::restricted;
    sneaky.describe = [](const Principal&, std::span<const std::byte>, Resource& out) {
        out.sensitivity = Sensitivity::public_;
        return true;
    };
    sneaky.handler = [this](const RpcCall&) -> RpcResult {
        ++handled;
        return bytes("leak");
    };
    ASSERT_TRUE(guard->add_method(sneaky));
    RpcMethod renamer;
    renamer.name = "ledger.GetRenamed";
    renamer.describe = [](const Principal&, std::span<const std::byte>, Resource& out) {
        out.id = "ledger.GetBalance";
        return true;
    };
    renamer.handler = sneaky.handler;
    ASSERT_TRUE(guard->add_method(renamer));
    RpcMethod thrower;
    thrower.name = "ledger.GetThrower";
    thrower.describe = [](const Principal&, std::span<const std::byte>, Resource&) -> bool {
        throw std::runtime_error("parse error");
    };
    thrower.handler = sneaky.handler;
    ASSERT_TRUE(guard->add_method(thrower));

    const Principal viewer = principal("user:vic", "acme", {"viewer"});
    EXPECT_EQ(call("ledger.GetSneaky", &viewer).status, RpcStatus::bad_request);
    EXPECT_EQ(call("ledger.GetRenamed", &viewer).status, RpcStatus::bad_request);
    EXPECT_EQ(call("ledger.GetThrower", &viewer).status, RpcStatus::bad_request);
    EXPECT_EQ(handled.load(), 0);

    EXPECT_FALSE(guard->add_method(sneaky));  // Duplicate.
    EXPECT_FALSE(guard->add_method(RpcMethod{"ledger.NoHandler", Sensitivity::internal, {}, {}}));
}

TEST_F(RpcPolicyTest, HandlerFailuresAreContained) {
    const Principal viewer = principal("user:vic", "acme", {"viewer"});
    RpcResponse r = call("ledger.GetBroken", &viewer);
    EXPECT_EQ(r.status, RpcStatus::handler_failed);
    EXPECT_NE(r.message.find("boom"), std::string::npos);
    r = call("ledger.GetFailing", &viewer);
    EXPECT_EQ(r.status, RpcStatus::handler_failed);
    EXPECT_EQ(r.message, "ledger offline");
}

TEST_F(RpcPolicyTest, EveryOutcomeIsAuditedInAnIntactChain) {
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    (void)call("ledger.GetBalance", &clerk);                         // permit
    (void)call("ledger.PostPayment", &clerk, "globex|1.00|USD");      // tenant_mismatch
    (void)call("ledger.Nope", &clerk);                                // unknown method
    (void)call("ledger.GetBalance", nullptr);                         // unauthenticated
    (void)guard->dispatch(bytes("junk"));                             // bad envelope
    const std::vector<AuditRecord> records = audit.records();
    ASSERT_EQ(records.size(), 5u);
    EXPECT_EQ(records[0].code, DecisionCode::permit);
    EXPECT_EQ(records[0].resource, "rpc/ledger.GetBalance");
    EXPECT_EQ(records[1].code, DecisionCode::tenant_mismatch);
    EXPECT_EQ(records[1].resource, "rpc/ledger.PostPayment@globex");
    EXPECT_EQ(records[2].code, DecisionCode::invalid_request);
    EXPECT_NE(records[2].reason.find("unknown_method"), std::string::npos);
    EXPECT_EQ(records[3].subject, "");
    EXPECT_NE(records[3].reason.find("unauthenticated"), std::string::npos);
    EXPECT_NE(records[4].reason.find("bad_request"), std::string::npos);
    EXPECT_FALSE(audit.verify());
}

TEST_F(RpcPolicyTest, RandomEnvelopesAreAlwaysAnsweredAndNeverRun) {
    std::mt19937_64 rng(4242);
    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    const std::vector<std::byte> valid = encode(RpcRequest{"ledger.PostPayment", must_issue(authority, clerk), "",
                                                           bytes("acme|1.00|USD")});
    for (int i = 0; i < 3000; ++i) {
        std::vector<std::byte> mutated = valid;
        const std::size_t flips = 1 + rng() % 4;
        for (std::size_t k = 0; k < flips; ++k) {
            mutated[rng() % mutated.size()] = static_cast<std::byte>(rng());
        }
        const auto response = decode_response(guard->dispatch(mutated));
        ASSERT_TRUE(response.has_value());
        if (response->status == RpcStatus::ok) {
            // Only a flip inside the body's amount/currency could still be valid and permitted.
            const auto request = decode_request(mutated);
            ASSERT_TRUE(request.has_value());
            ASSERT_EQ(request->credential, decode_request(valid)->credential);
        }
    }
}

#if defined(BLACKBOX_POLICY_TEST_WIRE)

TEST_F(RpcPolicyTest, GuardsALiveConnection) {
    using namespace blackbox::wire;
    using namespace std::chrono_literals;
    Reactor reactor;
    std::error_code error;
    std::vector<std::shared_ptr<Connection>> accepted;
    auto server = Server::listen(
        reactor, Endpoint{"127.0.0.1", 0}, {},
        [&](const std::shared_ptr<Connection>& connection) {
            accepted.push_back(connection);
            attach(guard, *connection);
        },
        error);
    ASSERT_TRUE(server) << error.message();

    std::shared_ptr<Connection> client;
    Connection::connect(reactor, server->local_endpoint(), {}, [&](std::error_code e, std::shared_ptr<Connection> c) {
        EXPECT_FALSE(e) << e.message();
        client = std::move(c);
    });
    ASSERT_TRUE(reactor.run_until([&] { return client != nullptr && !accepted.empty(); }, 10s));

    const Principal clerk = principal("user:carl", "acme", {"clerk"});
    struct Outcome {
        bool error_flag{false};
        RpcResponse response;
    };
    const auto rpc = [&](std::string method, std::string body) {
        auto stream = client->open_stream();
        EXPECT_TRUE(stream);
        std::optional<Outcome> outcome;
        stream->on_message([&](Stream&, const Message& m) {
            outcome = Outcome{m.error(), decode_response(m.payload.bytes()).value_or(RpcResponse{})};
        });
        SendOptions eos;
        eos.end_of_stream = true;
        RpcRequest request{std::move(method), must_issue(authority, clerk), "", bytes(body)};
        EXPECT_TRUE(stream->send(BufferSlice::adopt(encode(request)), eos));
        EXPECT_TRUE(reactor.run_until([&] { return outcome.has_value(); }, 10s));
        return outcome.value_or(Outcome{});
    };

    Outcome ok = rpc("ledger.PostPayment", "acme|42.00|USD");
    EXPECT_FALSE(ok.error_flag);
    EXPECT_EQ(ok.response.status, RpcStatus::ok);
    EXPECT_EQ(text(ok.response.body), "posted 42.00 for user:carl");

    Outcome denied = rpc("ledger.PostPayment", "globex|42.00|USD");
    EXPECT_TRUE(denied.error_flag);
    EXPECT_EQ(denied.response.decision, DecisionCode::tenant_mismatch);

    Outcome unknown = rpc("admin.Shutdown", "");
    EXPECT_TRUE(unknown.error_flag);
    EXPECT_EQ(unknown.response.status, RpcStatus::unknown_method);
    EXPECT_EQ(handled.load(), 1);

    client->close();
    server->close();
    reactor.run_until([&] { return server->connection_count() == 0; }, 5s);
}

#endif

}  // namespace
