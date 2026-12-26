#!/usr/bin/env python3
"""Tests for mutation_report.py. ctest runs them as mutation_report_tests."""

import importlib.util
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from contextlib import closing
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("mutation_report", HERE / "mutation_report.py")
mutation_report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mutation_report)

FAILED, PASSED, TIMED_OUT = 1, 2, 3


def write_report(path: Path, rows: list[tuple]) -> None:
    """A .sqlite file with the columns of Mull's mutant table that the report reads."""
    with closing(sqlite3.connect(path)) as db:
        db.execute("CREATE TABLE mutant (mutant_id TEXT, mutator TEXT, filename TEXT, directory TEXT,"
                   " line_number INT, column_number INT, end_line_number INT, end_column_number INT,"
                   " execution_status INT, exit_status INT, duration INT, stdout TEXT, stderr TEXT,"
                   " mutation_replacement TEXT, run_identity TEXT)")
        for filename, line, column, mutator, replacement, status in rows:
            mutant_id = f"{mutator}:{filename}:{line}:{column}"
            db.execute("INSERT INTO mutant (mutant_id, mutator, filename, line_number, column_number,"
                       " execution_status, mutation_replacement) VALUES (?, ?, ?, ?, ?, ?, ?)",
                       (mutant_id, mutator, filename, line, column, status, replacement))
        db.commit()


class Report(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_a_mutant_one_binary_catches_is_caught(self):
        header = "/home/runner/work/scratter/scratter/src/common/crc32c.hpp"
        write_report(self.dir / "test_crc32c.sqlite", [
            (header, 10, 5, "cxx_add_to_sub", "-", FAILED),
            (header, 20, 3, "cxx_le_to_lt", "<", PASSED),
        ])
        write_report(self.dir / "test_ipc_framing.sqlite", [
            (header, 10, 5, "cxx_add_to_sub", "-", PASSED),
            (header, 20, 3, "cxx_le_to_lt", "<", PASSED),
            ("/r/src/daemon/playback.cpp", 7, 1, "cxx_remove_void_call", "", TIMED_OUT),
        ])
        mutants = mutation_report.read_reports(self.dir)
        status = {(m.path, m.line): m.caught for m in mutants.values()}
        self.assertEqual(status, {("src/common/crc32c.hpp", 10): True,
                                  ("src/common/crc32c.hpp", 20): False,
                                  ("src/daemon/playback.cpp", 7): True})

        lines = mutation_report.report(mutants)
        self.assertEqual(lines[0].split(".**")[0], "**2 of 3 mutants caught (67%)")
        self.assertIn("| `src/common/crc32c.hpp` | 1 of 2 | 1 |", lines)
        self.assertIn("src/common/crc32c.hpp:20:3: cxx_le_to_lt -> <", lines)
        self.assertNotIn("src/common/crc32c.hpp:10:5: cxx_add_to_sub -> -", lines)

    def test_paths_are_made_repo_relative(self):
        self.assertEqual(mutation_report.relative("/repo/src/common/a.hpp"), "src/common/a.hpp")
        self.assertEqual(mutation_report.relative("/x/src/y/src/daemon/b.cpp"), "src/daemon/b.cpp")
        self.assertEqual(mutation_report.relative("/elsewhere/c.cpp"), "/elsewhere/c.cpp")

    def test_command_line_writes_the_summary_and_fails_on_no_results(self):
        script = str(HERE / "mutation_report.py")
        empty = subprocess.run([sys.executable, "-I", script, str(self.dir)],
                               capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(empty.returncode, 1)

        write_report(self.dir / "test_x.sqlite", [("/r/src/common/a.hpp", 1, 1, "cxx_eq_to_ne", "!=", PASSED)])
        summary = self.dir / "summary.md"
        result = subprocess.run([sys.executable, "-I", script, str(self.dir), "--summary", str(summary)],
                                capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0)
        self.assertIn("0 of 1 mutants caught", result.stdout)
        self.assertTrue(summary.read_text(encoding="utf-8").startswith("## Mutation testing\n"))


if __name__ == "__main__":
    unittest.main()
