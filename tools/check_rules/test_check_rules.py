#!/usr/bin/env python3
"""Tests for check_rules.py: python3 tools/check_rules/test_check_rules.py

The commit check is fed messages made up here, never real commits. The bad
ones are put together from pieces so that no attribution line appears in this
file or in the repo's history.
"""

import os
import shutil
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
                    check=True, capture_output=True, text=True, encoding="utf-8").stdout.strip()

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

    def test_flags_ai_identities(self):
        for identity in ("Claude <noreply@anthropic.com>", "robbie <noreply@anthropic.com>",
                         "Claude Code <me@example.com>",
                         "claude[bot] <1+claude[bot]@users.noreply.github.com>",
                         "copilot-swe-agent[bot] <1+Copilot@users.noreply.github.com>"):
            with self.subTest(identity=identity):
                self.assertTrue(check_rules.AI_IDENTITY.search(identity))
        for identity in ("kero <kero@users.noreply.github.com>", "GitHub <noreply@github.com>",
                         "Claude Dupont <claude@example.com>", "Claude <claude@example.com>",
                         "Jane <jane.codex@example.com>", "Jean Copilot <jean@example.com>", "dependabot[bot] <support@github.com>"):
            with self.subTest(identity=identity):
                self.assertFalse(check_rules.AI_IDENTITY.search(identity))

    def test_checks_author_and_committer(self):
        with tempfile.TemporaryDirectory() as tmp:
            person = {"NAME": "t", "EMAIL": "t@example.com"}
            ai = {"NAME": "Claude", "EMAIL": "noreply@anthropic.com"}

            def commit(author, committer):
                env = {**os.environ,
                       **{f"GIT_AUTHOR_{k}": v for k, v in author.items()},
                       **{f"GIT_COMMITTER_{k}": v for k, v in committer.items()}}
                subprocess.run(["git", "-C", tmp, "-c", "commit.gpgsign=false", "commit", "-q",
                                "--allow-empty", "-m", "Add seek to amctl"], check=True, env=env)
                return subprocess.run(["git", "-C", tmp, "rev-parse", "HEAD"], check=True,
                                      capture_output=True, text=True, encoding="utf-8").stdout.strip()

            subprocess.run(["git", "init", "-q", tmp], check=True)
            base = commit(ai, ai)
            commit(person, person)
            authored = commit(ai, person)
            committed = commit(person, ai)
            problems = check_rules.check_commits(base, committed, Path(tmp))
        self.assertEqual(len(problems), 2)
        self.assertTrue(problems[0].startswith(f"commit {committed[:12]}: the committer"))
        self.assertTrue(problems[1].startswith(f"commit {authored[:12]}: the author"))

    def test_own_sources_pass(self):
        # The patterns are built from pieces, so these files don't trip them.
        here = Path(__file__).resolve().parent
        for name in ("check_rules.py", "test_check_rules.py"):
            with self.subTest(name=name):
                text = (here / name).read_text(encoding="utf-8")
                self.assertEqual(check_rules.attribution_in(text), [])


