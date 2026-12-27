#!/usr/bin/env python3
"""Checks the play queue against its spec with styx.

    tools/styx/run.py                   5000 made-up runs, always the same ones
    tools/styx/run.py --seed 7          other runs
    tools/styx/run.py --src DIR         another copy of src/, say one with a bug put in

PlayQueue.lean, next to this script, says what the queue should do by the docs.
play_queue_adapter.hpp drives the daemon's own Playback (src/daemon/playback.cpp
and play_queue.hpp). styx (github.com/cocoa55/styx) proves the spec holds
together, makes up runs of commands, gives each to both, and shrinks one that
ends differently to the shortest that still does. The commands are Next,
Previous, play, pause, stop, load, append, play next, replace, remove, move,
clear, jump, shuffle, repeat, a song ending, and a browser that won't start.

Where the docs say nothing, the spec expects what the daemon does today, and
names the issue that asks whether it should.

styx and Lean are fetched once, at the versions pinned below, into --cache
(about 3 GB), and styx is built there. Later runs reuse both. styx isn't
developed any more and is used as it is: don't patch it to get past a problem.

Linux on x86-64 only. Needs Python 3, git, CMake, Ninja, tar, zstd and LLVM 20.
Exits 0 when the queue does what the spec says, 1 when it doesn't or the check
couldn't finish, 2 when something is missing or couldn't be fetched or built.
"""

import argparse
import hashlib
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]

STYX_URL = "https://github.com/cocoa55/styx"
STYX_COMMIT = "296a3462a6e840187b4f76ebb70ff9be1698e729"
# The version and hash styx's own Dockerfile pins.
LEAN_VERSION = "4.36.0"
LEAN_SHA256 = "2b7ab1ed8b92d2e6abfaf41344823b510064dbc9c0260cac73eb496ab2dea6eb"
LEAN_URL = (f"https://github.com/leanprover/lean4/releases/download/v{LEAN_VERSION}/"
            f"lean-{LEAN_VERSION}-linux.tar.zst")

# The program, and the Ubuntu package that has it.
TOOLS = {
    "git": "git",
    "cmake": "cmake",
    "ninja": "ninja-build",
    "tar": "tar",
    "zstd": "zstd",
    "clang-20": "clang-20",
    "clang++-20": "clang-20",
    "clang-tidy-20": "clang-tidy-20",
    "llvm-ar-20": "llvm-20",
}


class SetupError(Exception):
    pass


