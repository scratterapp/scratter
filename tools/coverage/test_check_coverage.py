#!/usr/bin/env python3
"""Tests for check_coverage.py. ctest runs them as check_coverage_tests."""

import contextlib
import importlib.util
import io
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("check_coverage", HERE / "check_coverage.py")
check_coverage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check_coverage)


def key(path: str) -> str:
    """parse_gcov resolves paths, which on Windows puts a drive in front."""
    return str(Path(path).resolve())


class ParseGcov(unittest.TestCase):
    def parse(self, *outputs: str) -> dict:
        counts: dict = {}
        for text in outputs:
            check_coverage.parse_gcov(text, counts)
        return counts

    def test_reads_ran_never_ran_and_not_code(self):
        counts = self.parse(
            "        -:    0:Source:/r/a.cpp\n"
            "        -:    0:Graph:a.gcno\n"
            "        -:    1:#include <x>\n"
            "        5:    2:int f() {\n"
            "    #####:    3:    return g();\n"
            "    =====:    4:    throw;\n"
            "       2*:    5:}\n")
        self.assertEqual(counts[key("/r/a.cpp")], {2: True, 3: False, 4: False, 5: True})

    def test_a_line_counts_as_run_if_any_translation_unit_ran_it(self):
        counts = self.parse("        -:    0:Source:/r/h.hpp\n    #####:    7:x();\n",
                            "        -:    0:Source:/r/h.hpp\n        3:    7:x();\n",
                            "        -:    0:Source:/r/h.hpp\n    #####:    7:x();\n")
        self.assertEqual(counts[key("/r/h.hpp")], {7: True})

    def test_keeps_files_apart(self):
        counts = self.parse("        -:    0:Source:/r/a.cpp\n        1:    1:a\n"
                            "        -:    0:Source:/r/b.cpp\n    #####:    1:b\n")
        self.assertEqual(counts[key("/r/a.cpp")], {1: True})
        self.assertEqual(counts[key("/r/b.cpp")], {1: False})

    def test_source_lines_with_colons_dont_confuse_it(self):
        counts = self.parse("        -:    0:Source:/r/a.cpp\n        4:   12:    std::string s = \"a:1:b\";\n")
        self.assertEqual(counts[key("/r/a.cpp")], {12: True})

    def test_ignores_template_instantiation_headers_and_separators(self):
        counts = self.parse("        -:    0:Source:/r/t.hpp\n"
                            "        1:    3:T f() {\n"
                            "------------------\n"
                            "_Z1fIiEvv:\n"
                            "        1:    3:T f() {\n"
                            "------------------\n")
        self.assertEqual(counts[key("/r/t.hpp")], {3: True})


class ChangedLines(unittest.TestCase):
    def changed(self, diff: str) -> dict:
        result = mock.Mock(stdout=diff)
        with mock.patch.object(check_coverage.subprocess, "run", return_value=result):
            return check_coverage.changed_lines("origin/main")

    def test_reads_added_lines_from_hunks(self):
        diff = ("diff --git a/src/a.cpp b/src/a.cpp\n--- a/src/a.cpp\n+++ b/src/a.cpp\n"
                "@@ -3,0 +4,2 @@\n+x\n+y\n@@ -10 +12 @@\n-old\n+new\n")
        self.assertEqual(self.changed(diff), {"src/a.cpp": {4, 5, 12}})

    def test_a_hunk_that_only_deletes_changes_no_line(self):
        diff = "+++ b/src/a.cpp\n@@ -3,2 +2,0 @@\n-x\n-y\n"
        self.assertEqual(self.changed(diff), {})

    def test_skips_deleted_and_non_cpp_files(self):
        diff = ("+++ /dev/null\n@@ -1,3 +0,0 @@\n-a\n"
                "+++ b/src/notes.md\n@@ -0,0 +1 @@\n+text\n"
                "+++ b/src/b.hpp\n@@ -0,0 +1,3 @@\n+a\n+b\n+c\n")
        self.assertEqual(self.changed(diff), {"src/b.hpp": {1, 2, 3}})


