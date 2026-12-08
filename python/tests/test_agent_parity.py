"""C++ bb-agent tokenizer / chat template == Python bb_lm.tokenizer, byte for byte.

Drives tests/agent/agent_probe_main.cpp (path in BB_AGENT_PROBE, set by CTest). Stdlib only.
"""

import json
import os
import random
import subprocess
import tempfile
import unicodedata
import unittest

from bb_lm.tokenizer import (
    Message,
    NormalizationForm,
    ToolCall,
    TrainerConfig,
    encode_chat,
    pretokenize,
    save,
    train,
)

from corpus import make_corpus
from test_normalization_pretokenize import random_text

PROBE = os.environ.get("BB_AGENT_PROBE")


def probe(*args: str) -> str:
    r = subprocess.run([PROBE, *args], capture_output=True, text=True, timeout=300)
    if r.returncode != 0:
        raise AssertionError(f"probe {args[0]} failed ({r.returncode}): {r.stderr}")
    return r.stdout


def needs_same_unicode(test):
    """Character classes, combining classes and compositions come from unicodedata on the Python
    side and from tables generated from one fixed Unicode version on the C++ side
    (python/tools/gen_unicode_tables.py), so they agree only on an interpreter with that version:
    a character assigned later is unassigned (class 0, no letter) in the older tables."""

    def wrapper(self):
        if self.cpp_unicode != unicodedata.unidata_version:
            self.skipTest(f"C++ tables are Unicode {self.cpp_unicode}, this Python has "
                          f"{unicodedata.unidata_version}; run under the training interpreter")
        test(self)

    wrapper.__name__ = test.__name__
    wrapper.__doc__ = test.__doc__
    return wrapper


def write_texts(path: str, texts: list[str]) -> None:
    with open(path, "wb") as f:
        for t in texts:
            f.write(t.encode("utf-8") + b"\x00")


def read_lines(path: str) -> list[str]:
    with open(path, encoding="utf-8", newline="\n") as f:
        return f.read().split("\n")[:-1]


def combining_text(rng: random.Random, length: int) -> str:
    """Text dense in what NFC must handle: marks in random order, jamo, composites, exclusions."""
    pools = [
        (0x41, 0x7A), (0x300, 0x36F), (0x1DC0, 0x1DFF), (0x591, 0x5C7), (0x900, 0x97F), (0x958, 0x95F),
        (0x1100, 0x1112), (0x1161, 0x1175), (0x11A8, 0x11C2), (0xAC00, 0xD7A3), (0x1E00, 0x1EFF),
        (0x1F00, 0x1FFF), (0x2126, 0x212B), (0xF900, 0xFAFF), (0x0F70, 0x0F8F), (0x3099, 0x309A), (0x304B, 0x30FE),
    ]
    return "".join(chr(rng.randint(*rng.choice(pools))) for _ in range(length))


