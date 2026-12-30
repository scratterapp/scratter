#!/usr/bin/env python3
"""Tests ci_report.py's arithmetic on made-up runs. ctest runs this as ci_report_tests."""

import contextlib
import io
import sys
import unittest
from pathlib import Path
from unittest import mock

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


    def test_a_job_that_timed_out_failed(self):
        runs = [(run("a"), [job("x", 1, 30, "timed_out"), job("x", 31, 32, attempt=2)])]
        self.assertEqual(ci_report.flaky_jobs(runs), ([("a", "x")], 1))


class Timeouts(unittest.TestCase):
    def test_a_cancelled_job_with_the_annotation_timed_out(self):
        jobs = [job("slow", 0, 30, "cancelled"), job("replaced", 0, 30, "cancelled"), job("short", 0, 4, "cancelled")]
        note = {"slow": "The job has exceeded the maximum execution time of 30m0s", "replaced": "The run was canceled"}
        ci_report.mark_timeouts(jobs, lambda j: [{"message": note[j["name"]]}])
        self.assertEqual([j["conclusion"] for j in jobs], ["timed_out", "cancelled", "cancelled"])

    def test_the_run_counts(self):
        times = ci_report.run_times(run(), [FIRST, job(ci_report.BUILD_JOB, 2, 6), job("slow", 2, 32, "timed_out")])
        self.assertEqual(times["wall"], 32)


class Fetch(unittest.TestCase):
    SINCE, UNTIL = ci_report.parse_time("2026-12-01"), ci_report.parse_time("2026-12-30")

    def test_a_cancelled_run_counts_only_with_an_earlier_try_or_a_timeout(self):
        runs = [{"id": 1, "status": "completed", "conclusion": "cancelled", "run_attempt": 1},
                {"id": 2, "status": "completed", "conclusion": "cancelled", "run_attempt": 2}]

        def answer(path):
            return {"jobs": []} if "/jobs" in path else {"workflow_runs": runs, "total_count": 2}
        with mock.patch.object(ci_report, "gh_api", answer):
            found = ci_report.fetch_runs("a/b", self.SINCE, self.UNTIL)
        self.assertEqual([run["id"] for run, _ in found], [2])

    def test_given_commits_only_their_pull_request_runs_and_main_are_asked_about(self):
        def listed(number, event, sha):
            return {"id": number, "status": "completed", "conclusion": "success", "run_attempt": 1, "event": event, "head_sha": sha}
        runs = [listed(1, "pull_request", "last"), listed(2, "pull_request", "earlier"), listed(3, "push", "main")]
        asked = []

        def answer(path):
            if "/jobs" not in path:
                return {"workflow_runs": runs, "total_count": 3}
            asked.append(path.split("/runs/")[1].split("/")[0])
            return {"jobs": []}
        with mock.patch.object(ci_report, "gh_api", answer):
            found = ci_report.fetch_runs("a/b", self.SINCE, self.UNTIL, {"last"})
        self.assertEqual([run["id"] for run, _ in found], [1, 3])
        self.assertEqual(sorted(asked), ["1", "3"])

    def test_says_when_pull_requests_are_left_out(self):
        pull = {"merged_at": "2026-12-02T00:00:00Z", "updated_at": "2026-12-02T00:00:00Z", "user": {"type": "User"}}
        for size, noted in ((100, True), (99, False)):
            said = io.StringIO()
            with mock.patch.object(ci_report, "gh_api", lambda _: [pull] * size), contextlib.redirect_stderr(said):
                ci_report.fetch_merged_pulls("a/b", self.SINCE, self.UNTIL)
            self.assertEqual("only the 1000" in said.getvalue(), noted)


class Steps(unittest.TestCase):
    def test_only_the_first_try_of_a_run_that_built_counts(self):
        step = {"name": "Build", "conclusion": "success", "started_at": "2026-12-20T10:01:00Z",
                "completed_at": "2026-12-20T10:03:00Z"}
        built = [job(ci_report.BUILD_JOB, 1, 4, steps=[step]), job(ci_report.BUILD_JOB, 5, 9, attempt=2, steps=[step])]
        documentation = [job("CLAUDE.md rules", 1, 4, steps=[step])]
        self.assertEqual(ci_report.step_times([(run(), built), (run(), documentation)]),
                         {(ci_report.BUILD_JOB, "Build"): [2.0]})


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
