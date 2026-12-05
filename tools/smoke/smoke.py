#!/usr/bin/env python3
"""Runs the daemon end to end and says pass or fail.

    tools/smoke/smoke.py [--build build/linux-debug]

Starts the daemon from the build folder with the test tone and no sound card
(--tone --tone-length 60 --no-audio), under its own --name and a private
XDG_RUNTIME_DIR, so it never meets a daemon already running. Then it drives
it with amctl: play, pause, toggle, volume, seek, the play queue, next, ping,
stop, status --json, and two commands amctl must refuse. Each result is
checked, and the daemon's CPU time and peak memory are printed. It ends the
daemon with SIGTERM, checks it stopped cleanly, and prints PASS or FAIL.

ctest runs it as the smoke test (ctest -L smoke). Linux only. Needs Python 3
and nothing else. Exits 0 on PASS, 1 on FAIL.
"""

import argparse
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
NAME = f"smoke{os.getpid()}"
COMMAND_TIMEOUT_S = 5


class Smoke:
    def __init__(self, amctl: Path, env: dict[str, str]):
        self.amctl = amctl
        self.env = env
        self.failures: list[str] = []

    def run(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run([str(self.amctl), "--name", NAME, *args], env=self.env,
                              capture_output=True, text=True, timeout=COMMAND_TIMEOUT_S)

    def check(self, what: str, ok: bool, detail: str = "") -> None:
        print(f"  {'ok  ' if ok else 'FAIL'} {what}" + ("" if ok else f": {detail}"))
        if not ok:
            self.failures.append(what)

    def command(self, *args: str, expect_rc: int = 0, expect_out: str = "") -> str:
        result = self.run(*args)
        out = result.stdout + result.stderr
        ok = result.returncode == expect_rc and expect_out in out
        self.check(f"amctl {' '.join(args)}", ok,
                   f"exit {result.returncode} (wanted {expect_rc}), output {out.strip()[:200]!r}")
        return out

    def status(self) -> dict:
        result = self.run("status", "--json")
        try:
            return json.loads(result.stdout)
        except json.JSONDecodeError:
            self.check("amctl status --json", False, f"not JSON: {result.stdout[:200]!r}")
            return {}

    def expect_status(self, what: str, **wanted) -> None:
        # The daemon answers a command before every client has seen its result,
        # so give the state a moment to land.
        deadline = time.monotonic() + 2
        while True:
            status = self.status()
            if all(status.get(k) == v for k, v in wanted.items()) or time.monotonic() > deadline:
                break
            time.sleep(0.05)
        got = {k: status.get(k) for k in wanted}
        self.check(f"status: {what}", got == wanted, f"got {got}, wanted {wanted}")


def wait_for_daemon(smoke: Smoke, daemon: subprocess.Popen) -> bool:
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if daemon.poll() is not None:
            return False
        if smoke.run("ping").returncode == 0:
            return True
        time.sleep(0.1)
    return False


def usage(pid: int) -> tuple[float, int]:
    """The process's CPU time so far in seconds, and its peak memory in KiB."""
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    cpu = (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
    peak = 0
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmHWM:"):
            peak = int(line.split()[1])
    return cpu, peak


def drive(smoke: Smoke) -> None:
    smoke.expect_status("plays the tone from the start", state="playing")
    smoke.command("pause", expect_out="ok")
    smoke.expect_status("paused", state="paused")
    smoke.command("play", expect_out="ok")
    smoke.expect_status("playing again", state="playing")
    smoke.command("toggle", expect_out="ok")
    smoke.expect_status("toggle pauses", state="paused")
    smoke.command("toggle", expect_out="ok")
    smoke.expect_status("toggle plays", state="playing")
    smoke.command("volume", "30", expect_out="ok")
    smoke.expect_status("volume 30", volume_percent=30)
    smoke.command("volume", "101", expect_rc=2)
    smoke.expect_status("volume 101 refused", volume_percent=30)
    # Paused, so the position stays where the seek put it.
    smoke.command("pause", expect_out="ok")
    smoke.command("seek", "0:10", expect_out="ok")
    smoke.expect_status("at 0:10", position_micros=10_000_000)
    smoke.command("seek", "+5", expect_out="ok")
    smoke.expect_status("5 s on", position_micros=15_000_000)
    smoke.command("queue", "tone", "tone", expect_out="ok")
    smoke.command("queue", "add", "tone", expect_out="ok")
    smoke.command("queue", expect_out="3 items")
    smoke.command("next", expect_out="ok")
    smoke.command("ping", expect_out="pong")
    smoke.command("stop", expect_out="ok")
    smoke.expect_status("stopped", state="stopped")
    smoke.command("no-such-command", expect_rc=2)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build", type=Path, default=REPO / "build/linux-debug",
                        help="build folder holding the daemon and amctl (default build/linux-debug)")
    args = parser.parse_args()
    daemon_path = args.build / "scratterd"
    amctl = args.build / "amctl"
    for path in (daemon_path, amctl):
        if not path.is_file():
            print(f"can't find {path}; build first, or point --build at the right folder")
            return 1

    with tempfile.TemporaryDirectory(prefix="smoke-") as runtime_dir:
        os.chmod(runtime_dir, 0o700)
        env = {**os.environ, "XDG_RUNTIME_DIR": runtime_dir}
        log_path = Path(runtime_dir) / "daemon.log"
        smoke = Smoke(amctl, env)
        print(f"{daemon_path.name} --name {NAME} --tone --tone-length 60 --no-audio")
        with open(log_path, "w", encoding="utf-8") as log:
            daemon = subprocess.Popen(
                [str(daemon_path), "--name", NAME, "--tone", "--tone-length", "60", "--no-audio"],
                env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            smoke.check("daemon answers a ping", wait_for_daemon(smoke, daemon),
                        "it never answered; its log is below")
            if not smoke.failures:
                drive(smoke)
                cpu, peak = usage(daemon.pid)
                print(f"  daemon used {cpu:.2f} s of CPU, peak memory {peak / 1024:.1f} MiB")
            daemon.send_signal(signal.SIGTERM)
            code = daemon.wait(timeout=10)
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()
        log = log_path.read_text(encoding="utf-8", errors="replace")
        smoke.check("daemon exits 0 on SIGTERM", code == 0, f"exit {code}")
        smoke.check("daemon stopped cleanly", "stopped cleanly" in log, "no \"stopped cleanly\" in its log")
        if smoke.failures:
            print("daemon log:\n" + log)

    print("PASS" if not smoke.failures else f"FAIL ({len(smoke.failures)} failed)")
    return 0 if not smoke.failures else 1


if __name__ == "__main__":
    sys.exit(main())
