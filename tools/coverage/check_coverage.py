#!/usr/bin/env python3
"""Fails if too few of the C++ lines a change adds under src/ ran in the tests.

    tools/coverage/check_coverage.py --base origin/main
        [--build build/linux-coverage] [--gcov "llvm-cov gcov"] [--min 80]

Build with the linux-coverage preset and run ctest first. This then:

  1. lists the lines `git diff BASE...HEAD` adds or changes in C++ files
     under src/;
  2. runs gcov on every .gcno file in the build (a translation unit no test
     ran counts as never run) and merges the counts, so a line in a header
     counts as run if any translation unit ran it;
  3. prints, file by file, which changed lines no test ran, and fails when
     fewer than --min percent of the changed lines that compile to code ran.

Only changed lines count, so old untested code doesn't block new work. Lines
that are comments, declarations or #if'd out aren't code and don't count.

A changed .cpp file this build doesn't compile at all has no counts. It must
match an entry in NOT_BUILT_HERE, with the reason, or the check fails: that's
how Windows-only and CEF-only code is left out.

A file listed in UNREACHABLE_STUBS isn't counted either, even though this
build compiles it: it's a stub whose lines no code can reach, so no test can
run them.

A single line CI can't reach (no sound card, no PipeWire session) is skipped by
ending it with `// coverage: <reason>`. It marks that line only, and a changed
line with the marker and no reason fails the check. The check prints what it
skipped. Put the marker on the line listed as never run, and run clang-format
afterwards: if the line gets too long it can wrap the statement, leaving the
marker on only one of the pieces, or push the end of the reason onto the next
line, so keep the reason short.

The --gcov tool must match the compiler: `llvm-cov gcov` (or llvm-cov-20 gcov)
for Clang, `gcov` for GCC. Linux only. Needs Python 3, git and gcov. Exits 0
when the changed lines are covered enough, 1 when not.
"""

import argparse
import re
import shlex
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CPP_SUFFIXES = (".cpp", ".hpp", ".h", ".cc")

# Folders and files under src/ the linux-coverage build doesn't compile, and why.
NOT_BUILT_HERE = {
    "src/pal/win32/": "Windows-only; the Windows CI job builds and tests it",
    "src/daemon/cef_host/": "needs CEF, which the coverage build doesn't download",
    "src/pal/linux/cef_main_args.cpp": "needs CEF, which the coverage build doesn't download",
    "src/pal/linux/qt_web_view.cpp": "needs QtWebEngine 6.7 (#426), newer than CI's Ubuntu 24.04 has; "
    "only a local build with AM_WITH_QTWEBENGINE tests it",
    "src/daemon/browser_host/web_view_host.cpp": "Windows-only (the WebView2 host, #200); the "
    "Windows CI job builds it",
}

# Files this build compiles whose lines no code can reach, and why. Only for a
# stub whose factory always fails, so no object exists to run the rest; keep
# it to the lines the linker needs. Take a file out as soon as it does
# something real.
UNREACHABLE_STUBS = {
    "src/pal/linux/web_view_none.cpp":
        "Linux has no web view: WebView::create() always fails, so its destructor and moves never run",
    "src/pal/linux/daemon_launch_none.cpp":
        "Linux can't start the daemon yet (#407): launch_daemon() always fails, so LaunchedDaemon's members never run",
    "src/pal/linux/loopback_listener_none.cpp":
        "Linux can't listen on 127.0.0.1 without CEF yet (#289): LoopbackListener::open() always fails, so no other member ever runs",
}

HUNK = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")
GCOV_LINE = re.compile(r"^\s*([^:]+):\s*(\d+):")
# Strings, chars and /* */ comments are matched so a // inside one isn't taken
# for a comment. A char is one character or escape, so 1'000'000 isn't one.
TOKEN = re.compile(r""""(?:\\.|[^"\\])*"|'(?:\\[^']+|[^'\\])'|/\*.*?\*/|//(.*)""")
MARKER = re.compile(r"\s*coverage:[\s:;,.\-]*(.*)")


def changed_lines(base: str) -> dict[str, set[int]]:
    """Repo-relative path -> the line numbers the diff adds or changes."""
    diff = subprocess.run(
        ["git", "diff", "-U0", "--no-color", "--no-ext-diff", f"{base}...HEAD", "--", "src"],
        cwd=REPO, capture_output=True, text=True, check=True).stdout
    lines: dict[str, set[int]] = {}
    path = None
    for line in diff.splitlines():
        if line.startswith("+++ "):
            name = line[4:]
            path = name[2:] if name.startswith("b/") and name.endswith(CPP_SUFFIXES) else None
        elif path and (hunk := HUNK.match(line)):
            start, count = int(hunk.group(1)), int(hunk.group(2) or "1")
            lines.setdefault(path, set()).update(range(start, start + count))
    return {path: numbers for path, numbers in lines.items() if numbers}


