"""End to end through the command lines: tokenizer -> prepare -> train (interrupted and
resumed) -> export -> sample -> bb-runtime inference on the exported file."""

import contextlib
import hashlib
import io
import json
import os
import sys
import unittest

import numpy as np
import torch

from bb_lm.model import load_safetensors
from bb_lm.tokenizer.__main__ import main as tokenizer_main
from bb_lm.train.__main__ import main as train_main

from corpus import make_corpus
from lm_util import TempDir, probe_logits, probe_path, relative_error


def run(main, argv) -> str:
    out = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
        if main(argv) != 0:
            raise AssertionError(f"{argv[0]} failed")
    return out.getvalue()


class PipelineTest(unittest.TestCase):
    def test_full_pipeline(self):
        with TempDir() as d:
            corpus = os.path.join(d, "corpus")
            os.mkdir(corpus)
            for i, doc in enumerate(make_corpus(40, lexicon_size=150, n_words=12_000, n_docs=24)):
                with open(os.path.join(corpus, f"{i:02d}.txt"), "w", encoding="utf-8", newline="") as f:
                    f.write(doc)
            tok = os.path.join(d, "tok.bbtok")
            run(tokenizer_main, ["train", corpus, "-o", tok, "--vocab-size", "700"])

            data = os.path.join(d, "data")
            prep = json.loads(run(train_main, ["prepare", corpus, "-t", tok, "-o", data, "--val-fraction", "0.2"]))
            self.assertEqual(prep["train"]["documents"] + prep["val"]["documents"], 24)

            out = os.path.join(d, "run")
            common = ["train", "--train", os.path.join(data, "train.bbds"), "--val", os.path.join(data, "val.bbds"),
                      "-o", out, "--tokenizer", tok, "--dim", "64", "--layers", "2", "--heads", "4", "--kv-heads", "2",
                      "--ffn", "192", "--max-context", "64", "--seq-len", "64", "--micro-batch", "4",
                      "--grad-accum", "2", "--max-steps", "30", "--warmup-steps", "5", "--lr", "3e-3",
                      "--min-lr", "3e-4", "--threads", "2", "--log-every", "5", "--eval-every", "15",
                      "--eval-batches", "2", "--checkpoint-every", "10", "--export-dtype", "BF16"]
            first = json.loads(run(train_main, common + ["--stop-at", "13"]))
            self.assertEqual(first["step"], 13)
            self.assertIsNone(first["export_path"])
            final = json.loads(run(train_main, common))
            self.assertEqual(final["resumed_from"], 13)
            self.assertEqual(final["step"], 30)
            self.assertLess(final["val_loss"], np.log(700))
            exported = final["export_path"]

            info = json.loads(run(train_main, ["info", exported]))
            self.assertEqual(info["config"]["vocab"], 700)          # taken from the dataset
            self.assertEqual(info["metadata"]["bb.weights_dtype"], "BF16")
            with open(tok, "rb") as f:
                self.assertEqual(info["metadata"]["bb.tokenizer.sha256"], hashlib.sha256(f.read()).hexdigest())

            f32 = os.path.join(d, "model-f32.safetensors")
            run(train_main, ["export", os.path.join(out, "checkpoints", "step_00000030.pt"), f32])
            a, _ = load_safetensors(f32)
            b, _ = load_safetensors(exported)
            x = torch.tensor([[1, 70, 80, 90]])
            with torch.no_grad():
                self.assertLess(float((a(x) - b(x)).abs().max()), 0.1)  # BF16 rounding only

            raw = io.BytesIO()
            wrapper = io.TextIOWrapper(raw, encoding="utf-8")
            old = sys.stdout
            sys.stdout = wrapper
            try:
                train_main(["sample", f32, "-t", tok, "--prompt", "the", "--max-new-tokens", "8"])
                wrapper.flush()
            finally:
                sys.stdout = old
            self.assertTrue(raw.getvalue().decode("utf-8").startswith("the"))

            if probe_path() is not None:
                tokens = [1, 70, 80, 90, 100, 110]
                got = probe_logits(f32, tokens, 700)
                with torch.no_grad():
                    want = a.eval()(torch.tensor([tokens]))[0].numpy()
                for pos in range(len(tokens)):
                    self.assertLess(relative_error(got[pos], want[pos]), 1e-4)


if __name__ == "__main__":
    unittest.main()
