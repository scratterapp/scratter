#!/usr/bin/env python3
"""Checks the repo rules that would otherwise rest on people and agents remembering them.

    tools/check_rules/check_rules.py all
    tools/check_rules/check_rules.py os-conditionals | includes | layers | nolint | tests | tracked | secrets | conflict-markers | doc-paths | app-name | banned | proc-reads | cloexec | ci-workflows | client-platform-words | long-strings
    tools/check_rules/check_rules.py commits BASE HEAD
    tools/check_rules/check_rules.py commit-msg FILE
    tools/check_rules/check_rules.py pr BRANCH [--no-issue] < description
    tools/check_rules/check_rules.py clean-description < description

all runs every check of the files in the repo; ctest runs it too (the check_rules test),
so a local test run catches what CI's rules job would.

includes: shared code (the folders below, plus src/pal/interfaces) includes no
OS or audio-stack header, and am-ui's code (src/client, src/common, src/net)
includes no CEF header, so am-ui never links CEF.

layers: every #include "..." in src/, tools/ and bench/ reaches only the
folders LAYERS allows for the including file's folder. An include is found
the way the compiler finds it: next to the file first, then under the
include roots CMake sets (src/, src/pal/interfaces/, tools/, tests/). One
found nowhere in the repo (a CEF header, say) isn't ours, so it's skipped.
A new folder fails until it has a LAYERS line.

nolint: every NOLINT names the checks it turns off, and says why: text after
it on the same line, or a comment on the line above.

tests: every tests/test_*.cpp is named in tests/CMakeLists.txt, so it builds
and runs.

tracked: git tracks no credentials, tokens, keys, CEF binaries or Widevine
files (the CEF patches in third_party/cef-patches/ are allowed).

secrets: no file git tracks holds a signed JWT, such as a developer token, or
a private key, such as the MusicKit one. The line it prints leaves out the
secret, because CI's log would show it. A test puts its made-up ones together
from pieces or keeps them shorter than a real one. A Music-User-Token has no
fixed form, so this can't find one.

conflict-markers: no text file git tracks has a line a merge or rebase left
behind: "<<<<<<< ", "||||||| ", ">>>>>>> ", or "=======" alone. The compiler
catches those in C++, but nothing else does in Markdown, CMake, JS or YAML.
A Markdown heading underlined with exactly seven = counts too; use # instead.

text-encoding: every subprocess call in a Python file that asks for text says
which encoding. Without one, Windows reads another program's UTF-8 as cp1252
and crashes on the first character that has no meaning there.

doc-paths: every repo path a Markdown file names in backticks or a relative
link exists, so docs can't point at moved or deleted files.

app-name: no C or C++ string literal under src/, tests/, tools/ or bench/
spells the app's name ("scratter", any case); runtime names come from
am::common::kAppName in src/common/app_name.hpp, which takes it from
AM_APP_NAME in the root CMakeLists.txt. Comments may name it: they're prose,
and renaming the app doesn't break them. APP_NAME_ALLOWED lists the few
literals that keep it, each with its reason.

banned: no name from BANNED in the folders it's banned from, each ban with
its reason. Only code counts, not comments or string literals; an #include
of a banned header counts. An exception goes on the line or the line above:
// check_rules: allow(<name>) <why>, the name as BANNED spells it.

proc-reads: no std::istreambuf_iterator in a C++ file that reads /proc. When the
process quits between open and read, libstdc++ throws through the iterator, and
without exceptions that ends the program. operator<< catches it itself.

cloexec: every Linux file descriptor syscall under src/pal/linux/ sets its
CLOEXEC flag (O_CLOEXEC, SOCK_CLOEXEC, EFD_CLOEXEC, SFD_CLOEXEC, TFD_CLOEXEC,
EPOLL_CLOEXEC, IN_CLOEXEC, MFD_CLOEXEC), and never calls bare pipe(), accept(),
epoll_create(), or inotify_init(). Otherwise child processes launched via exec
inherit descriptors and locks. Escape hatch: // check_rules: allow(cloexec) <why>.

ci-workflows: every external action in .github/workflows/*.yml and
.github/actions/*/*.yml is pinned to a 40-hex commit SHA, every checkout sets
persist-credentials: false, no step uses bare actions/cache@ (which writes on
pull requests), and every actions/cache/save@ step guards on refs/heads/main.

client-platform-words: no string literal under src/client/ names an OS-specific
store or desktop stack (such as GNOME Keyring, KWallet, Keychain, Credential
Manager, DPAPI, Win32, Wayland, X11, or D-Bus). Escape hatch:
// check_rules: allow(client-platform-words) <why>.

long-strings: no string literal under src/, tests/, tools/ or bench/ is over
16,380 bytes, the most Visual Studio 2022 compiles (error C2026). CI's Visual
Studio is newer and takes longer ones, so nothing else there catches it. Close
the literal and open another where a line ends: the compiler joins them.

os-conditionals: no OS checks in preprocessor conditionals outside src/pal/.
It reads the C and C++ files under the shared folders (src/daemon,
src/client, src/common, src/net and tools) and fails on any #if, #ifdef,
#ifndef or #elif line that tests an OS macro such as _WIN32 or __linux__.
Architecture and compiler checks (__x86_64__, _MSC_VER, __ARM_FEATURE_*)
stay allowed, as in src/common/crc32c.hpp. tests/ and bench/ aren't in the
rule, so they aren't checked. It reads one directive at a time (joining
backslash continuations) and drops comments on that line; a directive inside
a multi-line /* */ comment still counts, so reword such a comment.

commits: no AI attribution in the commit messages from BASE to HEAD (the
commits in HEAD that BASE doesn't have): no co-author trailer naming an AI,
no line saying an AI tool generated it, no link to a Claude session. Nor is
an AI the author or committer, as in a cloud session that kept its own git
identity. CI
passes the pull request's base and head, or on a push the commit before and
after it.

commit-msg: no AI attribution in the message in FILE, before the commit is
made. .githooks/commit-msg runs it (docs/SETUP.md says how to turn that on).

pr: a pull request's branch and description, the description on stdin. The
branch starts feature/, fix/, docs/, test/ or refactor/ (Dependabot's
dependabot/ too); the description has no AI attribution line (the commit
patterns) and links an issue: "Closes #N" (or another of GitHub's closing
words) for an issue it finishes, "Part of #N" for one it doesn't, unless
--no-issue says the PR has the no-issue label. Dependabot's
PRs close no issue. CI runs it again when the description or labels change.

clean-description: prints a pull request's or issue's description without the
hidden marker line and the footer that Claude's GitHub connection adds,
everything else byte for byte the same. CI saves the result as the
description, and for a pull request runs pr on it.

Exits 0 when clean and 1 with one line per problem otherwise. Needs Python 3
and git, nothing else. Run the tests with
    python3 tools/check_rules/test_check_rules.py
"""

