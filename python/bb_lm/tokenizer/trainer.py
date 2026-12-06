"""BPE training by pair-frequency merging.

1. **Count chunks.** Every document is split on special-token spellings (they
   are never learned), each segment is normalized and pre-tokenized, and the
   chunks are counted. Training then works on *distinct* chunks weighted by
   frequency, so a corpus of millions of words is usually tens of thousands of
   distinct chunks.
2. **Merge.** Every chunk starts as its byte tokens. Each step picks the
   adjacent pair with the highest total frequency, ties broken by the smallest
   ``(left, right)`` id pair, and rewrites every occurrence (left to right,
   non-overlapping) as a new token. Steps stop at the target vocabulary size,
   or when the best pair occurs fewer than ``min_frequency`` times.

The merge loop is incremental: ``pair -> count`` and ``pair -> chunks
containing it`` indexes are updated only for chunks touched by the merge, and
a max-heap with lazy invalidation yields the next best pair in O(log n). The
result depends only on the multiset of chunks, never on document order.
"""

from __future__ import annotations

from collections import Counter, defaultdict
from collections.abc import Callable, Iterable, Iterator, Sequence
from dataclasses import dataclass, field
import heapq
import os
import time

from .bpe import NUM_BYTE_TOKENS, Tokenizer, compile_special_pattern
from .normalization import NormalizationForm, normalize
from .pretokenize import pretokenize
from .special_tokens import SpecialTokens, default_special_tokens

DEFAULT_VOCAB_SIZE = 32_000


@dataclass(frozen=True)
class TrainerConfig:
    vocab_size: int = DEFAULT_VOCAB_SIZE  # total ids: specials + 256 bytes + merges
    min_frequency: int = 2
    normalization: NormalizationForm = NormalizationForm.NFC
    special_tokens: tuple[str, ...] = field(default_factory=default_special_tokens)

    def __post_init__(self) -> None:
        SpecialTokens(self.special_tokens)  # validates names
        floor = len(self.special_tokens) + NUM_BYTE_TOKENS
        if self.vocab_size < floor:
            raise ValueError(f"vocab_size {self.vocab_size} < specials + 256 byte tokens = {floor}")
        if self.min_frequency < 1:
            raise ValueError("min_frequency must be >= 1")
        object.__setattr__(self, "normalization", NormalizationForm.parse(self.normalization))

    @property
    def num_merges(self) -> int:
        return self.vocab_size - len(self.special_tokens) - NUM_BYTE_TOKENS


@dataclass
class TrainingStats:
    documents: int = 0
    chunks: int = 0               # chunk occurrences in the corpus
    distinct_chunks: int = 0
    merges: int = 0
    stopped_early: bool = False   # best pair fell below min_frequency first
    count_seconds: float = 0.0
    merge_seconds: float = 0.0


ProgressFn = Callable[[int, int], None]  # (merges_done, merges_target)


# ---------------------------------------------------------------------- counting


def _count_document(args: tuple[str, int, tuple[str, ...]]) -> Counter:
    text, form, specials = args
    pattern = compile_special_pattern(specials)
    counts: Counter = Counter()
    for segment in pattern.split(text):
        if segment:
            counts.update(pretokenize(normalize(segment, NormalizationForm(form))))
    return counts


def count_chunks(
    documents: Iterable[str],
    config: TrainerConfig,
    *,
    workers: int = 1,
    stats: TrainingStats | None = None,
) -> Counter:
    """Chunk -> occurrence count over the corpus (special spellings excluded)."""
    total: Counter = Counter()
    form = int(config.normalization)
    jobs = ((doc, form, config.special_tokens) for doc in documents)
    n_docs = 0
    if workers > 1:
        import multiprocessing

        with multiprocessing.get_context("spawn").Pool(workers) as pool:
            for counts in pool.imap_unordered(_count_document, jobs, chunksize=8):
                total.update(counts)
                n_docs += 1
    else:
        for job in jobs:
            total.update(_count_document(job))
            n_docs += 1
    if stats is not None:
        stats.documents += n_docs
        stats.chunks += sum(total.values())
        stats.distinct_chunks = len(total)
    return total


# ---------------------------------------------------------------------- merging


def _merge_word(word: list[int], left: int, right: int, new_id: int) -> list[int]:
    out: list[int] = []
    i = 0
    n = len(word)
    while i < n:
        if i + 1 < n and word[i] == left and word[i + 1] == right:
            out.append(new_id)
            i += 2
        else:
            out.append(word[i])
            i += 1
    return out


