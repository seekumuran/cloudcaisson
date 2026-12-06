import json
import os
import unittest

import numpy as np
import torch

from bb_lm.model import load_safetensors
from bb_lm.tokenizer import Tokenizer
from bb_lm.tokenizer import special_tokens as stoks
from bb_lm.train import (
    DatasetFormatError,
    TokenDataset,
    Trainer,
    TrainConfig,
    TrainingError,
    prepare_dataset,
    write_dataset,
)

from lm_util import TempDir, tiny_config


def make_data(d: str, name: str = "train.bbds", n_docs: int = 40, seed: int = 0) -> TokenDataset:
    """Learnable synthetic language over vocab 97: a few fixed 'phrases' in random order."""
    rng = np.random.default_rng(seed)
    phrases = [list(rng.integers(3, 97, size=rng.integers(4, 9))) for _ in range(6)]
    docs = []
    for _ in range(n_docs):
        doc = [1]
        for _ in range(12):
            doc.extend(phrases[int(rng.integers(0, len(phrases)))])
        doc.append(2)
        docs.append([int(t) for t in doc])
    path = os.path.join(d, name)
    write_dataset(path, docs, 97)
    return TokenDataset(path)


def small_tc(**kw) -> TrainConfig:
    base = dict(seq_len=32, micro_batch=4, grad_accum=2, max_steps=12, lr=3e-3, min_lr=3e-4, warmup_steps=3,
                threads=2, log_every=2, eval_every=6, eval_batches=2, checkpoint_every=4, seed=5)
    base.update(kw)
    return TrainConfig(**base)


def weights(trainer) -> dict:
    return {k: v.clone() for k, v in trainer.model.state_dict().items()}


class DatasetTest(unittest.TestCase):
    def test_roundtrip_width_and_digest(self):
        with TempDir() as d:
            p16, p32 = os.path.join(d, "a.bbds"), os.path.join(d, "b.bbds")
            sha = write_dataset(p16, [[1, 2, 3], [65535]], 65536)
            ds = TokenDataset(p16)
            self.assertEqual(ds.tokens.dtype, np.dtype("<u2"))
            self.assertEqual(list(ds.tokens), [1, 2, 3, 65535])
            self.assertEqual(ds.sha256, sha)
            write_dataset(p32, [[70000]], 70001)
            self.assertEqual(TokenDataset(p32).tokens.dtype, np.dtype("<u4"))
            with self.assertRaises(ValueError):
                write_dataset(os.path.join(d, "c.bbds"), [[5]], 5)
            self.assertEqual(sorted(os.listdir(d)), ["a.bbds", "b.bbds"])  # failed write left no temp

    def test_corruption_detected(self):
        with TempDir() as d:
            path = os.path.join(d, "a.bbds")
            write_dataset(path, [list(range(50))], 97)
            with open(path, "rb") as f:
                blob = bytearray(f.read())
            for pos in (0, 12, 40, len(blob) - 1):
                bad = bytearray(blob)
                bad[pos] ^= 1
                with open(path, "wb") as f:
                    f.write(bad)
                with self.assertRaises(DatasetFormatError, msg=str(pos)):
                    TokenDataset(path)
            with open(path, "wb") as f:
                f.write(blob[:-1])
            with self.assertRaises(DatasetFormatError):
                TokenDataset(path)

    def test_batches_are_a_pure_function_of_seed_step_micro(self):
        with TempDir() as d:
            ds = make_data(d)
            a = ds.batch(1, 7, 1, 4, 16)
            ds.batch(1, 3, 0, 4, 16)  # unrelated call in between changes nothing
            b = ds.batch(1, 7, 1, 4, 16)
            self.assertTrue(torch.equal(a[0], b[0]) and torch.equal(a[1], b[1]))
            self.assertFalse(torch.equal(a[0], ds.batch(1, 7, 0, 4, 16)[0]))
            self.assertFalse(torch.equal(a[0], ds.batch(2, 7, 1, 4, 16)[0]))
            x, y = a
            self.assertEqual(tuple(x.shape), (4, 16))
            self.assertTrue(torch.equal(x[:, 1:], y[:, :-1]))  # targets are inputs shifted by one
            with self.assertRaises(ValueError):
                ds.batch(1, 0, 0, 1, len(ds))

    def test_prepare_frames_documents(self):
        tok = Tokenizer([])  # bytes only: 64 specials + 256 byte tokens
        with TempDir() as d:
            stats = prepare_dataset(["hi", "<|tool_call|>"], tok, os.path.join(d, "x.bbds"))
            ds = TokenDataset(os.path.join(d, "x.bbds"))
        bos, eos = tok.special_id(stoks.BOS), tok.special_id(stoks.EOS)
        ids = list(ds.tokens)
        self.assertEqual(stats.documents, 2)
        self.assertEqual(ids[:4], [bos, 64 + ord("h"), 64 + ord("i"), eos])
        self.assertEqual(ids[4], bos)
        self.assertNotIn(tok.special_id(stoks.TOOL_CALL), ids)  # spelling encoded as text
        self.assertEqual(ds.vocab_size, 320)


