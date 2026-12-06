import random
import unittest

from bb_lm.tokenizer.normalization import NormalizationForm, normalize
from bb_lm.tokenizer.pretokenize import pretokenize

from reference import reference_pretokenize


def random_text(rng: random.Random, length: int) -> str:
    pools = [
        (0x20, 0x7E), (0x09, 0x0D), (0xA0, 0x24F), (0x300, 0x36F), (0x370, 0x3FF),
        (0x400, 0x4FF), (0x900, 0x97F), (0xE00, 0xE7F), (0x2000, 0x206F), (0x2160, 0x218F),
        (0x3000, 0x303F), (0x4E00, 0x4E80), (0xFF00, 0xFFEF), (0x10300, 0x1034F),
        (0x1D400, 0x1D7FF), (0x1F300, 0x1F64F), (0x1F100, 0x1F10C),
    ]
    weights = [30, 4, 4, 3, 3, 3, 3, 2, 3, 2, 2, 2, 2, 2, 2, 2, 1]
    out = []
    for _ in range(length):
        lo, hi = rng.choices(pools, weights=weights)[0]
        cp = rng.randint(lo, hi)
        if rng.random() < 0.1:
            cp = rng.choice([0x20, 0x0A, 0x0D, 0x27, 0x17F])
        out.append(chr(cp))
    return "".join(out)


class NormalizationTest(unittest.TestCase):
    def test_nfc_composes_equivalent_spellings(self):
        self.assertEqual(normalize("é"), "é")
        self.assertEqual(normalize("é"), "é")

    def test_nfkc_folds_compatibility_forms(self):
        self.assertEqual(normalize("ﬁx² Ａ", NormalizationForm.NFKC), "fix2 A")
        self.assertEqual(normalize("ﬁx²", NormalizationForm.NFC), "ﬁx²")

    def test_none_is_identity(self):
        s = "é ﬁ \r\n\t"
        self.assertEqual(normalize(s, NormalizationForm.NONE), s)

    def test_whitespace_and_case_untouched(self):
        s = "  A\r\n\tb  "
        for form in NormalizationForm:
            self.assertEqual(normalize(s, form), s)

    def test_lone_surrogate_rejected(self):
        for form in NormalizationForm:
            with self.assertRaises(ValueError):
                normalize("ok\ud800", form)

    def test_parse(self):
        self.assertIs(NormalizationForm.parse("nfkc"), NormalizationForm.NFKC)
        self.assertIs(NormalizationForm.parse(1), NormalizationForm.NFC)
        with self.assertRaises(ValueError):
            NormalizationForm.parse("NFD")

    def test_idempotent(self):
        rng = random.Random(7)
        for _ in range(300):
            s = random_text(rng, 40)
            for form in NormalizationForm:
                once = normalize(s, form)
                self.assertEqual(normalize(once, form), once)


class PretokenizeTest(unittest.TestCase):
    def test_examples(self):
        self.assertEqual(
            pretokenize("Hello world! It's 12345 dogs.\n\n  x  "),
            ["Hello", " world", "!", " It", "'s", " ", "123", "45", " dogs", ".\n\n", " ", " x", "  "],
        )
        self.assertEqual(pretokenize("I'LL do"), ["I", "'LL", " do"])
        self.assertEqual(pretokenize("a  \n\tb"), ["a", "  \n", "\tb"])
        self.assertEqual(pretokenize("foo(bar);\n"), ["foo", "(bar", ");\n"])

    def test_combining_marks_stay_in_word(self):
        # Devanagari virama / vowel signs are Mn/Mc; they must not split the word.
        self.assertEqual(pretokenize("नमस्ते दु"), ["नमस्ते", " दु"])
        self.assertEqual(pretokenize("café!"), ["café", "!"])

    def test_numbers_group_by_three(self):
        self.assertEqual(pretokenize("1234567"), ["123", "456", "7"])
        self.assertEqual(pretokenize("x²³Ⅷ"), ["x", "²³Ⅷ"])  # No / Nl are numbers

    def test_contractions_are_ascii_only(self):
        self.assertEqual(pretokenize("it’s"), ["it", "’s"])
        self.assertEqual(pretokenize("'ſ"), ["'ſ"])  # long s is a letter, not 's

    def test_astral_letters_and_symbols(self):
        self.assertEqual(pretokenize("\U0001d400\U0001d401 \U0001f600\U0001f601"), ["\U0001d400\U0001d401", " \U0001f600\U0001f601"])

    def test_concatenation_and_reference_agreement(self):
        rng = random.Random(39)
        for _ in range(3000):
            s = random_text(rng, rng.randint(0, 60))
            chunks = pretokenize(s)
            self.assertEqual("".join(chunks), s)
            self.assertTrue(all(chunks))
            self.assertEqual(chunks, reference_pretokenize(s), msg=repr(s))


if __name__ == "__main__":
    unittest.main()
