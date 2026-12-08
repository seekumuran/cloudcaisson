# CloudCaisson — Engineering Rules for Claude Code
1. ZERO STUBS: Never write `// TODO`, `not implemented`, or mock returns. Every function must be complete.
2. STRICT C++20/23: Compile with `-std=c++20 -Wall -Wextra -Werror -pedantic`. Zero warnings permitted.
3. SANITIZERS ON: Every test target must pass under `-fsanitize=address,undefined` (and `-fsanitize=thread` for concurrency modules).
4. VERIFY BEFORE DONE: Never finish a prompt until `cmake --build build -j` and `ctest --test-dir build --output-on-failure` pass 100%.
5. NO WRAPPERS: Do not wrap SQLite, RocksDB, gRPC, or HuggingFace Transformers. Implement raw byte layouts, framing, and math directly.
