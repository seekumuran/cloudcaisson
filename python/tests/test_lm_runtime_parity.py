"""PyTorch model <-> bb-runtime (C++) parity through exported safetensors files.

Needs the ``blackbox_lm_probe`` executable (CTest passes it in ``BB_LM_PROBE``).
"""

import os
import unittest

import numpy as np
import torch

from bb_lm import safetensors as st
from bb_lm.model import BBLM, export_safetensors, load_safetensors

from lm_util import TempDir, probe_logits, probe_path, relative_error, run_probe, tiny_config

TOKENS = [3, 14, 15, 92, 65, 35, 89, 79, 32, 38, 46, 26, 43, 38, 32, 79, 50, 28, 84, 19]


def perturbed(config, seed):
    """Random model with non-unit norm gains and larger weights, so every path is exercised."""
    m = BBLM.from_seed(config, seed)
    gen = torch.Generator().manual_seed(seed + 1)
    with torch.no_grad():
        for p in m.parameters():
            if p.dim() == 1:
                p.copy_(1.0 + 0.2 * torch.randn(p.shape, generator=gen))
            else:
                p.mul_(4.0)
    return m.eval()


@unittest.skipIf(probe_path() is None, "BB_LM_PROBE not set (run through CTest)")
class RuntimeParityTest(unittest.TestCase):
    def check(self, model, dtype, tol, *, tokens=TOKENS):
        with TempDir() as d:
            path = os.path.join(d, "m.safetensors")
            export_safetensors(model, path, dtype=dtype)
            # PyTorch reference over the weights as stored (BF16/F16 rounding included).
            stored, _ = load_safetensors(path)
            with torch.no_grad():
                want = stored.eval()(torch.tensor([tokens]))[0].numpy()
            got = probe_logits(path, tokens, model.config.vocab)
        for pos in range(len(tokens)):
            err = relative_error(got[pos], want[pos])
            self.assertLess(err, tol, f"{dtype} decode position {pos}: {err:.2e}")
            self.assertEqual(int(np.argmax(got[pos])), int(np.argmax(want[pos])), f"argmax at {pos}")
        self.assertLess(relative_error(got[-1], want[-1]), tol, "batched prefill")
        return got

    def test_f32_tied_and_untied_gqa_and_mha(self):
        for tie in (True, False):
            for kv in (1, 2, 6):
                with self.subTest(tie=tie, kv_heads=kv):
                    self.check(perturbed(tiny_config(tie_embeddings=tie, kv_heads=kv), 21), "F32", 1e-4)

    def test_half_precision_exports(self):
        model = perturbed(tiny_config(), 22)
        for dtype in ("BF16", "F16"):
            with self.subTest(dtype=dtype):
                self.check(model, dtype, 1e-4)

    def test_long_context_rope(self):
        c = tiny_config(max_context=64, rope_theta=500.0)
        tokens = [(7 * i + 3) % 97 for i in range(60)]
        self.check(perturbed(c, 23), "F32", 1e-4, tokens=tokens)

    def test_runtime_reads_config_and_parameter_count(self):
        for tie in (True, False):
            c = tiny_config(tie_embeddings=tie)
            with TempDir() as d:
                path = os.path.join(d, "m.safetensors")
                export_safetensors(BBLM.from_seed(c, 0), path)
                r = run_probe("info", path)
            self.assertEqual(r.returncode, 0, r.stderr)
            info = dict(line.split("=", 1) for line in r.stdout.split())
            self.assertEqual(int(info["parameters"]), c.parameters())
            self.assertEqual(info["tie_embeddings"], "true" if tie else "false")
            self.assertEqual(int(info["kv_heads"]), c.kv_heads)
            self.assertEqual(int(info["tensors"]), 2 * 9 + 2 + (0 if tie else 1))

    def test_python_and_cpp_writers_are_byte_identical(self):
        for dtype in ("F32", "BF16"):
            with TempDir() as d:
                path = os.path.join(d, "py.safetensors")
                export_safetensors(BBLM.from_seed(tiny_config(), 4), path, dtype=dtype,
                                   extra_metadata={"note": 'quote" backslash\\ tab\t ok'})
                cpp = os.path.join(d, "cpp.safetensors")
                r = run_probe("reserialize", path, cpp)
                self.assertEqual(r.returncode, 0, r.stderr)
                with open(path, "rb") as a, open(cpp, "rb") as b:
                    self.assertEqual(a.read(), b.read(), dtype)

    def test_runtime_rejects_inconsistent_tying(self):
        with TempDir() as d:
            path = os.path.join(d, "m.safetensors")
            export_safetensors(BBLM.from_seed(tiny_config(), 0), path)
            tensors, meta = st.load(path)
            tensors["lm_head.weight"] = tensors["model.embed_tokens.weight"]
            st.save(path, tensors, meta)              # tied metadata + an lm_head tensor
            r = run_probe("logits", path, os.path.join(d, "o.f32"), "1", "2")
            self.assertEqual(r.returncode, 1)
            self.assertIn("lm_head", r.stderr)


if __name__ == "__main__":
    unittest.main()
