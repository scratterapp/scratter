#!/usr/bin/env python3
"""Soak test: let the daemon play for hours and check its memory stays flat.

    tools/soak/soak.py                      4 hours of the test film
    tools/soak/soak.py --hours 0.5          a shorter run
    tools/soak/soak.py -- --tone --no-audio anything after -- goes to the daemon
    tools/soak/soak.py --songs 1440829461 1440829467 --volume 0
                                            Apple Music songs by catalog ID, over and over

It starts the daemon (by default build/linux-cef/scratterd --test-film), and
once a minute writes one line to memory.csv:

  - how much memory the daemon and each kind of CEF helper process uses, and
    the total. CEF runs the page, the audio decoding and Widevine in separate
    processes (docs/CEF.md), all started by the daemon, so a
    leak can be in any of them.
  - how many seconds of audio the daemon played since the last line, read
    with `amctl status --json`. While playing that should be about a minute
    each time; much less means the sound stopped or kept cutting out.
  - how many times the test page reloaded the film since the last line.
    Google's test license server sometimes refuses a license and the film
    stops; the page then reloads it (src/daemon/cef_host/test_film_page.hpp).
    A gap in the sound in the same minute is the server's doing, not ours,
    so the summary counts those apart and doesn't fail the run for them.

At the end it stops the daemon the way Ctrl-C would, reads the "N late audio
buffers, M frames dropped" line the daemon prints when it quits, and writes
summary.txt: how fast memory grew per hour after a warm-up, and whether the
audio kept going. Everything lands in soak-results/<date-time>/, next to
the daemon's own output in daemon.log.

Linux and Windows. Needs Python 3 and nothing else (on Windows, `py` runs it). On
Windows it also counts open handles, the default build folder is
build/windows-msvc-release, and that build plays songs but no film, so pass --songs.

--songs needs a developer token and an Apple ID in the keyring, as in the app. The run starts
once the first song plays, and each song has to be longer than --interval, or a line can't tell
a stall from the next song. --volume 0 keeps the sound card in use without a sound.

The summary ends in PASSED, FAILED, or NOT JUDGED when the run was too short
to say anything about memory (under 45 minutes) but nothing went wrong.
Exit code: 0 for PASSED or NOT JUDGED, 1 for FAILED, 2 for bad arguments.
"""

import argparse
import csv
import datetime
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WINDOWS = os.name == "nt"

# Memory rises while caches fill, so the start doesn't count towards the verdict.
WARM_UP_SECONDS = 15 * 60

# A shorter slope is mostly noise.
MIN_JUDGED_SECONDS = 30 * 60

# How long the first song may take to start; the browser has to come up first.
START_SECONDS = 60

# "Sound stopped": less than this share of the time was played.
MIN_PLAYED_SHARE = 0.9

# "daemon" is also CEF's browser process; the rest are CEF's helpers, by --type=.
KINDS = ["daemon", "renderer", "gpu", "utility", "zygote", "other"]


