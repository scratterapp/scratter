#!/usr/bin/env python3
"""Checks two CLAUDE.md rules that otherwise rest on people and agents remembering them.

    tools/check_rules/check_rules.py os-conditionals
    tools/check_rules/check_rules.py commits BASE HEAD

os-conditionals: no OS checks in preprocessor conditionals outside src/pal/.
It reads the C and C++ files under the folders CLAUDE.md names (src/daemon,
src/client, src/common, src/net and tools) and fails on any #if, #ifdef,
#ifndef or #elif line that tests an OS macro such as _WIN32 or __linux__.
Architecture and compiler checks (__x86_64__, _MSC_VER, __ARM_FEATURE_*)
stay allowed, as in src/common/crc32c.hpp. tests/ and bench/ aren't in the
rule, so they aren't checked.

commits: no AI attribution in the commit messages from BASE to HEAD (the
commits in HEAD that BASE doesn't have): no co-author trailer naming an AI,
no line saying an AI tool generated it, no link to a Claude session. CI
passes the pull request's base and head, or on a push the commit before and
after it.

Exits 0 when clean and 1 with one line per problem otherwise. Needs Python 3
and git, nothing else. Run the tests with
    python3 tools/check_rules/test_check_rules.py
"""

import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]

# The folders CLAUDE.md's rule names, relative to the repo root.
SHARED_DIRS = ("src/daemon", "src/client", "src/common", "src/net", "tools")
SOURCE_SUFFIXES = {".h", ".hpp", ".c", ".cc", ".cpp", ".cxx", ".inl", ".ipp", ".mm"}

# Macros that name an operating system. Compiler macros (_MSC_VER, __GNUC__,
# __clang__) and CPU ones (__x86_64__, _M_X64, __aarch64__) aren't here.
OS_MACROS = (
    "_WIN32", "_WIN64", "WIN32", "_WINDOWS", "__WINDOWS__", "__CYGWIN__",
    "__MINGW32__", "__MINGW64__", "__linux__", "__linux", "__gnu_linux__",
    "__unix__", "__unix", "__APPLE__", "__MACH__", "__FreeBSD__", "__NetBSD__",
    "__OpenBSD__", "__DragonFly__", "__ANDROID__", "__sun", "__HAIKU__",
    "__EMSCRIPTEN__", "__Fuchsia__",
)
OS_MACRO = re.compile(r"\b(?:" + "|".join(map(re.escape, OS_MACROS)) + r"|TARGET_OS_\w+)\b")
CONDITIONAL = re.compile(r"^\s*#\s*(?:if|ifdef|ifndef|elif|elifdef|elifndef)\b(.*)$")
COMMENT = re.compile(r"//.*$|/\*.*?\*/")

# The commit-message patterns are put together from pieces so that the text
# they look for never appears in this file, its tests or the repo's history.
AI_NAMES = r"(?:claude|anthropic|openai|chatgpt|gpt-\d|copilot|gemini|codex|devin)"
COAUTHOR = re.compile(r"^\s*co-" + r"authored-by:.*" + AI_NAMES, re.IGNORECASE | re.MULTILINE)
GENERATED = re.compile(r"\bgener" + r"ated (?:with|by)\b.*" + AI_NAMES, re.IGNORECASE)
SESSION_LINK = re.compile(r"\bclaude" + r"\.ai/", re.IGNORECASE)


def os_conditionals_in(text: str) -> list[tuple[int, str]]:
    """Returns (line number, line) for each conditional in the text that tests an OS macro."""
    found = []
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        number = i + 1
        line = lines[i]
        # A directive can go on over several lines with a backslash.
        while line.endswith("\\") and i + 1 < len(lines):
            i += 1
            line = line[:-1] + " " + lines[i]
        i += 1
        match = CONDITIONAL.match(line)
        if match and OS_MACRO.search(COMMENT.sub("", match.group(1))):
            found.append((number, line.strip()))
    return found


def check_os_conditionals(root: Path) -> list[str]:
    problems = []
    for folder in SHARED_DIRS:
        for path in sorted((root / folder).rglob("*")):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for number, line in os_conditionals_in(text):
                where = path.relative_to(root).as_posix()
                problems.append(f"{where}:{number}: OS check outside src/pal/: {line}")
    return problems


def attribution_in(message: str) -> list[str]:
    """Returns the lines of a commit message that attribute it to an AI."""
    found = []
    for line in message.splitlines():
        if COAUTHOR.search(line) or GENERATED.search(line) or SESSION_LINK.search(line):
            found.append(line.strip())
    return found


def commit_messages(base: str, head: str) -> list[tuple[str, str]]:
    """Returns (hash, message) for each commit in base..head."""
    out = subprocess.run(
        ["git", "-C", str(REPO), "log", "--format=%H%x00%B%x00", f"{base}..{head}"],
        check=True, capture_output=True, text=True,
    ).stdout
    parts = out.split("\0")
    return [(parts[i].strip(), parts[i + 1]) for i in range(0, len(parts) - 1, 2)]


def check_commits(base: str, head: str) -> list[str]:
    problems = []
    for sha, message in commit_messages(base, head):
        for line in attribution_in(message):
            problems.append(f"commit {sha[:12]}: AI attribution in the message: {line}")
    return problems


def main(argv: list[str]) -> int:
    if argv[:1] == ["os-conditionals"] and len(argv) == 1:
        problems = check_os_conditionals(REPO)
        what = "OS conditionals outside src/pal/"
    elif argv[:1] == ["commits"] and len(argv) == 3:
        problems = check_commits(argv[1], argv[2])
        what = f"AI attribution in commits {argv[1][:12]}..{argv[2][:12]}"
    else:
        print(__doc__, file=sys.stderr)
        return 2
    for problem in problems:
        print(problem)
    print(f"{what}: {len(problems)} found")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
