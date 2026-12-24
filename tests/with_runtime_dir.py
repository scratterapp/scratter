#!/usr/bin/env python3
"""Runs a command with $XDG_RUNTIME_DIR pointed at a new, private temporary folder.

    with_runtime_dir.py COMMAND [ARG...]

The daemon's socket goes in $XDG_RUNTIME_DIR, and a Unix socket's path has to
fit in sun_path (108 bytes with the closing zero). A folder under the build
tree can be too deep for that, in a git worktree for one, so the smoke tests in
tests/CMakeLists.txt get a short one from the temp folder instead, like the
C++ tests' RuntimeDir (tests/daemon_process.hpp). It's made 0700, because the
daemon refuses a runtime folder anyone else can open, and removed afterwards.

$XDG_STATE_HOME goes in there too, so the windows relaunch.py opens don't use
your real settings folder: one with nobody signed in clears the recent searches.

Exits with the command's exit code, or 128 + the signal number if a signal
killed it, as a shell does.
"""

import os
import subprocess
import sys
import tempfile


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    # mkdtemp makes the folder 0700.
    with tempfile.TemporaryDirectory(prefix="am-") as runtime:
        env = dict(os.environ, XDG_RUNTIME_DIR=runtime,
                   XDG_STATE_HOME=os.path.join(runtime, "state"))
        code = subprocess.run(sys.argv[1:], env=env, check=False).returncode
    return 128 - code if code < 0 else code


if __name__ == "__main__":
    sys.exit(main())