class CommitMsg(unittest.TestCase):
    def test_the_hook_stops_the_commit(self):
        repo = check_rules.REPO
        with tempfile.TemporaryDirectory(prefix="scratter hook ") as folder:
            def git(*args: str) -> subprocess.CompletedProcess:
                return subprocess.run(
                    ["git", "-C", folder, "-c", "user.name=A Person", "-c", "user.email=a@example.org",
                     "-c", "commit.gpgsign=false", "-c", "core.hooksPath=.githooks", *args],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8")

            git("init", "-q")
            for name in (".githooks/commit-msg", "tools/check_rules/check_rules.py"):
                (Path(folder) / name).parent.mkdir(parents=True)
                shutil.copy(repo / name, Path(folder) / name)
            bad = git("commit", "--allow-empty", "-m", f"Add a thing\n\n{TRAILER}: Claude <a@b.c>")
            self.assertNotEqual(bad.returncode, 0, bad.stdout)
            self.assertIn("AI attribution", bad.stdout)
            good = git("commit", "--allow-empty", "-m", "Add a thing")
            self.assertEqual(good.returncode, 0, good.stdout)

    def test_ignores_comments_and_verbose_diff(self):
        msg = (
            "Add a thing\n\n"
            f"# On branch fix/{SESSION_HOST}-note\n"
            f"{check_rules.SCISSOR}\n"
            f"+{TRAILER}: Claude <noreply@anthropic.com>\n"
        )
        self.assertEqual(check_rules.attribution_in(check_rules.commit_msg_body(msg)), [])


class Includes(unittest.TestCase):
    def make_tree(self, root: Path):
        for folder in (*check_rules.PLATFORM_HEADER_DIRS, *check_rules.CEF_FREE_DIRS, "src/pal/linux", "src/pal/win32"):
            (root / folder).mkdir(parents=True, exist_ok=True)

    def test_flags_platform_headers_in_shared_code(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_tree(root)
            (root / "src/common/a.hpp").write_text("#include <unistd.h>\n#include <cstdint>\n")
            (root / "src/pal/interfaces/b.hpp").write_text('#  include "windows.h"\n')
            (root / "src/daemon/c.cpp").write_text("#include <pipewire/pipewire.h>\n")
            (root / "tools/d.cpp").write_text("#include <sys/socket.h>\n")
            (root / "src/daemon/e.cpp").write_text(
                "#include <Windows.h>\n#include <WinSock2.h>\n#include <WebView2.h>\n"
                "#include <wil/resource.h>\n#include <ShellAPI.h>\n")
            (root / "src/pal/linux/ok.cpp").write_text("#include <unistd.h>\n")
            (root / "src/pal/win32/ok.cpp").write_text("#include <Windows.h>\n#include <WebView2.h>\n")
            problems = check_rules.check_includes(root)
        self.assertEqual(len(problems), 9, problems)
        self.assertTrue(problems[0].startswith("src/daemon/c.cpp:1:"))

    def test_flags_cef_headers_in_code_am_ui_links(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_tree(root)
            (root / "src/client/a.cpp").write_text('#include "include/cef_app.h"\n')
            (root / "src/net/b.cpp").write_text('#include "include/wrapper/cef_helpers.h"\n')
            (root / "src/daemon/ok.cpp").write_text('#include "include/cef_app.h"\n')
            problems = check_rules.check_includes(root)
        self.assertEqual(len(problems), 2, problems)

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_includes(check_rules.REPO), [])


class Layers(unittest.TestCase):
    def make(self, root, files):
        for name, text in files.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(text)

    def test_flags_an_include_across_layers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make(root, {
                "src/common/a.hpp": "",
                "src/daemon/d.hpp": "",
                "src/net/n.hpp": '#include "common/a.hpp"\n',
                "src/client/c.cpp": '#include "common/a.hpp"\n#include "daemon/d.hpp"\n',
                "src/common/b.cpp": '#include "a.hpp"\n\n#include "net/n.hpp"\n',
            })
            problems = check_rules.check_layers(root)
        self.assertEqual([p.split(" may")[0] for p in problems],
                         ["src/client/c.cpp:2: src/client", "src/common/b.cpp:3: src/common"])

    def test_finds_includes_the_way_the_compiler_does(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make(root, {
                # Next to the file wins over an include root.
                "src/daemon/x.hpp": "",
                "tests/x.hpp": "",
                "src/daemon/a.cpp": '#include "x.hpp"\n#include "include/cef_app.h"\n',
                # Found under src/pal/interfaces/, which the client may use.
                "src/pal/interfaces/p.hpp": "",
                "src/client/b.cpp": '#include "p.hpp"\n',
                "src/pal/linux/l.hpp": "",
                "tools/amctl/c.cpp": '#include "pal/linux/l.hpp"\n',
            })
            problems = check_rules.check_layers(root)
        self.assertEqual(len(problems), 1)
        self.assertTrue(problems[0].startswith("tools/amctl/c.cpp:1: tools/amctl may not include "
                                               "from src/pal/linux"))

    def test_a_folder_needs_a_line(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make(root, {"src/newthing/a.cpp": ""})
            problems = check_rules.check_layers(root)
        self.assertEqual(problems, ["src/newthing/a.cpp: src/newthing has no line in LAYERS in check_rules.py"])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_layers(check_rules.REPO), [])


class Nolint(unittest.TestCase):
    def test_flags_bare_and_unexplained_nolints(self):
        text = (
            "int a; // NOLINT\n"                                 # no check names
            "int b; // NOLINT: it's fine\n"                      # still no check names
            "\n"
            "int c; // NOLINT(bugprone-foo)\n"                   # no reason
            "    // NOLINTNEXTLINE(bugprone-foo)\n"              # no reason (blank line above)
            "int d;\n"
        )
        self.assertEqual([n for n, _ in check_rules.nolint_problems_in(text)], [1, 2, 4, 5])

    def test_allows_named_nolints_with_a_reason(self):
        text = (
            "int a; // NOLINT(bugprone-foo): the reason\n"
            "// A copy on purpose: the callback may drop it.\n"
            "// NOLINTNEXTLINE(performance-unnecessary-copy-initialization)\n"
            "int b;\n"
            "// Using it after the move is the point.\n"
            "// NOLINTBEGIN(bugprone-use-after-move)\n"
            "// NOLINTEND(bugprone-use-after-move)\n"
            'const char* k = "NOLINT";\n'
        )
        self.assertEqual(check_rules.nolint_problems_in(text), [])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_nolint(check_rules.REPO), [])


class TestsRegistered(unittest.TestCase):
    def test_flags_a_test_file_cmake_doesnt_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tests").mkdir()
            (root / "tests/CMakeLists.txt").write_text("set(AM_TESTS\n    test_a\n)\n")
            for name in ("test_a.cpp", "test_ab.cpp", "helper.cpp"):
                (root / "tests" / name).write_text("")
            problems = check_rules.check_tests_registered(root)
        self.assertEqual(len(problems), 1)
        self.assertTrue(problems[0].startswith("tests/test_ab.cpp:"))

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_tests_registered(check_rules.REPO), [])


class Tracked(unittest.TestCase):
    def test_flags_secrets_and_blobs(self):
        bad = ["libwidevinecdm.so", ".env", "config/.env.local", "dev.token", "AuthKey_X.key", "AuthKey_X.p8",
               "third_party/cef/linux64/libcef.so", "build/x.pak", "a/credentials.json"]
        good = ["third_party/cef-patches/widevine-cdm-dir.patch", "third_party/cef-patches/README.md",
                "src/net/developer_token.hpp", "tests/data/catalog/song.json", "docs/keys.md"]
        problems = check_rules.tracked_problems_in(bad + good)
        self.assertEqual([p.split(":")[0] for p in problems], bad)

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_tracked(check_rules.REPO), [])