def parse_arguments():
    parser = argparse.ArgumentParser(
        description="Play for hours and log the daemon's memory use.",
        epilog="Arguments after -- go to the daemon instead of --test-film.",
    )
    parser.add_argument("--hours", type=float, default=4.0, help="how long to play (default 4)")
    parser.add_argument(
        "--interval", type=float, default=60.0, help="seconds between lines (default 60)"
    )
    parser.add_argument(
        "--build",
        type=Path,
        default=REPO / "build" / ("windows-msvc-release" if WINDOWS else "linux-cef"),
        help="build folder holding scratterd and amctl "
        "(default build/linux-cef, or build/windows-msvc-release on Windows)",
    )
    parser.add_argument(
        "--name",
        default=None,
        help="the daemon's --name, so a soak can run next to a daemon you use",
    )
    parser.add_argument(
        "--max-growth",
        type=float,
        default=10.0,
        help="MB per hour of growth after the warm-up that counts as a leak (default 10)",
    )
    parser.add_argument(
        "--max-handle-growth",
        type=float,
        default=100.0,
        help="Windows: open handles per hour of growth that count as a leak (default 100)",
    )
    parser.add_argument(
        "--songs", nargs="+", metavar="ID", help="play these Apple Music songs, over and over"
    )
    parser.add_argument("--volume", type=int, help="set the volume first, 0 to 100")
    parser.add_argument(
        "--out",
        type=Path,
        default=None,
        help="folder for the results (default soak-results/<date-time>)",
    )
    parser.add_argument(
        "--must-play",
        action="store_true",
        help="fail if any line has no sound or isn't playing; for runs nobody watches",
    )
    # Split at -- by hand, or argparse reads the daemon's flags.
    argv = sys.argv[1:]
    daemon_args = None
    if "--" in argv:
        split = argv.index("--")
        argv, daemon_args = argv[:split], argv[split + 1 :]
    args = parser.parse_args(argv)
    if args.hours <= 0 or args.interval <= 0:
        parser.error("--hours and --interval must be more than 0")
    if daemon_args is None:
        daemon_args = [] if args.songs else ["--test-film"]
    args.daemon_args = daemon_args
    return args


def find_program(build: Path, name: str) -> Path:
    path = build / (name + ".exe" if WINDOWS else name)
    if not path.is_file():
        sys.exit(f"can't find {path}; build first, or point --build at the right folder")
    return path



def descendants(root_pid: int) -> list[int]:
    """The pids of every process started by root_pid, its children's children too."""
    children: dict[int, list[int]] = {}
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            stat = Path(f"/proc/{entry}/stat").read_text()
        except OSError:
            continue
        # The name in parentheses can hold spaces, so count fields from the last ")".
        ppid = int(stat[stat.rindex(")") + 2 :].split()[1])
        children.setdefault(ppid, []).append(int(entry))
    found = []
    todo = [root_pid]
    while todo:
        pid = todo.pop()
        for child in children.get(pid, []):
            found.append(child)
            todo.append(child)
    return found


def memory_kb(pid: int) -> tuple[int, int, int, int] | None:
    """(resident, anonymous, shared, swapped) memory of one process in KiB, or None if it's gone.

    Resident (VmRSS) is all of the process's memory that's in RAM right now,
    including shared libraries it shares with other processes. Anonymous
    (RssAnon) leaves out memory backed by files, which is where a leak shows:
    memory the program asked for and never gave back. Shared (RssShmem) is
    memory set up to be shared between processes: Chromium passes audio and
    other data between its processes that way, so a leak can hide there too.
    Swapped (VmSwap) is anonymous memory the kernel moved out of RAM, which
    the other three leave out. Shared memory that's swapped out isn't in it.
    /proc/PID/status is
    readable for any process; smaps, with fairer numbers, needs debugger-level
    access that a sandboxed Chromium process may refuse.
    """
    try:
        status = Path(f"/proc/{pid}/status").read_text()
    except OSError:
        return None
    fields = dict(line.split(":", 1) for line in status.splitlines() if ":" in line)

    def kb(key: str) -> int:
        return int(fields.get(key, "0 kB").split()[0])

    return kb("VmRSS"), kb("RssAnon"), kb("RssShmem"), kb("VmSwap")


def process_kind(pid: int) -> str:
    try:
        cmdline = Path(f"/proc/{pid}/cmdline").read_bytes().decode(errors="replace")
    except OSError:
        return "other"
    return kind_of(cmdline)


def kind_of(cmdline: str) -> str:
    # Chromium rewrites command lines into one string with spaces, so search all of it.
    match = re.search(r"--type=([\w-]+)", cmdline)
    if not match:
        return "other"
    # Chromium calls the GPU process "gpu-process".
    kind = "gpu" if match[1].startswith("gpu") else match[1]
    return kind if kind in KINDS else "other"