def marker_reason(line: str) -> str | None:
    """The reason of the line's `// coverage:` comment ("" if it gives none), or None."""
    for token in TOKEN.finditer(line):
        if token.group(1) is not None:
            marker = MARKER.match(token.group(1))
            return marker.group(1).strip() if marker else None
    return None


def markers(path: str, numbers: set[int]) -> dict[int, str]:
    """Line number -> reason, for the changed lines of a file that carry the marker."""
    file = REPO / path
    if not file.is_file():
        return {}
    text = file.read_text(encoding="utf-8", errors="replace").split("\n")
    found = {number: marker_reason(text[number - 1].rstrip("\r"))
             for number in sorted(numbers) if number <= len(text)}
    return {number: why for number, why in found.items() if why is not None}


def parse_gcov(text: str, counts: dict[str, dict[int, bool]]) -> None:
    """Adds gcov's text output to counts: path -> line -> whether it ran."""
    current = None
    for line in text.splitlines():
        match = GCOV_LINE.match(line)
        if not match:
            continue
        count, number = match.group(1).strip(), int(match.group(2))
        if number == 0:
            if line.split(":", 3)[2] == "Source":
                current = counts.setdefault(str(Path(line.split(":", 3)[3]).resolve()), {})
            continue
        if current is None or count == "-":
            continue
        ran = count.rstrip("*").isdigit() and int(count.rstrip("*")) > 0
        current[number] = current.get(number, False) or ran


def reason_not_counted(path: str, built: bool) -> str | None:
    """Why a changed file's lines don't count, or None when they do."""
    if path in UNREACHABLE_STUBS:
        return UNREACHABLE_STUBS[path]
    if built:
        return None
    return next((why for folder, why in NOT_BUILT_HERE.items() if path.startswith(folder)), None)


def line_counts(build: Path, gcov: list[str]) -> dict[str, dict[int, bool]]:
    notes = sorted(str(path) for path in build.rglob("*.gcno"))
    if not notes:
        sys.exit(f"no .gcno files under {build}; build with the linux-coverage preset first")
    counts: dict[str, dict[int, bool]] = {}
    # A few hundred at a time keeps the command line short.
    for start in range(0, len(notes), 200):
        result = subprocess.run([*gcov, "-t", *notes[start:start + 200]],
                                cwd=build, capture_output=True, text=True)
        if result.returncode != 0 and not result.stdout:
            sys.exit(f"{' '.join(gcov)} failed:\n{result.stderr}")
        parse_gcov(result.stdout, counts)
    return counts


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--base", required=True, help="what the change is compared with, e.g. origin/main")
    parser.add_argument("--build", type=Path, default=REPO / "build/linux-coverage",
                        help="the linux-coverage build, after ctest (default build/linux-coverage)")
    parser.add_argument("--gcov", default="llvm-cov gcov",
                        help='the gcov that matches the compiler (default "llvm-cov gcov")')
    parser.add_argument("--min", type=float, default=80.0,
                        help="the lowest share of changed lines that must have run, in percent")
    args = parser.parse_args()

    changed = changed_lines(args.base)
    counts = line_counts(args.build, shlex.split(args.gcov))

    total = ran_total = skipped = 0
    problems = 0
    for path, numbers in sorted(changed.items()):
        marked = markers(path, numbers)
        for number, why in marked.items():
            if not why:
                print(f"{path}:{number}: `// coverage:` without a reason")
                problems += 1
        lines = counts.get(str((REPO / path).resolve()))
        reason = reason_not_counted(path, built=lines is not None)
        if reason:
            print(f"{path}: not counted ({reason})")
            continue
        if lines is None:
            if path.endswith((".cpp", ".cc")) and (REPO / path).exists():
                print(f"{path}: this build doesn't compile it; add its folder to NOT_BUILT_HERE "
                      f"in tools/coverage/check_coverage.py with the reason")
                problems += 1
            continue
        code = sorted(number for number in numbers if number in lines)
        for number in code:
            if marked.get(number):
                print(f"{path}:{number}: skipped ({marked[number]})")
                skipped += 1
        code = [number for number in code if not marked.get(number)]
        missed = [number for number in code if not lines[number]]
        total += len(code)
        ran_total += len(code) - len(missed)
        if code:
            print(f"{path}: {len(code) - len(missed)} of {len(code)} changed lines ran"
                  + (f"; never ran: {', '.join(map(str, missed))}" if missed else ""))

    if skipped:
        print(f"skipped {skipped} changed line{'' if skipped == 1 else 's'} marked // coverage:")
    if total == 0:
        print("no changed line compiles to code this build runs")
        share = 100.0
    else:
        share = 100.0 * ran_total / total
        print(f"{ran_total} of {total} changed lines ran in the tests: {share:.1f}% "
              f"(at least {args.min:.0f}% needed)")
    ok = share >= args.min and problems == 0
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