class ReasonNotCounted(unittest.TestCase):
    def test_counts_a_file_this_build_runs(self):
        self.assertIsNone(check_coverage.reason_not_counted("src/common/ring.hpp", built=True))

    def test_leaves_out_a_folder_this_build_doesnt_compile(self):
        self.assertIn("Windows-only", check_coverage.reason_not_counted("src/pal/win32/a.cpp", built=False))

    def test_a_file_missing_from_both_lists_has_no_reason(self):
        self.assertIsNone(check_coverage.reason_not_counted("src/pal/linux/new.cpp", built=False))

    def test_leaves_out_an_unreachable_stub_even_when_built(self):
        for path, why in check_coverage.UNREACHABLE_STUBS.items():
            self.assertTrue(why)
            self.assertEqual(check_coverage.reason_not_counted(path, built=True), why)

    def test_an_unreachable_stub_is_a_whole_file_not_a_folder(self):
        for path in check_coverage.UNREACHABLE_STUBS:
            self.assertTrue(path.endswith((".cpp", ".cc")), path)
            self.assertTrue((check_coverage.REPO / path).is_file(), path)
        self.assertIsNone(check_coverage.reason_not_counted("src/pal/linux/web_view_none.hpp", built=True))

class Marker(unittest.TestCase):
    def test_reads_the_reason_at_the_end_of_a_line(self):
        for line in ("    recover();  // coverage: no sound card in CI",
                     "    x = 1'000'000 + '\\'';  // coverage: no sound card in CI",
                     '    log("// no");  // coverage: no sound card in CI'):
            self.assertEqual(check_coverage.marker_reason(line), "no sound card in CI", line)

    def test_a_marker_without_a_reason_reads_as_empty(self):
        for line in ("f();  // coverage:", "f();  // coverage:   ", "f();  // coverage: -"):
            self.assertEqual(check_coverage.marker_reason(line), "", line)

    def test_a_marker_inside_a_string_or_mid_line_doesnt_count(self):
        for line in ('log("// coverage: x");',
                     'log("\\" // coverage: x");',
                     "f(); /* // coverage: x */ g();",
                     "f();  // see // coverage: x",
                     "f();  /* coverage: x */",
                     "f();  // coverage is thin here"):
            self.assertIsNone(check_coverage.marker_reason(line), line)


class Main(unittest.TestCase):
    def run_check(self, source: str, ran: dict) -> tuple[int, str]:
        """Runs main() on a file whose every line changed; ran is gcov's line -> whether it ran."""
        with tempfile.TemporaryDirectory() as folder:
            repo = Path(folder).resolve()
            (repo / "src").mkdir()
            (repo / "src/a.cpp").write_text(source, encoding="utf-8")
            changed = {"src/a.cpp": set(range(1, len(source.splitlines()) + 1))}
            counts = {str(repo / "src/a.cpp"): ran}
            out = io.StringIO()
            with mock.patch.object(check_coverage, "REPO", repo), \
                    mock.patch.object(check_coverage, "changed_lines", return_value=changed), \
                    mock.patch.object(check_coverage, "line_counts", return_value=counts), \
                    mock.patch.object(check_coverage.sys, "argv", ["check", "--base", "b"]), \
                    contextlib.redirect_stdout(out):
                status = check_coverage.main()
        return status, out.getvalue()

    def test_skips_a_marked_line_and_prints_the_count(self):
        status, out = self.run_check("a();\nb();  // coverage: no sound card\n"
                                     "c();  // coverage: no session\n",
                                     {1: True, 2: False, 3: False})
        self.assertEqual(status, 0, out)
        self.assertIn("src/a.cpp:2: skipped (no sound card)", out)
        self.assertIn("src/a.cpp:3: skipped (no session)", out)
        self.assertIn("skipped 2 changed lines", out)
        self.assertIn("1 of 1 changed lines ran", out)

    def test_an_unmarked_line_that_never_ran_still_counts(self):
        status, out = self.run_check("a();  // coverage: no sound card\nb();\n", {1: False, 2: False})
        self.assertEqual(status, 1, out)
        self.assertIn("never ran: 2", out)
        self.assertIn("skipped 1 changed line marked", out)

    def test_fails_on_a_marker_without_a_reason(self):
        status, out = self.run_check("a();\nb();  // coverage:\n", {1: True, 2: True})
        self.assertEqual(status, 1, out)
        self.assertIn("src/a.cpp:2: `// coverage:` without a reason", out)


if __name__ == "__main__":
    unittest.main()