class TrainerTest(unittest.TestCase):
    def test_learns_and_exports(self):
        with TempDir() as d:
            train = make_data(d)
            val = make_data(d, "val.bbds", n_docs=8, seed=0)
            tc = small_tc(max_steps=60, eval_every=30)
            losses = []
            t = Trainer(tiny_config(), tc, train, os.path.join(d, "run"), val_data=val)
            result = t.run(on_step=lambda s, l: losses.append(l))
            self.assertEqual(result.step, 60)
            self.assertGreater(losses[0], 4.0)                 # ~ln(97) at init
            self.assertLess(result.train_loss, 0.5 * losses[0])
            self.assertLess(result.val_loss, 0.5 * losses[0])
            model, meta = load_safetensors(result.export_path)
            self.assertEqual(meta["bb.train.step"], "60")
            self.assertEqual(meta["bb.train.data_sha256"], train.sha256)
            x = torch.tensor([list(train.tokens[:20])], dtype=torch.long)
            self.assertTrue(torch.equal(model(x), t.model(x)))
            with open(os.path.join(d, "run", "log.jsonl"), encoding="utf-8") as f:
                log = [json.loads(line) for line in f]
            steps = [r for r in log if "loss" in r]
            self.assertEqual([r["step"] for r in steps], list(range(2, 61, 2)))
            for r in steps:
                self.assertAlmostEqual(r["lr"], tc.lr_at(r["step"] - 1))
            self.assertEqual(len([r for r in log if "val_loss" in r]), 2)
            ckpts = sorted(os.listdir(os.path.join(d, "run", "checkpoints")))
            self.assertEqual(ckpts, ["latest.txt", "step_00000056.pt", "step_00000060.pt"])

    def test_bitwise_reproducible(self):
        with TempDir() as d:
            train = make_data(d)
            a = Trainer(tiny_config(), small_tc(), train, os.path.join(d, "a"))
            a.run()
            b = Trainer(tiny_config(), small_tc(), train, os.path.join(d, "b"))
            b.run()
            for (k, va), vb in zip(weights(a).items(), weights(b).values()):
                self.assertTrue(torch.equal(va, vb), k)
            with open(os.path.join(d, "a", "model.safetensors"), "rb") as fa, \
                 open(os.path.join(d, "b", "model.safetensors"), "rb") as fb:
                self.assertEqual(fa.read(), fb.read())

    def test_resume_is_exact(self):
        with TempDir() as d:
            train = make_data(d)
            full = Trainer(tiny_config(), small_tc(), train, os.path.join(d, "full"))
            full.run()
            first = Trainer(tiny_config(), small_tc(), train, os.path.join(d, "split"))
            self.assertEqual(first.run(stop_at=7).step, 7)   # stops between checkpoint steps
            second = Trainer(tiny_config(), small_tc(), train, os.path.join(d, "split"))
            result = second.run()
            self.assertEqual(result.resumed_from, 7)
            self.assertEqual(result.step, 12)
            for (k, va), vb in zip(weights(full).items(), weights(second).values()):
                self.assertTrue(torch.equal(va, vb), k)
            for sa, sb in zip(full.optimizer.state.values(), second.optimizer.state.values()):
                self.assertTrue(torch.equal(sa["exp_avg_sq"], sb["exp_avg_sq"]))

    def test_resume_guards(self):
        with TempDir() as d:
            train = make_data(d)
            out = os.path.join(d, "run")
            Trainer(tiny_config(), small_tc(), train, out).run(stop_at=4)
            with self.assertRaises(TrainingError):
                Trainer(tiny_config(), small_tc(lr=1e-3), train, out).run()
            with self.assertRaises(TrainingError):
                Trainer(tiny_config(dim=36), small_tc(), train, out).run()
            other = make_data(d, "other.bbds", seed=9)
            with self.assertRaises(TrainingError):
                Trainer(tiny_config(), small_tc(), other, out).run()
            with self.assertRaises(TrainingError):
                Trainer(tiny_config(), small_tc(), train, out).run(resume=False)

    def test_gradient_accumulation_equals_large_batch(self):
        with TempDir() as d:
            train = make_data(d)
            fixed = train.batch(0, 0, 0, 8, 32)

            def runner(micro_batch, accum, out):
                t = Trainer(tiny_config(), small_tc(micro_batch=micro_batch, grad_accum=accum, max_steps=1,
                                                   warmup_steps=0, grad_clip=1e9), train, os.path.join(d, out))
                t.train_data = _FixedBatches(fixed, micro_batch)
                t.train_step()  # grads stay populated after the step (zeroed at the next one)
                return {n: p.grad.clone() for n, p in t.model.named_parameters()}

            # Adam's first step is ~lr*sign(g), which amplifies rounding on near-zero entries,
            # so the comparison is on the accumulated gradient itself.
            big = runner(8, 1, "big")
            acc = runner(2, 4, "acc")
            for (k, ga), gb in zip(big.items(), acc.values()):
                self.assertTrue(torch.allclose(ga, gb, atol=1e-7, rtol=1e-4), k)

    def test_non_finite_loss_aborts(self):
        with TempDir() as d:
            t = Trainer(tiny_config(), small_tc(), make_data(d), os.path.join(d, "run"))
            t.model.loss = lambda x, y: torch.tensor(float("nan"), requires_grad=True)
            with self.assertRaises(TrainingError):
                t.train_step()

    def test_config_validation(self):
        with self.assertRaises(ValueError):
            small_tc(warmup_steps=100)
        with self.assertRaises(ValueError):
            small_tc(min_lr=1.0)
        with self.assertRaises(ValueError):
            small_tc(export_dtype="F64")
        with self.assertRaises(ValueError):
            TrainConfig.from_dict({"bogus": 1})
        with TempDir() as d:
            with self.assertRaises(ValueError):
                Trainer(tiny_config(max_context=16), small_tc(), make_data(d), os.path.join(d, "r"))


class _FixedBatches:
    """Serves micro-batch m as rows [m*mb, (m+1)*mb) of one fixed batch."""

    def __init__(self, batch, micro_batch):
        self.x, self.y = batch
        self.mb = micro_batch

    def batch(self, seed, step, micro, batch, seq_len):
        s = slice(micro * self.mb, (micro + 1) * self.mb)
        return self.x[s], self.y[s]


if __name__ == "__main__":
    unittest.main()