@unittest.skipIf(not PROBE or not os.path.exists(PROBE), "BB_AGENT_PROBE not set (run through CTest)")
class AgentParityTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.cpp_unicode = probe("unicode-version").strip()
        docs = make_corpus(41, lexicon_size=1500, n_words=40_000, n_docs=16)
        cls.toks = {}
        for form in (NormalizationForm.NFC, NormalizationForm.NONE):
            tok = train(docs, TrainerConfig(vocab_size=64 + 256 + 1500, normalization=form))
            path = os.path.join(cls.dir.name, f"{form.name}.bbtok")
            save(tok, path)
            cls.toks[form] = (tok, path)
        rng = random.Random(4141)
        cls.texts = [random_text(rng, rng.randint(0, 70)) for _ in range(1500)]
        cls.texts += [combining_text(rng, rng.randint(1, 30)) for _ in range(1000)]
        cls.texts += [
            "", "<|", "<|tool_call", "<|tool_call|>", "x<|end_of_turn|≯", "a<|reserved_17|>b<|pad|>",
            "<|user|><|assistant|>", "＜｜tool_call｜＞", "it's 'LL 'd ’s", "\r\n\r\n  \t x",
        ]

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def path(self, name):
        return os.path.join(self.dir.name, name)

    def test_bbtok_files_round_trip_byte_identically(self):
        for tok, path in self.toks.values():
            probe("rewrite", path, self.path("rewritten.bbtok"))
            with open(path, "rb") as a, open(self.path("rewritten.bbtok"), "rb") as b:
                self.assertEqual(a.read(), b.read())

    @needs_same_unicode
    def test_encode_matches_in_every_special_mode(self):
        write_texts(self.path("in.txt"), self.texts)
        modes = {
            "as_text": dict(disallowed_special=()),
            "allow": dict(allowed_special="all"),
            "reject": dict(),
        }
        for form, (tok, path) in self.toks.items():
            for mode, kwargs in modes.items():
                probe("encode", path, mode, self.path("in.txt"), self.path("out.txt"))
                got = read_lines(self.path("out.txt"))
                self.assertEqual(len(got), len(self.texts))
                for text, line in zip(self.texts, got):
                    try:
                        want = " ".join(map(str, tok.encode(text, **kwargs)))
                    except ValueError:
                        want = None
                    if want is None:
                        self.assertTrue(line.startswith("ERR "), f"{form.name}/{mode}: {text!r}")
                    else:
                        self.assertEqual(line, want, f"{form.name}/{mode}: {text!r}")

    @needs_same_unicode
    def test_nfc_matches_unicodedata(self):
        write_texts(self.path("in.txt"), self.texts)
        probe("nfc", self.path("in.txt"), self.path("out.txt"))
        for text, line in zip(self.texts, read_lines(self.path("out.txt"))):
            self.assertEqual(line, unicodedata.normalize("NFC", text).encode("utf-8").hex(), repr(text))

    @needs_same_unicode
    def test_pretokenizer_matches(self):
        write_texts(self.path("in.txt"), self.texts)
        probe("pretok", self.path("in.txt"), self.path("out.txt"))
        for text, line in zip(self.texts, read_lines(self.path("out.txt"))):
            self.assertEqual(line, " ".join(str(len(c)) for c in pretokenize(text)), repr(text))

    def test_decode_with_replacement_matches(self):
        tok, path = self.toks[NormalizationForm.NFC]
        rng = random.Random(7)
        lists = []
        for _ in range(800):
            n = rng.randint(0, 12)
            lists.append([rng.choice([rng.randrange(tok.vocab_size), rng.randrange(64 + 0x80, 64 + 0x100)])
                          for _ in range(n)])
        with open(self.path("ids.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write("".join(" ".join(map(str, ids)) + "\n" for ids in lists))
        probe("decode", path, self.path("ids.txt"), self.path("out.txt"))
        for ids, line in zip(lists, read_lines(self.path("out.txt"))):
            self.assertEqual(line, tok.decode(ids).encode("utf-8").hex(), ids)

    def test_chat_template_matches(self):
        tok, path = self.toks[NormalizationForm.NFC]
        tools = [
            {"name": "procurement.create_purchase_order", "description": "Raise a PO — \"quoted\"\n",
             "parameters": {"type": "object", "properties": {"quantity": {"type": "integer", "minimum": 1}},
                            "required": ["quantity"], "additionalProperties": False}},
            {"name": "sql.query", "description": "", "parameters": {"type": "object", "properties": {}}},
        ]
        conversations = [
            ([Message("user", "Hi")], None, True, True),
            ([Message("system", "Be terse.\tOK"), Message("user", "café <|tool_call|> \u0001")], tools, True, False),
            ([Message("user", "x")], tools, False, True),
            ([Message("user", "Order 3 panels"),
              Message("assistant", "Checking.",
                      tool_calls=(ToolCall("procurement.create_purchase_order",
                                           {"sku": "PANEL-01", "quantity": 3, "meta": {"z": [1, None, True], "a": "é\n"}}),
                                  ToolCall("noop"))),
              Message("tool", '{"ok":true} <|end_of_turn|>', name="procurement.create_purchase_order"),
              Message("assistant", "Done \U0001f600")], None, True, True),
        ]
        for i, (messages, tool_list, bos, gen) in enumerate(conversations):
            want = encode_chat(tok, messages, tools=tool_list, add_bos=bos, add_generation_prompt=gen)
            spec = {
                "messages": [
                    {"role": m.role, "content": m.content, "name": m.name or "",
                     "tool_calls": [{"name": c.name, "arguments": json.dumps(dict(c.arguments))} for c in m.tool_calls]}
                    for m in messages
                ],
                "tools": json.dumps(tool_list) if tool_list is not None else None,
                "add_bos": bos,
                "add_generation_prompt": gen,
            }
            for m in spec["messages"]:
                if not m["name"]:
                    del m["name"]
            with open(self.path("spec.json"), "w", encoding="utf-8") as f:
                json.dump(spec, f, ensure_ascii=False)
            probe("chat", path, self.path("spec.json"), self.path("out.txt"))
            self.assertEqual(read_lines(self.path("out.txt"))[0], " ".join(map(str, want)), f"conversation {i}")


if __name__ == "__main__":
    unittest.main()
