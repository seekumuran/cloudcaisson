"""Full-size run: train the default 32 000-token vocabulary and serialize it."""

import os
import random
import tempfile
import time
import unittest

from bb_lm.tokenizer import (
    DEFAULT_VOCAB_SIZE,
    TrainerConfig,
    TrainingStats,
    count_chunks,
    learn_merges,
    load,
    normalize,
    save,
    train,
)

from corpus import make_corpus


class Vocab32kTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.docs = make_corpus(39, lexicon_size=40_000, n_words=400_000, n_docs=64)
        cls.config = TrainerConfig()
        cls.stats = TrainingStats()
        t0 = time.perf_counter()
        cls.tok = train(cls.docs, cls.config, stats=cls.stats)
        cls.train_seconds = time.perf_counter() - t0

    def test_reaches_exactly_32000(self):
        self.assertEqual(DEFAULT_VOCAB_SIZE, 32_000)
        self.assertEqual(self.tok.vocab_size, 32_000)
        self.assertEqual(len(self.tok.merges), 32_000 - 64 - 256)
        self.assertFalse(self.stats.stopped_early)
        print(f"\n[32k] {sum(map(len, self.docs))} chars, {self.stats.distinct_chunks} distinct chunks, "
              f"count {self.stats.count_seconds:.2f}s + merge {self.stats.merge_seconds:.2f}s")

    def test_encoding_reproduces_training_segmentation_for_every_chunk(self):
        counts = count_chunks(self.docs, self.config)
        keys = [c.encode("utf-8") for c in counts]
        result = learn_merges(dict(zip(keys, counts.values())), self.config.num_merges, byte_base=64)
        self.assertEqual(result.merges, list(self.tok.merges))
        for chunk, word in zip(counts, result.words):
            self.assertEqual(self.tok.encode_ordinary(chunk), word)

    def test_binary_and_json_roundtrip(self):
        with tempfile.TemporaryDirectory() as d:
            bin_path = os.path.join(d, "blackbox-32k.bbtok")
            json_path = os.path.join(d, "blackbox-32k.json")
            save(self.tok, bin_path)
            save(self.tok, json_path)
            size = os.path.getsize(bin_path)
            names = sum(1 + len(n) for n in self.tok.special_tokens.names)
            self.assertEqual(size, 32 + names + 8 * 31_680 + 32)
            t0 = time.perf_counter()
            back = load(bin_path)
            load_ms = (time.perf_counter() - t0) * 1e3
            self.assertEqual(back, self.tok)
            self.assertEqual(load(json_path), self.tok)
            print(f"\n[32k] .bbtok {size} bytes, load {load_ms:.1f} ms")

            sample = self.docs[7][:20_000]
            t0 = time.perf_counter()
            ids = back.encode(sample, disallowed_special=())
            enc_s = time.perf_counter() - t0
            self.assertEqual(back.decode(ids, errors="strict"), normalize(sample))
            self.assertEqual(ids, self.tok.encode(sample, disallowed_special=()))
            ratio = len(sample.encode("utf-8")) / len(ids)
            print(f"[32k] cold encode {len(sample) / enc_s / 1e3:.0f} kchar/s, {ratio:.2f} bytes/token")

    def test_random_text_roundtrip_at_full_size(self):
        rng = random.Random(32_000)
        for _ in range(500):
            s = "".join(chr(rng.choice([rng.randint(0x20, 0x7E), rng.randint(0xA0, 0x2FFF), rng.randint(0x1F300, 0x1F6FF)]))
                        for _ in range(rng.randint(0, 50)))
            ids = self.tok.encode(s, disallowed_special=())
            self.assertEqual(self.tok.decode(ids, errors="strict"), normalize(s))
            self.assertTrue(all(64 <= i < 32_000 for i in ids))


if __name__ == "__main__":
    unittest.main()
