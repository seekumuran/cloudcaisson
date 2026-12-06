import copy
import math
import unittest

import torch

from bb_lm.model import BBLM
from bb_lm.train import AdamW, clip_grad_norm, cosine_lr, parameter_groups

from lm_util import tiny_config


def _params(seed: int):
    gen = torch.Generator().manual_seed(seed)
    return [torch.nn.Parameter(torch.randn(5, 7, generator=gen)), torch.nn.Parameter(torch.randn(7, generator=gen))]


class AdamWTest(unittest.TestCase):
    def test_matches_torch_adamw_exactly(self):
        mine, ref = _params(0), _params(0)
        groups = lambda ps: [{"params": [ps[0]], "weight_decay": 0.1}, {"params": [ps[1]], "weight_decay": 0.0}]
        opt = AdamW(groups(mine), lr=3e-3, betas=(0.9, 0.95), eps=1e-8)
        oracle = torch.optim.AdamW(groups(ref), lr=3e-3, betas=(0.9, 0.95), eps=1e-8, foreach=False)
        gen = torch.Generator().manual_seed(1)
        for step in range(40):
            lr = 3e-3 * (1 - step / 50)
            for o in (opt, oracle):
                for g in o.param_groups:
                    g["lr"] = lr
            for a, b in zip(mine, ref):
                g = torch.randn(a.shape, generator=gen)
                a.grad, b.grad = g.clone(), g.clone()
            opt.step()
            oracle.step()
            for a, b in zip(mine, ref):
                self.assertTrue(torch.equal(a, b), f"step {step}: max diff {float((a - b).abs().max())}")

    def test_weight_decay_is_decoupled(self):
        p = torch.nn.Parameter(torch.full((3,), 2.0))
        opt = AdamW([p], lr=0.1, weight_decay=0.5)
        p.grad = torch.zeros(3)
        opt.step()
        # Zero gradient: Adam update is 0, so only decay acts: p *= 1 - lr*wd.
        self.assertTrue(torch.allclose(p, torch.full((3,), 2.0 * (1 - 0.05))))

    def test_state_dict_roundtrip_continues_identically(self):
        a, b = _params(2), _params(2)
        oa = AdamW(a, lr=1e-2)
        gen = torch.Generator().manual_seed(3)
        grads = [[torch.randn(p.shape, generator=gen) for p in a] for _ in range(6)]
        for g in grads[:3]:
            for p, gg in zip(a, g):
                p.grad = gg.clone()
            oa.step()
        with torch.no_grad():
            for pb, pa in zip(b, a):
                pb.copy_(pa)
        ob = AdamW(b, lr=1e-2)
        ob.load_state_dict(copy.deepcopy(oa.state_dict()))  # as after torch.save/torch.load
        for g in grads[3:]:
            for p, q, gg in zip(a, b, g):
                p.grad, q.grad = gg.clone(), gg.clone()
            oa.step()
            ob.step()
        for p, q in zip(a, b):
            self.assertTrue(torch.equal(p, q))

    def test_argument_validation(self):
        with self.assertRaises(ValueError):
            AdamW(_params(0), betas=(1.0, 0.9))
        with self.assertRaises(ValueError):
            AdamW(_params(0), lr=-1.0)

    def test_parameter_groups_exclude_norms_from_decay(self):
        m = BBLM.from_seed(tiny_config(), 0)
        decay, no_decay = parameter_groups(m, 0.1)
        self.assertEqual(decay["weight_decay"], 0.1)
        self.assertEqual(no_decay["weight_decay"], 0.0)
        self.assertTrue(all(p.dim() == 1 for p in no_decay["params"]))
        self.assertTrue(all(p.dim() >= 2 for p in decay["params"]))
        norms = [p for n, p in m.named_parameters() if n.endswith("norm.weight")]
        self.assertEqual(len(norms), 2 * m.config.layers + 1)
        self.assertEqual({id(p) for p in no_decay["params"]}, {id(p) for p in norms})
        self.assertTrue(any(p is m.model.embed_tokens.weight for p in decay["params"]))
        self.assertEqual(len(decay["params"]) + len(no_decay["params"]), len(list(m.parameters())))


class ScheduleTest(unittest.TestCase):
    kw = dict(max_lr=1.0, min_lr=0.1, warmup_steps=10, total_steps=110)

    def test_shape(self):
        lr = lambda s: cosine_lr(s, **self.kw)
        self.assertAlmostEqual(lr(0), 0.1)            # (0+1)/10
        self.assertAlmostEqual(lr(9), 1.0)            # end of warmup
        self.assertAlmostEqual(lr(10), 1.0)           # cosine starts at max
        self.assertAlmostEqual(lr(60), 0.55)          # halfway: (max+min)/2
        self.assertAlmostEqual(lr(110), 0.1)
        self.assertAlmostEqual(lr(10_000), 0.1)
        values = [lr(s) for s in range(10, 111)]
        self.assertTrue(all(a >= b for a, b in zip(values, values[1:])))
        warm = [lr(s) for s in range(10)]
        self.assertTrue(all(a < b for a, b in zip(warm, warm[1:])))

    def test_no_warmup_and_errors(self):
        self.assertAlmostEqual(cosine_lr(0, max_lr=2.0, min_lr=0.0, warmup_steps=0, total_steps=4), 2.0)
        self.assertAlmostEqual(cosine_lr(2, max_lr=2.0, min_lr=0.0, warmup_steps=0, total_steps=4), 1.0)
        with self.assertRaises(ValueError):
            cosine_lr(-1, **self.kw)


class ClipTest(unittest.TestCase):
    def test_matches_torch(self):
        for max_norm in (0.5, 100.0):
            a, b = _params(4), _params(4)
            gen = torch.Generator().manual_seed(5)
            for p, q in zip(a, b):
                g = torch.randn(p.shape, generator=gen) * 3
                p.grad, q.grad = g.clone(), g.clone()
            n1 = clip_grad_norm(a, max_norm)
            n2 = float(torch.nn.utils.clip_grad_norm_(b, max_norm))
            self.assertAlmostEqual(n1, n2, places=4)
            for p, q in zip(a, b):
                self.assertTrue(torch.allclose(p.grad, q.grad, atol=1e-6))
            total_after = math.sqrt(sum(float((p.grad ** 2).sum()) for p in a))
            self.assertLessEqual(total_after, max(max_norm, n1) + 1e-4)

    def test_no_grads(self):
        self.assertEqual(clip_grad_norm([torch.nn.Parameter(torch.ones(2))], 1.0), 0.0)


if __name__ == "__main__":
    unittest.main()
