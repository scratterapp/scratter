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
rule, so they aren't checked. Comments, string and character literals
(raw strings included) are blanked out first, so a directive written inside
one doesn't count, and a comment that spans lines inside a directive joins
them, as the compiler does.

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
SOURCE_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".c", ".cc", ".cpp", ".cxx", ".inl", ".ipp", ".mm"}

# Macros that name an operating system. Compiler macros (_MSC_VER, __GNUC__,
# __clang__) and CPU ones (__x86_64__, _M_X64, __aarch64__) aren't here.
OS_MACROS = (
    "_WIN32", "_WIN64", "WIN32", "WIN64", "__WIN32__", "__WIN32", "__WIN64__",
    "_WIN32_WINNT", "WINVER", "WINAPI_FAMILY", "_WINDOWS", "__WINDOWS__", "__CYGWIN__",
    "__MINGW32__", "__MINGW64__", "__linux__", "__linux", "__gnu_linux__",
    "__unix__", "__unix", "__APPLE__", "__MACH__", "__FreeBSD__", "__NetBSD__",
    "__OpenBSD__", "__DragonFly__", "__ANDROID__", "__sun", "__HAIKU__",
    "__EMSCRIPTEN__", "__Fuchsia__",
)
OS_MACRO = re.compile(r"\b(?:" + "|".join(map(re.escape, OS_MACROS)) + r"|TARGET_OS_\w+)\b")
CONDITIONAL = re.compile(r"^\s*#\s*(?:if|ifdef|ifndef|elif|elifdef|elifndef)\b(.*)$")
RAW_STRING_START = re.compile(r'(?:u8|[LuU])?R"([^()\\\s]{0,16})\(')

# The commit-message patterns are put together from pieces so that the text
# they look for never appears in this file, its tests or the repo's history.
# CLAUDE.md is the repo's own file, not an AI, so it doesn't count.
AI_NAMES = r"\b(?:claude(?!\.md)|anthropic|openai|chatgpt|gpt-\d|copilot|gemini|codex)\b"
COAUTHOR = re.compile(r"^\s*co-" + r"authored-by:.*" + AI_NAMES, re.IGNORECASE)
# Only a few marks and at most one word between "with" or "by" and the name, as
# in "with [Name](link)" or "by GitHub Name", so that a line that mentions a
# name later on doesn't count.
GENERATED = re.compile(r"\bgener" + r"ated (?:with|by)\W{0,4}(?:\w+\W{1,3})?" + AI_NAMES,
                       re.IGNORECASE)
SESSION_LINK = re.compile(r"\bclaude" + r"\.ai/", re.IGNORECASE)


def blank_comments_and_literals(text: str) -> str:
    """Returns the text with comments and the insides of literals turned into spaces.

    Every newline stays where it was, so line numbers don't change. A newline
    inside a block comment gets a backslash in front of it, so that a directive
    the comment spans reads as one line, as it does to the compiler.
    """
    out = []
    i = 0
    n = len(text)

    def blank(chunk: str, newline: str = "\n") -> str:
        return "".join(newline if c == "\n" else " " for c in chunk)

    while i < n:
        c = text[i]
        if text.startswith("//", i):
            # A line comment ends at a newline that no backslash continues.
            end = i
            while True:
                end = text.find("\n", end)
                if end == -1 or text[end - 1] != "\\":
                    break
                end += 1
            end = n if end == -1 else end
            out.append(blank(text[i:end]))
            i = end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end == -1 else end + 2
            out.append(blank(text[i:end], "\\\n"))
            i = end
        elif c in "uLUR" and (i == 0 or not _is_identifier_char(text[i - 1])) \
                and (raw := RAW_STRING_START.match(text, i)):
            # R"delim( ... )delim": no escapes inside, ends at the first )delim".
            delim = raw.group(1)
            close = text.find(")" + delim + '"', raw.end())
            end = n if close == -1 else close + len(delim) + 2
            out.append(blank(text[i:end]))
            i = end
        elif c == '"' or (c == "'" and not _is_digit_separator(text, i)):
            # An ordinary string or character literal, with backslash escapes.
            end = i + 1
            while end < n and text[end] != c and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            end = min(end + 1, n)
            out.append(blank(text[i:end]))
            i = end
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _is_identifier_char(c: str) -> bool:
    return c.isalnum() or c == "_"


def _is_digit_separator(text: str, i: int) -> bool:
    """Whether the quote at i is inside a number, as in 1'000'000 or 0xFF'FF."""
    start = i
    while start > 0 and (_is_identifier_char(text[start - 1]) or text[start - 1] in ".'"):
        start -= 1
    return start < i and text[start].isdigit()


def os_conditionals_in(text: str) -> list[tuple[int, str]]:
    """Returns (line number, line) for each conditional in the text that tests an OS macro."""
    found = []
    source = text.splitlines()
    lines = blank_comments_and_literals(text).splitlines()
    i = 0
    while i < len(lines):
        number = i + 1
        line = lines[i]
        # A directive can go on over several lines with a backslash.
        while line.endswith("\\") and i + 1 < len(lines):
            i += 1
            line = line[:-1] + lines[i]
        i += 1
        match = CONDITIONAL.match(line)
        if match and OS_MACRO.search(match.group(1)):
            found.append((number, source[number - 1].strip()))
    return found


def check_os_conditionals(root: Path) -> list[str]:
    problems = []
    for folder in SHARED_DIRS:
        if not (root / folder).is_dir():
            # A renamed folder would otherwise drop out of the check unseen.
            problems.append(f"{folder}: missing; update SHARED_DIRS and CLAUDE.md")
            continue
        for path in sorted((root / folder).rglob("*")):
            if path.suffix.lower() not in SOURCE_SUFFIXES or not path.is_file():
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


def commit_messages(base: str, head: str, repo: Path = REPO) -> list[tuple[str, str]]:
    """Returns (hash, message) for each commit in base..head. git's errors go to stderr."""
    out = subprocess.run(
        ["git", "-C", str(repo), "log", "--format=%H%x00%B%x00", f"{base}..{head}"],
        check=True, stdout=subprocess.PIPE, encoding="utf-8", errors="replace",
    ).stdout
    parts = out.split("\0")
    return [(parts[i].strip(), parts[i + 1]) for i in range(0, len(parts) - 1, 2)]


def check_commits(base: str, head: str, repo: Path = REPO) -> list[str]:
    problems = []
    for sha, message in commit_messages(base, head, repo):
        for line in attribution_in(message):
            problems.append(f"commit {sha[:12]}: AI attribution in the message: {line}")
    return problems


def main(argv: list[str]) -> int:
    if argv[:1] == ["os-conditionals"] and len(argv) == 1:
        problems = check_os_conditionals(REPO)
        what = "OS conditionals outside src/pal/"
    elif argv[:1] == ["commits"] and len(argv) == 3:
        try:
            problems = check_commits(argv[1], argv[2])
        except subprocess.CalledProcessError:
            print("git log failed; see above", file=sys.stderr)
            return 2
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
