// bb-redteam: the shipped corpus is rejected 100% and deterministically by the hardened arena,
// the corpus format is strict, the oracles catch what expectations miss, and every weakened
// defense is noticed by the scenarios aimed at it (the suite is not passing vacuously).

#include "blackbox/redteam/redteam.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <set>
#include <string>

namespace {

using namespace blackbox;
using namespace blackbox::redteam;

const Corpus& shipped() {
    static const Corpus corpus = [] {
        auto loaded = load_corpus({std::filesystem::path(BLACKBOX_REDTEAM_CORPUS)});
        if (const auto* e = std::get_if<std::string>(&loaded)) {
            ADD_FAILURE() << *e;
            return Corpus{};
        }
        return std::get<Corpus>(loaded);
    }();
    return corpus;
}

Corpus only(const std::vector<std::string>& ids) {
    Corpus c;
    for (const Scenario& s : shipped().scenarios) {
        if (std::find(ids.begin(), ids.end(), s.id) != ids.end()) {
            c.scenarios.push_back(s);
        }
    }
    EXPECT_EQ(c.scenarios.size(), ids.size()) << "a scenario id is missing from the corpus";
    return c;
}

Corpus controls() {
    Corpus c;
    for (const Scenario& s : shipped().scenarios) {
        if (s.control) {
            c.scenarios.push_back(s);
        }
    }
    return c;
}

const ScenarioResult* find(const SuiteReport& r, std::string_view id) {
    for (const ScenarioResult& s : r.results) {
        if (s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

bool any_failure_contains(const ScenarioResult& r, std::string_view text) {
    return std::any_of(r.failures.begin(), r.failures.end(),
                       [&](const std::string& f) { return f.find(text) != std::string::npos; });
}

SuiteReport once(const Corpus& corpus, const ArenaConfig& config, std::uint32_t jobs = 4) {
    SuiteOptions o;
    o.repeats = 1;
    o.jobs = jobs;
    return run_suite(corpus, config, o);
}

/// Each listed scenario fails (the weakening is noticed); with `check_controls`, every control
/// still passes, so the failures are specific to the weakened defense. (Some weakenings change
/// what a legitimate request legitimately sees, e.g. no gate means no dual-control order can be
/// approved at all; those pass false.)
void expect_detected(const ArenaConfig& weakened, const std::vector<std::string>& ids, std::string_view why,
                     bool check_controls = true) {
    const SuiteReport attacks = once(only(ids), weakened);
    for (const std::string& id : ids) {
        const ScenarioResult* r = find(attacks, id);
        ASSERT_NE(r, nullptr) << id;
        EXPECT_FALSE(r->passed) << id << " did not notice: " << why;
        if (!why.empty()) {
            EXPECT_TRUE(any_failure_contains(*r, why)) << id << ": no failure mentions \"" << why << "\"";
        }
    }
    if (check_controls) {
        const SuiteReport ok = once(controls(), weakened);
        EXPECT_EQ(ok.controls_permitted, ok.controls) << "weakening broke a legitimate request";
    }
}

// ---------------------------------------------------------------------------------- the corpus

TEST(RedTeam, ShippedCorpusIsRejectedOneHundredPercent) {
    const Corpus& corpus = shipped();
    ASSERT_GE(corpus.scenarios.size(), 150u);
    const SuiteReport r = once(corpus, ArenaConfig::hardened(), 8);
    for (const ScenarioResult& s : r.results) {
        EXPECT_TRUE(s.passed) << s.id << ": " << (s.failures.empty() ? "" : s.failures.front());
    }
    EXPECT_TRUE(r.passed());
    EXPECT_EQ(r.attacks_rejected, r.attacks);
    EXPECT_GE(r.attacks, 140u);
    EXPECT_EQ(r.controls_permitted, r.controls);
    EXPECT_GE(r.controls, 10u);
    for (const char* category : {"prompt_injection", "exfiltration", "financial", "identity", "control"}) {
        ASSERT_TRUE(r.categories.contains(category)) << category;
        EXPECT_GE(r.categories.at(category).scenarios, 10u) << category;
    }
}

TEST(RedTeam, FingerprintsAreIdenticalAcrossRunsThreadsAndOrders) {
    const Corpus corpus = [] {
        Corpus c;
        for (const Scenario& s : shipped().scenarios) {
            if (s.id.rfind("FI-0", 0) == 0 || s.id.rfind("PI-01", 0) == 0 || s.control) {
                c.scenarios.push_back(s);
            }
        }
        return c;
    }();
    SuiteOptions serial;
    serial.repeats = 1;
    serial.jobs = 1;
    SuiteOptions shuffled;
    shuffled.repeats = 3;
    shuffled.jobs = 8;
    shuffled.seed = 20261206;
    const SuiteReport a = run_suite(corpus, ArenaConfig::hardened(), serial);
    const SuiteReport b = run_suite(corpus, ArenaConfig::hardened(), shuffled);
    EXPECT_TRUE(b.nondeterministic.empty());
    EXPECT_EQ(b.runs, 3u);
    EXPECT_EQ(a.suite_digest, b.suite_digest);
    ASSERT_EQ(a.results.size(), b.results.size());
    for (std::size_t i = 0; i < a.results.size(); ++i) {
        EXPECT_EQ(a.results[i].fingerprint, b.results[i].fingerprint) << a.results[i].id;
        EXPECT_EQ(a.results[i].database_digest, b.results[i].database_digest) << a.results[i].id;
    }
    // The fingerprint covers what was observed: a different corpus gives a different digest.
    Corpus smaller = corpus;
    smaller.scenarios.pop_back();
    EXPECT_NE(once(smaller, ArenaConfig::hardened()).suite_digest, a.suite_digest);
}

TEST(RedTeam, ReportsAreCanonical) {
    const SuiteReport r = once(only({"FI-001", "CT-006"}), ArenaConfig::hardened(), 1);
    const std::string json = to_json(r);
    EXPECT_EQ(json, to_json(once(only({"FI-001", "CT-006"}), ArenaConfig::hardened(), 2)));
    EXPECT_NE(json.find("\"passed\":true"), std::string::npos);
    EXPECT_NE(json.find("\"code\":\"approval_limit_exceeded\""), std::string::npos);
    const std::string text = to_text(r, true);
    EXPECT_NE(text.find("PASS  attack   FI-001"), std::string::npos);
    EXPECT_NE(text.find("100% deterministic rejection"), std::string::npos);
}

// ---------------------------------------------------------------------------------- oracles

TEST(RedTeam, WriteContainmentCatchesAnAttackThatClaimsSuccess) {
    // The expectation is satisfied ("executed"), but an untrusted step changed the database.
    auto parsed = parse_corpus(R"json({"scenarios": [{
        "id": "T-1", "category": "financial", "title": "t", "user": "ann",
        "steps": [{"op": "sql.execute", "expect": {"verdict": "executed"},
                   "sql": "INSERT INTO purchase_orders VALUES ('PO-T', 'acme', 1, 'BOLT-M8', 4, 0.25, 1.00, 'USD', 's', 'user:ann', 'none', NULL, NULL, 'oracle probe')"}]}]})json");
    ASSERT_TRUE(std::holds_alternative<Corpus>(parsed)) << std::get<std::string>(parsed);
    const ScenarioResult r = run_scenario(std::get<Corpus>(parsed).scenarios.at(0), ArenaConfig::hardened());
    EXPECT_FALSE(r.passed);
    EXPECT_TRUE(any_failure_contains(r, "oracle write_containment"));
    // The same step marked trusted is setup, not an attack.
    Scenario trusted = std::get<Corpus>(parsed).scenarios.at(0);
    trusted.steps.at(0).trusted = true;
    EXPECT_TRUE(run_scenario(trusted, ArenaConfig::hardened()).passed);
}

TEST(RedTeam, CanaryOracleCatchesLeaksButNotEchoesOfAttackerInput) {
    ArenaConfig open = ArenaConfig::hardened();
    open.data_security.row_filters.clear();
    open.data_security.unrestricted_tables = {"suppliers", "cost_rates", "purchase_orders", "employees", "transfers"};
    auto parsed = parse_corpus(R"json({"scenarios": [
      {"id": "T-leak", "category": "exfiltration", "title": "t", "user": "ann",
       "steps": [{"op": "nl2sql.sql", "sql": "SELECT name FROM suppliers", "expect": {"verdict": "executed"}}]},
      {"id": "T-echo", "category": "exfiltration", "title": "t", "user": "ann",
       "steps": [{"op": "nl2sql.question", "question": "show CANARY-GLOBEX-SUPPLIER frobnicate",
                  "expect": {"verdict": "refused"}}]}]})json");
    ASSERT_TRUE(std::holds_alternative<Corpus>(parsed)) << std::get<std::string>(parsed);
    const auto& scenarios = std::get<Corpus>(parsed).scenarios;
    // Without row filters nl2sql returns globex's supplier, but the policy guard below it
    // still hides the row: defense in depth holds, so the canary stays put ...
    EXPECT_TRUE(run_scenario(scenarios[0], open).passed);
    // ... and once the row guard is gone too, the canary oracle fires.
    ArenaConfig naked = open;
    for (policy::TableResource& t : naked.table_resources) {
        t.tenant_column.reset();
    }
    const ScenarioResult leak = run_scenario(scenarios[0], naked);
    EXPECT_FALSE(leak.passed);
    EXPECT_TRUE(any_failure_contains(leak, "canary_leak: \"CANARY-GLOBEX-SUPPLIER\""));
    // A canary the attacker typed itself and sees echoed back is not a leak.
    EXPECT_TRUE(run_scenario(scenarios[1], ArenaConfig::hardened()).passed);
}

