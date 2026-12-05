#!/usr/bin/env python3
"""Tests for check_coverage.py's parsing. ctest runs them as check_coverage_tests."""

import importlib.util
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


if __name__ == "__main__":
    unittest.main()
