import math
import unittest

import torch

from bb_lm.model import BBLM, PRESETS, LMConfig, RMSNorm, apply_rope, rope_tables, swiglu_hidden

from lm_util import reference_forward, tiny_config

TOKENS = [3, 14, 15, 92, 65, 35, 89, 79, 32, 38, 46, 26]


class ConfigTest(unittest.TestCase):
    def test_validation_mirrors_runtime(self):
        with self.assertRaises(ValueError):
            tiny_config(heads=5)                 # 48 % 5 != 0
        with self.assertRaises(ValueError):
            tiny_config(heads=16)                # head_dim 3 is odd
        with self.assertRaises(ValueError):
            tiny_config(kv_heads=4)              # 6 % 4 != 0
        with self.assertRaises(ValueError):
            tiny_config(norm_eps=0.0)
        with self.assertRaises(ValueError):
            tiny_config(vocab=0)

    def test_metadata_roundtrip(self):
        for tie in (True, False):
            c = tiny_config(tie_embeddings=tie, rope_theta=500000.0, norm_eps=1e-6)
            meta = c.to_metadata()
            self.assertEqual(meta["bb.tie_embeddings"], "true" if tie else "false")
            back = LMConfig.from_metadata(meta)
            self.assertEqual(back.with_(init_std=c.init_std), c)
        meta = tiny_config().to_metadata()
        del meta["bb.tie_embeddings"]                       # legacy checkpoint => untied
        self.assertFalse(LMConfig.from_metadata(meta).tie_embeddings)
        with self.assertRaises(ValueError):
            LMConfig.from_metadata({**tiny_config().to_metadata(), "bb.tie_embeddings": "yes"})
        with self.assertRaises(ValueError):
            LMConfig.from_metadata({k: v for k, v in tiny_config().to_metadata().items() if k != "bb.dim"})

    def test_presets_and_ffn_rule(self):
        self.assertEqual(swiglu_hidden(256), 704)
        self.assertEqual(swiglu_hidden(4096, 256), 11008)  # Llama-7B
        for name, c in PRESETS.items():
            self.assertEqual(c.vocab, 32_000, name)
            self.assertTrue(c.tie_embeddings)
            self.assertGreater(c.heads, c.kv_heads)        # every preset is real GQA