import ast
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]

# The folders with no OS checks, relative to the repo root.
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
COMMENT = re.compile(r"//.*$|/\*.*?\*/")

# The commit-message patterns are put together from pieces so that the text
# they look for never appears in this file, its tests or the repo's history.
# CLAUDE.md is the repo's own file, not an AI, so it doesn't count.
AI_NAMES = r"\b(?:claude(?!\.md)|anthropic|openai|chatgpt|gpt-\d|copilot|gemini|codex)\b"
COAUTHOR = re.compile(r"^\s*co-" + r"authored-by:.*" + AI_NAMES, re.IGNORECASE)
# Only a few marks between "with" or "by" and the name, as in "with [Name](link)",
# so that a line that mentions a name later on doesn't count.
GENERATED = re.compile(r"\bgener" + r"ated (?:with|by)\W{0,4}" + AI_NAMES, re.IGNORECASE)
AI_IDENTITY = re.compile(
    r"^claude code <|^(?:claude|codex|copilot|copilot-swe-agent)\[bot\] <|\+copilot@users\.noreply\.github\.com>"
    r"|@(?:[\w-]+\.)*(?:anthropic|openai)\.com>", re.IGNORECASE)
SESSION_LINK = re.compile(r"\bclaude" + r"\.ai/", re.IGNORECASE)

# Only at the very start and the very end, so a description can still quote them.
PR_MARKER = re.compile(r"\A<!-- claude-" + r"projects-attribution: [^\r\n]*-->[ \t]*(?:\r?\n)*")
PR_FOOTER = re.compile(
    r"(?:(?:\A|(?:\r?\n)+)---\r?\n_Gener" + r"ated by \[Claude Code\]\(https://claude" + r"\.ai/code\)_\s*)+\Z")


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
            line = line[:-1] + lines[i]
        i += 1
        match = CONDITIONAL.match(line)
        if match and OS_MACRO.search(COMMENT.sub("", match.group(1))):
            found.append((number, line.strip()))
    return found


def check_os_conditionals(root: Path) -> list[str]:
    problems = []
    for folder in SHARED_DIRS:
        if not (root / folder).is_dir():
            # A renamed folder would otherwise drop out of the check unseen.
            problems.append(f"{folder}: missing; update SHARED_DIRS")
            continue
        for path in sorted((root / folder).rglob("*")):
            if path.suffix.lower() not in SOURCE_SUFFIXES or not path.is_file():
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for number, line in os_conditionals_in(text):
                where = path.relative_to(root).as_posix()
                problems.append(f"{where}:{number}: OS check outside src/pal/: {line}")
    return problems


# Headers that tie code to one OS or audio stack. Shared code reaches these only
# through src/pal/interfaces/. Case-insensitive: Windows code usually spells them
# <Windows.h>, <WinSock2.h>, and MSVC accepts any case.
PLATFORM_HEADER = re.compile(
    r"^\s*#\s*include\s*[<\"]("
    r"windows\.h|winsock2?\.h|ws2tcpip\.h|unistd\.h|fcntl\.h|poll\.h|pthread\.h|signal\.h|"
    r"dlfcn\.h|spawn\.h|sys/[\w/]+\.h|netinet/[\w/]+\.h|arpa/[\w/]+\.h|"
    r"pipewire/[\w/.]+|spa/[\w/.]+|alsa/[\w/.]+|systemd/[\w/.]+|libsecret/[\w/.]+|dbus/[\w/.]+|"
    r"winrt/[\w/.]+|wrl[\w/.]*|mmdeviceapi\.h|audioclient\.h|avrt\.h|wincred\.h|dpapi\.h|"
    r"shlobj\.h|combaseapi\.h|objbase\.h|wincrypt\.h|shellapi\.h|shlwapi\.h|knownfolders\.h|"
    r"winerror\.h|winbase\.h|winuser\.h|winnt\.h|handleapi\.h|synchapi\.h|processthreadsapi\.h|"
    r"webview2\.h|webview2environmentoptions\.h|wil/[\w/.]+"
    r")[>\"]", re.IGNORECASE)
PLATFORM_HEADER_DIRS = (*SHARED_DIRS, "src/pal/interfaces")
# am-ui links am_common, am_net and its own code; CEF stays in the daemon.
CEF_HEADER = re.compile(r"^\s*#\s*include\s*[<\"](include/(cef_|wrapper/|base/cef_)|cef_)")
CEF_FREE_DIRS = ("src/client", "src/common", "src/net")


def source_files(root: Path, folder: str):
    for path in sorted((root / folder).rglob("*")):
        if path.suffix.lower() in SOURCE_SUFFIXES and path.is_file():
            yield path


