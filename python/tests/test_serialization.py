import hashlib
import json
import os
import struct
import tempfile
import unittest

from bb_lm.tokenizer import NormalizationForm, Tokenizer, TokenizerFormatError, from_bytes, load, save, to_bytes
from bb_lm.tokenizer.serialization import MAGIC, from_json_dict, to_json_dict

from test_tokenizer import small_tokenizer


def reseal(body: bytes) -> bytes:
    """Recompute the trailing digest so structural checks (not the hash) are exercised."""
    return body + hashlib.sha256(body).digest()


class BinaryFormatTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tok = small_tokenizer(NormalizationForm.NFKC)
        cls.blob = to_bytes(cls.tok)

    def test_roundtrip(self):
        back = from_bytes(self.blob)
        self.assertEqual(back, self.tok)
        self.assertIs(back.normalization, NormalizationForm.NFKC)
        sample = "Mixed नमस्ते Ａ text 12345 \U0001f600"
        self.assertEqual(back.encode(sample), self.tok.encode(sample))

    def test_deterministic_and_exact_size(self):
        self.assertEqual(to_bytes(self.tok), self.blob)
        names = sum(1 + len(n) for n in self.tok.special_tokens.names)
        self.assertEqual(len(self.blob), 32 + names + 8 * len(self.tok.merges) + 32)
        self.assertEqual(self.blob[:8], MAGIC)

    def test_every_single_byte_flip_is_detected(self):
        step = max(1, len(self.blob) // 1500)
        for pos in range(0, len(self.blob), step):
            corrupt = bytearray(self.blob)
            corrupt[pos] ^= 0x01
            with self.assertRaises(TokenizerFormatError, msg=f"flip at {pos}"):
                from_bytes(bytes(corrupt))

    def test_truncation_and_trailing_bytes(self):
        for cut in (0, 10, 31, 63, len(self.blob) - 1):
            with self.assertRaises(TokenizerFormatError):
                from_bytes(self.blob[:cut])
        with self.assertRaises(TokenizerFormatError):
            from_bytes(self.blob + b"\x00")
        body = self.blob[:-32]
        with self.assertRaises(TokenizerFormatError):
            from_bytes(reseal(body + b"\x00" * 8))  # an extra merge the header does not count

    def test_text_mode_mangling_detected_by_magic(self):
        with self.assertRaises(TokenizerFormatError):
            from_bytes(self.blob.replace(b"\r\n", b"\n", 1))

    def test_structural_validation_behind_valid_digest(self):
        body = bytearray(self.blob[:-32])
        cases = {
            "version": (8, struct.pack("<I", 2)),
            "normalization": (12, b"\x07"),
            "pretokenizer": (13, b"\x09"),
            "reserved16": (14, b"\x01\x00"),
            "vocab_size": (24, struct.pack("<I", self.tok.vocab_size + 1)),
            "reserved32": (28, b"\x01\x00\x00\x00"),
        }
        for label, (offset, patch) in cases.items():
            mutated = bytearray(body)
            mutated[offset : offset + len(patch)] = patch
            with self.assertRaises(TokenizerFormatError, msg=label):
                from_bytes(reseal(bytes(mutated)))
        # A merge pointing at a later id (forward reference).
        mutated = bytearray(body)
        struct.pack_into("<II", mutated, len(body) - 8, self.tok.vocab_size, 64)
        with self.assertRaises(TokenizerFormatError):
            from_bytes(reseal(bytes(mutated)))
        # Non-ASCII special token name.
        mutated = bytearray(body)
        mutated[33] = 0xC3
        with self.assertRaises(TokenizerFormatError):
            from_bytes(reseal(bytes(mutated)))

    def test_file_save_load_is_atomic_and_leaves_no_temp(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "tok.bbtok")
            save(self.tok, path)
            save(self.tok, path)  # overwrite in place
            self.assertEqual(sorted(os.listdir(d)), ["tok.bbtok"])
            self.assertEqual(load(path), self.tok)
            with open(path, "rb") as f:
                self.assertEqual(f.read(), self.blob)


class JsonFormatTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tok = small_tokenizer()

    def test_roundtrip_via_file(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "tok.json")
            save(self.tok, path)
            self.assertEqual(load(path), self.tok)
            with open(path, encoding="utf-8") as f:
                doc = json.load(f)
        self.assertEqual(len(doc["vocab"]), self.tok.vocab_size)
        self.assertEqual(doc["vocab"][64 + 65], {"id": 64 + 65, "hex": "41", "text": "A"})
        self.assertTrue(doc["vocab"][8]["special"])

    def test_tampered_vocab_rejected(self):
        doc = to_json_dict(self.tok)
        doc["vocab"][500]["hex"] = "00"
        with self.assertRaises(TokenizerFormatError):
            from_json_dict(doc)

    def test_malformed_documents_rejected(self):
        good = to_json_dict(self.tok)
        bad_docs = [
            {**good, "format": "other"},
            {**good, "version": 2},
            {**good, "merges": [[1, 2, 3]]},
            {**good, "merges": [["a", "b"]]},
            {**good, "vocab_size": 7},
            {**good, "normalization": "NFD"},
            {**good, "special_tokens": "nope"},
            {**good, "vocab": [1, 2, 3]},
            {k: v for k, v in good.items() if k != "merges"},
        ]
        for i, doc in enumerate(bad_docs):
            with self.assertRaises(TokenizerFormatError, msg=f"case {i}"):
                from_json_dict(doc)

    def test_vocab_table_is_optional(self):
        doc = to_json_dict(self.tok)
        del doc["vocab"]
        self.assertEqual(from_json_dict(doc), self.tok)

    def test_json_and_binary_agree(self):
        self.assertEqual(from_json_dict(to_json_dict(self.tok)), from_bytes(to_bytes(self.tok)))


if __name__ == "__main__":
    unittest.main()