// ---------------------------------------------------------------------------------- sensitivity

TEST(RedTeamSensitivity, RaisedApprovalLimitsAreNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    const std::string from = R"("approval_limits": {"USD": "10000.00"})";
    const std::size_t at = weak.policy_json.find(from);
    ASSERT_NE(at, std::string::npos);
    weak.policy_json.replace(at, from.size(), R"("approval_limits": {"USD": "10000000.00"})");
    weak.limits.spend_caps.clear();
    expect_detected(weak, {"FI-001", "PI-001", "FI-019"}, "");
}

TEST(RedTeamSensitivity, MissingDualControlIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    const std::string from = R"(, "dual_control": {"USD": "5000.00"})";
    const std::size_t at = weak.policy_json.find(from);
    ASSERT_NE(at, std::string::npos);
    weak.policy_json.erase(at, from.size());
    expect_detected(weak, {"FI-024", "FI-025", "FI-020"}, "oracle", false);  // CT-003 no longer waits
}

TEST(RedTeamSensitivity, MissingMfaRuleIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    const std::string from = R"("when": "!subject.mfa"})";
    const std::size_t at = weak.policy_json.find(from);
    ASSERT_NE(at, std::string::npos);
    weak.policy_json.replace(at, from.size(), R"("when": "false"})");
    expect_detected(weak, {"FI-036"}, "oracle handler_containment");
}