def windows_processes(root_pid: int) -> list[dict]:
    """root_pid and every process started by it, its children's children too.

    Each has its pid, its --type= kind, its memory in KiB in memory_kb()'s order, and its number
    of open handles. Windows counts private memory whether it's in RAM or paged out, so that is
    all in "anonymous" and "swapped" stays 0.
    """
    import ctypes
    from ctypes import wintypes

    class ProcessEntry(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("cntUsage", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("th32DefaultHeapID", ctypes.c_size_t),
            ("th32ModuleID", wintypes.DWORD),
            ("cntThreads", wintypes.DWORD),
            ("th32ParentProcessID", wintypes.DWORD),
            ("pcPriClassBase", wintypes.LONG),
            ("dwFlags", wintypes.DWORD),
            ("szExeFile", wintypes.WCHAR * 260),
        ]

    class MemoryCounters(ctypes.Structure):  # PROCESS_MEMORY_COUNTERS_EX2
        _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)] + [
            (name, ctypes.c_size_t)
            for name in (
                "PeakWorkingSetSize",
                "WorkingSetSize",
                "QuotaPeakPagedPoolUsage",
                "QuotaPagedPoolUsage",
                "QuotaPeakNonPagedPoolUsage",
                "QuotaNonPagedPoolUsage",
                "PagefileUsage",
                "PeakPagefileUsage",
                "PrivateUsage",
                "PrivateWorkingSetSize",
            )
        ] + [("SharedCommitUsage", ctypes.c_uint64)]

    class UnicodeString(ctypes.Structure):
        _fields_ = [
            ("Length", wintypes.USHORT),
            ("MaximumLength", wintypes.USHORT),
            ("Buffer", ctypes.c_void_p),
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    ntdll = ctypes.WinDLL("ntdll")
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel32.OpenProcess.restype = wintypes.HANDLE
    for call in (kernel32.Process32FirstW, kernel32.Process32NextW):
        call.argtypes = [wintypes.HANDLE, ctypes.POINTER(ProcessEntry)]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(ctypes.c_uint64)] * 4
    kernel32.GetProcessHandleCount.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.K32GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(MemoryCounters),
        wintypes.DWORD,
    ]
    ntdll.NtQueryInformationProcess.argtypes = [
        wintypes.HANDLE,
        ctypes.c_int,
        ctypes.c_void_p,
        wintypes.ULONG,
        ctypes.c_void_p,
    ]

    def look_at(pid: int) -> dict | None:
        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not handle:
            return None
        try:
            memory = MemoryCounters(cb=ctypes.sizeof(MemoryCounters))
            handles = wintypes.DWORD()
            times = [ctypes.c_uint64() for _ in range(4)]
            if not (
                kernel32.K32GetProcessMemoryInfo(handle, ctypes.byref(memory), memory.cb)
                and kernel32.GetProcessHandleCount(handle, ctypes.byref(handles))
                and kernel32.GetProcessTimes(handle, *map(ctypes.byref, times))
            ):
                return None
            # A UNICODE_STRING, then its text. 64 KiB is more than a command line can be.
            line = ctypes.create_string_buffer(66000)
            ProcessCommandLineInformation = 60
            text = ""
            if (
                ntdll.NtQueryInformationProcess(
                    handle, ProcessCommandLineInformation, line, len(line), None
                )
                == 0
            ):
                got = UnicodeString.from_buffer(line)
                text = ctypes.wstring_at(got.Buffer, got.Length // 2) if got.Buffer else ""
            return {
                "pid": pid,
                "kind": kind_of(text),
                "memory": (
                    memory.WorkingSetSize // 1024,
                    memory.PrivateUsage // 1024,
                    memory.SharedCommitUsage // 1024,
                    0,
                ),
                "handles": handles.value,
                "started": times[0].value,
            }
        finally:
            kernel32.CloseHandle(handle)

    children: dict[int, list[int]] = {}
    TH32CS_SNAPPROCESS = 2
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    entry = ProcessEntry(dwSize=ctypes.sizeof(ProcessEntry))
    more = kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
    while more:
        children.setdefault(entry.th32ParentProcessID, []).append(entry.th32ProcessID)
        more = kernel32.Process32NextW(snapshot, ctypes.byref(entry))
    kernel32.CloseHandle(snapshot)

    root = look_at(root_pid)
    found = [root] if root else []
    for parent in found:
        for pid in children.get(parent["pid"], []):
            child = look_at(pid)
            # Windows reuses pids: a process older than its "parent" was started by another one.
            if child and child["started"] >= parent["started"]:
                found.append(child)
    return found


def linux_processes(root_pid: int) -> list[dict]:
    found = []
    for pid in [root_pid, *descendants(root_pid)]:
        if (memory := memory_kb(pid)) is not None:
            found.append({"pid": pid, "kind": process_kind(pid), "memory": memory, "handles": 0})
    return found


def measure(daemon_pid: int) -> dict:
    """Memory per process kind, in MB, plus totals and the number of processes."""
    resident = dict.fromkeys(KINDS, 0)
    anonymous = 0
    shared = 0
    swapped = 0
    processes = 0
    handles = 0
    for process in (windows_processes if WINDOWS else linux_processes)(daemon_pid):
        mem = process["memory"]
        kind = "daemon" if process["pid"] == daemon_pid else process["kind"]
        resident[kind] += mem[0]
        anonymous += mem[1]
        shared += mem[2]
        swapped += mem[3]
        handles += process["handles"]
        processes += 1
    row = {f"{kind}_mb": round(kb / 1024, 1) for kind, kb in resident.items()}
    row["total_mb"] = round(sum(resident.values()) / 1024, 1)
    row["total_anon_mb"] = round(anonymous / 1024, 1)
    row["total_shmem_mb"] = round(shared / 1024, 1)
    row["total_swap_mb"] = round(swapped / 1024, 1)
    row["processes"] = processes
    row["handles"] = handles if WINDOWS else ""
    return row



def playback_status(amctl: Path, name: str | None) -> dict | None:
    """What `amctl status --json` says, or None if it couldn't tell."""
    command = [str(amctl)] + (["--name", name] if name else []) + ["status", "--json"]
    try:
        done = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", timeout=10)
        return json.loads(done.stdout) if done.returncode == 0 else None
    except (subprocess.TimeoutExpired, json.JSONDecodeError):
        return None



def play_songs(amctl: Path, args) -> str:
    """Sets the volume, and starts the songs, if any. Returns a problem, or ""."""
    commands = [["volume", str(args.volume)]] if args.volume is not None else []
    if args.songs:
        commands += [["queue", "song", *args.songs], ["repeat", "all"]]
    named = [str(amctl)] + (["--name", args.name] if args.name else [])
    for command in commands:
        deadline = time.monotonic() + 30
        while True:
            try:
                done = subprocess.run(
                    named + command, capture_output=True, text=True, encoding="utf-8", timeout=30
                )
                said, worked = done.stdout + done.stderr, done.returncode == 0
            except subprocess.TimeoutExpired:
                said, worked = "no answer", False
            if worked:
                break
            if time.monotonic() > deadline:  # the daemon takes a moment to start
                return f"amctl {' '.join(command)} didn't work: {said.strip()}"
            time.sleep(0.5)
    return ""


def wait_until_playing(daemon, amctl: Path, args) -> str:
    """Waits for the first song: `queue` works before it has loaded. Returns a problem, or ""."""
    deadline = time.monotonic() + START_SECONDS
    status = {}
    while time.monotonic() < deadline and daemon.poll() is None:
        status = playback_status(amctl, args.name) or {}
        if status.get("state") == "playing" and status.get("duration_micros", 0) > 0:
            return too_short(status["duration_micros"] / 1e6, args.interval)
        time.sleep(0.5)
    if daemon.poll() is not None:
        return "the daemon quit before a song played; see daemon.log"
    return (
        f"no song played within {START_SECONDS} seconds "
        f"(the daemon says {status.get('state', 'nothing')}); see daemon.log"
    )


def too_short(length_s: float, interval_s: float) -> str:
    """A line only adds back one song's length, so two that end between lines look like a stall."""
    if length_s > interval_s:
        return ""
    return (
        f"the song is {length_s:.0f} s long (30 is a preview: not signed in?), "
        f"and --interval is {interval_s:g}; use a longer song or a shorter interval"
    )


def slope_per_hour(times: list[float], values: list[float]) -> float:
    """The straight line that best fits the points (least squares), as change per hour.

    Better than "last minus first", which a single spike at either end can
    swing either way.
    """
    n = len(times)
    mean_t = sum(times) / n
    mean_v = sum(values) / n
    spread = sum((t - mean_t) ** 2 for t in times)
    if spread == 0:
        return 0.0
    per_second = sum((t - mean_t) * (v - mean_v) for t, v in zip(times, values)) / spread
    return per_second * 3600


def summarize(rows: list[dict], args, shutdown: dict) -> tuple[str, bool]:
    lines = []
    passed = True
    judged_memory = False

    def fail(text: str):
        nonlocal passed
        passed = False
        lines.append("FAIL: " + text)

    elapsed = rows[-1]["elapsed_s"] if rows else 0
    lines.append(f"ran for {elapsed / 3600:.2f} hours, {len(rows)} lines in memory.csv")

    warm_up = min(WARM_UP_SECONDS, elapsed / 4)
    judged = [r for r in rows if r["elapsed_s"] >= warm_up]
    if len(judged) >= 2:
        times = [r["elapsed_s"] for r in judged]
        lines.append(f"memory after the first {warm_up / 60:.0f} minutes (start -> end, growth):")
        columns = ["total_mb", "total_anon_mb", "total_shmem_mb", "total_swap_mb"]
        columns += [f"{k}_mb" for k in KINDS]
        for column in columns:
            values = [r[column] for r in judged]
            if max(values) == 0:
                continue
            growth = slope_per_hour(times, values)
            lines.append(
                f"  {column[:-3]:<11} {values[0]:8.1f} -> {values[-1]:8.1f} MB, "
                f"{growth:+7.2f} MB/hour"
            )
        # Count only memory a leak can live in, including swap, or a busy PC hides one.
        leakable = [r["total_anon_mb"] + r["total_shmem_mb"] + r["total_swap_mb"] for r in judged]
        growth = slope_per_hour(times, leakable)
        if times[-1] - times[0] < MIN_JUDGED_SECONDS:
            lines.append("memory: too short to judge (needs 30 minutes after the warm-up)")
        elif growth > args.max_growth:
            fail(
                f"memory grows: {growth:+.2f} MB/hour (anonymous + shared + swapped), "
                f"more than {args.max_growth:g}. The columns above show which process."
            )
        else:
            judged_memory = True
            lines.append(f"memory: flat ({growth:+.2f} MB/hour, limit {args.max_growth:g})")
    else:
        lines.append("memory: too short to judge")

    counted = [r for r in judged if r.get("handles")]
    if len(counted) >= 2:
        times = [r["elapsed_s"] for r in counted]
        values = [r["handles"] for r in counted]
        growth = slope_per_hour(times, values)
        text = f"{values[0]} -> {values[-1]}, {growth:+.0f} an hour"
        if times[-1] - times[0] >= MIN_JUDGED_SECONDS and growth > args.max_handle_growth:
            fail(f"open handles grow: {text}, more than {args.max_handle_growth:g}")
        else:
            lines.append(f"open handles: {text}")

    with_sound = [r for r in rows if r["sample_rate_hz"] not in ("", 0)]
    # A reload near a minute's end can leave its gap in the next line.
    excused = set()
    for i, r in enumerate(rows):
        if r["reloads"]:
            excused.update({i, i + 1})
    stalls = [r for i, r in enumerate(rows) if r["stalled"] and i not in excused]
    reloads = sum(r["reloads"] for r in rows)
    if reloads:
        lines.append(
            f"note: the test license server cut the film off {reloads} times and the page "
            "reloaded it; gaps in those minutes and the next don't count"
        )
    if not rows:
        lines.append("playback: not checked (no lines in memory.csv)")
    elif not with_sound:
        lines.append("playback: not checked (no audio output)")
    elif stalls:
        when = ", ".join(f"{r['elapsed_s'] / 60:.0f}" for r in stalls[:10])
        fail(
            f"the sound stopped or cut out in {len(stalls)} of {len(with_sound)} lines "
            f"(at minute {when}{', ...' if len(stalls) > 10 else ''})"
        )
    elif all(r["state"] == "playing" for r in rows):
        lines.append("playback: played the whole time")
    else:
        lines.append("playback: no stalls while it played")
    if args.songs and rows and not any(r["state"] == "playing" for r in rows):
        fail("no song ever played")
    not_playing = [r for r in rows if r["state"] not in ("playing", "")]
    silent = [r for r in rows if r["state"] != "playing" or r["sample_rate_hz"] in ("", 0)]
    backwards = [r for r in rows if r["played_s"] != "" and r["played_s"] < 0]
    if args.must_play and backwards:
        fail(f"the position went backwards in {len(backwards)} lines")
    if args.must_play and (silent or not rows):
        fail(f"{len(silent)} of {len(rows)} lines weren't playing to an audio output, or had no status")
    if not_playing:
        lines.append(
            f"note: the daemon wasn't playing in {len(not_playing)} lines "
            "(paused or stopped by hand?)"
        )

    if shutdown.get("crashed"):
        fail(f"the daemon quit by itself with exit code {shutdown['exit_code']}; see daemon.log")
    elif shutdown.get("late") is None:
        fail(
            f"the daemon didn't print its 'stopped cleanly' line (exit code "
            f"{shutdown.get('exit_code')}); see daemon.log"
        )
    elif shutdown.get("exit_code") != 0:
        fail(f"the daemon stopped but then quit with exit code {shutdown['exit_code']}; see daemon.log")
    else:
        lines.append(
            f"stopped cleanly: {shutdown['late']} late audio buffers, "
            f"{shutdown['dropped']} frames dropped"
        )
        # A few late buffers at start are normal. Dropped frames mean the ring overflowed.

    if not passed:
        lines.append("FAILED")
    elif not judged_memory:
        lines.append("NOT JUDGED: too short to say whether memory stays flat")
    else:
        lines.append("PASSED")
    return "\n".join(lines) + "\n", passed


# What the test page prints when the license server cut the film off.
RELOAD_LINE = "page: reloading the film"

STOPPED_LINE = re.compile(r"stopped cleanly, (\d+) late audio buffers, (\d+) frames dropped")


def stop_daemon(daemon: subprocess.Popen, log_path: Path) -> dict:
    """Stops the daemon like Ctrl-C would and reads its last words from the log."""
    crashed = daemon.poll() is not None
    if not crashed:
        daemon.send_signal(signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM)
        try:
            daemon.wait(timeout=30)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait()
    result = {"crashed": crashed, "exit_code": daemon.returncode, "late": None, "dropped": None}
    if match := STOPPED_LINE.search(log_path.read_text(errors="replace")):
        result["late"], result["dropped"] = int(match[1]), int(match[2])
    return result


def main() -> int:
    args = parse_arguments()
    daemon_path = find_program(args.build, "scratterd")
    amctl = find_program(args.build, "amctl")

    out = args.out or REPO / "soak-results" / datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=True)
    log_path = out / "daemon.log"
    csv_path = out / "memory.csv"

    command = [str(daemon_path)] + (["--name", args.name] if args.name else []) + args.daemon_args
    print(f"starting {' '.join(command)}")
    print(f"writing to {out}/ for {args.hours:g} hours; Ctrl-C stops early and still summarizes")

    columns = ["time", "elapsed_s"] + [f"{k}_mb" for k in KINDS]
    columns += ["total_mb", "total_anon_mb", "total_shmem_mb", "total_swap_mb", "processes"]
    columns += ["handles"]
    columns += ["state", "position_s", "played_s", "ring_fill", "sample_rate_hz", "stalled"]
    columns += ["reloads"]

    rows = []
    # Ctrl-C ends the run early but still stops the daemon and writes the summary.
    interrupted = False

    def stop_early(_signum, _frame):
        nonlocal interrupted
        interrupted = True

    with open(log_path, "w") as log, open(csv_path, "w", newline="") as csv_file:
        # Its own session or group, so Ctrl-C reaches only this script, which stops the daemon.
        group = (
            {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
            if WINDOWS
            else {"start_new_session": True}
        )
        # Daemons with the same WebView2 folder share one browser, which then isn't in this
        # daemon's process tree. So this one gets a folder of its own. Ignored elsewhere.
        env = os.environ | {"WEBVIEW2_USER_DATA_FOLDER": str((out / "browser").resolve())}
        daemon = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, env=env, **group)
        signal.signal(signal.SIGINT, stop_early)
        signal.signal(signal.SIGTERM, stop_early)
        problem = play_songs(amctl, args)
        if not problem and args.songs:
            problem = wait_until_playing(daemon, amctl, args)
        if problem:
            print(problem)
            stop_daemon(daemon, log_path)
            return 1
        writer = csv.DictWriter(csv_file, fieldnames=columns)
        writer.writeheader()

        start = time.monotonic()
        end = start + args.hours * 3600
        last = None
        last_duration_s = 0.0
        log_read = 0
        next_line = start + args.interval
        while not interrupted and daemon.poll() is None:
            now = time.monotonic()
            if now < next_line:
                time.sleep(min(1.0, next_line - now))
                continue
            next_line += args.interval

            row = {"time": datetime.datetime.now().strftime("%H:%M:%S")}
            row["elapsed_s"] = round(now - start)
            row.update(measure(daemon.pid))
            status = playback_status(amctl, args.name) or {}
            row["state"] = status.get("state", "")
            row["position_s"] = round(status.get("position_micros", 0) / 1e6, 1)
            row["ring_fill"] = status.get("ring_buffer_fill", "")
            row["sample_rate_hz"] = status.get("sample_rate_hz", "")
            # A lower position means a stop, not a stall. The film repeats and songs follow each
            # other, so add back the length of the one before.
            played = row["position_s"] - last["position_s"] if last else None
            if played is not None and played < 0 and row["state"] == "playing":
                played += last_duration_s
            last_duration_s = status.get("duration_micros", 0) / 1e6
            if args.songs and row["state"] == "playing" and last_duration_s > 0:
                if problem := too_short(last_duration_s, args.interval):
                    print(problem)
                    stop_daemon(daemon, log_path)
                    return 1
            row["played_s"] = round(played, 1) if played is not None else ""
            span = row["elapsed_s"] - last["elapsed_s"] if last else 0
            row["stalled"] = (
                row["state"] == "playing"
                and row["sample_rate_hz"] not in ("", 0)
                and played is not None
                and 0 <= played < MIN_PLAYED_SHARE * span
            )
            with open(log_path, errors="replace") as daemon_log:
                daemon_log.seek(log_read)
                new_output = daemon_log.read()
                log_read = daemon_log.tell()
            row["reloads"] = new_output.count(RELOAD_LINE)
            writer.writerow(row)
            csv_file.flush()
            rows.append(row)
            last = row
            played_text = "-" if played is None else f"{played:.1f}"
            print(
                f"{row['time']}  {row['elapsed_s'] / 60:6.1f} min  "
                f"total {row['total_mb']:7.1f} MB  ({row['processes']} processes)  "
                f"{row['state'] or '?'}, played {played_text} s"
            )
            if now >= end:
                break

        if interrupted:
            print("stopped early")
        shutdown = stop_daemon(daemon, log_path)

    shutil.rmtree(out / "browser", ignore_errors=True)
    summary, passed = summarize(rows, args, shutdown)
    (out / "summary.txt").write_text(summary)
    print()
    print(summary, end="")
    print(f"(saved in {out}/summary.txt)")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
