#!/usr/bin/env python3
"""Prints how long pull requests wait for CI, which job is slowest, and how often a check is flaky.

    tools/ci_report/ci_report.py                                  the last 7 days, and the 7 before
    tools/ci_report/ci_report.py --since 2026-12-19 --until 2026-12-26T00:27
    tools/ci_report/ci_report.py --since 2026-12-19 --merged      fewer requests

It reads GitHub's run history with `gh api`, so gh has to be signed in, and prints
Markdown. That's a request for every run, and a workflow's own token gets 1000 an hour. With
--merged, of the pull request runs only those of a merged pull request's last commit count
(weekly-report.yml), so what failed on an earlier commit isn't in the flake rate. The two columns of times mean:

  push to done     from the push until the last job ended, waiting for runners included
  without waiting  "Detect platform changes" plus the longest job after it: what the
                   same run takes when every job gets a runner at once

Only the first try of each run counts towards times, and runs that were cancelled
or built nothing (documentation only) don't. GitHub also says "cancelled" for a job that ran
into its timeout; those are told apart by their annotation and do count, as failed. Runs still going aren't counted, and those
are the slow ones, so a period that ends now looks a little too fast. A job is flaky when it failed and passed on
the same commit, so a failure nobody re-ran isn't in the flake rate.

Exits 0 whatever the numbers are; it reports, it doesn't gate.
"""

import argparse
import collections
import concurrent.futures
import datetime
import json
import math
import subprocess
import sys

FIRST_JOB = "Detect platform changes"
BUILD_JOB = "Linux build (linux-debug)"
TARGET_P90_MIN = 5.0
FINISHED = ("success", "failure", "timed_out")
MIN_RANKED = 5  # fewer runs than this say too little to call a job or step the slowest
SHORTEST_TIMEOUT_MIN = 5.0  # timeout-minutes in ci.yml; a job cancelled sooner didn't run into it
TIMEOUT_NOTE = "exceeded the maximum execution time"
MAX_PAGES = 10  # GitHub lists at most 1000 runs per query


def parse_time(text: str) -> datetime.datetime:
    time = datetime.datetime.fromisoformat(text.replace("Z", "+00:00"))
    return time if time.tzinfo else time.replace(tzinfo=datetime.timezone.utc)


def minutes(start: str, end: str) -> float:
    return (parse_time(end) - parse_time(start)).total_seconds() / 60


def percentile(values: list[float], percent: int) -> float:
    """The nearest-rank percentile: always one of the values."""
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * percent / 100) - 1)]


def p50_p90(values: list[float], unit: str = "min") -> str:
    if not values:
        return "no data"
    return f"{percentile(values, 50):.1f} / {percentile(values, 90):.1f} {unit} (n={len(values)})"


def run_times(run: dict, jobs: list[dict]) -> dict | None:
    """The times of a run's first try, or None if it was cancelled or built nothing."""
    first = [j for j in jobs if j["run_attempt"] == 1]
    if any(j["conclusion"] == "cancelled" for j in first):
        return None
    lengths = {j["name"]: minutes(j["started_at"], j["completed_at"]) for j in first if j["conclusion"] in FINISHED}
    if BUILD_JOB not in lengths:
        return None
    before = lengths.get(FIRST_JOB, 0.0)
    after = [length for name, length in lengths.items() if name != FIRST_JOB]
    ended = max(j["completed_at"] for j in first if j["conclusion"] in FINISHED)
    return {"wall": minutes(run["created_at"], ended), "running": before + max(after), "machine": sum(lengths.values()),
            "jobs": lengths}


def flaky_jobs(runs: list[tuple[dict, list[dict]]]) -> tuple[list[tuple[str, str]], int]:
    """The (commit, job) pairs that both failed and passed, and how many pairs there were."""
    results = collections.defaultdict(set)
    for run, jobs in runs:
        for job in jobs:
            if job["conclusion"] in FINISHED:
                results[run["head_sha"], run["event"], job["name"]].add(job["conclusion"] == "success")
    flaky = [(sha, name) for (sha, _, name), seen in results.items() if len(seen) == 2]
    return sorted(flaky, key=lambda pair: pair[1]), len(results)


def step_times(runs: list[tuple[dict, list[dict]]]) -> dict[tuple[str, str], list[float]]:
    times = collections.defaultdict(list)
    for run, jobs in runs:
        if run_times(run, jobs) is None:
            continue
        for job in jobs:
            if job["run_attempt"] != 1:
                continue
            for step in job.get("steps", []):
                if step["conclusion"] == "success" and step["started_at"] and step["completed_at"]:
                    times[job["name"], step["name"]].append(minutes(step["started_at"], step["completed_at"]))
    return times


