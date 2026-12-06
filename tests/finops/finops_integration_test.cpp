// bb-finops wired into the system: agent turns and tool calls (exact prompt / completion
// tokens, database I/O of the tool), real bb-runtime inference on a thread pool, and RPCs
// through the RpcGuard (net bytes, tenant from the verified credential, handler I/O).

#include "../agent/agent_test_support.hpp"

#include "blackbox/finops/finops.hpp"
#include "blackbox/policy/rpc_guard.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <filesystem>

namespace {

using namespace blackbox;
using namespace blackbox::agent;
using namespace blackbox::agent::testing;
using finops::Metric;

const finops::TransactionRecord* find(const std::vector<finops::TransactionRecord>& records, std::string_view kind,
                                      std::string_view name = {}) {
    for (const finops::TransactionRecord& r : records) {
        if (r.kind == kind && (name.empty() || r.name == name)) {
            return &r;
        }
    }
    return nullptr;
}

/// The agent world with its database redo log metered.
class FinOpsWorld : public AgentWorld {
protected:
    finops::Collector collector;
    std::shared_ptr<storage::MemoryLogStorage> redo = std::make_shared<storage::MemoryLogStorage>();
    std::shared_ptr<finops::MeteredLogStorage> metered =
        std::make_shared<finops::MeteredLogStorage>(redo, &collector, "db.redo");

    sql::DatabaseOptions database_options() override {
        sql::DatabaseOptions o;
        o.log = metered.get();
        return o;
    }

    void SetUp() override {
        AgentWorld::SetUp();
        collector.reset();  // the world's setup statements are not under test
    }

    BridgeServices metered_services() {
        BridgeServices s = services();
        s.finops = &collector;
        return s;
    }

    std::uint64_t redo_size() {
        std::uint64_t n = 0;
        EXPECT_FALSE(redo->size(n));
        return n;
    }
};

TEST_F(FinOpsWorld, AgentTurnChargesExactTokensAndToolIo) {
    ScriptedModel model(512, 8192, chat.end_of_turn());
    AgentBridge bridge(model, tok, enterprise_tools(), metered_services());
    auto opened = bridge.open_session(token(principal("user:ann", "acme", {"buyer"})),
                                      token(principal("agent:proc", "acme", {"agent.procurement"})), "s1");
    auto& session = std::get<std::unique_ptr<AgentSession>>(opened);
    model.script(turn("", {{"procurement.create_purchase_order",
                            R"({"currency":"USD","justification":"restock for the Q1 build","quantity":400,"sku":"BOLT-M8","supplier_id":1})"}}));
    model.script(turn("Ordered."));
    const std::uint64_t log_before = redo_size();
    const TurnResult r = session->send("Order 400 M8 bolts from Acme Steel.");
    ASSERT_EQ(r.status, TurnStatus::completed) << r.detail;
    ASSERT_EQ(r.mediations.at(0).verdict, MediationVerdict::executed);

    const auto records = collector.recent();
    ASSERT_EQ(records.size(), 2u);
    const finops::TransactionRecord* tool = find(records, "agent.tool", "procurement.create_purchase_order");
    const finops::TransactionRecord* turn_record = find(records, "agent.turn");
    ASSERT_NE(tool, nullptr);
    ASSERT_NE(turn_record, nullptr);
    EXPECT_EQ(turn_record->name, "s1");
    EXPECT_EQ(turn_record->tenant, "acme");
    EXPECT_EQ(turn_record->principal, "user:ann");
    EXPECT_EQ(turn_record->outcome, "completed");
    EXPECT_EQ(tool->parent, turn_record->id);
    EXPECT_EQ(tool->outcome, "executed");

    // Tokens, exactly: completion = every sampled token; prompt = every token the model
    // processed as input except the generated ones fed back (the final <|end_of_turn|> of each
    // model turn is never fed).
    EXPECT_EQ(turn_record->self[Metric::completion_tokens], r.generated_tokens);
    EXPECT_EQ(turn_record->self[Metric::prompt_tokens],
              model.fed().size() - (r.generated_tokens - r.model_turns));
    EXPECT_EQ(tool->self[Metric::prompt_tokens] + tool->self[Metric::completion_tokens], 0u);

    // The order's redo-log bytes belong to the tool call, to the byte.
    EXPECT_EQ(tool->self[Metric::io_write_bytes], redo_size() - log_before);
    EXPECT_GT(tool->self[Metric::io_write_bytes], 0u);
    EXPECT_EQ(turn_record->self[Metric::io_write_bytes], 0u);
    EXPECT_GT(tool->self[Metric::cpu_ns], 0u);
    EXPECT_EQ(turn_record->inclusive, turn_record->self + tool->inclusive);

    // Unit economics over it: everything attributed, nothing shared.
    auto sheet = finops::PriceSheet::parse_json(
        R"({"version": "t", "rates": {"cpu_second": "0.0000134", "io_write_gb": "0.02",
            "prompt_million_tokens": "0.15", "completion_million_tokens": "0.60"}})");
    const auto report = finops::economics(collector, std::get<finops::PriceSheet>(sheet));
    EXPECT_TRUE(report.unattributed.empty());
    ASSERT_EQ(report.tenants.size(), 1u);
    EXPECT_EQ(report.tenants[0].roots, 1u);
    EXPECT_EQ(report.tenants[0].fully_loaded,
              finops::price(turn_record->inclusive, std::get<finops::PriceSheet>(sheet)).total);
}

