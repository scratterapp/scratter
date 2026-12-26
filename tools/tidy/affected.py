#!/usr/bin/env python3
"""Prints the C++ files whose clang-tidy result a change can have changed, one per line.

    tools/tidy/affected.py --base ../base --scan-deps clang-scan-deps-23

--base is a checkout of the commit the change starts from. Both it and this one need
build/linux-debug configured. clang-tidy's result for a .cpp file depends on how it's
compiled, the files it includes and the .clang-tidy files. This prints the files where any
of those differs between the two checkouts, dependencies' headers included, and every file
if a header is gone or the .clang-tidy files or the CI job differ. CI uses it on pull requests; main always checks
every file.

Exits 1 when it can't tell, so a check built on it fails instead of checking less.
"""

import argparse
import filecmp
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
COMMANDS = "build/linux-debug/compile_commands.json"
CHECKED = ("src", "tests", "tools", "bench")
# A difference in one of these can change any file's result.
SHARED = ("**/.clang-tidy", ".github/workflows/ci.yml", ".github/actions/**/*.yml", "tools/tidy/*.py")


def parse_deps(text: str) -> dict[str, set[str]]:
    """What each source file includes, itself among them, from clang-scan-deps' make rules."""
    deps = {}
    for rule in text.replace("\\\n", " ").splitlines():
        _, colon, files = rule.partition(": ")
        # A space in a path is written "\ ".
        paths = [path.replace("\\ ", " ") for path in re.split(r"(?<!\\)\s+", files.strip()) if path]
        if colon and paths:
            deps.setdefault(paths[0], set()).update(paths)
    return deps


def is_ours(file: str) -> bool:
    return file.split("/")[0] in CHECKED


def commands(root: Path) -> dict[str, list[str]]:
    """How each source file is compiled, with paths inside the checkout made relative."""
    found = {}
    for entry in json.loads((root / COMMANDS).read_text(encoding="utf-8")):
        file = entry["file"].removeprefix(f"{root}/")
        found.setdefault(file, []).append(entry["command"].replace(str(root), "."))
    return {file: sorted(lines) for file, lines in found.items()}


def same(name: str, head: Path, base: Path) -> bool:
    return (base / name).is_file() and (head / name).is_file() and filecmp.cmp(head / name, base / name, shallow=False)


def shared_files(root: Path) -> set[str]:
    return {str(path.relative_to(root)) for pattern in SHARED for path in root.glob(pattern)
            if not path.is_relative_to(root / "build")}


def headers(root: Path) -> set[str]:
    return {str(path.relative_to(root)) for folder in CHECKED for path in (root / folder).rglob("*.h*")}


def affected(deps: dict[str, set[str]], head: Path, base: Path) -> list[str]:
    now, before = commands(head), commands(base)
    ours = [file for file in now if is_ours(file)]
    if any(not same(name, head, base) for name in shared_files(head) | shared_files(base)):
        return sorted(ours)
    # A file that included a header that's gone may find another one by the same name.
    if headers(base) - headers(head):
        return sorted(ours)

    known = {}

    def unchanged(path: str) -> bool:
        # The compiler's and the system's headers are the same for both.
        if not path.startswith(f"{head}/"):
            return True
        if path not in known:
            known[path] = same(path.removeprefix(f"{head}/"), head, base)
        return known[path]

    result = []
    for file in ours:
        if str(head / file) not in deps:
            sys.exit(f"clang-scan-deps didn't list {file}")
        if now[file] != before.get(file) or not all(map(unchanged, deps[str(head / file)])):
            result.append(file)
    return sorted(result)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--base", type=Path, required=True, help="a configured checkout of the base commit")
    parser.add_argument("--scan-deps", default="clang-scan-deps", help="which clang-scan-deps to run")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        # Only our own files: SDL's include headers that its build makes, so they don't scan.
        ours = Path(folder) / "compile_commands.json"
        entries = json.loads((REPO / COMMANDS).read_text(encoding="utf-8"))
        ours.write_text(json.dumps([entry for entry in entries if is_ours(entry["file"].removeprefix(f"{REPO}/"))]),
                        encoding="utf-8")
        scan = subprocess.run([args.scan_deps, "-format=make", "-compilation-database", str(ours)],
                              capture_output=True, text=True, encoding="utf-8", check=False)
    if scan.returncode != 0:
        sys.exit(f"{args.scan_deps} exited {scan.returncode}: {scan.stderr.strip()[-2000:]}")
    for file in affected(parse_deps(scan.stdout), REPO, args.base.resolve()):
        print(REPO / file)
    return 0


if __name__ == "__main__":
    sys.exit(main())
