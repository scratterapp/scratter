#!/usr/bin/env python3
"""Opens the real window on a hidden screen, uses it, and takes screenshots.

    tools/try_window/try_window.py
    tools/try_window/try_window.py "shot before" "key space" "shot after"
    tools/try_window/try_window.py "amctl queue tone tone" "click 512 40" "wait 1" "shot queue"

Each argument is one step, done in order:

    shot NAME        save NAME.png and print amctl's status next to it
    click X Y        click there; X and Y are pixels in the screenshots
    rightclick X Y   the same with the right button
    scroll N         turn the wheel N notches down where the mouse is; -N for up
    key KEYS         press keys, as xdotool names them: space, Tab, ctrl+f
    type TEXT        type text
    wait SECONDS     wait, for something that takes a while
    amctl ARGS       run an amctl command against the same daemon

Without steps it takes one screenshot. The daemon plays the test tone to no
sound card. A clicked link is written to links.log, not opened. The daemon, the
screen, the settings and the runtime folder are all private to the run, so it
can't touch a Scratter you're using. Nobody is signed in, so the library, search
and Home have nothing to show.

Screenshots and logs go to build/try-window/ (--out changes that). Exits 1 if a
step fails, or the window or daemon quits early or doesn't stop cleanly.

Linux only. Needs Xvfb, xdotool and ImageMagick (docs/SETUP.md).
"""

import argparse
import os
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
NAME = f"trywindow{os.getpid()}"
SCREEN = "1024x600x24"  # am-ui's default window size, so the window fills it
SETTLE_S = 0.4
START_TIMEOUT_S = 20
STEP_ARGS = {"shot": 1, "click": 2, "rightclick": 2, "scroll": 1, "key": 1, "type": None, "wait": 1, "amctl": None}


def parse_step(text: str) -> list[str]:
    try:
        words = shlex.split(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"{text!r}: {error}")
    if not words or words[0] not in STEP_ARGS:
        raise argparse.ArgumentTypeError(f"{text!r} isn't a step; steps start with {', '.join(STEP_ARGS)}")
    wanted, got = STEP_ARGS[words[0]], len(words) - 1
    if got != wanted if wanted is not None else got == 0:
        raise argparse.ArgumentTypeError(f"{text!r}: wrong number of values")
    if words[0] in ("click", "rightclick") and not all(w.isdecimal() for w in words[1:]):
        raise argparse.ArgumentTypeError(f"{text!r}: X and Y are whole numbers")
    if words[0] == "scroll" and not words[1].removeprefix("-").isdecimal():
        raise argparse.ArgumentTypeError(f"{text!r}: N is a whole number")
    if words[0] == "wait" and not words[1].replace(".", "", 1).isdecimal():
        raise argparse.ArgumentTypeError(f"{text!r}: SECONDS is a number")
    if words[0] == "shot" and "/" in words[1]:
        raise argparse.ArgumentTypeError(f"{text!r}: NAME is a file name, not a path")
    return words