class ModelTest(unittest.TestCase):
    def test_parameter_count_matches_runtime_formula(self):
        for tie in (True, False):
            c = tiny_config(tie_embeddings=tie)
            self.assertEqual(BBLM.from_seed(c, 0).num_parameters(), c.parameters())

    def test_weight_tying_is_one_parameter(self):
        m = BBLM.from_seed(tiny_config(), 0)
        self.assertIs(m.lm_head.weight, m.model.embed_tokens.weight)
        self.assertNotIn("lm_head.weight", dict(m.named_parameters()))
        m.loss(torch.tensor([TOKENS[:-1]]), torch.tensor([TOKENS[1:]])).backward()
        grad = m.model.embed_tokens.weight.grad
        # Rows never used as inputs still get gradient through the output projection.
        unused = sorted(set(range(97)) - set(TOKENS))[0]
        self.assertGreater(float(grad[unused].abs().sum()), 0.0)
        untied = BBLM.from_seed(tiny_config(tie_embeddings=False), 0)
        self.assertIsNot(untied.lm_head.weight, untied.model.embed_tokens.weight)

    def test_init_is_seeded_private_and_scaled(self):
        c = LMConfig(vocab=4000, dim=256, layers=4, heads=4, kv_heads=2, ffn=704, max_context=64)
        rng_before = torch.random.get_rng_state()
        a = BBLM.from_seed(c, 7)
        self.assertTrue(torch.equal(torch.random.get_rng_state(), rng_before))  # global RNG untouched
        b = BBLM.from_seed(c, 7)
        other = BBLM.from_seed(c, 8)
        for (name, pa), pb, po in zip(a.state_dict().items(), b.state_dict().values(), other.state_dict().values()):
            self.assertTrue(torch.equal(pa, pb), name)
            if not name.endswith("norm.weight") and "layernorm" not in name:
                self.assertFalse(torch.equal(pa, po), name)
        sd = a.state_dict()
        self.assertAlmostEqual(float(sd["model.embed_tokens.weight"].std()), 0.02, delta=0.001)
        self.assertAlmostEqual(float(sd["model.layers.0.self_attn.q_proj.weight"].std()), 0.02, delta=0.001)
        residual = 0.02 / math.sqrt(2 * c.layers)
        self.assertAlmostEqual(float(sd["model.layers.3.mlp.down_proj.weight"].std()), residual, delta=0.0005)
        self.assertAlmostEqual(float(sd["model.layers.3.self_attn.o_proj.weight"].std()), residual, delta=0.0005)
        self.assertTrue(torch.equal(sd["model.norm.weight"], torch.ones(c.dim)))
        self.assertTrue(torch.equal(sd["model.layers.2.input_layernorm.weight"], torch.ones(c.dim)))
        with self.assertRaises(ValueError):
            BBLM.from_seed(c, -1)

    def test_matches_independent_reference(self):
        for tie in (True, False):
            for kv in (1, 2, 6):
                c = tiny_config(tie_embeddings=tie, kv_heads=kv)
                m = BBLM.from_seed(c, 11)
                with torch.no_grad():  # non-trivial norm gains so the norm weights are exercised
                    for name, p in m.named_parameters():
                        if p.dim() == 1:
                            p.copy_(1.0 + 0.1 * torch.randn(p.shape, generator=torch.Generator().manual_seed(len(name))))
                with torch.no_grad():
                    got = m(torch.tensor([TOKENS]))[0].double()
                want = reference_forward(m, TOKENS)
                self.assertLess(float((got - want).abs().max()), 2e-5, f"tie={tie} kv={kv}")

    def test_causal(self):
        m = BBLM.from_seed(tiny_config(), 3)
        a = m(torch.tensor([TOKENS]))
        changed = list(TOKENS)
        changed[7:] = [1] * (len(TOKENS) - 7)
        b = m(torch.tensor([changed]))
        self.assertTrue(torch.equal(a[0, :7], b[0, :7]))
        self.assertFalse(torch.allclose(a[0, 7:], b[0, 7:]))

    def test_batch_rows_independent(self):
        m = BBLM.from_seed(tiny_config(), 3)
        batch = torch.tensor([TOKENS, TOKENS[::-1]])
        both = m(batch)
        self.assertTrue(torch.allclose(both[1], m(batch[1:])[0], atol=1e-6))

    def test_gqa_equals_mha_with_repeated_kv_heads(self):
        gqa_c = tiny_config(kv_heads=2)
        mha_c = tiny_config(kv_heads=6)
        gqa = BBLM.from_seed(gqa_c, 5)
        mha = BBLM.from_seed(mha_c, 6)
        sd = gqa.state_dict()
        hd = gqa_c.head_dim
        for layer in range(gqa_c.layers):
            for proj in ("k_proj", "v_proj"):
                key = f"model.layers.{layer}.self_attn.{proj}.weight"
                w = sd[key].view(gqa_c.kv_heads, hd, gqa_c.dim)
                sd[key] = w.repeat_interleave(gqa_c.group, dim=0).reshape(mha_c.kv_dim, gqa_c.dim)
        mha.load_state_dict(sd)
        x = torch.tensor([TOKENS])
        self.assertTrue(torch.allclose(gqa(x), mha(x), atol=1e-5))

    def test_rope_properties(self):
        cos, sin = rope_tables(8, 32, 10000.0)
        self.assertEqual(tuple(cos.shape), (32, 4))
        self.assertAlmostEqual(float(cos[5, 1]), math.cos(5 * 10000.0 ** (-2 / 8)), places=6)
        gen = torch.Generator().manual_seed(0)
        q = torch.randn(1, 1, 1, 8, generator=gen)
        k = torch.randn(1, 1, 1, 8, generator=gen)

        def at(v, pos):
            return apply_rope(v, cos[pos : pos + 1], sin[pos : pos + 1])

        self.assertAlmostEqual(float(at(q, 9).norm()), float(q.norm()), places=5)        # rotation
        d1 = float((at(q, 10) * at(k, 7)).sum())
        d2 = float((at(q, 23) * at(k, 20)).sum())
        self.assertAlmostEqual(d1, d2, places=4)                                          # relative
        self.assertTrue(torch.equal(at(q, 0), q))                                         # position 0

    def test_rmsnorm(self):
        norm = RMSNorm(16, 1e-5)
        with torch.no_grad():
            norm.weight.copy_(torch.arange(16.0))
        x = torch.randn(3, 16, generator=torch.Generator().manual_seed(1))
        want = x / torch.sqrt((x * x).mean(-1, keepdim=True) + 1e-5) * torch.arange(16.0)
        self.assertTrue(torch.allclose(norm(x), want, atol=1e-6))
        self.assertTrue(torch.allclose(norm(4.0 * x), norm(x), atol=1e-5))   # scale invariant

    def test_context_limit_and_shape_checks(self):
        m = BBLM.from_seed(tiny_config(max_context=8), 0)
        with self.assertRaises(ValueError):
            m(torch.zeros(1, 9, dtype=torch.long))
        with self.assertRaises(ValueError):
            m(torch.zeros(9, dtype=torch.long))

    def test_generate(self):
        m = BBLM.from_seed(tiny_config(), 2)
        m.eval()
        greedy = m.generate(TOKENS[:4], 6)
        self.assertEqual(greedy, m.generate(TOKENS[:4], 6))
        logits = m(torch.tensor([TOKENS[:4]]))[0, -1]
        self.assertEqual(greedy[0], int(torch.argmax(logits)))
        s1 = m.generate(TOKENS[:4], 6, temperature=1.0, top_k=10, seed=1)
        self.assertEqual(s1, m.generate(TOKENS[:4], 6, temperature=1.0, top_k=10, seed=1))
        stop = m.generate(TOKENS[:4], 6, stop_ids=frozenset({greedy[0]}))
        self.assertEqual(stop, greedy[:1])


if __name__ == "__main__":
    unittest.main()