class Secrets(unittest.TestCase):
    # Put together here, so that this file holds nothing the check looks for.
    JWT = ".".join(("eyJ" + "hbGciOiJFUzI1NiJ9", "eyJ" + "pc3MiOiJURUFNIn0", "s_-a" * 21 + "ss"))
    BEGIN = "-----BEGIN " + "PRIVATE KEY-----"
    KEY_LINE = "M" * 64

    def test_flags_secrets(self):
        for text in (
            f'constexpr auto kToken = "{self.JWT}";',
            f"{self.BEGIN}\r\n{self.KEY_LINE}\r\n",
            f'"{self.BEGIN}\\n"\n    "{self.KEY_LINE}\\n"',
            f"{self.BEGIN.replace('PRIVATE', 'EC PRIVATE')}\n{self.KEY_LINE}\n",
        ):
            with self.subTest(text=text):
                self.assertEqual(len(check_rules.secrets_in(text.encode())), 1)

    def test_allows_made_up_ones(self):
        for text in (
            self.JWT[:-60],  # a signature too short to be real
            f"{self.BEGIN}\nMIGTAgEAMBMG\n",
            self.BEGIN.replace("PRIVATE", "PUBLIC") + "\n" + self.KEY_LINE,
        ):
            with self.subTest(text=text):
                self.assertEqual(check_rules.secrets_in(text.encode()), [])

    def test_names_the_line_but_not_the_secret(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            subprocess.run(["git", "-C", folder, "init", "-q"], check=True)
            (root / "notes.md").write_text(f"one\ntwo {self.JWT}\n", encoding="utf-8")
            (root / "deleted.md").write_text(self.JWT, encoding="utf-8")
            (root / "blob.bin").write_bytes(b"\0\x01" + self.JWT.encode() + b"\0")
            (root / "untracked.md").write_text(self.JWT, encoding="utf-8")
            subprocess.run(["git", "-C", folder, "add", "notes.md", "deleted.md", "blob.bin"], check=True)
            (root / "deleted.md").unlink()
            problems = check_rules.check_secrets(root)
        self.assertEqual(len(problems), 2)
        self.assertTrue(problems[0].startswith("blob.bin:1: "), problems[0])
        self.assertTrue(problems[1].startswith("notes.md:2: "), problems[1])
        for problem in problems:
            self.assertNotIn("eyJ", problem)

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_secrets(check_rules.REPO), [])