class TryWindow:
    def __init__(self, build: Path, out: Path, home: Path):
        self.build = build
        self.out = out
        self.processes: dict[str, subprocess.Popen] = {}
        self.env = {k: v for k, v in os.environ.items()
                    if k not in ("WAYLAND_DISPLAY", "DISPLAY")}
        # Links would open the person's own browser on the hidden screen.
        no_browser = home / "bin" / "xdg-open"
        no_browser.parent.mkdir()
        no_browser.write_text(f"#!/bin/sh\necho \"$1\" >> {shlex.quote(str(out / 'links.log'))}\n",
                              encoding="utf-8")
        no_browser.chmod(0o755)
        self.env |= {"HOME": str(home), "PATH": f"{no_browser.parent}:{os.environ['PATH']}",
                     # Nothing listens there. Unset, GLib would start a bus of its own.
                     "DBUS_SESSION_BUS_ADDRESS": f"unix:path={home}/no-bus",
                     "XDG_RUNTIME_DIR": str(home), "XDG_CONFIG_HOME": str(home / "config"),
                     "XDG_DATA_HOME": str(home / "data"), "XDG_CACHE_HOME": str(home / "cache"),
                     "XDG_STATE_HOME": str(home / "state"), "SDL_VIDEO_DRIVER": "x11"}

    def start(self, name: str, *command: str, **kwargs) -> subprocess.Popen:
        with open(self.out / f"{name}.log", "w", encoding="utf-8") as log:
            process = subprocess.Popen(command, env=self.env, stderr=log,
                                       **{"stdout": log, **kwargs})
        self.processes[name] = process
        return process

    def run(self, *command: str, check: bool = True, stderr: int = subprocess.PIPE) -> str:
        result = subprocess.run(command, env=self.env, stdout=subprocess.PIPE, stderr=stderr,
                                text=True, encoding="utf-8", timeout=15)
        if check and result.returncode != 0:
            raise RuntimeError(f"{shlex.join(command)} failed: {(result.stdout + (result.stderr or '')).strip()}")
        return result.stdout.strip()

    def amctl(self, *args: str, check: bool = True) -> str:
        return self.run(str(self.build / "amctl"), "--name", NAME, *args, check=check)

    def check_alive(self) -> None:
        for name, process in self.processes.items():
            if process.poll() is not None:
                raise RuntimeError(f"{name} quit early (exit {process.returncode}); see {self.out / name}.log")

    def wait_for(self, what: str, ready) -> str:
        deadline = time.monotonic() + START_TIMEOUT_S
        while time.monotonic() < deadline:
            self.check_alive()
            if result := ready():
                return result
            time.sleep(0.1)
        raise RuntimeError(f"{what} didn't start in {START_TIMEOUT_S} s; logs are in {self.out}")

    def open(self) -> None:
        # Xvfb picks a free display number and writes it to stdout.
        screen = self.start("screen", "Xvfb", "-displayfd", "1", "-screen", "0", SCREEN,
                            "-nolisten", "tcp", stdout=subprocess.PIPE)
        if not select.select([screen.stdout], [], [], START_TIMEOUT_S)[0]:
            raise RuntimeError(f"Xvfb didn't start in {START_TIMEOUT_S} s; see {self.out / 'screen.log'}")
        self.env["DISPLAY"] = ":" + screen.stdout.readline().decode().strip()
        self.start("daemon", str(self.build / "scratterd"), "--name", NAME, "--vault", NAME,
                   "--tone", "--tone-length", "240", "--no-audio")
        self.wait_for("the daemon", lambda: self.amctl("ping", check=False))
        self.start("window", str(self.build / "am-ui"), "--name", NAME, "--vault", NAME)
        find = ("xdotool", "search", "--onlyvisible", "--pid", str(self.processes["window"].pid))
        window = self.wait_for("the window", lambda: self.run(*find, check=False)).split()[0]
        # There is no window manager here to place the window or give it the keyboard.
        self.run("xdotool", "windowmove", window, "0", "0", "windowfocus", window)
        # Until it's connected the window drops the player's keys. Then its title has the song.
        self.wait_for("the window's connection",
                      lambda: "test tone" in self.run("xdotool", "getwindowname", window))
        time.sleep(1)

    def step(self, kind: str, *args: str) -> None:
        if kind == "shot":
            path = self.out / f"{args[0]}.png"
            self.run("import", "-window", "root", str(path))
            print(f"{path}\n{self.amctl('status')}")
        elif kind in ("click", "rightclick"):
            button = "1" if kind == "click" else "3"
            # Separate calls: SDL reads xdotool's instant click as a double click.
            self.run("xdotool", "mousemove", *args)
            time.sleep(0.1)
            self.run("xdotool", "mousedown", button)
            time.sleep(0.05)
            self.run("xdotool", "mouseup", button)
        elif kind == "scroll":
            notches = int(args[0])
            if notches:
                self.run("xdotool", "click", "--delay", "50", "--repeat", str(abs(notches)),
                         "5" if notches > 0 else "4")
        elif kind == "key":
            # xdotool exits 0 for a key it doesn't know, and says so on stderr.
            if problem := self.run("xdotool", "key", args[0], stderr=subprocess.STDOUT):
                raise RuntimeError(f"key {args[0]}: {problem}")
        elif kind == "type":
            self.run("xdotool", "type", "--delay", "40", "--", " ".join(args))
        elif kind == "wait":
            time.sleep(float(args[0]))
        elif kind == "amctl":
            print(self.amctl(*args))
        time.sleep(SETTLE_S)
        self.check_alive()

    def close(self) -> list[str]:
        """Stops everything, and returns what went wrong."""
        problems = []
        for name, process in reversed(self.processes.items()):
            if name == "daemon" and "window" in self.processes and self.processes["window"].returncode == 0:
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    problems.append("the daemon kept running after its last window closed")
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        return problems + [f"{name} didn't stop cleanly"
                           for name, process in self.processes.items() if process.returncode != 0]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("steps", nargs="*", type=parse_step, metavar="STEP")
    parser.add_argument("--build", type=Path, default=REPO / "build/linux-debug",
                        help="build folder (default build/linux-debug)")
    parser.add_argument("--out", type=Path, default=REPO / "build/try-window",
                        help="folder for screenshots and logs (default build/try-window)")
    args = parser.parse_args()
    missing = [p for p in ("Xvfb", "xdotool", "import") if not shutil.which(p)]
    if missing:
        print(f"can't find {', '.join(missing)}: install Xvfb, xdotool and ImageMagick (docs/SETUP.md)")
        return 1
    missing = [p for p in ("scratterd", "am-ui", "amctl") if not (args.build / p).is_file()]
    if missing:
        print(f"can't find {', '.join(missing)} in {args.build}; build first, or pass --build")
        return 1

    # So that being stopped still stops what this started.
    for stop in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(stop, lambda number, _: sys.exit(128 + number))
    args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="try-window-") as home:
        attempt = TryWindow(args.build.resolve(), args.out.resolve(), Path(home))
        try:
            attempt.open()
            for step in args.steps or [["shot", "window"]]:
                attempt.step(*step)
        except (RuntimeError, subprocess.TimeoutExpired) as error:
            print(f"FAIL: {error}")
            return 1
        finally:
            problems = attempt.close()
    if problems:
        print(f"FAIL: {', '.join(problems)}; logs are in {args.out}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