def check_includes(root: Path) -> list[str]:
    problems = []
    for folders, pattern, what in (
        (PLATFORM_HEADER_DIRS, PLATFORM_HEADER, "platform header outside src/pal/linux|win32"),
        (CEF_FREE_DIRS, CEF_HEADER, "CEF header in code am-ui links"),
    ):
        for folder in folders:
            if not (root / folder).is_dir():
                problems.append(f"{folder}: missing; update check_rules.py")
                continue
            for path in source_files(root, folder):
                text = path.read_text(encoding="utf-8", errors="replace")
                for number, line in enumerate(text.splitlines(), 1):
                    if pattern.match(line):
                        where = path.relative_to(root).as_posix()
                        problems.append(f"{where}:{number}: {what}: {line.strip()}")
    return problems


# Which folders the code in each folder may include from, besides its own.
# Lower layers first: common is the base, then net and the PAL interfaces,
# then their users. Nothing includes a platform folder but tests.
LAYERS = {
    "src/common": (),
    "src/net": ("src/common",),
    "src/pal/interfaces": ("src/common",),
    "src/pal/linux": ("src/common", "src/pal/interfaces"),
    "src/pal/win32": ("src/common", "src/pal/interfaces"),
    "src/daemon/audio_engine": ("src/common",),
    # The CEF host implements daemon/browser_host.hpp, so it reaches up to it.
    "src/daemon/cef_host": ("src/common", "src/net", "src/pal/interfaces", "src/daemon",
                            "src/daemon/sign_in"),
    # The sign-in page both hosts serve (#830). It reports PageEvents, as the player page does.
    "src/daemon/sign_in": ("src/common", "src/net", "src/pal/interfaces", "src/daemon/cef_host"),
    # The WebView2 host (#200) implements daemon/browser_host.hpp too, on the
    # PAL web view, and shares the page, its policy and its scripts with CEF's.
    "src/daemon/browser_host": ("src/common", "src/net", "src/pal/interfaces", "src/daemon",
                                "src/daemon/cef_host", "src/daemon/sign_in"),
    "src/daemon": ("src/common", "src/net", "src/pal/interfaces", "src/daemon/audio_engine",
                   "src/daemon/cef_host"),
    "src/client/fonts": (),
    "src/client/views": ("src/common", "src/client"),
    "src/client": ("src/common", "src/net", "src/pal/interfaces", "src/client/views",
                   "src/client/fonts"),
    "tools/amctl": ("src/common", "src/pal/interfaces"),
    "tools/amapi": ("src/common", "src/net", "src/pal/interfaces"),
    # Drives the daemon's Playback as styx asks, so it reaches what Playback does.
    "tools/styx": ("src/common", "src/daemon", "src/daemon/audio_engine", "src/daemon/cef_host"),
    "bench": ("src/common", "src/net", "src/pal/interfaces", "src/daemon/audio_engine", "tests"),
}
LAYER_DIRS = ("src", "tools", "bench")
INCLUDE_ROOTS = ("src", "src/pal/interfaces", "tools", "tests")
QUOTED_INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"')


def check_layers(root: Path) -> list[str]:
    problems = []
    for top in LAYER_DIRS:
        for path in source_files(root, top):
            folder = path.parent.relative_to(root).as_posix()
            where = path.relative_to(root).as_posix()
            if folder not in LAYERS:
                problems.append(f"{where}: {folder} has no line in LAYERS in check_rules.py")
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for number, line in enumerate(text.splitlines(), 1):
                match = QUOTED_INCLUDE.match(line)
                if not match:
                    continue
                name = match.group(1)
                found = next((c for c in (path.parent / name, *(root / r / name for r in INCLUDE_ROOTS))
                              if c.is_file()), None)
                if found is None:
                    continue
                target = found.resolve().parent.relative_to(root.resolve()).as_posix()
                if target != folder and target not in LAYERS[folder]:
                    problems.append(f"{where}:{number}: {folder} may not include from {target}: "
                                    f"{line.strip()}")
    return problems


NOLINT = re.compile(r"NOLINT(?:NEXTLINE|BEGIN|END)?\b(\([^)]*\))?(.*)$")


def nolint_problems_in(text: str) -> list[tuple[int, str]]:
    """Returns (line number, problem) for each NOLINT without check names or a reason."""
    found = []
    lines = text.splitlines()
    for i, line in enumerate(lines):
        match = NOLINT.search(line)
        if not match or "//" not in line[: match.start()]:
            continue
        checks, after = match.group(1), match.group(2)
        if not checks or not checks.strip("() "):
            found.append((i + 1, "NOLINT without check names turns off every check"))
            continue
        if line[match.start():].startswith("NOLINTEND"):
            continue
        reason_after = re.sub(r"^[\s:;,.\-]*", "", after) != ""
        above = lines[i - 1].strip() if i > 0 else ""
        reason_above = above.startswith("//") and "NOLINT" not in above
        if not (reason_after or reason_above):
            found.append((i + 1, "NOLINT without a reason (after it, or a comment above)"))
    return found


def check_nolint(root: Path) -> list[str]:
    problems = []
    for folder in ("src", "tests", "tools", "bench"):
        for path in source_files(root, folder):
            text = path.read_text(encoding="utf-8", errors="replace")
            for number, problem in nolint_problems_in(text):
                problems.append(f"{path.relative_to(root).as_posix()}:{number}: {problem}")
    return problems


def check_tests_registered(root: Path) -> list[str]:
    cmake = (root / "tests/CMakeLists.txt").read_text(encoding="utf-8")
    problems = []
    for path in sorted((root / "tests").glob("test_*.cpp")):
        if not re.search(rf"\b{re.escape(path.stem)}\b", cmake):
            problems.append(f"tests/{path.name}: not in tests/CMakeLists.txt, so it never builds or runs; add it to AM_TESTS")
    return problems


FORBIDDEN_FILE = re.compile(
    r"(widevine|\.token$|\.key$|\.pem$|\.p8$|\.p12$|(^|/)\.env|^third_party/cef/|"
    r"\.(so|dll|dylib|pak|dat|bin)$|credentials?\.json$)", re.IGNORECASE)