TEST_F(FinOpsWorld, RefusedToolCallsAreStillPricedWithTheirOutcome) {
    ScriptedModel model(512, 8192, chat.end_of_turn());
    AgentBridge bridge(model, tok, enterprise_tools(), metered_services());
    auto opened = bridge.open_session(token(principal("user:ann", "acme", {"buyer"})),
                                      token(principal("agent:proc", "acme", {"agent.procurement"})), "s1");
    auto& session = std::get<std::unique_ptr<AgentSession>>(opened);
    const MediationRecord m = session->mediate(
        {"procurement.create_purchase_order",
         R"({"currency":"USD","justification":"one turbine for the site","quantity":5,"sku":"PANEL-01","supplier_id":1})"},
        "c1");
    ASSERT_EQ(m.verdict, MediationVerdict::refused);
    const auto records = collector.recent();
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].kind, "agent.tool");
    EXPECT_EQ(records[0].outcome, "refused");
    EXPECT_EQ(records[0].parent, 0u);  // mediated directly: its own root
    EXPECT_EQ(records[0].self[Metric::io_write_bytes], 0u);
    EXPECT_GT(records[0].self[Metric::cpu_ns], 0u);
}

TEST_F(FinOpsWorld, RealInferenceOnAThreadPoolIsFullyAttributed) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "bb_finops_inference";
    std::filesystem::create_directories(dir);
    runtime::ModelConfig c;
    c.vocab = tok.vocab_size();
    c.dim = 128;
    c.layers = 2;
    c.heads = 4;
    c.kv_heads = 2;
    c.ffn = 256;
    c.max_context = 4096;
    c.tie_embeddings = true;
    runtime::write_synthetic_model(dir / "model.safetensors", c, runtime::DType::F32, 41);
    {
        runtime::ThreadPool pool(4);
        RuntimeLanguageModel model(dir / "model.safetensors", &pool);
        BridgeLimits limits;
        limits.max_new_tokens = 24;
        limits.max_turns = 2;
        AgentBridge bridge(model, tok, enterprise_tools(), metered_services(), limits);
        auto opened = bridge.open_session(token(principal("user:ann", "acme", {"buyer"})),
                                          token(principal("agent:proc", "acme", {"agent.procurement"})), "rt");
        auto& session = std::get<std::unique_ptr<AgentSession>>(opened);
        const std::uint64_t cpu_before = finops::process_cpu_ns();
        const TurnResult r = session->send("How much would 10 M8 bolts cost?");
        const std::uint64_t cpu_used = finops::process_cpu_ns() - cpu_before;
        const auto records = collector.recent();
        const finops::TransactionRecord* t = find(records, "agent.turn");
        ASSERT_NE(t, nullptr);
        EXPECT_EQ(t->self[Metric::completion_tokens], r.generated_tokens);
        EXPECT_GT(t->self[Metric::prompt_tokens], 20u);
        // Every processed token is either prompt or a fed-back completion; only a turn's final
        // <|end_of_turn|> (at most one per model turn) is generated without being fed.
        const std::uint64_t processed = t->self[Metric::prompt_tokens] + t->self[Metric::completion_tokens];
        EXPECT_LE(model.position(), processed);
        EXPECT_GE(model.position() + r.model_turns, processed);
        // The model's CPU (caller plus pool workers) is attributed, and never more than the
        // process actually burned in that window.
        EXPECT_GT(t->inclusive[Metric::cpu_ns], 0u);
        EXPECT_LE(t->inclusive[Metric::cpu_ns], cpu_used);
        EXPECT_TRUE(collector.snapshot().unattributed.empty());
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_F(FinOpsWorld, RpcTransactionsCarryTheVerifiedTenantAndExactBytes) {
    auto parsed = policy::PolicySet::parse_json(R"json({"version": "rpc-1", "roles": {
        "clerk": {"grants": [{"actions": ["rpc.call"], "resources": ["rpc/ledger.*"]}]}}})json");
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const policy::PolicySet>>(parsed));
    policy::PolicyEngine rpc_engine(std::get<std::shared_ptr<const policy::PolicySet>>(parsed));
    policy::RpcGuard guard(authority, rpc_engine, clock);
    guard.set_finops(&collector);
    policy::RpcMethod post;
    post.name = "ledger.Post";
    post.handler = [this](const policy::RpcCall& call) -> policy::RpcResult {
        auto session = db->connect();
        auto r = session->execute("INSERT INTO suppliers VALUES (77, 'acme', 'Rpc Supplier', 'approved', 'DE')");
        if (!r.ok()) {
            return r.error().message;
        }
        const std::string reply = "posted for " + call.caller.subject;
        return std::vector<std::byte>(reinterpret_cast<const std::byte*>(reply.data()),
                                      reinterpret_cast<const std::byte*>(reply.data()) + reply.size());
    };
    ASSERT_TRUE(guard.add_method(std::move(post)));

    policy::RpcRequest request;
    request.method = "ledger.Post";
    request.credential = token(principal("user:cleo", "acme", {"clerk"}));
    request.body = std::vector<std::byte>(64, std::byte{1});
    const std::vector<std::byte> wire = policy::encode(request);
    const std::uint64_t log_before = redo_size();
    const std::vector<std::byte> reply = guard.dispatch(wire);
    ASSERT_EQ(policy::decode_response(reply)->status, policy::RpcStatus::ok);

    request.credential = "forged";
    const std::vector<std::byte> refused_wire = policy::encode(request);
    const std::vector<std::byte> refused = guard.dispatch(refused_wire);
    const std::vector<std::byte> garbage(10, std::byte{0xFF});
    (void)guard.dispatch(garbage);

    const auto records = collector.recent();
    ASSERT_EQ(records.size(), 3u);
    const finops::TransactionRecord& ok = records[0];
    EXPECT_EQ(ok.kind, "rpc");
    EXPECT_EQ(ok.name, "ledger.Post");
    EXPECT_EQ(ok.tenant, "acme");
    EXPECT_EQ(ok.principal, "user:cleo");
    EXPECT_EQ(ok.outcome, "ok");
    EXPECT_EQ(ok.self[Metric::net_rx_bytes], wire.size());
    EXPECT_EQ(ok.self[Metric::net_tx_bytes], reply.size());
    EXPECT_EQ(ok.self[Metric::io_write_bytes], redo_size() - log_before);
    EXPECT_GT(ok.self[Metric::io_write_bytes], 0u);
    const finops::TransactionRecord& denied = records[1];
    EXPECT_EQ(denied.outcome, "unauthenticated");
    EXPECT_EQ(denied.tenant, "");  // never trusts an unverified claim
    EXPECT_EQ(denied.self[Metric::net_rx_bytes], refused_wire.size());
    EXPECT_EQ(denied.self[Metric::net_tx_bytes], refused.size());
    EXPECT_EQ(denied.self[Metric::io_write_bytes], 0u);
    EXPECT_EQ(records[2].name, "(malformed)");
    EXPECT_EQ(records[2].outcome, "bad_request");
    EXPECT_EQ(records[2].self[Metric::net_rx_bytes], garbage.size());
}

}  // namespace
