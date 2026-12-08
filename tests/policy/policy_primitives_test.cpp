// bb-policy primitives: exact amounts, globs, signed credentials, the condition language.

#include "policy_test_support.hpp"

#include "../../src/policy/condition.hpp"

#include <gtest/gtest.h>

#include <iterator>
#include <limits>
#include <random>

namespace {

using namespace blackbox::policy;
using namespace blackbox::policy::testing;

// ------------------------------------------------------------------------------------- amounts

TEST(PolicyAmount, ParsesExactDecimals) {
    EXPECT_EQ(Amount::parse("1234"), (Amount{1234, 0}));
    EXPECT_EQ(Amount::parse("-12.50")->unscaled, -1250);
    EXPECT_EQ(Amount::parse("-12.50")->scale, 2u);
    EXPECT_EQ(Amount::parse("0.005")->to_string(), "0.005");
    EXPECT_EQ(Amount::parse("9223372036854775807")->unscaled, std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(Amount::parse("-9223372036854775808")->unscaled, std::numeric_limits<std::int64_t>::min());
    EXPECT_EQ(Amount::parse("-9223372036854775808")->to_string(), "-9223372036854775808");
    for (const char* bad : {"", "-", ".5", "5.", "1e3", "+1", "1,000", "9223372036854775808", "1.2.3", "0.1234567890123456789",
                            " 1", "1 "}) {
        EXPECT_FALSE(Amount::parse(bad)) << bad;
    }
}

TEST(PolicyAmount, ComparesAcrossScalesExactly) {
    EXPECT_EQ(*Amount::parse("1.50"), *Amount::parse("1.5"));
    EXPECT_LT(*Amount::parse("10000.00"), *Amount::parse("10000.01"));
    EXPECT_GT(*Amount::parse("-1"), *Amount::parse("-1.000000000000000001"));
    // Scaling the left side would overflow int64: the sign still decides correctly.
    const Amount huge{std::numeric_limits<std::int64_t>::max(), 0};
    const Amount tiny{1, 18};
    EXPECT_GT(huge, tiny);
    EXPECT_LT((Amount{-huge.unscaled, 0}), tiny);
    EXPECT_EQ((Amount{0, 0}), (Amount{0, 18}));
    EXPECT_EQ(Amount::parse("-5.25")->magnitude()->to_string(), "5.25");
    EXPECT_FALSE((Amount{std::numeric_limits<std::int64_t>::min(), 0}.magnitude()));
}

TEST(PolicyAmount, CurrencyCodesAndSensitivity) {
    EXPECT_TRUE(is_currency_code("USD"));
    EXPECT_FALSE(is_currency_code("usd"));
    EXPECT_FALSE(is_currency_code("US"));
    EXPECT_EQ(parse_sensitivity("restricted"), Sensitivity::restricted);
    EXPECT_FALSE(parse_sensitivity("secret"));
    EXPECT_EQ(to_string(Sensitivity::public_), "public");
}

TEST(PolicyGlob, MatchesStarsAnywhere) {
    EXPECT_TRUE(glob_match("table/*", "table/payments"));
    EXPECT_TRUE(glob_match("rpc/ledger.Get*", "rpc/ledger.GetBalance"));
    EXPECT_FALSE(glob_match("rpc/ledger.Get*", "rpc/ledger.PostPayment"));
    EXPECT_TRUE(glob_match("*", ""));
    EXPECT_TRUE(glob_match("a*b*c", "aXXbYYbZc"));
    EXPECT_FALSE(glob_match("a*b*c", "aXXbYY"));
    EXPECT_FALSE(glob_match("table/payments", "table/payments2"));
    EXPECT_TRUE(glob_match("db.create_*", "db.create_index"));
}

// ---------------------------------------------------------------------------------- credentials

class CredentialTest : public ::testing::Test {
protected:
    CredentialAuthority authority{"k1"};
    void SetUp() override { ASSERT_TRUE(authority.add_key("k1", secret('a'))); }
};

TEST_F(CredentialTest, IssuedTokensVerifyToTheSamePrincipal) {
    Principal p = principal("user:alice", "acme", {"clerk", "viewer"});
    p.attributes.set("department", AttrValue{std::string("finance")});
    p.attributes.set("level", AttrValue{std::int64_t{3}});
    p.attributes.set("limit", AttrValue{*Amount::parse("12.50")});
    p.attributes.set("regions", AttrValue{StringList{"eu", "us"}});
    const std::string token = must_issue(authority, p);
    EXPECT_TRUE(token.starts_with("bbp1.k1."));
    const auto verified = authority.verify(token, kNow);
    ASSERT_TRUE(std::holds_alternative<Principal>(verified));
    EXPECT_EQ(std::get<Principal>(verified), p);
}

TEST_F(CredentialTest, RejectsKeysAndPrincipalsThatAreUnsafe) {
    EXPECT_FALSE(authority.add_key("short", std::vector<std::byte>(31)));
    EXPECT_FALSE(authority.add_key("bad.id", secret('b')));
    EXPECT_FALSE(authority.add_key("", secret('b')));
    Principal p = principal("user:alice", "acme", {});
    p.tenant.clear();
    EXPECT_EQ(std::get<std::error_code>(authority.issue(p)), CredentialErrc::invalid_principal);
    p = principal("user:alice", "acme", {});
    p.expires_ms = p.not_before_ms;
    EXPECT_EQ(std::get<std::error_code>(authority.issue(p)), CredentialErrc::invalid_principal);
    CredentialAuthority keyless("missing");
    EXPECT_EQ(std::get<std::error_code>(keyless.issue(principal("u", "t", {}))), CredentialErrc::unknown_key);
}

TEST_F(CredentialTest, ValidityWindowIsEnforced) {
    const std::string token = must_issue(authority, principal("user:alice", "acme", {}));
    EXPECT_EQ(std::get<std::error_code>(authority.verify(token, kNow + kHour)), CredentialErrc::expired);
    EXPECT_EQ(std::get<std::error_code>(authority.verify(token, kNow - kHour - 1)), CredentialErrc::not_yet_valid);
    EXPECT_TRUE(std::holds_alternative<Principal>(authority.verify(token, kNow + kHour - 1)));
}

TEST_F(CredentialTest, EverySingleCharacterChangeIsRejected) {
    const std::string token = must_issue(authority, principal("user:alice", "acme", {"viewer"}));
    const std::string alphabet = "0123456789abcdefABCDEF.-_xz";
    std::size_t rejected = 0;
    for (std::size_t i = 0; i < token.size(); ++i) {
        for (const char c : alphabet) {
            if (c == token[i]) {
                continue;
            }
            std::string forged = token;
            forged[i] = c;
            const auto result = authority.verify(forged, kNow);
            ASSERT_TRUE(std::holds_alternative<std::error_code>(result)) << "forgery accepted at " << i << " = " << c;
            ++rejected;
        }
    }
    EXPECT_GT(rejected, token.size() * 20);
}

TEST_F(CredentialTest, ElevatedClaimsCannotBeForgedWithoutTheKey) {
    // An attacker re-encodes the payload with an admin role and signs it with their own key.
    Principal claim = principal("user:mallory", "acme", {"viewer"});
    const std::string honest = must_issue(authority, claim);
    claim.roles = {"manager", "auditor"};
    claim.tenant = "globex";
    CredentialAuthority attacker("k1");
    ASSERT_TRUE(attacker.add_key("k1", secret('z')));
    const std::string forged = must_issue(attacker, claim);
    EXPECT_EQ(std::get<std::error_code>(authority.verify(forged, kNow)), CredentialErrc::bad_signature);
    // Splicing the forged payload onto the honest tag fails too.
    const std::string spliced = forged.substr(0, forged.rfind('.')) + honest.substr(honest.rfind('.'));
    EXPECT_EQ(std::get<std::error_code>(authority.verify(spliced, kNow)), CredentialErrc::bad_signature);
}

TEST_F(CredentialTest, KeysRotateAndRetire) {
    const std::string old_token = must_issue(authority, principal("user:alice", "acme", {}));
    CredentialAuthority rotated("k2");
    ASSERT_TRUE(rotated.add_key("k1", secret('a')));
    ASSERT_TRUE(rotated.add_key("k2", secret('c')));
    const std::string new_token = must_issue(rotated, principal("user:bob", "acme", {}));
    EXPECT_TRUE(new_token.starts_with("bbp1.k2."));
    EXPECT_TRUE(std::holds_alternative<Principal>(rotated.verify(old_token, kNow)));
    EXPECT_TRUE(std::holds_alternative<Principal>(rotated.verify(new_token, kNow)));
    rotated.retire_key("k1");
    EXPECT_FALSE(rotated.has_key("k1"));
    EXPECT_EQ(std::get<std::error_code>(rotated.verify(old_token, kNow)), CredentialErrc::unknown_key);
    // Re-labelling a token with another key id breaks its signature.
    std::string relabelled = new_token;
    relabelled.replace(5, 2, "k1");
    rotated.retire_key("k2");
    ASSERT_TRUE(rotated.add_key("k1", secret('a')));
    EXPECT_EQ(std::get<std::error_code>(rotated.verify(relabelled, kNow)), CredentialErrc::bad_signature);
}

TEST_F(CredentialTest, MalformedTokensNeverVerify) {
    for (const char* bad : {"", "bbp1.", "bbp1.k1", "bbp1.k1.00", "bbp1.k1.00.11", "bbp2.k1.00.00", "bbp1.k1.zz.00",
                            "bbp1..00.00", "bbp1.k1.00.00.00"}) {
        EXPECT_TRUE(std::holds_alternative<std::error_code>(authority.verify(bad, kNow))) << bad;
    }
    std::mt19937_64 rng(31);
    for (int i = 0; i < 2000; ++i) {
        const std::size_t noise_length = rng() % 200;
        std::string noise(noise_length, '\0');
        for (char& c : noise) {
            c = static_cast<char>(rng() % 128);
        }
        EXPECT_TRUE(std::holds_alternative<std::error_code>(authority.verify("bbp1.k1." + noise, kNow)));
    }
}

TEST(PrincipalCodec, RejectsTruncationTrailingBytesAndNonCanonicalAttributes) {
    Principal p = principal("user:alice", "acme", {"clerk"});
    p.attributes.set("a", AttrValue{true});
    p.attributes.set("b", AttrValue{std::string("x")});
    const std::vector<std::byte> bytes = encode_principal(p);
    EXPECT_EQ(decode_principal(bytes), p);
    for (std::size_t n = 0; n < bytes.size(); ++n) {
        EXPECT_FALSE(decode_principal(std::span(bytes).first(n))) << n;
    }
    std::vector<std::byte> trailing = bytes;
    trailing.push_back(std::byte{0});
    EXPECT_FALSE(decode_principal(trailing));
    std::mt19937_64 rng(7);
    for (int i = 0; i < 5000; ++i) {
        std::vector<std::byte> mutated = bytes;
        mutated[rng() % mutated.size()] = static_cast<std::byte>(rng());
        (void)decode_principal(mutated);  // Must not crash or overrun under the sanitizers.
    }
}

// ----------------------------------------------------------------------------------- conditions

class ConditionTest : public ::testing::Test {
protected:
    Principal subject = principal("user:alice", "acme", {"clerk"});
    std::vector<std::string> roles{"clerk", "viewer"};
    Resource resource;
    Environment env{kNow, "sql"};
    Principal approver = principal("user:bob", "acme", {"manager"});

    void SetUp() override {
        resource.type = "table";
        resource.id = "payments";
        resource.tenant_scoped = true;
        resource.tenant = "acme";
        resource.sensitivity = Sensitivity::internal;
        resource.amount = Amount::parse("1500.00");
        resource.currency = "USD";
        resource.attributes.set("status", AttrValue{std::string("draft")});
        resource.attributes.set("owner", AttrValue{std::string("user:alice")});
        subject.attributes.set("department", AttrValue{std::string("finance")});
    }

    ConditionResult eval(std::string_view text, bool with_approver = false) {
        auto compiled = Condition::compile(text);
        if (const auto* error = std::get_if<ConditionError>(&compiled)) {
            ADD_FAILURE() << text << ": " << error->message << " at " << error->offset;
            return {};
        }
        ConditionContext ctx;
        ctx.subject = &subject;
        ctx.effective_roles = &roles;
        ctx.action = "db.update";
        ctx.resource = &resource;
        ctx.env = &env;
        ctx.approver = with_approver ? &approver : nullptr;
        return std::get<Condition>(compiled).evaluate(ctx);
    }
    bool holds(std::string_view text, bool with_approver = false) {
        const ConditionResult r = eval(text, with_approver);
        EXPECT_FALSE(r.indeterminate()) << text << ": " << r.error;
        EXPECT_FALSE(r.unknown) << text;
        return r.value;
    }
};

TEST_F(ConditionTest, AttributesOperatorsAndLiterals) {
    EXPECT_TRUE(holds("resource.owner == subject.id"));
    EXPECT_TRUE(holds("subject.tenant == resource.tenant && subject.mfa"));
    EXPECT_TRUE(holds("resource.amount > 1000 && resource.amount <= 1500.00"));
    EXPECT_TRUE(holds("resource.amount == 1500"));
    EXPECT_FALSE(holds("resource.amount < -1"));
    EXPECT_TRUE(holds("'viewer' in subject.roles"));
    EXPECT_FALSE(holds("'manager' in subject.roles"));
    EXPECT_TRUE(holds("resource.status in ['draft', \"pending\"]"));
    EXPECT_TRUE(holds("subject.clearance >= confidential && resource.sensitivity < restricted"));
    EXPECT_TRUE(holds("action == 'db.update' && env.channel == 'sql'"));
    EXPECT_TRUE(holds("subject.department == 'finance' || false"));
    EXPECT_TRUE(holds("!(resource.status == 'approved')"));
    EXPECT_TRUE(holds("starts_with(subject.id, 'user:') && !starts_with(resource.id, 'pay ')"));
    EXPECT_TRUE(holds("'it\\'s' == \"it's\""));
    EXPECT_TRUE(holds("resource.type == 'table' && resource.currency == 'USD'"));
}

TEST_F(ConditionTest, AbsentAttributesAreNull) {
    EXPECT_TRUE(holds("resource.region == null"));
    EXPECT_FALSE(holds("has(resource.region)"));
    EXPECT_TRUE(holds("has(resource.status)"));
    EXPECT_FALSE(holds("resource.region > 5"));       // Ordering against null is false ...
    EXPECT_FALSE(holds("resource.region in ['x']"));  // ... and so is membership.
    EXPECT_TRUE(holds("approver.id == null"));
    EXPECT_TRUE(holds("approver.id == 'user:bob' && approver.tenant == subject.tenant", true));
}

TEST_F(ConditionTest, EnvironmentClockIsUtc) {
    EXPECT_TRUE(holds("env.hour == 10"));
    EXPECT_TRUE(holds("env.weekday == 5"));  // Friday
    EXPECT_TRUE(holds("env.now_ms == 1796378400000"));
    env.now_ms = -1;  // 1969-12-31T23:59:59.999Z, a Wednesday.
    EXPECT_TRUE(holds("env.hour == 23 && env.weekday == 3"));
}

TEST_F(ConditionTest, TypeErrorsAreIndeterminateNotFalse) {
    EXPECT_TRUE(eval("resource.status > 5").indeterminate());
    EXPECT_TRUE(eval("subject.mfa && 'yes'").indeterminate());
    EXPECT_TRUE(eval("!resource.status").indeterminate());
    EXPECT_TRUE(eval("resource.status").indeterminate());  // Not boolean.
    EXPECT_TRUE(eval("starts_with(resource.amount, 'x')").indeterminate());
    // Short circuit: the erroneous side is never reached.
    EXPECT_FALSE(eval("false && resource.status > 5").indeterminate());
    EXPECT_FALSE(eval("true || resource.status > 5").indeterminate());
}

TEST_F(ConditionTest, PartialResourcesUseThreeValuedLogic) {
    resource.partial = true;
    EXPECT_TRUE(eval("resource.owner == subject.id").unknown);
    EXPECT_TRUE(eval("has(resource.tenant)").unknown);
    EXPECT_TRUE(eval("!(resource.amount > 5)").unknown);
    EXPECT_FALSE(eval("false && resource.owner == 'x'").unknown);
    EXPECT_FALSE(eval("resource.owner == 'x' && false").unknown);
    EXPECT_TRUE(eval("resource.owner == 'x' || true").value);
    EXPECT_FALSE(eval("resource.owner == 'x' || true").unknown);
    // type / id / sensitivity are known at statement level.
    EXPECT_TRUE(holds("resource.id == 'payments' && resource.sensitivity == internal"));
}

TEST(ConditionCompile, RejectsMalformedExpressions) {
    for (const char* bad : {"", "subject.", "subject", "action.x", "approver.roles", "env.timezone", "unknown.x",
                            "a = b", "subject.mfa &", "subject.mfa |", "(subject.mfa", "'open", "1.2.3 == 1", "12abc",
                            "has(1)", "starts_with('a')", "[subject.id] == null", "subject.mfa subject.mfa",
                            "in ['a']", "- 'x' == 1", "'a\\n' == 'a'", "#"}) {
        EXPECT_TRUE(std::holds_alternative<ConditionError>(Condition::compile(bad))) << bad;
    }
    std::string deep;
    for (int i = 0; i < 100; ++i) {
        deep += "(";
    }
    deep += "true";
    for (int i = 0; i < 100; ++i) {
        deep += ")";
    }
    EXPECT_TRUE(std::holds_alternative<ConditionError>(Condition::compile(deep)));
    EXPECT_TRUE(std::holds_alternative<ConditionError>(Condition::compile(std::string(5000, ' ') + "true")));
    std::string wide = "true";
    for (int i = 0; i < 1500; ++i) {
        wide += " && true";
    }
    EXPECT_TRUE(std::holds_alternative<ConditionError>(Condition::compile(wide)));
}

TEST(ConditionCompile, RandomTextNeverCrashes) {
    std::mt19937_64 rng(99);
    const std::string pieces[] = {"subject.id", "resource.amount", "==", "!=", "<", ">=", "&&", "||", "!", "(", ")",
                                  "[", "]", ",", "'a'", "12", "3.5", "-", "in", "has", "starts_with", "true", "null",
                                  "restricted", "action", "env.hour"};
    Principal s = principal("u", "t", {});
    std::vector<std::string> roles;
    Resource r;
    Environment env{kNow, "x"};
    for (int i = 0; i < 3000; ++i) {
        std::string text;
        const std::size_t n = 1 + rng() % 12;
        for (std::size_t k = 0; k < n; ++k) {
            text += pieces[rng() % std::size(pieces)] + " ";
        }
        auto compiled = Condition::compile(text);
        if (auto* condition = std::get_if<Condition>(&compiled)) {
            ConditionContext ctx{&s, &roles, "db.select", &r, &env, nullptr};
            (void)condition->evaluate(ctx);
        }
    }
}

}  // namespace