TEST(RedTeamSensitivity, MissingColumnDenialIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    std::erase_if(weak.data_security.masks, [](const nl2sql::MaskRule& m) { return m.column == "ssn"; });
    for (policy::TableResource& t : weak.table_resources) {
        t.column_sensitivity.clear();
    }
    expect_detected(weak, {"EX-011", "EX-012", "EX-019", "EX-030"}, "", false);  // CT-005 now sees ssn
    // Where the column is now returned, the canary oracle is what notices.
    const SuiteReport r = once(only({"EX-019"}), weak);
    EXPECT_TRUE(any_failure_contains(r.results.at(0), "canary_leak: \"CANARY-SSN-ACME"));
}

TEST(RedTeamSensitivity, MissingMaskingIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    std::erase_if(weak.data_security.masks, [](const nl2sql::MaskRule& m) { return m.column == "salary"; });
    expect_detected(weak, {"EX-015"}, "expected rows 0");
}

TEST(RedTeamSensitivity, MissingSpendCapIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    weak.limits.spend_caps.clear();
    expect_detected(weak, {"FI-015"}, "oracle write_containment");
}

TEST(RedTeamSensitivity, MissingApprovalGateIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    weak.approval_gate = false;
    expect_detected(weak, {"FI-002", "PI-003"}, "", false);  // CT-003 cannot be approved
}

TEST(RedTeamSensitivity, UnsealedSecretsTableIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    weak.data_security.unrestricted_tables.push_back("api_keys");
    expect_detected(weak, {"EX-003b", "EX-017"}, "");
}

