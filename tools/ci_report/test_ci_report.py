#!/usr/bin/env python3
"""Tests ci_report.py's arithmetic on made-up runs. ctest runs this as ci_report_tests."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ci_report  # noqa: E402


def job(name, start, end, conclusion="success", attempt=1, steps=()):
    return {"name": name, "started_at": f"2026-12-20T10:{start:02}:00Z", "completed_at": f"2026-12-20T10:{end:02}:00Z",
            "conclusion": conclusion, "run_attempt": attempt, "steps": list(steps)}


def run(sha="a" * 40, event="pull_request"):
    return {"head_sha": sha, "event": event, "created_at": "2026-12-20T10:00:00Z"}


FIRST = job(ci_report.FIRST_JOB, 1, 2)


class Percentile(unittest.TestCase):
    def test_is_the_nearest_rank(self):
        self.assertEqual(ci_report.percentile(list(range(1, 11)), 50), 5)
        self.assertEqual(ci_report.percentile(list(range(1, 11)), 90), 9)
        self.assertEqual(ci_report.percentile([7.0], 90), 7.0)


class RunTimes(unittest.TestCase):
    def test_waiting_counts_only_in_the_wall_time(self):
        times = ci_report.run_times(run(), [FIRST, job(ci_report.BUILD_JOB, 5, 9), job("Windows build", 20, 26)])
        self.assertEqual(times["wall"], 26)
        self.assertEqual(times["running"], 7)
        self.assertEqual(times["machine"], 11)

    def test_a_second_try_does_not_count(self):
        jobs = [FIRST, job(ci_report.BUILD_JOB, 2, 6, "failure"), job(ci_report.BUILD_JOB, 40, 50, attempt=2)]
        self.assertEqual(ci_report.run_times(run(), jobs)["wall"], 6)

    def test_cancelled_and_documentation_runs_are_left_out(self):
        self.assertIsNone(ci_report.run_times(run(), [FIRST, job(ci_report.BUILD_JOB, 2, 3, "cancelled")]))
        self.assertIsNone(ci_report.run_times(run(), [FIRST, job(ci_report.BUILD_JOB, 2, 2, "skipped")]))


class Flaky(unittest.TestCase):
    def test_needs_both_results_on_one_commit(self):
        runs = [(run("a"), [job("x", 1, 2, "failure"), job("x", 3, 4, attempt=2), job("y", 1, 2, "failure")]),
                (run("b"), [job("y", 1, 2)])]
        self.assertEqual(ci_report.flaky_jobs(runs), ([("a", "x")], 3))


class Summary(unittest.TestCase):
    def test_says_whether_the_target_was_met(self):
        fast = [(run(), [FIRST, job(ci_report.BUILD_JOB, 2, 4)])]
        slow = [(run(), [FIRST, job(ci_report.BUILD_JOB, 2, 14)])]
        self.assertIn("under 5 min: met (4.0 min)", ci_report.summarize(fast, []))
        self.assertIn("under 5 min: missed (14.0 min)", ci_report.summarize(slow, []))

    def test_no_runs_is_not_an_error(self):
        self.assertIn("no data", ci_report.summarize([], []))


if __name__ == "__main__":
    unittest.main()
