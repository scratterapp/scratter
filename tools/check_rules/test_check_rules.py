#!/usr/bin/env python3
"""Tests for check_rules.py: python3 tools/check_rules/test_check_rules.py

The commit check is fed messages made up here, never real commits. The bad
ones are put together from pieces so that no attribution line appears in this
file or in the repo's history.
"""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_rules  # noqa: E402

TRAILER = "Co-" + "Authored-By"
GENERATED = "Gener" + "ated"
SESSION_HOST = "claude" + ".ai"


class OsConditionals(unittest.TestCase):
    def test_flags_os_checks(self):
        for line in (
            "#ifdef _WIN32",
            "#ifndef __linux__",
            "#if defined(__APPLE__) && defined(__MACH__)",
            "#  if defined(_WIN64)",
            "#elif defined(__FreeBSD__)",
            "#if __ANDROID__",
            "#if defined(WIN32)",
            "#if TARGET_OS_IPHONE",
            "#elifdef __unix__",
            "#if defined(__x86_64__) || \\\n    defined(_WIN32)",
            "#ifdef _WIN\\\n32",
            "#if _WIN32_WINNT >= 0x0A00",
        ):
            with self.subTest(line=line):
                self.assertEqual(len(check_rules.os_conditionals_in(line)), 1)

    def test_allows_architecture_and_compiler_checks(self):
        for line in (
            "#if defined(__x86_64__) || defined(_M_X64)",
            "#if defined(_MSC_VER)",
            "#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)",
            "#if defined(__GNUC__) || defined(__clang__)",
            "#ifndef AM_COMMON_CRC32C_HPP",
            "#if 0 // was _WIN32 only",
            "#if defined(AM_WIN32_HELPER)",
        ):
            with self.subTest(line=line):
                self.assertEqual(check_rules.os_conditionals_in(line), [])

    def test_ignores_code_and_comments_outside_directives(self):
        text = "// #ifdef _WIN32 used to be here\nconst char* k = \"_WIN32\";\n"
        self.assertEqual(check_rules.os_conditionals_in(text), [])

    def test_ignores_directives_inside_comments_and_strings(self):
        for text in (
            "/* an old note:\n#ifdef _WIN32\n*/\n",
            "/*\n * #if defined(__linux__)\n */\n",
            'const char* page = R"js(\n#ifdef _WIN32\n)js";\n',
            'auto s = u8R"x(a)" \n#if __APPLE__\n)x";\n',
            "// a note \\\n#ifdef _WIN32\n",
            "#if 1 /* was _WIN32\n only */\n#endif\n",
            "const char* mime = \"audio/*\";\nint n = 1'000'000;\n#if 0\n#endif\n",
        ):
            with self.subTest(text=text):
                self.assertEqual(check_rules.os_conditionals_in(text), [])

    def test_follows_a_directive_across_a_block_comment(self):
        text = "#if defined(AM_X) /* why:\n   it's needed */ || defined(_WIN32)\n#endif\n"
        self.assertEqual(check_rules.os_conditionals_in(text),
                         [(1, "#if defined(AM_X) /* why:")])

    def test_finds_directives_after_literals_and_comments(self):
        text = ('const char* p = R"(\n")";\nchar q = \'"\';\n'
                "int big = 0xFF'FF;\n/* a */ \n#ifdef __linux__\n#endif\n")
        self.assertEqual(check_rules.os_conditionals_in(text), [(6, "#ifdef __linux__")])

    def test_blanking_keeps_the_lines(self):
        text = 'a /* x\ny */ b // c\n"d\\"e" R"(f\ng)" \'h\'\n'
        blanked = check_rules.blank_comments_and_literals(text)
        self.assertEqual(len(blanked.splitlines()), len(text.splitlines()))
        self.assertNotRegex(blanked, "[c-hxy]")

    def test_reports_the_line_number(self):
        text = "#pragma once\n\n#ifdef __linux__\n#endif\n"
        self.assertEqual(check_rules.os_conditionals_in(text), [(3, "#ifdef __linux__")])

    def test_crc32c_passes(self):
        text = (check_rules.REPO / "src/common/crc32c.hpp").read_text(encoding="utf-8")
        self.assertEqual(check_rules.os_conditionals_in(text), [])

    def test_scans_only_the_shared_folders(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for folder in (*check_rules.SHARED_DIRS, "src/pal/linux", "tests"):
                (root / folder).mkdir(parents=True)
            for folder in ("src/net", "src/pal/linux", "tests"):
                (root / folder / "x.cpp").write_text("#ifdef _WIN32\n#endif\n")
            (root / "src/net/notes.md").write_text("#ifdef _WIN32\n")
            (root / "tools/Y.HPP").write_text("#ifdef __linux__\n#endif\n")
            problems = check_rules.check_os_conditionals(root)
        self.assertEqual(len(problems), 2)
        self.assertTrue(problems[0].startswith("src/net/x.cpp:1:"))
        self.assertTrue(problems[1].startswith("tools/Y.HPP:1:"))

    def test_reports_a_missing_shared_folder(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for folder in check_rules.SHARED_DIRS[1:]:
                (root / folder).mkdir(parents=True)
            problems = check_rules.check_os_conditionals(root)
        self.assertEqual(len(problems), 1)
        self.assertIn(check_rules.SHARED_DIRS[0], problems[0])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_os_conditionals(check_rules.REPO), [])


class CommitAttribution(unittest.TestCase):
    def test_flags_attribution(self):
        for line in (
            f"{TRAILER}: Claude <noreply@anthropic.com>",
            f"{TRAILER.lower()}: Some Bot <bot@anthropic.com>",
            f"  {TRAILER}: GitHub Copilot <copilot@users.noreply.github.com>",
            f"{GENERATED} with [Claude Code](https://claude.com/claude-code)",
            f"🤖 {GENERATED} by ChatGPT",
            f"{GENERATED.lower()} with codex",
            f"{GENERATED} with GitHub Copilot",
            f"Session: https://{SESSION_HOST}/code/session_0123",
        ):
            with self.subTest(line=line):
                message = f"Add seek to amctl\n\nSome body text.\n\n{line}\n"
                self.assertEqual(check_rules.attribution_in(message), [line.strip()])

    def test_allows_ordinary_messages(self):
        for message in (
            "Add seek to amctl",
            f"Merge pair work\n\n{TRAILER}: kero <kero@users.noreply.github.com>\n",
            "Update CLAUDE.md for the new preset",
            f"Fix the {GENERATED.lower()} catalog parser samples",
            f"Update the table {GENERATED.lower()} by the script, per CLAUDE.md",
            f"Note what {GENERATED.lower()} with care means; mention Claude later",
            f"{TRAILER}: Claudette Devine <cd@example.com>",
        ):
            with self.subTest(message=message):
                self.assertEqual(check_rules.attribution_in(message), [])

    def test_checks_only_the_commits_in_the_range(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)

            def git(*args):
                return subprocess.run(
                    ["git", "-C", tmp, "-c", "user.name=t", "-c", "user.email=t@example.com",
                     "-c", "commit.gpgsign=false", *args],
                    check=True, capture_output=True, text=True).stdout.strip()

            git("init", "-q")
            bad = f"Old change\n\n{TRAILER}: Claude <noreply@anthropic.com>\n"
            git("commit", "-q", "--allow-empty", "-m", bad)
            base = git("rev-parse", "HEAD")
            git("commit", "-q", "--allow-empty", "-m", "Add seek to amctl")
            git("commit", "-q", "--allow-empty", "-m", f"Add a view\n\n{GENERATED} by Gemini\n")
            head = git("rev-parse", "HEAD")
            problems = check_rules.check_commits(base, head, repo)
        self.assertEqual(len(problems), 1)
        self.assertTrue(problems[0].startswith(f"commit {head[:12]}:"))

    def test_own_sources_pass(self):
        # The patterns are built from pieces, so these files don't trip them.
        here = Path(__file__).resolve().parent
        for name in ("check_rules.py", "test_check_rules.py"):
            with self.subTest(name=name):
                text = (here / name).read_text(encoding="utf-8")
                self.assertEqual(check_rules.attribution_in(text), [])


if __name__ == "__main__":
    unittest.main()