ALLOWED_FILE = re.compile(r"^third_party/cef-patches/[\w.-]+\.(patch|md)$")


def tracked_problems_in(paths: list[str]) -> list[str]:
    return [f"{p}: tracked by git, but credentials, keys, CEF and Widevine files must never be committed"
            for p in paths if FORBIDDEN_FILE.search(p) and not ALLOWED_FILE.match(p)]


def tracked_files(root: Path) -> list[str]:
    out = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], check=True,
                         stdout=subprocess.PIPE, encoding="utf-8").stdout
    return sorted({p for p in out.split("\0") if p})  # a file in conflict is listed three times


def check_tracked(root: Path) -> list[str]:
    return tracked_problems_in(tracked_files(root))


# A real signature is 43 characters or more (HS256), and a developer token's is 86.
JWT = re.compile(rb"eyJ[\w-]{8,}\.eyJ[\w-]{8,}\.[\w-]{43,}")
# A real key's first line is 64 characters. Between it and the BEGIN line there
# can be a line break, or an escaped one and quotes when it sits in a string.
PRIVATE_KEY = re.compile(rb"-----BEGIN [A-Z ]*PRIVATE KEY-----(?:\\[rn]|[\s\"'])*[A-Za-z0-9+/]{40}")


def secrets_in(data: bytes) -> list[tuple[int, str]]:
    """Returns (line, what it looks like) for each secret, never the secret itself."""
    return [(data.count(b"\n", 0, match.start()) + 1, what)
            for pattern, what in ((JWT, "a signed token (JWT)"), (PRIVATE_KEY, "a private key"))
            for match in pattern.finditer(data)]


def check_secrets(root: Path) -> list[str]:
    return [f"{name}:{number}: holds what looks like {what}; take it out, and revoke it if it's real"
            for name in tracked_files(root)
            if not (root / name).is_symlink() and (root / name).is_file()
            for number, what in secrets_in((root / name).read_bytes())]


# At the start of a line, as git writes them. git ends "=======" there.
CONFLICT_MARKER = re.compile(r"^(?:(?:<{7}|\|{7}|>{7})(?: |$)|={7}$)")


def conflict_markers_in(text: str) -> list[tuple[int, str]]:
    return [(number, line) for number, line in enumerate(text.splitlines(), 1)
            if CONFLICT_MARKER.match(line)]


def check_conflict_markers(root: Path) -> list[str]:
    problems = []
    for name in tracked_files(root):
        path = root / name
        if not path.is_file():
            continue
        data = path.read_bytes()
        if b"\0" in data:  # binary: an image or a font
            continue
        for number, line in conflict_markers_in(data.decode("utf-8", errors="replace")):
            problems.append(f"{name}:{number}: a leftover merge conflict marker: {line}")
    return problems


TOP_DIRS = ("src", "tests", "tools", "bench", "cmake", "docs", "packaging", "third_party", ".github")
BACKTICK_PATH = re.compile(r"`((?:" + "|".join(map(re.escape, TOP_DIRS)) + r")/[^`\s]*)`")
LINK_PATH = re.compile(r"\]\(([^)#\s]+)(?:#[^)]*)?\)")


def doc_paths_in(text: str) -> list[str]:
    """Returns the repo paths a Markdown text names: `src/...` in backticks, and relative links."""
    found = []
    for match in BACKTICK_PATH.finditer(text):
        path = match.group(1).rstrip(".,:;")
        # Placeholders and patterns, not paths: <name>, *.cpp, {a,b}, ...
        if not re.search(r"[<>*{}…$|]|\.\.\.", path):
            found.append(path)
    for match in LINK_PATH.finditer(text):
        target = match.group(1)
        if not re.match(r"^[a-z]+:", target) and not target.startswith("/"):
            found.append(target)
    return found


def ignored_by_git(root: Path, path: str) -> bool:
    return subprocess.run(["git", "-C", str(root), "check-ignore", "-q", "--no-index", path],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


SUBPROCESS_CALLS = {"run", "Popen", "call", "check_call", "check_output"}


def text_without_encoding_in(text: str) -> list[int]:
    """The lines of subprocess calls that ask for text but name no encoding."""
    found = []
    for node in ast.walk(ast.parse(text)):
        if isinstance(node, ast.Call) and getattr(node.func, "attr", getattr(node.func, "id", "")) in SUBPROCESS_CALLS:
            given = {keyword.arg: getattr(keyword.value, "value", None) for keyword in node.keywords}
            wants_text = given.get("text") is True or given.get("universal_newlines") is True or "errors" in given
            if wants_text and "encoding" not in given:
                found.append(node.lineno)
    return sorted(found)


def check_text_encoding(root: Path) -> list[str]:
    return [f'{path.relative_to(root).as_posix()}:{line}: text=True without encoding="utf-8" breaks on Windows; add it'
            for path in sorted((root / "tools").rglob("*.py"))
            for line in text_without_encoding_in(path.read_text(encoding="utf-8"))]


def check_doc_paths(root: Path) -> list[str]:
    out = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "*.md"], check=True,
                         stdout=subprocess.PIPE, encoding="utf-8").stdout
    problems = []
    for name in sorted(p for p in out.split("\0") if p):
        doc = root / name
        if not doc.is_file():
            continue
        for path in doc_paths_in(doc.read_text(encoding="utf-8", errors="replace")):
            # A link is relative to the file; a backticked path to the repo root.
            # Paths git ignores (third_party/cef/, build/) exist only once made.
            if not ((doc.parent / path).exists() or (root / path).exists()
                    or ignored_by_git(root, path)):
                problems.append(f"{name}: names {path}, which doesn't exist")
    return problems