def run(what: str, *command: str | Path, **kwargs) -> None:
    result = subprocess.run([str(part) for part in command], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", **kwargs)
    if result.returncode != 0:
        raise SetupError(f"couldn't {what} (exit {result.returncode}):\n{result.stdout[-4000:]}")


def check_tools() -> None:
    if sys.platform != "linux" or platform.machine() != "x86_64":
        raise SetupError("styx is only set up here for Linux on x86-64")
    missing = {tool: package for tool, package in TOOLS.items() if shutil.which(tool) is None}
    if "clang-20" not in missing:
        sanitizer = subprocess.run(
            ["clang-20", "-print-file-name=libclang_rt.asan-x86_64.a"],
            capture_output=True, text=True, encoding="utf-8", check=False).stdout.strip()
        # Clang echoes the bare name when it has no such file.
        if not Path(sanitizer).is_absolute():
            missing["the clang 20 sanitizers"] = "libclang-rt-20-dev"
    if missing:
        raise SetupError(f"can't find {', '.join(missing)}\n"
                         f"  sudo apt-get install {' '.join(sorted(set(missing.values())))}")


def fetch_lean(cache: Path) -> Path:
    lean = cache / f"lean-{LEAN_VERSION}"
    if lean.is_dir():
        return lean
    print(f"fetching Lean {LEAN_VERSION} (about 600 MB)", flush=True)
    with tempfile.TemporaryDirectory(prefix="lean-", dir=cache) as scratch:
        archive = Path(scratch) / "lean.tar.zst"
        digest = hashlib.sha256()
        try:
            with urllib.request.urlopen(LEAN_URL, timeout=60) as response, open(archive, "wb") as out:
                while chunk := response.read(1 << 20):
                    digest.update(chunk)
                    out.write(chunk)
        except OSError as error:
            raise SetupError(f"couldn't fetch {LEAN_URL}: {error}") from error
        if digest.hexdigest() != LEAN_SHA256:
            raise SetupError(f"{LEAN_URL} has SHA-256 {digest.hexdigest()}, not the pinned one")
        unpacked = Path(scratch) / "lean"
        unpacked.mkdir()
        run("unpack Lean", "tar", "--zstd", "-xf", archive, "-C", unpacked,
            "--strip-components=1", "--no-same-owner")
        unpacked.rename(lean)
    return lean


def fetch_styx(cache: Path) -> Path:
    source = cache / f"styx-{STYX_COMMIT[:12]}"
    if not source.is_dir():
        print(f"fetching styx {STYX_COMMIT[:12]}", flush=True)
        with tempfile.TemporaryDirectory(prefix="styx-", dir=cache) as scratch:
            clone = Path(scratch) / "styx"
            run("start a repository", "git", "init", "--quiet", clone)
            run("fetch styx", "git", "-C", clone, "fetch", "--quiet", "--depth", "1", STYX_URL,
                STYX_COMMIT)
            run("check styx out", "git", "-C", clone, "checkout", "--quiet", "FETCH_HEAD")
            clone.rename(source)
    head = subprocess.run(["git", "-C", source, "rev-parse", "HEAD"], capture_output=True,
                          text=True, encoding="utf-8", check=False).stdout.strip()
    changed = subprocess.run(["git", "-C", source, "status", "--porcelain"], capture_output=True,
                             text=True, encoding="utf-8", check=False).stdout.strip()
    if head != STYX_COMMIT or changed:
        raise SetupError(f"{source} isn't styx as pinned; delete it and run this again\n{changed}")
    return source


def build_styx(source: Path, env: dict[str, str], jobs: int) -> Path:
    # Written last, so a build that was stopped halfway goes on where it was.
    done = source / "build/built"
    if not done.exists():
        print("building styx", flush=True)
        run("configure styx", "cmake", "-S", source, "-B", source / "build", "-G", "Ninja",
            "-DCMAKE_BUILD_TYPE=Release", "-DSTYX_UPSTREAM=OFF", "-DCMAKE_C_COMPILER=clang-20",
            "-DCMAKE_CXX_COMPILER=clang++-20", env=env)
        run("build styx", "ninja", "-C", source / "build", f"-j{jobs}", "styx", env=env)
        done.touch()
    return source / "build/styx"


def default_cache() -> Path:
    base = os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache"
    return Path(base) / "scratter/styx"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--runs", type=int, default=5000, help="how many runs (default 5000)")
    parser.add_argument("--max-ops", type=int, default=32,
                        help="most commands in a run (default 32)")
    parser.add_argument("--seed", type=int, default=1, help="which runs (default 1)")
    parser.add_argument("--src", type=Path, default=REPO / "src",
                        help="the src folder to check (default this checkout's)")
    parser.add_argument("--cache", type=Path, default=default_cache(),
                        help="where styx, Lean and the last build are kept (default %(default)s)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1,
                        help="how much to build at once (default one per core)")
    args = parser.parse_args()
    # With none of either styx compares nothing and still passes.
    if args.runs < 1 or args.max_ops < 1 or args.jobs < 1:
        parser.error("--runs, --max-ops and --jobs must be at least 1")
    src = args.src.resolve()
    cache = args.cache.resolve()

    start = time.monotonic()
    try:
        if not (src / "daemon/playback.cpp").is_file():
            raise SetupError(f"{src} has no daemon/playback.cpp")
        check_tools()
        import fcntl  # Windows has none, and check_tools() says why this can't run there

        cache.mkdir(parents=True, exist_ok=True)
        # One run at a time per cache: they build in the same folder, and one could test the
        # other's code. The lock goes when this process ends.
        lock = open(cache / "lock", "w", encoding="utf-8")
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print(f"another run is using {cache}; waiting for it", flush=True)
            fcntl.flock(lock, fcntl.LOCK_EX)
        lean = fetch_lean(cache)
        source = fetch_styx(cache)
        env = {**os.environ, "PATH": f"{lean / 'bin'}:{os.environ['PATH']}",
               "LEAN_NUM_THREADS": str(args.jobs)}
        styx = build_styx(source, env, args.jobs)
    except SetupError as error:
        print(error)
        return 2
    print(f"styx ready after {time.monotonic() - start:.0f} s", flush=True)

    start = time.monotonic()
    # prng only: libFuzzer's raw bytes hardly ever make a run longer than a few commands.
    # libstdc++ because libc++ 20 has no std::move_only_function, which media_controls.hpp uses.
    result = subprocess.run(
        [styx, "check", "PlayQueue.spec", "--spec-root", HERE, "--adapter",
         "--impl", HERE / "play_queue_adapter.hpp", "--type", "am::styx_check::PlaybackAdapter",
         "--source", src / "daemon/playback.cpp", "-I", src, "-I", src / "pal/interfaces",
         "-D", 'AM_APP_NAME="styx_check"', "--stdlib", "libstdc++", "--backend", "prng",
         "--seed", str(args.seed), "--runs", str(args.runs), "--max-ops", str(args.max_ops),
         "--work", cache / "work"],
        env=env, cwd=cache, check=False)
    passed = result.returncode == 0
    print(f"{args.runs} runs of up to {args.max_ops} commands, seed {args.seed}: "
          f"{time.monotonic() - start:.0f} s")
    print("PASS" if passed else f"FAIL (styx exited {result.returncode})")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
