"""Run a CI command, stream its output, and on failure publish the relevant log lines.

The full output always goes to the job log. When the command fails, the lines that explain
why are also emitted as GitHub `::error` annotations, which show up on the run summary page and
through the public checks API, so failures are readable without downloading the raw log.

GitHub truncates each annotation to a few KB and keeps about ten per step, so the report is
dense: echoed compiler command lines are dropped, every compiler diagnostic appears once (a
header warning is reported by every translation unit that includes it), and the result is
packed into small chunks. Test failures keep a few lines of context instead.

usage: python .github/scripts/run_logged.py <title> -- <command> [args...]
"""
import os
import re
import subprocess
import sys

CHUNK_CHARS = 3500
MAX_ANNOTATIONS = 9  # GitHub keeps 10 error annotations per step; one is the exit status.
CONTEXT_AFTER = 6
MAX_LINE = 400
SANITIZER_MAX = 60  # lines kept from one sanitizer report (up to its SUMMARY line)

DIAGNOSTIC = re.compile(r"^(?P<loc>[^\s:][^:]*:\d+(?::\d+)?): (?:fatal )?(?P<kind>error|warning): ")
CONTEXT = re.compile(r": In (?:member )?function |: In instantiation of |: In lambda function|: required from ")
LINKER = re.compile(r"undefined reference to|ld(\.lld)?: error|ld: error|error: linker command failed|"
                    r"collect2: error|multiple definition of|cannot find -l|^ld: |"
                    r"Undefined symbols for architecture|duplicate symbol|referenced from:|^FAILED: ")
# Apple ld lists the symbols on the lines after "Undefined symbols" / "duplicate symbol".
LINKER_DETAIL = re.compile(r"^\s+(\"|_|\S+\.o|.*\.a\()")
CTEST_NOISE = re.compile(r"^\s*Start\s+\d+: |^\s*\d+/\d+ Test\s+#\d+: .*Passed|^Running main\(\) from |"
                         r"^Note: Google Test filter|^\[(==========|----------)\]|^\s*$")
COMMAND = re.compile(r"(^|\s)-c\s+\S+\.(?:cpp|cc|c)\b.*-o\s|(^|\s)-o\s+\S+\.o(bj)?\s.*\s-c\s")
TEST_EVENT = re.compile(
    r"(CMake Error|\[  FAILED  \]|\*\*\*Failed|\(Failed\)|\(Timeout\)|Failure$|Expected|Which is|Value of|"
    r"Actual:|ERROR: (Address|Thread|Undefined|Leak)Sanitizer|WARNING: ThreadSanitizer|runtime error:|"
    r"Traceback|AssertionError|Error:|undefined reference|ld(\.lld)?: error|SUMMARY:)")
SANITIZER_REPORT = re.compile(r"(ERROR|WARNING): (Address|Thread|Leak)Sanitizer")
ROOT_PREFIX = re.compile(r"^(?:/home/runner/work|/Users/runner/work|[A-Za-z]:[\\/]a)[\\/][^\\/]+[\\/][^\\/]+[\\/]")


def escape(text):
    return text.replace("%", "%25").replace("\r", "").replace("\n", "%0A")


def shorten(line):
    return ROOT_PREFIX.sub("", line)[:MAX_LINE]


def compiler_report(lines):
    """Distinct diagnostics, each preceded by its function context line, in first-seen order."""
    seen, out = set(), []
    context = None
    detail_budget = 0
    for line in lines:
        if detail_budget and LINKER_DETAIL.match(line):
            detail_budget -= 1
            text = shorten(line)
            if text not in seen:
                seen.add(text)
                out.append(text)
            continue
        detail_budget = 0
        if COMMAND.search(line):
            continue
        if CONTEXT.search(line):
            context = shorten(line)
            continue
        m = DIAGNOSTIC.match(shorten(line))
        if m or LINKER.search(line):
            if LINKER.search(line):
                detail_budget = 8
            text = shorten(line)
            if text not in seen:
                seen.add(text)
                if context and context not in seen:
                    out.append(context)
                    seen.add(context)
                out.append(text)
            context = None
    return out


def test_report(lines):
    lines = [l for l in lines if not CTEST_NOISE.search(l)]
    keep = set()
    for i, line in enumerate(lines):
        if TEST_EVENT.search(line) and not COMMAND.search(line):
            # The [ RUN ] line above names the test; keep it with the failure.
            run = next((j for j in range(i, max(-1, i - 40), -1) if "[ RUN      ]" in lines[j]), None)
            if run is not None:
                keep.add(run)
            end = i + CONTEXT_AFTER
            if SANITIZER_REPORT.search(line):
                # Keep the whole report: the frames that name our code sit below the runtime's.
                end = next((j for j in range(i, min(len(lines), i + SANITIZER_MAX))
                            if lines[j].startswith("SUMMARY:")), i + SANITIZER_MAX)
            keep.update(range(i, min(len(lines), end + 1)))
    return [shorten(lines[i]) for i in sorted(keep) if not COMMAND.search(lines[i])]


def main():
    # The Windows console code page cannot encode everything tests print; never let the logger
    # itself fail the step.
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if "--" not in sys.argv:
        sys.exit("usage: run_logged.py <title> -- <command> [args...]")
    split = sys.argv.index("--")
    title = " ".join(sys.argv[1:split]) or "command"
    command = sys.argv[split + 1:]

    # LC_ALL=C: GCC prints ASCII quotes instead of locale-dependent typographic ones.
    env = dict(os.environ, LC_ALL="C")
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, encoding="utf-8", errors="replace", bufsize=1, env=env)
    lines = []
    assert proc.stdout is not None
    for line in proc.stdout:
        sys.stdout.write(line)
        lines.append(line.rstrip("\n"))
    code = proc.wait()
    if code == 0:
        return 0

    selected = compiler_report(lines)
    if not selected:
        selected = test_report(lines) or [shorten(l) for l in lines[-60:]]

    chunks, current = [], ""
    for line in selected:
        piece = line + "\n"
        if current and len(current) + len(piece) > CHUNK_CHARS:
            chunks.append(current)
            current = ""
        current += piece
    if current:
        chunks.append(current)
    if len(chunks) > MAX_ANNOTATIONS:
        dropped = sum(c.count("\n") for c in chunks[MAX_ANNOTATIONS:])
        chunks = chunks[:MAX_ANNOTATIONS]
        chunks[-1] += f"... {dropped} more lines in the job log\n"
    for n, chunk in enumerate(chunks, start=1):
        print(f"::error title={title} ({n}/{len(chunks)})::{escape(chunk)}", flush=True)
    return code


if __name__ == "__main__":
    sys.exit(main())