def code_pieces(text: str):
    """Splits C or C++ source into (kind, line number, text) pieces, kind being
    "code", "comment", "string" (a string literal's contents, raw strings too)
    or "char". A rough lexer: enough for literals and comments, not a parser."""
    i, line, n = 0, 1, len(text)
    start, start_line = 0, 1

    def flush(end):
        if end > start:
            yield ("code", start_line, text[start:end])

    while i < n:
        c = text[i]
        two = text[i:i + 2]
        kind = None
        if two == "//":
            end = text.find("\n", i)
            end = n if end < 0 else end
            kind, body, body_end = "comment", text[i + 2:end], end
        elif two == "/*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end
            kind, body, body_end = "comment", text[i + 2:end], min(n, end + 2)
        elif two == 'R"' and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")
                              or text[i - 1] in "uUL8"):
            open_paren = text.find("(", i + 2)
            delim = text[i + 2:open_paren]
            close = text.find(")" + delim + '"', open_paren)
            close = n if close < 0 else close
            kind, body, body_end = "string", text[open_paren + 1:close], min(n, close + len(delim) + 2)
        elif c == '"' or (c == "'" and not is_digit_separator(text, i)):
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            kind = "string" if c == '"' else "char"
            body, body_end = text[i + 1:j], min(n, j + 1)
        if kind is None:
            if c == "\n":
                line += 1
            i += 1
            continue
        yield from flush(i)
        yield (kind, line, body)
        line += text.count("\n", i, body_end)
        i = start = body_end
        start_line = line
    yield from flush(n)


APP_NAME = re.compile(r"\w*scratter\w*", re.IGNORECASE)
APP_NAME_DIRS = ("src", "tests", "tools", "bench")
# (file, word in a literal) -> why it may spell the name.
APP_NAME_ALLOWED = {
    ("src/pal/linux/alsa_sink.cpp", "SCRATTER_ALSA_DEVICE"):
        "an environment variable people set by hand; its name stays put if the app is renamed",
    ("tests/test_alsa_sink.cpp", "SCRATTER_ALSA_DEVICE"): "sets the variable alsa_sink.cpp reads",
    ("tests/test_pipewire_sink.cpp", "SCRATTER_ALSA_DEVICE"): "sets the variable alsa_sink.cpp reads",
    ("tests/test_smtc_controls.cpp", "scratter_test_smtc"): "a made-up id for one test's session",
}


def app_names_in(text: str) -> list[tuple[int, str]]:
    """Returns (line number, word) for each word in a string or char literal that
    spells the app's name, such as "scratterd" or "SCRATTER_ALSA_DEVICE"."""
    return [(line, word) for kind, line, body in code_pieces(text)
            if kind in ("string", "char") for word in APP_NAME.findall(body)]


def check_app_name(root: Path) -> list[str]:
    problems = []
    for folder in APP_NAME_DIRS:
        for path in source_files(root, folder):
            where = path.relative_to(root).as_posix()
            if where == "src/common/app_name.hpp":
                continue
            for number, word in app_names_in(path.read_text(encoding="utf-8", errors="replace")):
                if (where, word) not in APP_NAME_ALLOWED:
                    problems.append(f'{where}:{number}: hard-coded app name "{word}" in a literal; '
                                    "build it from am::common::kAppName")
    return problems


# The most bytes Visual Studio 2022 takes in one literal, before joining neighbours.
MAX_STRING_BYTES = 16380


def long_strings_in(text: str) -> list[tuple[int, int]]:
    """Returns (line number, bytes) for each string literal over MAX_STRING_BYTES.
    Bytes as written in the file, so an escape such as \\n counts as two."""
    sizes = ((line, len(body.encode("utf-8")))
             for kind, line, body in code_pieces(text) if kind == "string")
    return [(line, size) for line, size in sizes if size > MAX_STRING_BYTES]


def check_long_strings(root: Path) -> list[str]:
    return [f"{path.relative_to(root).as_posix()}:{number}: a string literal of {size} bytes; Visual Studio "
            f"2022 takes {MAX_STRING_BYTES}, so split it in two, as src/daemon/cef_host/player_page.hpp does"
            for folder in APP_NAME_DIRS for path in source_files(root, folder)
            for number, size in long_strings_in(path.read_text(encoding="utf-8", errors="replace"))]


# (name, pattern, folders, why). The pattern is matched against code with
# comments and literal contents blanked; <header> in an #include stays.
EVERYWHERE = ("src", "tools", "bench")
HOT = ("src/common", "src/daemon/audio_engine")
BANNED = (
    ("<regex>", r"#\s*include\s*<regex>|\bstd::w?regex\b", EVERYWHERE,
     "slow to build and to run, and allocates; parse by hand or with std::string_view"),
    ("<iostream>", r"#\s*include\s*<iostream>", EVERYWHERE,
     "static constructors in every program and slow output; use std::fprintf"),
    ("<sstream>", r"#\s*include\s*<[io]?sstream>", EVERYWHERE,
     "allocates and depends on the locale; use std::format or std::to_chars"),
    ("std::endl", r"\bstd::endl\b", EVERYWHERE, "flushes on every line; write '\\n'"),
    # A call, bare or as std:: or ::, but not a member or another namespace's.
    ("rand", r"(?<![\w:.>])(?<!\w::)(?:std::|::)?s?rand\s*\(", EVERYWHERE,
     "poor numbers from hidden global state; use <random>"),
    ("unsafe C string", r"(?<![\w:.>])(?<!\w::)(?:std::|::)?(?:sprintf|vsprintf|strcpy|strcat|gets"
     r"|strtok|atoi|atol|atof|wcscpy|wcscat|wcstok|_wtoi(?:64)?|_wtol|_wtof|lstrcpy[AW]?|lstrcat[AW]?)\s*\(",
     EVERYWHERE, "no bounds or no error reporting; use std::format_to_n, std::from_chars"),
    ("std::async", r"\bstd::async\b", EVERYWHERE,
     "may run on any thread or none until waited on; start a thread on purpose"),
    ("std::function", r"\bstd::(?:move_only_)?function\b", HOT,
     "may allocate and calls through a pointer; take a template or a function pointer"),
    ("std::shared_ptr", r"\bstd::(?:shared_ptr|make_shared|weak_ptr)\b", HOT,
     "atomic reference counts and a heap block; give the object one owner"),
    ("lock", r"\bstd::(?:mutex|recursive_mutex|shared_mutex|timed_mutex|condition_variable\w*"
     r"|counting_semaphore|binary_semaphore|latch|barrier)\b", HOT,
     "this code is lock-free on purpose: the audio thread reads it and must never wait"),
)
ITERATOR_READ = re.compile(r"\bistreambuf_iterator\b")