class ConflictMarkers(unittest.TestCase):
    def test_catches_each_marker(self):
        # Built up, so this file has none at the start of a line itself.
        for marker in ("<" * 7 + " HEAD", "|" * 7 + " 394e193", "=" * 7, ">" * 7 + " 32e25ee",
                       "<" * 7, ">" * 7):
            with self.subTest(marker):
                self.assertEqual(check_rules.conflict_markers_in(f"# Title\n{marker}\ntext\n"),
                                 [(2, marker)])
                self.assertEqual(check_rules.conflict_markers_in(f"# Title\r\n{marker}\r\n"),
                                 [(2, marker)])

    def test_leaves_what_only_looks_like_one(self):
        for line in ("=" * 6, "=" * 8, "=" * 7 + " text", "  " + "=" * 7, "<" * 8 + " HEAD",
                     "a " + "<" * 7 + " HEAD", "| a | b |", "<<<<<<<HEAD"):
            with self.subTest(line):
                self.assertEqual(check_rules.conflict_markers_in(line + "\n"), [])

    def test_reads_tracked_text_files_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", tmp], check=True)
            conflict = "<" * 7 + " HEAD\nours\n" + "=" * 7 + "\ntheirs\n" + ">" * 7 + " main\n"
            for name in ("README.md", "CMakeLists.txt", "page.js", "ci.yml"):
                (root / name).write_text(conflict, encoding="utf-8")
            (root / "image.png").write_bytes(b"\0\n" + b"=" * 7 + b"\n")
            subprocess.run(["git", "-C", tmp, "add", "."], check=True)
            (root / "untracked.md").write_text(conflict, encoding="utf-8")
            problems = check_rules.check_conflict_markers(root)
        self.assertEqual([p.split(": ")[0] for p in problems],
                         [f"{name}:{line}" for name in ("CMakeLists.txt", "README.md", "ci.yml", "page.js")
                          for line in (1, 3, 5)])

    def test_the_repo_has_none(self):
        self.assertEqual(check_rules.check_conflict_markers(check_rules.REPO), [])


class DocPaths(unittest.TestCase):
    def test_finds_backticked_paths_and_relative_links(self):
        text = ("See `src/common/crc32c.hpp`, `tests/test_*.cpp`, `src/pal/<os>/`, "
                "`build/x`, [spec](docs/SPECIFICATION.md#5), [web](https://x.org/a) "
                "and `docs/STATUS.md`.")
        self.assertEqual(check_rules.doc_paths_in(text),
                         ["src/common/crc32c.hpp", "docs/STATUS.md", "docs/SPECIFICATION.md"])

    def test_flags_missing_paths(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", tmp], check=True)
            (root / "src").mkdir()
            (root / "src/a.hpp").write_text("")
            (root / "README.md").write_text("`src/a.hpp` and `src/gone.hpp`, [b](src/a.hpp)\n")
            subprocess.run(["git", "-C", tmp, "add", "."], check=True)
            problems = check_rules.check_doc_paths(root)
        self.assertEqual(problems, ["README.md: names src/gone.hpp, which doesn't exist"])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_doc_paths(check_rules.REPO), [])


