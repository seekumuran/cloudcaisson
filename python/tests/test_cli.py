import contextlib
import io
import json
import os
import sys
import tempfile
import unittest

from bb_lm.tokenizer import load
from bb_lm.tokenizer.__main__ import main

from corpus import make_corpus


class CliTest(unittest.TestCase):
    def test_train_encode_decode_inspect_convert(self):
        with tempfile.TemporaryDirectory() as d:
            corpus_dir = os.path.join(d, "corpus")
            os.mkdir(corpus_dir)
            for i, doc in enumerate(make_corpus(21, lexicon_size=300, n_words=5000, n_docs=4)):
                with open(os.path.join(corpus_dir, f"{i}.txt"), "w", encoding="utf-8", newline="") as f:
                    f.write(doc)
            out = os.path.join(d, "tok.bbtok")
            js = os.path.join(d, "tok.json")
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(main(["train", corpus_dir, "-o", out, "--vocab-size", "600", "--also-save", js]), 0)
            summary = json.loads(buf.getvalue())
            self.assertEqual(summary["vocab_size"], 600)
            self.assertEqual(summary["documents"], 4)
            self.assertEqual(load(out), load(js))

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                main(["encode", "-t", out, "--text", "hello <|tool_call|>"])
            ids = buf.getvalue().split()
            self.assertNotIn("8", ids)  # special spelling encoded as text by default
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                main(["encode", "-t", out, "--text", "hello <|tool_call|>", "--allow-special"])
            self.assertEqual(buf.getvalue().split()[-1], "8")

            raw = io.BytesIO()
            fake_stdout = io.TextIOWrapper(raw, encoding="utf-8")
            old = sys.stdout
            sys.stdout = fake_stdout
            try:
                main(["decode", "-t", out, *ids])
                fake_stdout.flush()
            finally:
                sys.stdout = old
            self.assertEqual(raw.getvalue().decode("utf-8"), "hello <|tool_call|>\n")

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                main(["inspect", "-t", out, "--top", "3"])
            self.assertEqual(json.loads(buf.getvalue())["merges"], 600 - 64 - 256)

            js2 = os.path.join(d, "again.json")
            main(["convert", out, js2])
            self.assertEqual(load(js2), load(out))


if __name__ == "__main__":
    unittest.main()
