"""Special (control) tokens of the CloudCaisson tokenizer.

Special tokens occupy the lowest ids, ``0 .. NUM_SPECIAL_SLOTS - 1``, so their
ids never depend on the training corpus or on the number of learned merges.
The C++ runtime and the chat template can therefore hard-code them.

Unused slots are filled with ``<|reserved_N|>`` placeholders: a later release
can give a slot a real name without shifting any other id.

Special tokens are never produced from ordinary text. ``Tokenizer.encode``
emits a special id only for names the caller explicitly allows, which is what
stops user-supplied text from forging a ``<|tool_call|>``.
"""

from __future__ import annotations

from dataclasses import dataclass
import re

NUM_SPECIAL_SLOTS = 64

# Order defines the id. Never reorder or remove entries; only replace a
# ``<|reserved_N|>`` slot (by appending here) in a new format version.
NAMED_SPECIAL_TOKENS: tuple[str, ...] = (
    "<|pad|>",              # 0  padding, never attended
    "<|begin_of_text|>",    # 1  BOS
    "<|end_of_text|>",      # 2  EOS (document end)
    "<|system|>",           # 3  role header: system
    "<|user|>",             # 4  role header: user
    "<|assistant|>",        # 5  role header: assistant
    "<|tool|>",             # 6  role header: tool output message
    "<|end_of_turn|>",      # 7  closes one message
    "<|tool_call|>",        # 8  opens a tool call:   <|tool_call|>name<|tool_sep|>{json}<|/tool_call|>
    "<|/tool_call|>",       # 9  closes a tool call
    "<|tool_sep|>",         # 10 separates a tool name from its payload
    "<|tool_result|>",      # 11 opens a tool result: <|tool_result|>name<|tool_sep|>text<|/tool_result|>
    "<|/tool_result|>",     # 12 closes a tool result
    "<|tools|>",            # 13 opens the tool-schema declaration block
    "<|/tools|>",           # 14 closes the tool-schema declaration block
)

PAD = "<|pad|>"
BOS = "<|begin_of_text|>"
EOS = "<|end_of_text|>"
SYSTEM = "<|system|>"
USER = "<|user|>"
ASSISTANT = "<|assistant|>"
TOOL = "<|tool|>"
END_OF_TURN = "<|end_of_turn|>"
TOOL_CALL = "<|tool_call|>"
TOOL_CALL_END = "<|/tool_call|>"
TOOL_SEP = "<|tool_sep|>"
TOOL_RESULT = "<|tool_result|>"
TOOL_RESULT_END = "<|/tool_result|>"
TOOLS = "<|tools|>"
TOOLS_END = "<|/tools|>"

TOOL_CALL_TOKENS: frozenset[str] = frozenset(
    {TOOL_CALL, TOOL_CALL_END, TOOL_SEP, TOOL_RESULT, TOOL_RESULT_END, TOOLS, TOOLS_END}
)

_SPECIAL_NAME = re.compile(r"<\|[A-Za-z0-9_/]{1,48}\|>")


def is_valid_special_name(name: str) -> bool:
    """A special token is ``<|...|>`` around ASCII letters, digits, ``_`` or ``/``."""
    return _SPECIAL_NAME.fullmatch(name) is not None


def default_special_tokens() -> tuple[str, ...]:
    """All ``NUM_SPECIAL_SLOTS`` names, named tokens first, then reserved slots."""
    reserved = tuple(
        f"<|reserved_{i}|>" for i in range(len(NAMED_SPECIAL_TOKENS), NUM_SPECIAL_SLOTS)
    )
    return NAMED_SPECIAL_TOKENS + reserved


@dataclass(frozen=True)
class SpecialTokens:
    """Bidirectional name <-> id table for the special-token block."""

    names: tuple[str, ...]

    def __post_init__(self) -> None:
        if not self.names:
            raise ValueError("at least one special token is required")
        seen: set[str] = set()
        for name in self.names:
            if not is_valid_special_name(name):
                raise ValueError(f"invalid special token name: {name!r}")
            if name in seen:
                raise ValueError(f"duplicate special token: {name!r}")
            seen.add(name)
        # Every special must be findable by a left-to-right scan: no special may
        # be a substring of another, or the longer one could be split.
        for a in self.names:
            for b in self.names:
                if a != b and a in b:
                    raise ValueError(f"special token {a!r} is a substring of {b!r}")

    def __len__(self) -> int:
        return len(self.names)

    def id_of(self, name: str) -> int:
        try:
            return self.names.index(name)
        except ValueError:
            raise KeyError(f"unknown special token: {name!r}") from None

    def name_of(self, token_id: int) -> str:
        if not 0 <= token_id < len(self.names):
            raise KeyError(f"id {token_id} is not a special token")
        return self.names[token_id]

    def ids(self) -> dict[str, int]:
        return {name: i for i, name in enumerate(self.names)}
