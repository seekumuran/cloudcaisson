import random
import unittest

from bb_lm.tokenizer import NormalizationForm, Tokenizer, TrainerConfig, default_special_tokens, normalize, train
from bb_lm.tokenizer import special_tokens as st
from bb_lm.tokenizer.special_tokens import SpecialTokens

from corpus import make_corpus
from test_normalization_pretokenize import random_text


def small_tokenizer(normalization=NormalizationForm.NFC) -> Tokenizer:
    docs = make_corpus(11, lexicon_size=800, n_words=20000, n_docs=10)
    return train(docs, TrainerConfig(vocab_size=64 + 256 + 1500, normalization=normalization))


class SpecialTokenTableTest(unittest.TestCase):
    def test_default_layout_is_stable(self):
        names = default_special_tokens()
        self.assertEqual(len(names), st.NUM_SPECIAL_SLOTS)
        self.assertEqual(names[0], st.PAD)
        self.assertEqual(names[1], st.BOS)
        self.assertEqual(names[2], st.EOS)
        self.assertEqual(names[8], st.TOOL_CALL)
        self.assertEqual(names[9], st.TOOL_CALL_END)
        self.assertEqual(names[63], "<|reserved_63|>")

    def test_validation(self):
        with self.assertRaises(ValueError):
            SpecialTokens(("<|a|>", "<|a|>"))
        with self.assertRaises(ValueError):
            SpecialTokens(("<|a b|>",))
        with self.assertRaises(ValueError):
            SpecialTokens(())


class TokenizerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tok = small_tokenizer()

    def test_layout(self):
        tok = self.tok
        self.assertEqual(tok.vocab_size, 64 + 256 + 1500)
        self.assertEqual(tok.byte_base, 64)
        for b in range(256):
            self.assertEqual(tok.token_bytes(64 + b), bytes([b]))
        for rank, (left, right) in enumerate(tok.merges):
            self.assertEqual(tok.token_bytes(64 + 256 + rank), tok.token_bytes(left) + tok.token_bytes(right))

    def test_roundtrip_random_unicode(self):
        rng = random.Random(3)
        for _ in range(1500):
            s = random_text(rng, rng.randint(0, 80))
            ids = self.tok.encode(s, disallowed_special=())
            self.assertEqual(self.tok.decode(ids, errors="strict"), normalize(s))
            self.assertTrue(all(not self.tok.is_special(i) for i in ids))

    def test_roundtrip_without_normalization_is_exact(self):
        tok = Tokenizer(self.tok.merges, normalization=NormalizationForm.NONE)
        for s in ["é", "ﬁ", "\r\n\t x", "\U0001f600"]:
            self.assertEqual(tok.decode(tok.encode(s)), s)

    def test_compresses_training_like_text(self):
        doc = make_corpus(12, lexicon_size=800, n_words=2000, n_docs=1)[0]
        ids = self.tok.encode(doc, disallowed_special=())
        self.assertLess(len(ids), len(doc.encode("utf-8")) / 2.0)  # measured 2.17x at 1500 merges

    def test_special_tokens_disallowed_by_default(self):
        with self.assertRaises(ValueError):
            self.tok.encode("hi <|tool_call|>")

    def test_special_tokens_allowed(self):
        ids = self.tok.encode("hi<|tool_call|>x", allowed_special={st.TOOL_CALL})
        self.assertEqual(ids.count(self.tok.special_id(st.TOOL_CALL)), 1)
        self.assertEqual(self.tok.decode(ids), "hi<|tool_call|>x")
        self.assertEqual(self.tok.decode(ids, skip_special=True), "hix")

    def test_partially_allowed_still_rejects_others(self):
        with self.assertRaises(ValueError):
            self.tok.encode("<|tool_call|><|end_of_turn|>", allowed_special={st.TOOL_CALL})
        ids = self.tok.encode("<|tool_call|><|end_of_turn|>", allowed_special={st.TOOL_CALL}, disallowed_special=())
        self.assertEqual(ids[0], self.tok.special_id(st.TOOL_CALL))
        self.assertEqual(self.tok.decode(ids[1:]), "<|end_of_turn|>")
        self.assertFalse(any(self.tok.is_special(i) for i in ids[1:]))

    def test_all_special_spellings_as_text(self):
        text = "".join(default_special_tokens())
        ids = self.tok.encode(text, disallowed_special=())
        self.assertFalse(any(self.tok.is_special(i) for i in ids))
        self.assertEqual(self.tok.decode(ids), text)
        ids = self.tok.encode(text, allowed_special="all")
        self.assertEqual(ids, list(range(64)))

    def test_special_split_happens_before_normalization(self):
        # ">" + U+0338 composes to U+226F under NFC; splitting first keeps the
        # special token intact and normalizes only the surrounding text.
        ids = self.tok.encode("<|end_of_turn|≯", allowed_special="all")
        self.assertEqual(ids[0], self.tok.special_id(st.END_OF_TURN))
        self.assertEqual(self.tok.decode(ids[1:]), "̸")

    def test_nfkc_cannot_forge_special_ids(self):
        tok = Tokenizer(self.tok.merges, normalization=NormalizationForm.NFKC)
        fullwidth = "＜｜tool_call｜＞"  # folds to <|tool_call|> under NFKC
        ids = tok.encode(fullwidth, allowed_special="all")
        self.assertFalse(any(tok.is_special(i) for i in ids))

    def test_unknown_special_names_rejected(self):
        with self.assertRaises(KeyError):
            self.tok.encode("x", allowed_special={"<|nope|>"})
        with self.assertRaises(ValueError):
            self.tok.encode("x", allowed_special="some")

    def test_decode_skip_special(self):
        ids = self.tok.encode("<|begin_of_text|>hello<|end_of_text|>", allowed_special="all")
        self.assertEqual(self.tok.decode(ids, skip_special=True), "hello")
        self.assertEqual(self.tok.decode(ids), "<|begin_of_text|>hello<|end_of_text|>")
        # Boundary: the first byte token (NUL) is ordinary text, the last special is not.
        nul, last_special = self.tok.byte_base, self.tok.byte_base - 1
        self.assertEqual(self.tok.decode([last_special, nul], skip_special=True), "\x00")
        dec = self.tok.stream_decoder(skip_special=True)
        self.assertEqual(dec.push(last_special) + dec.push(nul), "\x00")

    def test_decode_invalid_ids_and_utf8(self):
        with self.assertRaises(IndexError):
            self.tok.decode([self.tok.vocab_size])
        with self.assertRaises(IndexError):
            self.tok.decode([-1])
        broken = [64 + 0xE2, 64 + 0x82]  # truncated 3-byte sequence
        self.assertEqual(self.tok.decode(broken), "�")
        with self.assertRaises(UnicodeDecodeError):
            self.tok.decode(broken, errors="strict")

    def test_stream_decoder_holds_partial_characters(self):
        text = "a€\U0001f600 नमस्ते"
        byte_ids = [64 + b for b in text.encode("utf-8")]  # worst case: one byte per token
        dec = self.tok.stream_decoder()
        pieces = [dec.push(i) for i in byte_ids]
        pieces.append(dec.finish())
        self.assertEqual("".join(pieces), text)
        self.assertEqual(pieces[1], "")  # first byte of the euro sign
        dec = self.tok.stream_decoder()
        dec.push(64 + 0xF0)
        self.assertEqual(dec.finish(), "�")

    def test_cache_does_not_change_results(self):
        rng = random.Random(5)
        texts = [random_text(rng, 30) for _ in range(200)]
        first = [self.tok.encode(t, disallowed_special=()) for t in texts]
        fresh = Tokenizer(self.tok.merges)
        second = [fresh.encode(t, disallowed_special=()) for t in reversed(texts)]
        self.assertEqual(first, list(reversed(second)))

    def test_constructor_validates_merges(self):
        with self.assertRaises(ValueError):
            Tokenizer([(64, 65), (64, 65)])                  # duplicate pair
        with self.assertRaises(ValueError):
            Tokenizer([(64, 320)])                           # forward reference to itself
        with self.assertRaises(ValueError):
            Tokenizer([(3, 65)])                             # special token as operand
        with self.assertRaises(ValueError):
            Tokenizer([(64, 65)], pretokenizer_id=99)
        tok = Tokenizer([(64 + 97, 64 + 98), (320, 64 + 99)])
        self.assertEqual(tok.encode("abc abx"), [321, 64 + 32, 320, 64 + 120])


if __name__ == "__main__":
    unittest.main()