class CodePieces(unittest.TestCase):
    def kinds(self, text):
        return [(kind, body) for kind, _, body in check_rules.code_pieces(text) if kind != "code"]

    def test_splits_comments_and_literals(self):
        text = 'int a = 1\'000; // one "x"\nauto s = "a\\"b" + \'c\'; /* y\n z */ R"d(r)"q)d";\n'
        self.assertEqual(self.kinds(text), [
            ("comment", ' one "x"'), ("string", 'a\\"b'), ("char", "c"),
            ("comment", " y\n z "), ("string", 'r)"q')])

    def test_counts_lines(self):
        text = '/* a\nb */\n"one"\nR"(x\ny)"\n"two"\n'
        lines = [(kind, line) for kind, line, _ in check_rules.code_pieces(text) if kind == "string"]
        self.assertEqual(lines, [("string", 3), ("string", 4), ("string", 6)])

    def test_prefixed_literals(self):
        self.assertEqual(self.kinds("u8R\"(a)\" L'b' LR\"x(c)x\""),
                         [("string", "a"), ("char", "b"), ("string", "c")])

    def test_digit_separators_are_not_char_literals(self):
        self.assertEqual(self.kinds("int a = 1'000 + 0xFF'FF; auto c = u8'x' + U'y';"),
                         [("char", "x"), ("char", "y")])


class AppName(unittest.TestCase):
    def test_flags_the_name_in_literals(self):
        text = ('auto a = "scratterd";\n'
                'auto b = std::format("{}/Scratter.sock", dir);\n'
                'auto c = R"(SCRATTER)";\n')
        self.assertEqual(check_rules.app_names_in(text),
                         [(1, "scratterd"), (2, "Scratter"), (3, "SCRATTER")])

    def test_allows_the_name_in_comments_and_identifiers(self):
        text = ('// scratterd reads this\n/* "scratter" */\n'
                "const auto name = std::string(am::common::kDaemonName); // \"scratterd\"\n"
                "int scratter_count = 0;\n")
        self.assertEqual(check_rules.app_names_in(text), [])

    def test_skips_app_name_hpp_and_honours_the_allowlist(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for folder in ("src/common", "src/pal/linux", "tests"):
                (root / folder).mkdir(parents=True)
            (root / "src/common/app_name.hpp").write_text('#define X "scratter"\n')
            (root / "src/pal/linux/alsa_sink.cpp").write_text(
                'getenv("SCRATTER_ALSA_DEVICE");\nputs("scratterd");\n')
            (root / "tests/test_x.cpp").write_text('auto s = "SCRATTER_ALSA_DEVICE";\n')
            problems = check_rules.check_app_name(root)
        self.assertEqual([p.split(" hard")[0] for p in problems],
                         ["src/pal/linux/alsa_sink.cpp:2:", "tests/test_x.cpp:1:"])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_app_name(check_rules.REPO), [])


