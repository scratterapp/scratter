#!/usr/bin/env python3
"""Merges Mull's results from every test binary and prints the mutants no test caught.

    tools/mutation/mutation_report.py REPORT_DIR [--summary FILE]

The nightly mutation job (.github/workflows/mutation.yml) runs mull-runner on
each test binary with `--reporters SQLite`, which leaves one .sqlite file per
binary in REPORT_DIR. A header's mutant is in every binary that includes the
header, so a mutant counts as caught when any binary's tests failed or timed
out on it, and as surviving only when every binary that ran it passed.

Prints, file by file, how many mutants the tests caught, then each surviving
mutant as path:line:column with what Mull changed. --summary also writes that
as Markdown (CI passes $GITHUB_STEP_SUMMARY). Only reports: exits 0 whatever
survives, 1 only when REPORT_DIR has no results. Needs Python 3 alone.
"""

import argparse
import sqlite3
import sys
from contextlib import closing
from dataclasses import dataclass, field
from pathlib import Path


# Mull's ExecutionStatus values (mull-runner's SQLite reporter): the tests
# passed with the mutant in, i.e. it survived. Every other status (failed,
# timed out, crashed, ...) means the tests noticed the change.
PASSED = 2


@dataclass
class Mutant:
    path: str
    line: int
    column: int
    mutator: str
    replacement: str
    caught: bool = False
    binaries: set[str] = field(default_factory=set)


def read_reports(report_dir: Path) -> dict[str, Mutant]:
    """mutant_id -> the mutant, merged over every binary's report."""
    mutants: dict[str, Mutant] = {}
    for report in sorted(report_dir.glob("*.sqlite")):
        with closing(sqlite3.connect(f"file:{report}?mode=ro", uri=True)) as db:
            rows = db.execute("SELECT mutant_id, filename, line_number, column_number, mutator,"
                              " mutation_replacement, execution_status FROM mutant").fetchall()
        for mutant_id, path, line, column, mutator, replacement, status in rows:
            mutant = mutants.setdefault(
                mutant_id, Mutant(relative(path), line, column, mutator, replacement or ""))
            mutant.caught = mutant.caught or status != PASSED
            mutant.binaries.add(report.stem)
    return mutants


def relative(path: str) -> str:
    """A repo-relative path, whichever checkout the binaries were built in."""
    parts = Path(path).parts
    for i in range(len(parts) - 1, -1, -1):
        if parts[i] == "src":
            return "/".join(parts[i:])
    return path


def report(mutants: dict[str, Mutant]) -> list[str]:
    """The report as Markdown lines."""
    by_file: dict[str, list[Mutant]] = {}
    for mutant in mutants.values():
        by_file.setdefault(mutant.path, []).append(mutant)
    caught_total = sum(mutant.caught for mutant in mutants.values())
    lines = [f"**{caught_total} of {len(mutants)} mutants caught "
             f"({100.0 * caught_total / len(mutants):.0f}%).** "
             "A surviving mutant is a change to the code that no test noticed.", "",
             "| File | Caught | Survived |", "|---|---|---|"]
    for path, group in sorted(by_file.items()):
        caught = sum(mutant.caught for mutant in group)
        lines.append(f"| `{path}` | {caught} of {len(group)} | {len(group) - caught} |")
    survivors = sorted((m for m in mutants.values() if not m.caught),
                       key=lambda m: (m.path, m.line, m.column, m.mutator))
    if survivors:
        lines += ["", "Surviving mutants:", "", "```"]
        lines += [f"{m.path}:{m.line}:{m.column}: {m.mutator}"
                  + (f" -> {m.replacement}" if m.replacement else "") for m in survivors]
        lines.append("```")
    return lines


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("report_dir", type=Path, help="where mull-runner wrote its .sqlite reports")
    parser.add_argument("--summary", type=Path, help="also append the report here, as Markdown")
    args = parser.parse_args()

    mutants = read_reports(args.report_dir)
    if not mutants:
        print(f"no Mull results in {args.report_dir}", file=sys.stderr)
        return 1
    lines = report(mutants)
    print("\n".join(lines))
    if args.summary:
        with args.summary.open("a", encoding="utf-8") as summary:
            summary.write("## Mutation testing\n\n" + "\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
