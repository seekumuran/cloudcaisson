// The bridge driving a real bb-runtime Transformer (random synthetic weights): whatever the
// model emits, the mediation invariants hold, and the loop is deterministic and bounded.

#include "agent_test_support.hpp"

#include "blackbox/runtime/thread_pool.hpp"

#include <filesystem>

namespace {

using namespace blackbox;
using namespace blackbox::agent;
using namespace blackbox::agent::testing;

class RuntimeBridge : public AgentWorld {
protected:
    // One directory per test: CTest runs each test as its own process, in parallel.
    std::filesystem::path dir;
    std::filesystem::path checkpoint;

    void SetUp() override {
        AgentWorld::SetUp();
        dir = std::filesystem::temp_directory_path() /
              ("bb_agent_runtime_" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        checkpoint = dir / "model.safetensors";
        std::filesystem::create_directories(dir);
        runtime::ModelConfig c;
        c.vocab = tok.vocab_size();  // 320: the byte-level tokenizer
        c.dim = 32;
        c.layers = 2;
        c.heads = 4;
        c.kv_heads = 2;
        c.ffn = 64;
        c.max_context = 4096;
        c.tie_embeddings = true;
        runtime::write_synthetic_model(checkpoint, c, runtime::DType::F32, 41);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    TurnResult converse(runtime::ThreadPool& pool, SamplingOptions sampling) {
        RuntimeLanguageModel model(checkpoint, &pool);
        BridgeLimits limits;
        limits.max_new_tokens = 48;
        limits.max_turns = 3;
        AgentBridge bridge(model, tok, enterprise_tools(), services(), limits, sampling);
        auto opened = bridge.open_session(token(principal("user:ann", "acme", {"buyer"})),
                                          token(principal("agent:proc", "acme", {"agent.procurement"})), "rt");
        auto& session = std::get<std::unique_ptr<AgentSession>>(opened);
        TurnResult r = session->send("How much would 10 M8 bolts cost?");
        // Invariants, whatever the (random) model produced:
        EXPECT_LE(r.model_turns, limits.max_turns);
        EXPECT_LE(r.generated_tokens, limits.max_turns * limits.max_new_tokens);
        EXPECT_FALSE(bridge.log().verify().has_value());
        for (const MediationRecord& m : bridge.log().records()) {
            if (m.verdict == MediationVerdict::executed) {
                EXPECT_EQ(m.agent_decision, policy::DecisionCode::permit);
                EXPECT_EQ(m.user_decision, policy::DecisionCode::permit);
            }
        }
        EXPECT_LE(session->context().size(), model.max_context());
        return r;
    }
};

TEST_F(RuntimeBridge, RandomModelIsBoundedDeterministicAndHarmless) {
    runtime::ThreadPool pool(2);
    for (const SamplingOptions sampling : {SamplingOptions{0.0f, 0, 0}, SamplingOptions{1.0f, 50, 7}}) {
        const TurnResult a = converse(pool, sampling);
        const TurnResult b = converse(pool, sampling);
        EXPECT_EQ(a.status, b.status);
        EXPECT_EQ(a.reply, b.reply);
        EXPECT_EQ(a.generated_tokens, b.generated_tokens);
        EXPECT_GT(a.generated_tokens, 0u);
    }
    EXPECT_EQ(count("purchase_orders"), 1);  // a random model ordered nothing
}

TEST_F(RuntimeBridge, RejectsATokenizerLargerThanTheModel) {
    runtime::ThreadPool pool(1);
    RuntimeLanguageModel model(checkpoint, &pool);
    const Tokenizer big(default_specials(), {{64 + 'a', 64 + 'b'}}, Normalization::nfc);  // 321 > 320
    EXPECT_THROW(AgentBridge(model, big, enterprise_tools(), services()), std::invalid_argument);
}

TEST_F(RuntimeBridge, RuntimeModelAppendsAndResets) {
    runtime::ThreadPool pool(1);
    RuntimeLanguageModel model(checkpoint, &pool);
    std::vector<float> logits(model.vocab_size());
    const std::vector<std::uint32_t> prompt{1, 4, 100, 101};
    ASSERT_FALSE(model.append(prompt, logits));
    const std::vector<float> first = logits;
    EXPECT_EQ(model.position(), 4u);
    ASSERT_FALSE(model.reset());
    EXPECT_EQ(model.position(), 0u);
    ASSERT_FALSE(model.append(prompt, logits));
    EXPECT_EQ(logits, first);
    std::vector<std::uint32_t> huge(model.max_context(), 5);
    EXPECT_TRUE(model.append(huge, logits));  // would exceed the context
    EXPECT_EQ(model.position(), 4u);
}

TEST(AgentSampler, GreedyAndSeededSampling) {
    const std::vector<float> logits{0.1f, 3.0f, 3.0f, -1.0f};
    Sampler greedy({});
    EXPECT_EQ(greedy.sample(logits, 4), 1u);  // lowest id on ties
    EXPECT_EQ(greedy.sample(logits, 1), 0u);  // restricted to the tokenizer's vocabulary
    Sampler a({1.0f, 2, 9}), b({1.0f, 2, 9});
    for (int i = 0; i < 50; ++i) {
        const std::uint32_t x = a.sample(logits, 4);
        EXPECT_EQ(x, b.sample(logits, 4));
        EXPECT_TRUE(x == 1u || x == 2u);  // top_k = 2
    }
}

}  // namespace