class LongStrings(unittest.TestCase):
    LIMIT = check_rules.MAX_STRING_BYTES

    def test_finds_a_literal_over_the_limit(self):
        over = "x" * (self.LIMIT + 1)
        text = f'int a;\nauto s = "{over}";\nauto r = R"html({over})html";\n'
        self.assertEqual(check_rules.long_strings_in(text), [(2, self.LIMIT + 1), (3, self.LIMIT + 1)])

    def test_allows_one_at_the_limit_and_a_split_one(self):
        full = "x" * self.LIMIT
        self.assertEqual(check_rules.long_strings_in(f'auto s = R"html({full})html"\nR"html({full})html";\n'), [])

    def test_counts_bytes_not_characters(self):
        text = 'auto s = "' + "\u00e9" * (self.LIMIT // 2 + 1) + '";\n'
        self.assertEqual(check_rules.long_strings_in(text), [(1, self.LIMIT + 2)])

    def test_ignores_long_comments(self):
        self.assertEqual(check_rules.long_strings_in("/*" + "x" * (self.LIMIT + 1) + "*/\n"), [])

    def test_names_the_file_and_line(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src/daemon").mkdir(parents=True)
            (root / "src/daemon/page.hpp").write_text("\n" + 'auto s = "' + "x" * (self.LIMIT + 1) + '";\n')
            problems = check_rules.check_long_strings(root)
        self.assertEqual([p.split(": ")[0] for p in problems], ["src/daemon/page.hpp:2"])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_long_strings(check_rules.REPO), [])


class PullRequest(unittest.TestCase):
    def test_a_good_pr_passes(self):
        for branch, text in (
            ("feature/12-x", "Does a thing.\n\nCloses #12"),
            ("fix/y", "fixes #3 and resolves scratterapp/scratter#4"),
            ("docs/z", "Resolved: #9"),
            ("test/a", "closed #1"),
            ("refactor/b", "Fix #2"),
            ("feature/c", "First step.\n\nPart of #4"),
            ("feature/d", "part of scratterapp/scratter#5"),
            ("dependabot/github_actions/actions-abc", "Bumps the actions group."),
        ):
            with self.subTest(branch=branch):
                self.assertEqual(check_rules.check_pr(branch, text, no_issue=False), [])

    def test_flags_the_branch_name(self):
        for branch in ("main", "my-change", "features/x", "Feature/x"):
            with self.subTest(branch=branch):
                self.assertEqual(len(check_rules.check_pr(branch, "Closes #1", no_issue=False)), 1)

    def test_flags_attribution(self):
        text = f"Closes #1\n\n{GENERATED} with [Claude Code](https://x)\n"
        problems = check_rules.check_pr("fix/x", text, no_issue=False)
        self.assertEqual(len(problems), 1)
        self.assertIn("AI attribution", problems[0])

    def test_needs_an_issue_unless_labelled(self):
        for text in ("No issue here.", "See #12", "Closes issue 12", "Part of issue 4", "part #4"):
            with self.subTest(text=text):
                self.assertEqual(len(check_rules.check_pr("fix/x", text, no_issue=False)), 1)
                self.assertEqual(check_rules.check_pr("fix/x", text, no_issue=True), [])

    def test_command_line(self):
        script = str(Path(check_rules.__file__))
        good = subprocess.run([sys.executable, "-I", script, "pr", "fix/x"], input="Closes #1",
                              capture_output=True, text=True, encoding="utf-8")
        bad = subprocess.run([sys.executable, "-I", script, "pr", "x", "--no-issue"], input="",
                             capture_output=True, text=True, encoding="utf-8")
        self.assertEqual((good.returncode, bad.returncode), (0, 1))


class CleanPullRequest(unittest.TestCase):
    MARKER = "<!-- claude-" + 'projects-attribution: {"github_login":"cocoa55"} -->'
    FOOTER = f"---\n_{GENERATED} by [Claude Code](https://{SESSION_HOST}/code)_"

    def test_removes_only_the_marker_and_footer(self):
        body = "Part of #1\n\n---\n\n- [x] Done  \n"
        for text, want in (
            (f"{self.MARKER}\n{body}", body),
            (f"{self.MARKER}\n\n{body}", body),
            (f"{body}\n\n{self.FOOTER}", body.rstrip("\n")),
            (f"{self.MARKER}\n{body}\n{self.FOOTER}\n\n{self.FOOTER}\n", body.rstrip("\n")),
            (f"{self.MARKER}\nA\n\nB\n\n{self.FOOTER}".replace("\n", "\r\n"), "A\r\n\r\nB"),
            (self.MARKER, ""),
            (self.FOOTER, ""),
        ):
            with self.subTest(text=text):
                self.assertEqual(check_rules.clean_description(text), want)

    def test_leaves_other_text_alone(self):
        for text in (
            "",
            "Closes #1\r\n\r\ntrailing spaces  \r\n\r\n",
            f"This removes:\n\n{self.MARKER}\n\nand\n\n{self.FOOTER}\n\nfrom descriptions.",
            f"Closes #1\n\n{GENERATED} with [Claude Code](https://x)",
            "<!-- What changed and why? -->\nCloses #1\n\n---\n_Thanks_",
        ):
            with self.subTest(text=text):
                self.assertEqual(check_rules.clean_description(text), text)

    def test_command_line_keeps_the_bytes(self):
        script = str(Path(check_rules.__file__))
        run = subprocess.run([sys.executable, "-I", script, "clean-description"],
                             input=f"{self.MARKER}\r\nCaf\u00e9\r\n".encode(), capture_output=True)
        self.assertEqual((run.returncode, run.stdout), (0, "Caf\u00e9\r\n".encode()))


class ProcReads(unittest.TestCase):
    ITERATOR = "std::string s{std::istreambuf_iterator<char>(in), {}};"

    def test_flags_the_iterator_only_where_proc_is_read(self):
        self.assertEqual(check_rules.proc_reads_in(f'std::ifstream in("/proc/1/stat");\n{self.ITERATOR}'), [2])
        self.assertEqual(check_rules.proc_reads_in(f'std::ifstream in("a.txt");\n{self.ITERATOR}'), [])
        self.assertEqual(check_rules.proc_reads_in('open("/proc/1/stat"); // not istreambuf_iterator'), [])

    def test_the_repo_has_none(self):
        self.assertEqual(check_rules.check_proc_reads(check_rules.REPO), [])


class TextEncoding(unittest.TestCase):
    def test_flags_a_call_that_reads_text_without_an_encoding(self):
        text = 'run(["gh"],\n    text=True)\nrun(["gh"], text=True, encoding="utf-8")\nrun(["gh"])\n'
        self.assertEqual(check_rules.text_without_encoding_in(text), [1])
        self.assertEqual(check_rules.text_without_encoding_in('subprocess.check_output(a, errors="replace")'), [1])
        self.assertEqual(check_rules.text_without_encoding_in('label(text=True)'), [])

    def test_the_repo_has_none(self):
        self.assertEqual(check_rules.check_text_encoding(check_rules.REPO), [])


class Banned(unittest.TestCase):
    def names(self, text, folder="src/daemon"):
        return [(line, name) for line, name, _ in check_rules.banned_in(text, folder)]

    def test_flags_banned_names_everywhere(self):
        text = ("#include <regex>\n#include <iostream>\n#include <sstream>\n"
                "std::cout << 1 << std::endl;\nint r = std::rand();\nsrand(1);\n"
                "sprintf(buf, \"x\");\nauto f = std::async([] {});\nint n = atoi(s);\n"
                "int m = ::atoi(s) + ::rand();\nwcscpy(d, s);\nint w = _wtoi(s);\nlstrcatW(d, s);\n"
                "_wtol(s);\n_wtof(s);\n_wtoi64(s);\n")
        self.assertEqual(self.names(text), [
            (1, "<regex>"), (2, "<iostream>"), (3, "<sstream>"), (4, "std::endl"), (5, "rand"),
            (6, "rand"), (7, "unsafe C string"), (8, "std::async"), (9, "unsafe C string"),
            (10, "rand"), (10, "unsafe C string"), (11, "unsafe C string"), (12, "unsafe C string"),
            (13, "unsafe C string"), (14, "unsafe C string"), (15, "unsafe C string"),
            (16, "unsafe C string")])

    def test_ignores_comments_literals_and_lookalikes(self):
        text = ("// std::regex is slow\n/* #include <iostream> */\nauto s = \"std::endl\";\n"
                "int x = brand(1) + operand(2) + gen.rand(3) + my_atoi(s) + foo::rand();\n"
                "int y = p->atoi(s) + lib::atoi(s) + wcscpy_s(d, n, s);\n"
                "std::snprintf(buf, n, \"%d\", 1);\n")
        self.assertEqual(self.names(text), [])

    def test_hot_folders_ban_more(self):
        text = ("std::function<void()> f;\nstd::shared_ptr<int> p;\nstd::mutex m;\n"
                "std::counting_semaphore<4> s{0};\nstd::latch l{1};\n")
        self.assertEqual(self.names(text, "src/daemon"), [])
        self.assertEqual(self.names(text, "src/client/views"), [])
        self.assertEqual(self.names(text, "src/common"),
                         [(1, "std::function"), (2, "std::shared_ptr"), (3, "lock"), (4, "lock"),
                          (5, "lock")])
        self.assertEqual(len(self.names(text, "src/daemon/audio_engine")), 5)

    def test_an_allow_needs_the_name_and_a_reason(self):
        text = ("#include <iostream> // check_rules: allow(<iostream>) reads std::cin\n"
                "// check_rules: allow(std::endl) the flush is the point\nstd::endl;\n"
                "std::endl; // check_rules: allow(<regex>) wrong name\n"
                "std::endl; // check_rules: allow(std::endl)\n")
        problems = check_rules.banned_in(text, "tools/amapi")
        self.assertEqual([(line, problem.split(": ")[0]) for line, _, problem in problems],
                         [(4, "std::endl is banned here"), (5, "allow(std::endl) without a reason")])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_banned(check_rules.REPO), [])


