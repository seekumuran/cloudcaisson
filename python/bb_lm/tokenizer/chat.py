"""Chat template and tool-call framing on top of the special tokens.

Rendered layout (``⟨x⟩`` = a single special-token id, everything else is
ordinary BPE text)::

    ⟨begin_of_text⟩
    ⟨system⟩ You are ... ⟨tools⟩ [json tool schemas] ⟨/tools⟩ ⟨end_of_turn⟩
    ⟨user⟩ What is the balance of account 42? ⟨end_of_turn⟩
    ⟨assistant⟩ Let me check.
        ⟨tool_call⟩ get_balance ⟨tool_sep⟩ {"account":42} ⟨/tool_call⟩ ⟨end_of_turn⟩
    ⟨tool⟩ ⟨tool_result⟩ get_balance ⟨tool_sep⟩ {"balance":"10.00"} ⟨/tool_result⟩ ⟨end_of_turn⟩
    ⟨assistant⟩ ...

Security property: every piece of message text (content, tool names,
arguments, results) is encoded with special spellings treated as plain text.
A user who types ``<|tool_call|>`` gets byte tokens, never id 8, so the model
only ever sees structural tokens that this module placed itself, and
``parse_assistant`` only ever acts on real special ids.

Tool arguments are rendered as canonical JSON (sorted keys, no whitespace,
UTF-8), so the same call always produces the same ids.
"""

from __future__ import annotations

from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
import json
import re

from . import special_tokens as st
from .bpe import Tokenizer

ROLES = {"system": st.SYSTEM, "user": st.USER, "assistant": st.ASSISTANT, "tool": st.TOOL}
_TOOL_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_.\-]{0,63}")


class ToolCallParseError(ValueError):
    """Model output violates the tool-call grammar."""


def validate_tool_name(name: str) -> str:
    if not isinstance(name, str) or _TOOL_NAME.fullmatch(name) is None:
        raise ValueError(f"invalid tool name {name!r}: need [A-Za-z_][A-Za-z0-9_.-]{{0,63}}")
    return name


def canonical_json(value: object) -> str:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"), sort_keys=True, allow_nan=False)


@dataclass(frozen=True)
class ToolCall:
    name: str
    arguments: Mapping[str, object] = field(default_factory=dict)

    def __post_init__(self) -> None:
        validate_tool_name(self.name)
        if not isinstance(self.arguments, Mapping):
            raise TypeError("tool-call arguments must be a JSON object (mapping)")
        canonical_json(dict(self.arguments))  # must be JSON-serializable


@dataclass(frozen=True)
class Message:
    role: str
    content: str = ""
    tool_calls: tuple[ToolCall, ...] = ()
    name: str | None = None  # tool name; required for role "tool"

    def __post_init__(self) -> None:
        if self.role not in ROLES:
            raise ValueError(f"unknown role {self.role!r}")
        if not isinstance(self.content, str):
            raise TypeError("content must be str")
        object.__setattr__(self, "tool_calls", tuple(self.tool_calls))
        if self.tool_calls and self.role != "assistant":
            raise ValueError("only assistant messages carry tool calls")
        if self.role == "tool":
            if self.name is None:
                raise ValueError("tool messages need the name of the tool that produced them")
            validate_tool_name(self.name)
        elif self.name is not None:
            raise ValueError("name is only valid on tool messages")


def _text(tok: Tokenizer, text: str) -> list[int]:
    # disallowed_special=() -> every special spelling is plain text.
    return tok.encode(text, allowed_special=(), disallowed_special=())


def encode_tool_call(tok: Tokenizer, call: ToolCall) -> list[int]:
    return [
        tok.special_id(st.TOOL_CALL),
        *_text(tok, call.name),
        tok.special_id(st.TOOL_SEP),
        *_text(tok, canonical_json(dict(call.arguments))),
        tok.special_id(st.TOOL_CALL_END),
    ]


def encode_message(tok: Tokenizer, message: Message, *, tools: Sequence[Mapping] | None = None) -> list[int]:
    ids = [tok.special_id(ROLES[message.role])]
    if message.role == "tool":
        assert message.name is not None
        ids += [tok.special_id(st.TOOL_RESULT), *_text(tok, message.name), tok.special_id(st.TOOL_SEP)]
        ids += _text(tok, message.content)
        ids.append(tok.special_id(st.TOOL_RESULT_END))
    else:
        ids += _text(tok, message.content)
        if tools is not None:
            ids += [tok.special_id(st.TOOLS), *_text(tok, canonical_json(list(tools))), tok.special_id(st.TOOLS_END)]
        for call in message.tool_calls:
            ids += encode_tool_call(tok, call)
    ids.append(tok.special_id(st.END_OF_TURN))
    return ids


