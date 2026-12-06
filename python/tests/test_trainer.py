import random
import unittest

from bb_lm.tokenizer import NormalizationForm, TrainerConfig, TrainingStats, count_chunks, learn_merges, train
from bb_lm.tokenizer.pretokenize import pretokenize

from corpus import make_corpus
from reference import reference_train

SMALL = (
    "<|pad|>", "<|begin_of_text|>", "<|end_of_text|>", "<|tool_call|>", "<|/tool_call|>", "<|tool_sep|>",
)


class LearnMergesTest(unittest.TestCase):
    def test_textbook_example(self):
        # "aaabdaaabac": (a,a) occurs 4x. Merging left to right gives
        # [aa a b d aa a b a c]; now (aa,a) and (a,b) tie at 2 and the smaller
        # id pair (a,b) wins; then (aa,ab) occurs 2x.
        result = learn_merges({b"aaabdaaabac": 1}, 3, byte_base=0, min_frequency=1)
        a, b = ord("a"), ord("b")
        self.assertEqual(result.merges, [(a, a), (a, b), (256, 257)])
        self.assertEqual(result.words[0], [258, ord("d"), 258, a, ord("c")])

    def test_overlapping_run_merges_left_to_right(self):
        result = learn_merges({b"aaaaa": 1}, 1, byte_base=0, min_frequency=1)
        self.assertEqual(result.words[0], [256, 256, ord("a")])

    def test_matches_naive_reference(self):
        rng = random.Random(1234)
        for trial in range(25):
            counts = {}
            for _ in range(rng.randint(1, 40)):
                word = bytes(rng.choice(b"abcde\xc3\xa9 ") for _ in range(rng.randint(1, 12)))
                counts[word] = counts.get(word, 0) + rng.randint(1, 9)
            base = rng.choice([0, 6, 64])
            min_freq = rng.choice([1, 2, 5])
            fast = learn_merges(counts, 60, byte_base=base, min_frequency=min_freq)
            ref_merges, ref_words = reference_train(counts, 60, base, min_freq)
            self.assertEqual(fast.merges, ref_merges, msg=f"trial {trial}")
            self.assertEqual(dict(zip(counts, fast.words)), ref_words, msg=f"trial {trial}")

    def test_stops_below_min_frequency(self):
        result = learn_merges({b"abcd": 3, b"xy": 1}, 100, byte_base=0, min_frequency=2)
        self.assertTrue(result.stopped_early)
        self.assertEqual(len(result.merges), 3)  # ab, abc, abcd (each count 3); xy never
        result = learn_merges({b"ab": 1}, 100, byte_base=0, min_frequency=1)
        self.assertTrue(result.stopped_early)     # ran out of pairs
        self.assertEqual(result.merges, [(97, 98)])


class TrainTest(unittest.TestCase):
    def config(self, vocab_size=SMALL.__len__() + 256 + 200, **kw):
        return TrainerConfig(vocab_size=vocab_size, special_tokens=SMALL, **kw)

    def test_vocab_size_counts_specials_bytes_and_merges(self):
        docs = make_corpus(5, lexicon_size=300, n_words=4000, n_docs=8)
        tok = train(docs, self.config())
        self.assertEqual(tok.vocab_size, len(SMALL) + 256 + 200)
        self.assertEqual(len(tok.merges), 200)

    def test_rejects_vocab_below_floor(self):
        with self.assertRaises(ValueError):
            TrainerConfig(vocab_size=len(SMALL) + 255, special_tokens=SMALL)
        with self.assertRaises(ValueError):
            TrainerConfig(min_frequency=0)

    def test_independent_of_document_order(self):
        docs = make_corpus(6, lexicon_size=300, n_words=3000, n_docs=12)
        a = train(docs, self.config())
        shuffled = list(docs)
        random.Random(0).shuffle(shuffled)
        b = train(shuffled, self.config())
        self.assertEqual(a, b)

    def test_special_spellings_are_never_learned(self):
        docs = ["<|tool_call|> hi <|tool_call|> hi <|tool_call|>"] * 50
        tok = train(docs, self.config(vocab_size=len(SMALL) + 256 + 50))
        for token_id in range(tok.byte_base + 256, tok.vocab_size):
            self.assertNotIn(b"<|", tok.token_bytes(token_id))
            self.assertNotIn(b"|>", tok.token_bytes(token_id))
        stats = TrainingStats()
        counts = count_chunks(docs, self.config(), stats=stats)
        self.assertEqual(set(counts), {" hi", " "})

    def test_normalization_applied_before_counting(self):
        decomposed = ["café "] * 10
        composed = ["café "] * 10
        cfg = self.config(vocab_size=len(SMALL) + 256 + 10)
        self.assertEqual(train(decomposed, cfg), train(composed, cfg))
        raw = self.config(vocab_size=len(SMALL) + 256 + 10, normalization=NormalizationForm.NONE)
        self.assertNotEqual(train(decomposed, raw), train(composed, raw))

    def test_encoding_reproduces_training_segmentation(self):
        docs = make_corpus(8, lexicon_size=500, n_words=8000, n_docs=10)
        cfg = self.config(vocab_size=len(SMALL) + 256 + 600)
        counts = count_chunks(docs, cfg)
        keys = [c.encode("utf-8") for c in counts]
        result = learn_merges(dict(zip(keys, counts.values())), cfg.num_merges, byte_base=len(SMALL))
        tok = train(docs, cfg)
        self.assertEqual(list(tok.merges), result.merges)
        for chunk, word in zip(counts, result.words):
            self.assertEqual(tok.encode_ordinary(chunk), word, msg=repr(chunk))

    def test_parallel_counting_matches_serial(self):
        docs = make_corpus(9, lexicon_size=200, n_words=2000, n_docs=16)
        cfg = self.config()
        self.assertEqual(count_chunks(docs, cfg, workers=2), count_chunks(docs, cfg, workers=1))

    def test_stats(self):
        docs = ["ab ab ab", "ab"]
        stats = TrainingStats()
        train(docs, self.config(vocab_size=len(SMALL) + 256 + 5), stats=stats)
        self.assertEqual(stats.documents, 2)
        self.assertEqual(stats.chunks, sum(len(pretokenize(d)) for d in docs))
        self.assertEqual(stats.distinct_chunks, 2)
        self.assertEqual(stats.merges, 2)  # "ab", " ab"... then nothing >= 2
        self.assertTrue(stats.stopped_early)


if __name__ == "__main__":
    unittest.main()
