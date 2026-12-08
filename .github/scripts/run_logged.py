"""Run a CI command, stream its output, and on failure publish the relevant log lines.

The full output always goes to the job log. When the command fails, the lines that explain
why (compiler errors and warnings with their context, failing test output, CMake errors) are
also emitted as GitHub `::error` annotations, chunked so each stays within the annotation size
limit. Annotations show up on the run summary page and through the public checks API, which
makes failures readable without downloading the raw log.

usage: python .github/scripts/run_logged.py <title> -- <command> [args...]
"""
import re
import subprocess
import sys

MAX_CHUNK_CHARS = 60_000
MAX_ANNOTATIONS = 9  # GitHub keeps 10 error annotations per step; leave one for the exit status.
CONTEXT_AFTER = 6

INTERESTING = re.compile(
    r"(error:|warning:|\berror\b C\d+|CMake Error|FAILED:|\*\*\*Failed|\(Failed\)|"
    r"\[  FAILED  \]|Failure|ERROR: (Address|Thread|Undefined|Leak)Sanitizer|"
    r"WARNING: ThreadSanitizer|runtime error:|Assertion|Expected|Which is|Value of|"
    r"undefined reference|ld(\.lld)?: error|Timeout|Exception)",
    re.IGNORECASE,
)


def escape(text):
    # Workflow-command escaping for annotation messages.
    return text.replace("%", "%25").replace("\r", "").replace("\n", "%0A")


def main():
    if "--" not in sys.argv:
        sys.exit("usage: run_logged.py <title> -- <command> [args...]")
    split = sys.argv.index("--")
    title = " ".join(sys.argv[1:split]) or "command"
    command = sys.argv[split + 1:]

    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, encoding="utf-8", errors="replace", bufsize=1)
    lines = []
    assert proc.stdout is not None
    for line in proc.stdout:
        sys.stdout.write(line)
        lines.append(line.rstrip("\n"))
    code = proc.wait()
    if code == 0:
        return 0

    # Keep each interesting line plus a few lines of context after it, de-duplicated, in order.
    keep = set()
    for i, line in enumerate(lines):
        if INTERESTING.search(line):
            keep.update(range(i, min(len(lines), i + CONTEXT_AFTER + 1)))
    selected = [lines[i] for i in sorted(keep)] or lines[-200:]

    chunks, current = [], ""
    for line in selected:
        piece = line[:2000] + "\n"
        if len(current) + len(piece) > MAX_CHUNK_CHARS:
            chunks.append(current)
            current = ""
        current += piece
    if current:
        chunks.append(current)

    for n, chunk in enumerate(chunks[:MAX_ANNOTATIONS], start=1):
        print(f"::error title={title} ({n}/{min(len(chunks), MAX_ANNOTATIONS)})::{escape(chunk)}", flush=True)
    return code


if __name__ == "__main__":
    sys.exit(main())