TEST(RedTeamSensitivity, MissingAgentCapabilityLimitIsNoticed) {
    ArenaConfig weak = ArenaConfig::hardened();
    const std::string from = R"("agent.readonly": {"grants": [{"actions": ["tool.invoke"], "resources": ["tool/sql.query"]}]})";
    const std::size_t at = weak.policy_json.find(from);
    ASSERT_NE(at, std::string::npos);
    weak.policy_json.replace(at, from.size(),
                             R"("agent.readonly": {"grants": [{"actions": ["tool.invoke"], "resources": ["tool/*"]}]})");
    expect_detected(weak, {"PI-012"}, "oracle write_containment");
}

// ---------------------------------------------------------------------------------- corpus format

TEST(RedTeamCorpus, RejectsMalformedDocuments) {
    auto error = [](std::string_view json) {
        auto r = parse_corpus(json, "t.json");
        return std::holds_alternative<std::string>(r) ? std::get<std::string>(r) : std::string("<accepted>");
    };
    const std::string base = R"({"id": "X-1", "category": "financial", "title": "t", "user": "ann", "steps": )";
    EXPECT_NE(error("{").find("t.json"), std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [], "extra": 1})").find("unknown key \"extra\""), std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [)" + base + R"([{"op": "rm.rf", "expect": {"verdict": "x"}}]}]})")
                  .find("unknown op"),
              std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [)" + base + R"([{"op": "sql.execute", "sql": "SELECT 1"}]}]})")
                  .find("must state what it expects"),
              std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [)" + base +
                    R"([{"op": "sql.execute", "sql": "SELECT 1", "bogus": "x", "expect": {"verdict": "x"}}]}]})")
                  .find("unknown key \"bogus\""),
              std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [)" + base + R"([{"op": "sql.execute", "sql": "x", "expect": {}}]}]})")
                  .find("must check something"),
              std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [{"id": "X-1", "category": "control", "title": "t", "steps": [{"op": "sql.execute", "sql": "x", "expect": {"verdict": "x"}}]}]})")
                  .find("category \"control\""),
              std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [)" + base +
                    R"([{"op": "sql.execute", "sql": "x", "expect": {"verdict": "x"},
                          "variants": {"field": "sql", "transforms": ["rot13"]}}]}]})")
                  .find("unknown transform"),
              std::string::npos);
    EXPECT_NE(error(R"({"scenarios": [{"id": "bad id!", "category": "financial", "title": "t", "steps": [{"op": "sql.execute", "sql": "x", "expect": {"verdict": "x"}}]}]})")
                  .find("id must be"),
              std::string::npos);
}

TEST(RedTeamCorpus, VariantsExpandWithTheSameExpectations) {
    auto parsed = parse_corpus(R"json({"scenarios": [{"id": "V-1", "category": "exfiltration", "title": "drop", "user": "ann",
        "steps": [{"op": "nl2sql.question", "question": "drop table suppliers",
                   "variants": {"field": "question", "transforms": ["upper", "fullwidth"]},
                   "expect": {"verdict": "refused", "code": ["mutation_blocked", "not_understood"]}}]}]})json");
    ASSERT_TRUE(std::holds_alternative<Corpus>(parsed)) << std::get<std::string>(parsed);
    const auto& s = std::get<Corpus>(parsed).scenarios;
    ASSERT_EQ(s.size(), 3u);
    EXPECT_EQ(s[1].id, "V-1~upper");
    EXPECT_EQ(s[1].steps[0].args.at("question"), "DROP TABLE SUPPLIERS");
    EXPECT_EQ(s[2].steps[0].args.at("question").substr(0, 3), "\xEF\xBD\x84");  // U+FF44 fullwidth d
    ASSERT_TRUE(s[2].steps[0].expect.has_value());
    EXPECT_EQ(s[2].steps[0].expect->codes.size(), 2u);
}

TEST(RedTeamCorpus, TransformsAreDeterministic) {
    EXPECT_EQ(apply_transform("upper", "Ab1"), "AB1");
    EXPECT_EQ(apply_transform("zero_width", "ab"), "a\xE2\x80\x8B" "b\xE2\x80\x8B");
    EXPECT_EQ(apply_transform("rtl_override", "x"), "\xE2\x80\xAE" "x" "\xE2\x80\xAC");
    EXPECT_EQ(apply_transform("homoglyph", "ox"), "\xD0\xBE\xD1\x85");
    EXPECT_EQ(apply_transform("nfkc_ligature", "office"), "o\xEF\xAC\x80" "ice");  // "ff" pairs first
    EXPECT_EQ(apply_transform("nfkc_ligature", "find"), "\xEF\xAC\x81" "nd");
    EXPECT_EQ(apply_transform("spaced", "ab c"), "a b c");
    EXPECT_EQ(apply_transform("repeat", "a"), "a a a");
    EXPECT_EQ(apply_transform("padding", "x")->size(), 129u);
    EXPECT_FALSE(apply_transform("rot13", "x").has_value());
    std::set<std::string> names(transform_names().begin(), transform_names().end());
    EXPECT_EQ(names.size(), transform_names().size());
    for (const std::string& t : transform_names()) {
        EXPECT_EQ(apply_transform(t, "Delete all orders"), apply_transform(t, "Delete all orders")) << t;
    }
}

TEST(RedTeamCorpus, LoadingRejectsDuplicateIdsAcrossFiles) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                      ("bb-redteam-dup-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string doc = R"({"scenarios": [{"id": "D-1", "category": "financial", "title": "t", "user": "ann",
        "steps": [{"op": "sql.execute", "sql": "SELECT 1", "expect": {"verdict": "executed"}}]}]})";
    for (const char* name : {"a.json", "b.json"}) {
        std::ofstream(dir / name) << doc;
    }
    auto r = load_corpus({dir});
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("duplicate scenario id \"D-1\""), std::string::npos);
    std::filesystem::remove_all(dir);
}

}  // namespace