def proc_reads_in(text: str) -> list[int]:
    if '"/proc' not in text:
        return []
    return [number for number, line in enumerate(code_only(text).split("\n"), 1) if ITERATOR_READ.search(line)]


def check_proc_reads(root: Path) -> list[str]:
    return [f"{path.relative_to(root).as_posix()}:{number}: std::istreambuf_iterator throws if a file in /proc "
            "goes away while it's read; use `text << file.rdbuf()` with a std::ostringstream"
            for folder in APP_NAME_DIRS for path in source_files(root, folder)
            for number in proc_reads_in(path.read_text(encoding="utf-8", errors="replace"))]


CLOEXEC_BANNED_CALLS = {
    "pipe": "use ::pipe2(..., O_CLOEXEC)",
    "accept": "use ::accept4(..., SOCK_CLOEXEC)",
    "epoll_create": "use ::epoll_create1(EPOLL_CLOEXEC)",
    "inotify_init": "use ::inotify_init1(IN_CLOEXEC)",
}
CLOEXEC_FLAG_CALLS = {
    "open": "O_CLOEXEC",
    "openat": "O_CLOEXEC",
    "socket": "SOCK_CLOEXEC",
    "socketpair": "SOCK_CLOEXEC",
    "pipe2": "O_CLOEXEC",
    "accept4": "SOCK_CLOEXEC",
    "eventfd": "EFD_CLOEXEC",
    "signalfd": "SFD_CLOEXEC",
    "timerfd_create": "TFD_CLOEXEC",
    "epoll_create1": "EPOLL_CLOEXEC",
    "inotify_init1": "IN_CLOEXEC",
    "memfd_create": "MFD_CLOEXEC",
}
CLOEXEC_CALL = re.compile(
    r"(?<!\w)::(" + "|".join((*CLOEXEC_BANNED_CALLS, *CLOEXEC_FLAG_CALLS)) + r")\s*\("
)