def summarize(runs: list[tuple[dict, list[dict]]], pulls: list[dict]) -> str:
    lines = []
    pull_runs = [(run, jobs) for run, jobs in runs if run["event"] == "pull_request"]
    for event, label in (("pull_request", "Pull request"), ("push", "main")):
        times = [t for run, jobs in runs if run["event"] == event and (t := run_times(run, jobs))]
        lines.append(f"- {label} runs, p50 / p90: push to done {p50_p90([t['wall'] for t in times])}, "
                     f"without waiting {p50_p90([t['running'] for t in times])}, "
                     f"runner time {p50_p90([t['machine'] for t in times])}")
        if event == "pull_request" and times:
            p90 = percentile([t["wall"] for t in times], 90)
            verdict = "met" if p90 < TARGET_P90_MIN else "missed"
            lines.append(f"- Target, pull request p90 under {TARGET_P90_MIN:.0f} min: {verdict} ({p90:.1f} min)")
            jobs = collections.defaultdict(list)
            for time in times:
                for name, length in time["jobs"].items():
                    jobs[name].append(length)
            slowest = sorted(((n, v) for n, v in jobs.items() if len(v) >= MIN_RANKED or len(times) < MIN_RANKED), key=lambda item: -percentile(item[1], 90))[:3]
            lines.append("- Slowest pull request jobs: " + "; ".join(f"{n} {p50_p90(v)}" for n, v in slowest))
            steps = sorted(((k, v) for k, v in step_times(pull_runs).items() if len(v) >= MIN_RANKED or len(times) < MIN_RANKED), key=lambda item: -percentile(item[1], 90))[:3]
            lines.append("- Slowest pull request steps: " + "; ".join(f"{j}, {s} {p50_p90(v)}" for (j, s), v in steps))
    flaky, checked = flaky_jobs(runs)
    rate = 100 * len(flaky) / checked if checked else 0.0
    lines.append(f"- Flake rate: {rate:.2f}% ({len(flaky)} of {checked} jobs failed and passed on the same commit)")
    lines += [f"  - {name} at {sha[:8]}" for sha, name in flaky]
    hours = [minutes(p["created_at"], p["merged_at"]) / 60 for p in pulls]
    lines.append(f"- Pull request opened to merged, p50 / p90: {p50_p90(hours, 'h')}")
    return "\n".join(lines)


def gh_api(path: str) -> dict | list:
    result = subprocess.run(["gh", "api", path], capture_output=True, text=True, encoding="utf-8", check=False)
    if result.returncode != 0:
        sys.exit(f"gh api {path} failed: {result.stderr.strip()}")
    return json.loads(result.stdout)


def mark_timeouts(jobs: list[dict], annotations) -> None:
    """Turns "cancelled" into "timed_out" where a job ran into its timeout."""
    for job in jobs:
        if (job["conclusion"] == "cancelled" and job["started_at"]
                and minutes(job["started_at"], job["completed_at"]) >= SHORTEST_TIMEOUT_MIN
                and any(TIMEOUT_NOTE in note["message"] for note in annotations(job))):
            job["conclusion"] = "timed_out"


def fetch_jobs(repo: str, run: dict) -> list[dict]:
    jobs = gh_api(f"repos/{repo}/actions/runs/{run['id']}/jobs?filter=all&per_page=100")["jobs"]
    mark_timeouts(jobs, lambda job: gh_api(f"repos/{repo}/check-runs/{job['id']}/annotations"))
    return jobs


def fetch_runs(repo: str, since: datetime.datetime, until: datetime.datetime,
               commits: set[str] | None = None) -> list[tuple[dict, list[dict]]]:
    """The finished runs and their jobs; with `commits`, only pull request runs of those."""
    span = f"{since:%Y-%m-%dT%H:%M:%SZ}..{until:%Y-%m-%dT%H:%M:%SZ}"
    runs = []
    for page in range(1, MAX_PAGES + 1):
        found = gh_api(f"repos/{repo}/actions/workflows/ci.yml/runs?created={span}&per_page=100&page={page}")
        runs += found["workflow_runs"]
        if len(found["workflow_runs"]) < 100:
            break
    if len(runs) < found["total_count"]:
        print(f"note: only the newest {len(runs)} of {found['total_count']} runs are counted", file=sys.stderr)
    if commits is not None:
        runs = [r for r in runs if r["event"] != "pull_request" or r["head_sha"] in commits]
    if going := sum(r["status"] != "completed" for r in runs):
        print(f"{going} runs are still going and aren't counted.\n")
    runs = [r for r in runs if r["status"] == "completed"]
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        found = list(zip(runs, pool.map(lambda run: fetch_jobs(repo, run), runs)))
    return [(run, jobs) for run, jobs in found
            # A second try that was cancelled doesn't take back the first.
            if run["conclusion"] != "cancelled" or run["run_attempt"] > 1 or any(j["conclusion"] == "timed_out" for j in jobs)]


def fetch_merged_pulls(repo: str, since: datetime.datetime, until: datetime.datetime) -> list[dict]:
    """Merged pull requests of people, not of bots like Dependabot."""
    merged = []
    for page in range(1, MAX_PAGES + 1):
        pulls = gh_api(f"repos/{repo}/pulls?state=closed&sort=updated&direction=desc&per_page=100&page={page}")
        merged += [p for p in pulls if p["merged_at"] and since <= parse_time(p["merged_at"]) < until
                   and p["user"]["type"] != "Bot"]
        # A pull request is never updated before it's merged, so older pages have none.
        if len(pulls) < 100 or parse_time(pulls[-1]["updated_at"]) < since:
            break
    else:
        print(f"note: only the {100 * MAX_PAGES} pull requests updated last are counted", file=sys.stderr)
    return merged


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--repo", default="scratterapp/scratter")
    parser.add_argument("--since", type=parse_time, help="UTC, like 2026-12-19 or 2026-12-19T06:31; gives one period, not two")
    parser.add_argument("--merged", action="store_true", help="count only the last commit of each merged pull request, and main")
    parser.add_argument("--until", type=parse_time, default=datetime.datetime.now(datetime.timezone.utc))
    args = parser.parse_args()
    if args.since:
        periods = [(args.since, args.until)]
    else:
        week = datetime.timedelta(days=7)
        periods = [(args.until - week, args.until), (args.until - 2 * week, args.until - week)]
    for since, until in periods:
        print(f"## CI from {since:%Y-%m-%d %H:%M} to {until:%Y-%m-%d %H:%M} UTC\n")
        pulls = fetch_merged_pulls(args.repo, since, until)
        commits = {pull["head"]["sha"] for pull in pulls} if args.merged else None
        if args.merged:
            print("Only the last commit of each merged pull request counts, and `main`.\n")
        print(summarize(fetch_runs(args.repo, since, until, commits), pulls) + "\n", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
