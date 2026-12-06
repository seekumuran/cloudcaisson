"""bb_lm.tokenizer — standalone byte-level BPE tokenizer (stdlib only).

    from bb_lm.tokenizer import TrainerConfig, train, save, load
    tok = train(documents, TrainerConfig(vocab_size=32_000))
    save(tok, "blackbox.bbtok")
    ids = load("blackbox.bbtok").encode("hello")
"""

from .bpe import NUM_BYTE_TOKENS, StreamDecoder, Tokenizer
from .chat import (
    AssistantTurn,
    Message,
    ToolCall,
    ToolCallParseError,
    encode_chat,
    encode_message,
    encode_tool_call,
    parse_assistant,
)
from .normalization import NormalizationForm, normalize
from .pretokenize import pretokenize
from .serialization import TokenizerFormatError, from_bytes, load, save, to_bytes
from .special_tokens import NUM_SPECIAL_SLOTS, SpecialTokens, default_special_tokens
from .trainer import (
    DEFAULT_VOCAB_SIZE,
    TrainerConfig,
    TrainingStats,
    count_chunks,
    iter_text_files,
    learn_merges,
    train,
)

__all__ = [
    "AssistantTurn", "DEFAULT_VOCAB_SIZE", "Message", "NUM_BYTE_TOKENS", "NUM_SPECIAL_SLOTS",
    "NormalizationForm", "SpecialTokens", "StreamDecoder", "Tokenizer", "TokenizerFormatError",
    "ToolCall", "ToolCallParseError", "TrainerConfig", "TrainingStats", "count_chunks",
    "default_special_tokens", "encode_chat", "encode_message", "encode_tool_call", "from_bytes",
    "iter_text_files", "learn_merges", "load", "normalize", "parse_assistant", "pretokenize",
    "save", "to_bytes", "train",
]
