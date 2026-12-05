#!/usr/bin/env python3
"""Fails if the player got bigger than tools/perf/budgets.json allows; prints its times.

    tools/perf/check_budgets.py [--build build/linux-release]

Runs the four benchmarks in bench/ three times (keeping each one's fastest
time) and the tone-only daemon, reads each number named in budgets.json, and
holds it against its baseline, by kind:

  - memory: how much memory something holds. Steady from run to run, so it
    fails when more than its margin over the baseline.
  - count: something that must stay at its baseline exactly, like heap
    allocations in the catalog parser or late audio buffers. Fails above it.
  - time: how long something takes. Printed beside its baseline, never fails:
    the same code timed 4x apart on two CI runners, so no margin both
    catches slowdowns and passes unchanged code.

The daemon is measured the way tools/perf/footprint.py measures it (its own
/proc readers are imported from there), playing the test tone with no sound
card and without CEF, so it's our code's memory, not Chromium's.

Raising a budget means editing budgets.json, so the change shows in review.
Run this from a release build (the linux-release preset); CI does, in the
"Performance budgets" job. Linux only. Needs Python 3 and nothing else. Exits
0 when every memory and count number is within budget, 1 otherwise.
"""

import argparse
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
DAEMON_SETTLE_S = 3
BENCH_RUNS = 3


def load_footprint():
    # Imported by path: under python -I the script's own folder isn't on sys.path.
    spec = importlib.util.spec_from_file_location("footprint", HERE / "footprint.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run_bench(build: Path, name: str, *args: str, missed_time_target: int | None = None) -> str:
    """missed_time_target: the exit code with which the benchmark says it ran
    but missed its own time target, which here is reported, not a failure."""
    path = build / "bench" / name
    if not path.is_file():
        sys.exit(f"can't find {path}; build first, or point --build at the right folder")
    result = subprocess.run([str(path), *args], capture_output=True, text=True, timeout=300)
    if result.returncode not in (0, missed_time_target):
        sys.exit(f"{name} failed (exit {result.returncode}):\n{result.stdout}{result.stderr}")
    return result.stdout


def number(output: str, pattern: str, what: str) -> float:
    match = re.search(pattern, output)
    if not match:
        sys.exit(f"can't find {what} in this output:\n{output}")
    return float(match.group(1))


def measure_benchmarks(build: Path) -> dict[str, float]:
    found = {}
    out = run_bench(build, "ipc_ping_pong", "20000", missed_time_target=1)
    found["ipc_round_trip_median_us"] = number(out, r"median\s+([\d.]+) us", "the median")
    out = run_bench(build, "audio_render", "600")
    found["audio_render_core_percent"] = number(out, r"([\d.]+)% of one core", "the CPU share")
    found["audio_render_late_buffers"] = number(out, r"late buffers: (\d+)", "late buffers")
    found["audio_render_dropped_frames"] = number(out, r"dropped frames: (\d+)", "dropped frames")
    out = run_bench(build, "catalog_parse", "500")
    found["catalog_parse_median_ms"] = number(out, r"median ([\d.]+) ms", "the median")
    found["catalog_parse_allocations"] = number(out, r"allocations during the parses: (\d+)",
                                                "the allocation count")
    found["catalog_parse_arena_kb"] = number(out, r"(\d+) KB in the arena", "the arena size")
    out = run_bench(build, "spectrum_fft", "20000")
    found["spectrum_update_us"] = number(out, r"([\d.]+) us each", "the time per update")
    return found


def measure_daemon(build: Path) -> dict[str, float]:
    footprint = load_footprint()
    daemon = build / footprint.DAEMON_NAME
    if not daemon.is_file():
        sys.exit(f"can't find {daemon}; build first, or point --build at the right folder")
    with tempfile.TemporaryDirectory(prefix="budgets-") as runtime_dir:
        os.chmod(runtime_dir, 0o700)
        env = {**os.environ, "XDG_RUNTIME_DIR": runtime_dir}
        process = subprocess.Popen(
            [str(daemon), "--name", f"budgets{os.getpid()}", "--tone", "--no-audio"],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            time.sleep(DAEMON_SETTLE_S)
            if process.poll() is not None:
                sys.exit(f"the daemon quit during the measurement (exit {process.returncode})")
            own_kb = 0
            for pid in [process.pid, *footprint.descendants(process.pid)]:
                status = footprint.kb_fields(f"/proc/{pid}/status") or {}
                own_kb += status.get("RssAnon", 0) + status.get("RssShmem", 0)
        finally:
            process.terminate()
            process.wait(timeout=10)
    return {"daemon_own_memory_kb": float(own_kb)}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build", type=Path, default=REPO / "build/linux-release",
                        help="a release build folder (default build/linux-release)")
    parser.add_argument("--budgets", type=Path, default=HERE / "budgets.json",
                        help="the budgets file (default tools/perf/budgets.json)")
    args = parser.parse_args()

    config = json.loads(args.budgets.read_text(encoding="utf-8"))
    margins = config["margins"]
    kinds = {name: budget["kind"] for name, budget in config["budgets"].items()}
    runs = [measure_benchmarks(args.build) for _ in range(BENCH_RUNS)]
    measured = {}
    for name in runs[0]:
        values = [run[name] for run in runs]
        # The fastest time is the one least disturbed by whatever else the
        # runner was doing; memory and counts should be the same every run,
        # so take the worst.
        measured[name] = min(values) if kinds.get(name) == "time" else max(values)
    measured |= measure_daemon(args.build)

    failures = 0
    print(f"{'number':<30} {'measured':>10} {'baseline':>10} {'limit':>10}")
    for name, budget in config["budgets"].items():
        if name not in measured:
            print(f"{name:<30} isn't measured by this script")
            failures += 1
            continue
        baseline = budget["baseline"]
        if budget["kind"] == "time":
            print(f"{name:<30} {measured[name]:>10.3f} {baseline:>10.3f} {'(report)':>10}")
            continue
        limit = baseline * (1 + margins[budget["kind"]])
        ok = measured[name] <= limit
        failures += not ok
        print(f"{name:<30} {measured[name]:>10.3f} {baseline:>10.3f} {limit:>10.3f}"
              f"{'' if ok else '  OVER BUDGET'}")
    for name in measured.keys() - config["budgets"].keys():
        print(f"{name:<30} is measured but has no budget")
        failures += 1

    print("PASS" if not failures else
          f"FAIL ({failures} over budget or unmatched; a deliberate change raises the "
          f"baseline in {args.budgets.name})")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