def encode_chat(
    tok: Tokenizer,
    messages: Iterable[Message],
    *,
    tools: Sequence[Mapping] | None = None,
    add_bos: bool = True,
    add_generation_prompt: bool = False,
) -> list[int]:
    """Render a conversation. ``tools`` (JSON schemas) go in the system message,
    which is created empty if the conversation does not start with one."""
    msgs = list(messages)
    if tools is not None:
        for tool in tools:
            if not isinstance(tool, Mapping):
                raise TypeError("each tool schema must be a JSON object")
            validate_tool_name(tool.get("name"))  # type: ignore[arg-type]
        if not msgs or msgs[0].role != "system":
            msgs.insert(0, Message("system"))
    ids: list[int] = [tok.special_id(st.BOS)] if add_bos else []
    for i, message in enumerate(msgs):
        ids += encode_message(tok, message, tools=tools if (i == 0 and tools is not None) else None)
    if add_generation_prompt:
        ids.append(tok.special_id(st.ASSISTANT))
    return ids


@dataclass(frozen=True)
class AssistantTurn:
    content: str
    tool_calls: tuple[ToolCall, ...]
    finished: bool  # saw <|end_of_turn|> or <|end_of_text|>


def parse_assistant(tok: Tokenizer, ids: Iterable[int], *, require_end: bool = False) -> AssistantTurn:
    """Parse generated ids following an ``<|assistant|>`` header.

    Text outside tool calls becomes ``content``. Parsing stops at the first
    ``<|end_of_turn|>``/``<|end_of_text|>``; any other special token outside the
    tool-call grammar, a malformed or unterminated call, a bad tool name or
    non-object JSON arguments raises :class:`ToolCallParseError`.
    """
    sid = tok.special_id
    tool_call, tool_sep, tool_call_end = sid(st.TOOL_CALL), sid(st.TOOL_SEP), sid(st.TOOL_CALL_END)
    terminators = {sid(st.END_OF_TURN), sid(st.EOS)}

    content: list[int] = []
    calls: list[ToolCall] = []
    state = "text"  # text | name | args
    name_ids: list[int] = []
    arg_ids: list[int] = []
    finished = False

    for pos, token_id in enumerate(ids):
        if not 0 <= token_id < tok.vocab_size:
            raise ToolCallParseError(f"token id {token_id} at {pos} outside vocabulary")
        if not tok.is_special(token_id):
            {"text": content, "name": name_ids, "args": arg_ids}[state].append(token_id)
            continue
        if token_id in terminators:
            if state != "text":
                raise ToolCallParseError(f"turn ended inside an unterminated tool call at {pos}")
            finished = True
            break
        if token_id == tool_call and state == "text":
            state = "name"
            name_ids, arg_ids = [], []
        elif token_id == tool_sep and state == "name":
            state = "args"
        elif token_id == tool_call_end and state == "args":
            calls.append(_build_call(tok, name_ids, arg_ids, pos))
            state = "text"
        else:
            raise ToolCallParseError(
                f"unexpected {tok.special_tokens.name_of(token_id)} at {pos} (state: {state})"
            )

    if state != "text":
        raise ToolCallParseError("output ends inside an unterminated tool call")
    if require_end and not finished:
        raise ToolCallParseError("output has no <|end_of_turn|>")
    return AssistantTurn(tok.decode(content), tuple(calls), finished)


def _build_call(tok: Tokenizer, name_ids: list[int], arg_ids: list[int], pos: int) -> ToolCall:
    try:
        name = tok.decode(name_ids, errors="strict")
        raw_args = tok.decode(arg_ids, errors="strict")
    except UnicodeDecodeError as exc:
        raise ToolCallParseError(f"tool call ending at {pos} is not valid UTF-8") from exc
    try:
        validate_tool_name(name)
    except ValueError as exc:
        raise ToolCallParseError(str(exc)) from exc
    try:
        args = json.loads(raw_args)
    except json.JSONDecodeError as exc:
        raise ToolCallParseError(f"arguments of {name!r} are not valid JSON: {exc}") from exc
    if not isinstance(args, dict):
        raise ToolCallParseError(f"arguments of {name!r} must be a JSON object")
    return ToolCall(name, args)