def call_args_span(code: str, open_paren: int) -> str:
    """Returns the slice of `code` inside the balanced parentheses starting at `open_paren`."""
    depth = 1
    i = open_paren + 1
    n = len(code)
    while i < n and depth > 0:
        ch = code[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        i += 1
    return code[open_paren + 1:i - 1]


def allow_reason(raw: list[str], line_index: int, name: str) -> tuple[bool, bool]:
    """Returns (allowed, has_reason) for `// check_rules: allow(name) reason` on line or line above."""
    for idx in (line_index, line_index - 1):
        if 0 <= idx < len(raw):
            match = ALLOW.search(raw[idx])
            if match and match.group(1).strip() == name:
                return True, bool(match.group(2))
    return False, False


def cloexec_in(text: str) -> list[tuple[int, str]]:
    """Returns (line number, problem) for Linux fd syscalls that omit a CLOEXEC flag."""
    found = []
    raw = text.splitlines()
    code = code_only(text)
    for match in CLOEXEC_CALL.finditer(code):
        call = match.group(1)
        line_num = code.count("\n", 0, match.start()) + 1
        if call in CLOEXEC_BANNED_CALLS:
            problem = f"::{call}() has no CLOEXEC flag: {CLOEXEC_BANNED_CALLS[call]}"
        else:
            flag = CLOEXEC_FLAG_CALLS[call]
            args = call_args_span(code, match.end() - 1)
            if re.search(rf"\b{flag}\b", args):
                continue
            problem = f"::{call}() without {flag}: child processes launched via exec would inherit the fd"
        allowed, has_reason = allow_reason(raw, line_num - 1, "cloexec")
        if allowed and has_reason:
            continue
        if allowed:
            found.append((line_num, "allow(cloexec) without a reason"))
        else:
            found.append((line_num, problem))
    return found


def check_cloexec(root: Path) -> list[str]:
    problems = []
    linux_dir = root / "src/pal/linux"
    if not linux_dir.is_dir():
        return problems
    for path in source_files(root, "src/pal/linux"):
        where = path.relative_to(root).as_posix()
        for number, problem in cloexec_in(path.read_text(encoding="utf-8", errors="replace")):
            problems.append(f"{where}:{number}: {problem}")
    return problems


CLIENT_PLATFORM_WORD = re.compile(
    r"\b(?:GNOME Keyring|KWallet|Keychain|Credential Manager|DPAPI|Win32|Wayland|X11|D-Bus)\b",
    re.IGNORECASE,
)


def client_platform_words_in(text: str) -> list[tuple[int, str]]:
    """Returns (line number, problem) for OS-specific terms in string literals."""
    found = []
    raw = text.splitlines()
    for kind, line, body in code_pieces(text):
        if kind != "string":
            continue
        for match in CLIENT_PLATFORM_WORD.finditer(body):
            word = match.group(0)
            hit_line = line + body.count("\n", 0, match.start())
            allowed, has_reason = allow_reason(raw, hit_line - 1, "client-platform-words")
            if allowed and has_reason:
                continue
            if allowed:
                found.append((hit_line, "allow(client-platform-words) without a reason"))
            else:
                found.append((hit_line, f'platform-specific term "{word}" in a client string literal'))
    return found


def check_client_platform_words(root: Path) -> list[str]:
    problems = []
    if not (root / "src/client").is_dir():
        return problems
    for path in source_files(root, "src/client"):
        where = path.relative_to(root).as_posix()
        for number, problem in client_platform_words_in(path.read_text(encoding="utf-8", errors="replace")):
            problems.append(f"{where}:{number}: {problem}")
    return problems


YAML_USES = re.compile(r"^\s*(?:-\s*)?uses:\s*([^\s#]+)")
SHA_PINNED = re.compile(r"@([0-9a-f]{40})$")
STEP_START = re.compile(r"^(\s*)-\s+")


def ci_workflow_problems_in(text: str) -> list[tuple[int, str]]:
    """Checks workflow/action YAML for SHA pinning, checkout credentials, and main-only cache saves."""
    problems = []
    lines = text.splitlines()
    step_starts = []
    for i, line in enumerate(lines):
        if STEP_START.match(line):
            indent = len(line) - len(line.lstrip(" "))
            step_starts.append((i, indent))

    # Find each step block (from a `- ` line until the next line at <= indent).
    for idx, (start, indent) in enumerate(step_starts):
        end = len(lines)
        for j in range(start + 1, len(lines)):
            stripped = lines[j].strip()
            if not stripped or stripped.startswith("#"):
                continue
            cur_indent = len(lines[j]) - len(lines[j].lstrip(" "))
            if cur_indent <= indent:
                end = j
                break
        block = lines[start:end]
        uses_line = None
        action = None
        for offset, line in enumerate(block):
            m = YAML_USES.match(line)
            if m:
                uses_line = start + offset + 1
                action = m.group(1).strip("'\"")
                break
        if action is None:
            continue
        if not action.startswith("./") and not SHA_PINNED.search(action):
            problems.append((uses_line, f"action {action} is not pinned to a 40-hex commit SHA"))
        action_name = action.split("@", 1)[0]
        block_text = "\n".join(block)
        if action_name == "actions/cache":
            problems.append((uses_line, "bare actions/cache saves on pull requests; use actions/cache/restore "
                             "and a main-only actions/cache/save"))
        elif action_name == "actions/cache/save":
            if not re.search(r"^\s*(?:-\s*)?if:.*refs/heads/main", block_text, re.MULTILINE):
                problems.append((uses_line, "actions/cache/save must guard on github.ref == 'refs/heads/main'"))
        elif action_name == "actions/checkout":
            if not re.search(r"^\s*persist-credentials:\s*false\b", block_text, re.MULTILINE):
                problems.append((uses_line, "actions/checkout should set persist-credentials: false"))
    return problems


def check_ci_workflows(root: Path) -> list[str]:
    problems = []
    files = sorted((root / ".github/workflows").glob("*.yml")) if (root / ".github/workflows").is_dir() else []
    if (root / ".github/actions").is_dir():
        files.extend(sorted((root / ".github/actions").rglob("*.yml")))
    for path in files:
        where = path.relative_to(root).as_posix()
        for number, problem in ci_workflow_problems_in(path.read_text(encoding="utf-8", errors="replace")):
            problems.append(f"{where}:{number}: {problem}")
    return problems


ALLOW = re.compile(r"//\s*check_rules:\s*allow\(([^)]+)\)\s*(\S.*)?$")


def is_digit_separator(text: str, i: int) -> bool:
    """Whether the ' at text[i] is inside a number (1'000, 0xFF'FF), not a char
    literal's opening quote (u8'x' ends in a digit too, but starts with a letter)."""
    start = i
    while start > 0 and (text[start - 1].isalnum() or text[start - 1] in "_'"):
        start -= 1
    return start < i and text[start].isdigit()


def code_only(text: str) -> str:
    """The text with comments and literal contents replaced by spaces; newlines kept."""
    out = []
    for kind, _, body in code_pieces(text):
        if kind == "code":
            out.append(body)
        else:
            out.append(re.sub(r"[^\n]", " ", body))
    return "".join(out)


def banned_in(text: str, folder: str) -> list[tuple[int, str, str]]:
    """Returns (line number, name, problem) for each banned use the folder can't make."""
    found = []
    raw = text.splitlines()
    code = code_only(text).splitlines()
    for name, pattern, folders, why in BANNED:
        if not any(folder == f or folder.startswith(f + "/") for f in folders):
            continue
        regex = re.compile(pattern)
        for i, line in enumerate(code):
            original = raw[i] if i < len(raw) else ""
            if not regex.search(line):
                continue
            allows = [ALLOW.search(original), ALLOW.search(raw[i - 1]) if i else None]
            allow = next((a for a in allows if a and a.group(1).strip() == name), None)
            if allow is None:
                found.append((i + 1, name, f"{name} is banned here: {why}"))
            elif not allow.group(2):
                found.append((i + 1, name, f"allow({name}) without a reason"))
    return sorted(found)


def check_banned(root: Path) -> list[str]:
    problems = []
    for top in EVERYWHERE:
        for path in source_files(root, top):
            folder = path.parent.relative_to(root).as_posix()
            where = path.relative_to(root).as_posix()
            for number, _, problem in banned_in(path.read_text(encoding="utf-8", errors="replace"), folder):
                problems.append(f"{where}:{number}: {problem}")
    return problems


LOCAL_CHECKS = {
    "os-conditionals": (check_os_conditionals, "OS conditionals outside src/pal/"),
    "includes": (check_includes, "platform or CEF headers where they don't belong"),
    "layers": (check_layers, "includes that cross a layer"),
    "nolint": (check_nolint, "NOLINTs without check names or a reason"),
    "tests": (check_tests_registered, "test files missing from tests/CMakeLists.txt"),
    "tracked": (check_tracked, "files that must never be committed"),
    "secrets": (check_secrets, "tokens or private keys in tracked files"),
    "conflict-markers": (check_conflict_markers, "leftover merge conflict markers"),
    "text-encoding": (check_text_encoding, "subprocess calls that read text without an encoding"),
    "doc-paths": (check_doc_paths, "Markdown paths that don't exist"),
    "app-name": (check_app_name, "hard-coded app names"),
    "banned": (check_banned, "banned APIs"),
    "proc-reads": (check_proc_reads, "reads of /proc that can throw"),
    "cloexec": (check_cloexec, "Linux fd syscalls without CLOEXEC"),
    "ci-workflows": (check_ci_workflows, "CI workflow hardening problems"),
    "client-platform-words": (check_client_platform_words, "OS-specific terms in client UI strings"),
    "long-strings": (check_long_strings, "string literals too long for Visual Studio 2022"),
}


SCISSOR = "# ------------------------ >8 ------------------------"


def commit_msg_body(text: str) -> str:
    """Strips git's comment lines and any verbose diff below the scissor line."""
    lines = []
    for line in text.splitlines():
        if line == SCISSOR:
            break
        if not line.startswith("#"):
            lines.append(line)
    return "\n".join(lines)


def attribution_in(message: str) -> list[str]:
    """Returns the lines of a commit message that attribute it to an AI."""
    found = []
    for line in message.splitlines():
        if COAUTHOR.search(line) or GENERATED.search(line) or SESSION_LINK.search(line):
            found.append(line.strip())
    return found


def clean_description(description: str) -> str:
    return PR_FOOTER.sub("", PR_MARKER.sub("", description))


def commit_messages(base: str, head: str, repo: Path = REPO) -> list[tuple[str, str]]:
    """Returns (hash, message) for each commit in base..head. git's errors go to stderr."""
    out = subprocess.run(
        ["git", "-C", str(repo), "log", "--format=%H%x00%B%x00", f"{base}..{head}"],
        check=True, stdout=subprocess.PIPE, encoding="utf-8", errors="replace",
    ).stdout
    parts = out.split("\0")
    return [(parts[i].strip(), parts[i + 1]) for i in range(0, len(parts) - 1, 2)]


def commit_identities(base: str, head: str, repo: Path = REPO) -> list[tuple[str, str, str]]:
    """Returns (hash, "author" or "committer", "name <email>") for each commit in base..head."""
    out = subprocess.run(
        ["git", "-C", str(repo), "log", "--format=%H%x00author%x00%an <%ae>%n%H%x00committer%x00%cn <%ce>",
         f"{base}..{head}"],
        check=True, stdout=subprocess.PIPE, encoding="utf-8", errors="replace",
    ).stdout
    return [tuple(line.split("\0")) for line in out.splitlines()]


def check_commits(base: str, head: str, repo: Path = REPO) -> list[str]:
    problems = []
    for sha, message in commit_messages(base, head, repo):
        for line in attribution_in(message):
            problems.append(f"commit {sha[:12]}: AI attribution in the message: {line}")
    for sha, role, identity in commit_identities(base, head, repo):
        if AI_IDENTITY.search(identity):
            problems.append(f"commit {sha[:12]}: the {role} is an AI: {identity}; set git's user.name and "
                            "user.email to a person's, then git commit --amend --reset-author")
    return problems


BRANCH_PREFIXES = ("feature/", "fix/", "docs/", "test/", "refactor/")
BOT_BRANCH_PREFIX = "dependabot/"
# GitHub's closing words, or "Part of" for an issue the PR doesn't finish.
LINKS_ISSUE = re.compile(
    r"\b(?:close[sd]?|fix(?:e[sd])?|resolve[sd]?|part\s+of):?\s+(?:[\w.-]+/[\w.-]+)?#\d+\b",
    re.IGNORECASE)


def check_pr(branch: str, description: str, no_issue: bool) -> list[str]:
    problems = []
    bot = branch.startswith(BOT_BRANCH_PREFIX)
    if not bot and not branch.startswith(BRANCH_PREFIXES):
        problems.append(f"branch {branch}: should start with " + ", ".join(BRANCH_PREFIXES))
    for line in attribution_in(description):
        problems.append(f"PR description: AI attribution: {line}")
    if not (bot or no_issue or LINKS_ISSUE.search(description)):
        problems.append("PR description: no \"Closes #N\" or \"Part of #N\"; add one, or the "
                        "no-issue label if the PR has no issue")
    return problems


def main(argv: list[str]) -> int:
    if argv == ["all"]:
        failed = 0
        for check, what in LOCAL_CHECKS.values():
            problems = check(REPO)
            for problem in problems:
                print(problem)
            print(f"{what}: {len(problems)} found")
            failed |= bool(problems)
        return 1 if failed else 0
    if argv == ["clean-description"]:
        # Bytes, because text mode would turn GitHub's \r\n into \n.
        sys.stdout.buffer.write(clean_description(sys.stdin.buffer.read().decode()).encode())
        return 0
    if len(argv) == 1 and argv[0] in LOCAL_CHECKS:
        check, what = LOCAL_CHECKS[argv[0]]
        problems = check(REPO)
    elif argv[:1] == ["commits"] and len(argv) == 3:
        try:
            problems = check_commits(argv[1], argv[2])
        except subprocess.CalledProcessError:
            print("git log failed; see above", file=sys.stderr)
            return 2
        what = f"AI attribution in commits {argv[1][:12]}..{argv[2][:12]}"
    elif argv[:1] == ["commit-msg"] and len(argv) == 2:
        text = Path(argv[1]).read_text(encoding="utf-8", errors="replace")
        problems = attribution_in(commit_msg_body(text))
        what = "AI attribution in the commit message"
    elif argv[:1] == ["pr"] and len(argv) in (2, 3) and argv[2:] in ([], ["--no-issue"]):
        problems = check_pr(argv[1], sys.stdin.read(), argv[2:] == ["--no-issue"])
        what = "pull request problems"
    else:
        print(__doc__, file=sys.stderr)
        return 2
    for problem in problems:
        print(problem)
    print(f"{what}: {len(problems)} found")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
