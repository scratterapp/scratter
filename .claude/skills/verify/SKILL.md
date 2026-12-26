---
name: verify
description: Prove a change works by running it before it ships. Use before opening or updating a PR with any functional change to Scratter.
---
Run the change, then try to break it. Reading the code or a green build isn't evidence.

1. **Pick the tier from `git diff --stat origin/main`.** Full: `src/daemon/`, `src/pal/`, IPC, the ring buffer, audio, playback, the queue, or any thread. Fast (under 2 minutes): everything else. When unsure, full.
2. **Build:** `cmake --preset linux-debug -DCMAKE_CXX_COMPILER=clang++-20 -DCMAKE_C_COMPILER=clang-20 && cmake --build --preset linux-debug`
3. **Use it:** `tools/smoke/smoke.py` drives the daemon through `amctl`. For the window, `tools/try_window/try_window.py "amctl queue tone tone" "key space" "shot after"`, then look at the picture. `ctest --preset linux-debug -R page_js` runs the player page against a fake MusicKit.
4. **Break it.** Start your own daemon, never the user's: `export XDG_RUNTIME_DIR=$(mktemp -d); build/linux-debug/scratterd --name verify --tone --no-audio &`, then `build/linux-debug/amctl --name verify ...`. Try odd and huge input (`seek 99999999999`, 4095 queue items and one more), the same command twice, 40 clients at once, a client killed halfway (`timeout 0.02 ... watch`), the feature's flag or setting off, and 2 or 3 edge cases of what you changed. It must still answer `ping`, and say "stopped cleanly" after `kill`.
5. **Test:** `dbus-run-session -- ctest --preset linux-debug -j"$(nproc)"`, with `XDG_RUNTIME_DIR` set.
6. **Full tier only:** build and test again (steps 2 and 5) with the preset for the change, and both of the first two for the daemon or IPC: `linux-asan` parses bytes or does pointer math, `linux-tsan` threads and locks, `linux-rtsan` the audio callback. If TSan says "unexpected memory mapping": `sudo sysctl vm.mmap_rnd_bits=28`.
7. **Report in the PR:** the tier and why, each command with its result, what you tried to break and what happened, and what nobody checked. If something never started, give its error and stop: that's the result.

Can't be checked here, so say so: real songs and sign-in (needs an Apple ID and Widevine), how it sounds, a real graphics driver, native Wayland, the media keys of a real desktop, and anything Windows (its CI job builds and tests it).