class Cloexec(unittest.TestCase):
    def test_flags_missing_cloexec_and_banned_calls(self):
        text = (
            "int a = ::open(p, O_RDONLY);\n"
            "int b = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);\n"
            "int c = ::accept(fd, nullptr, nullptr);\n"
            "int d = ::pipe(fds);\n"
            "int e = ::eventfd(0, EFD_NONBLOCK);\n"
            "int f = ::accept4(fd, nullptr, nullptr,\n"
            "                  SOCK_NONBLOCK);\n"
        )
        found = check_rules.cloexec_in(text)
        self.assertEqual([line for line, _ in found], [1, 2, 3, 4, 5, 6])

    def test_allows_cloexec_and_annotated_exceptions(self):
        text = (
            "int a = ::open(p, join_flags<int>(O_WRONLY, O_CLOEXEC), 0600);\n"
            "int b = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);\n"
            "int c = ::accept4(fd, nullptr, nullptr,\n"
            "                  SOCK_CLOEXEC | SOCK_NONBLOCK);\n"
            "int d = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);\n"
            "auto x = LoopbackListener::open();\n"
            "auto y = IpcListener::accept();\n"
            "// ::open(p, O_RDONLY) in a comment\n"
            "const char* s = \"::pipe(fds)\";\n"
            "int e = ::open(p, O_RDONLY); // check_rules: allow(cloexec) passed to child\n"
        )
        self.assertEqual(check_rules.cloexec_in(text), [])

    def test_allow_needs_a_reason(self):
        found = check_rules.cloexec_in("int a = ::open(p, O_RDONLY); // check_rules: allow(cloexec)\n")
        self.assertEqual(len(found), 1)
        self.assertIn("without a reason", found[0][1])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_cloexec(check_rules.REPO), [])