@dataclass
class MergeResult:
    merges: list[tuple[int, int]]
    words: list[list[int]]   # final segmentation of every distinct chunk (bytes order of input)
    stopped_early: bool


def learn_merges(
    chunk_counts: dict[bytes, int],
    num_merges: int,
    *,
    byte_base: int,
    min_frequency: int = 2,
    progress: ProgressFn | None = None,
) -> MergeResult:
    """Core pair-frequency loop over weighted byte chunks."""
    keys = list(chunk_counts)
    words: list[list[int]] = [[byte_base + b for b in k] for k in keys]
    counts: list[int] = [chunk_counts[k] for k in keys]

    pair_counts: dict[tuple[int, int], int] = defaultdict(int)
    where: dict[tuple[int, int], set[int]] = defaultdict(set)
    for wi, word in enumerate(words):
        c = counts[wi]
        for pair in zip(word, word[1:]):
            pair_counts[pair] += c
            where[pair].add(wi)

    heap = [(-c, pair) for pair, c in pair_counts.items()]
    heapq.heapify(heap)

    merges: list[tuple[int, int]] = []
    next_id = byte_base + NUM_BYTE_TOKENS
    stopped_early = False
    report_every = max(1, num_merges // 100)

    while len(merges) < num_merges:
        if not heap:
            stopped_early = True
            break
        neg, pair = heapq.heappop(heap)
        current = pair_counts.get(pair, 0)
        if current != -neg:
            continue  # stale entry; a fresher one for this pair is (or was) queued
        if current < min_frequency:
            stopped_early = True
            break

        left, right = pair
        new_id = next_id
        next_id += 1
        merges.append(pair)
        changed: set[tuple[int, int]] = set()

        for wi in where.pop(pair):
            word = words[wi]
            merged = _merge_word(word, left, right, new_id)
            if len(merged) == len(word):
                continue  # index entry outlived the pair in this chunk
            c = counts[wi]
            for old in zip(word, word[1:]):
                pair_counts[old] -= c
                changed.add(old)
            for new in zip(merged, merged[1:]):
                pair_counts[new] += c
                changed.add(new)
                where[new].add(wi)
            words[wi] = merged

        for q in changed:
            v = pair_counts[q]
            if v > 0:
                heapq.heappush(heap, (-v, q))
            else:
                if v < 0:
                    raise AssertionError(f"negative pair count for {q}: {v}")
                del pair_counts[q]
                where.pop(q, None)
        if pair in pair_counts:
            raise AssertionError(f"merged pair {pair} still present after merge")

        if progress is not None and (len(merges) % report_every == 0 or len(merges) == num_merges):
            progress(len(merges), num_merges)

    return MergeResult(merges=merges, words=words, stopped_early=stopped_early)


# ---------------------------------------------------------------------- front end


def train(
    documents: Iterable[str],
    config: TrainerConfig = TrainerConfig(),
    *,
    workers: int = 1,
    progress: ProgressFn | None = None,
    stats: TrainingStats | None = None,
) -> Tokenizer:
    """Train a tokenizer on an iterable of documents."""
    if stats is None:
        stats = TrainingStats()
    t0 = time.perf_counter()
    chunks = count_chunks(documents, config, workers=workers, stats=stats)
    byte_counts: dict[bytes, int] = defaultdict(int)
    for chunk, n in chunks.items():
        byte_counts[chunk.encode("utf-8")] += n
    t1 = time.perf_counter()
    result = learn_merges(
        byte_counts,
        config.num_merges,
        byte_base=len(config.special_tokens),
        min_frequency=config.min_frequency,
        progress=progress,
    )
    t2 = time.perf_counter()
    stats.merges = len(result.merges)
    stats.stopped_early = result.stopped_early
    stats.count_seconds = t1 - t0
    stats.merge_seconds = t2 - t1
    return Tokenizer(result.merges, config.special_tokens, config.normalization)


def iter_text_files(paths: Sequence[str | os.PathLike], *, encoding: str = "utf-8") -> Iterator[str]:
    """Yield each file (directories are walked, sorted) as one document.

    Undecodable bytes raise: a training corpus with mojibake should be fixed,
    not silently learned.
    """
    for root in paths:
        root = os.fspath(root)
        if os.path.isdir(root):
            for dirpath, dirnames, filenames in os.walk(root):
                dirnames.sort()
                for name in sorted(filenames):
                    with open(os.path.join(dirpath, name), encoding=encoding, newline="") as f:
                        yield f.read()
        else:
            with open(root, encoding=encoding, newline="") as f:
                yield f.read()