class ClientPlatformWords(unittest.TestCase):
    def test_flags_os_terms_in_strings_only(self):
        text = (
            '// GNOME Keyring and Wayland in a comment\n'
            'const char* a = "Unlock GNOME Keyring";\n'
            'const char* b = "Open Credential Manager";\n'
            'const char* c = "Use D-Bus here";\n'
            'const char* d = "Password store locked";\n'
            'const char* e = "X11"; // check_rules: allow(client-platform-words) test only\n'
        )
        found = check_rules.client_platform_words_in(text)
        self.assertEqual([line for line, _ in found], [2, 3, 4])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_client_platform_words(check_rules.REPO), [])


class CiWorkflows(unittest.TestCase):
    SHA = "a" * 40

    def test_flags_unpinned_bare_cache_unguarded_save_and_persisted_creds(self):
        text = (
            "jobs:\n"
            "  build:\n"
            "    steps:\n"
            "      - uses: actions/checkout@v4\n"
            f"      - uses: actions/cache@{self.SHA}\n"
            "        with:\n"
            "          path: .cache\n"
            f"      - uses: actions/cache/save@{self.SHA}\n"
            "        with:\n"
            "          path: .cache\n"
            f"      - uses: actions/checkout@{self.SHA}\n"
        )
        found = check_rules.ci_workflow_problems_in(text)
        self.assertEqual([line for line, _ in found], [4, 4, 5, 8, 11])

    def test_allows_hardened_steps(self):
        text = (
            "jobs:\n"
            "  build:\n"
            "    steps:\n"
            f"      - uses: actions/checkout@{self.SHA}\n"
            "        with:\n"
            "          persist-credentials: false\n"
            "      - uses: ./.github/actions/configure\n"
            f"      - uses: actions/cache/restore@{self.SHA}\n"
            "        with:\n"
            "          path: .cache\n"
            "      - if: github.ref == 'refs/heads/main'\n"
            f"        uses: actions/cache/save@{self.SHA}\n"
            "        with:\n"
            "          path: .cache\n"
        )
        self.assertEqual(check_rules.ci_workflow_problems_in(text), [])

    def test_repo_is_clean(self):
        self.assertEqual(check_rules.check_ci_workflows(check_rules.REPO), [])


if __name__ == "__main__":
    unittest.main()
