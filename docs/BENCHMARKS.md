# Benchmarks

How heavy and how fast `scratterd` is, measured the same way every time, so each
improvement can be held against the day we started measuring. The table at the
top of [`SPECIFICATION.md`](SPECIFICATION.md) and [`RATIONALE.md`](RATIONALE.md)
are the design targets; this page is what we actually measured.

## How we measure

Always the same way, so the numbers compare:

- **Machine:** robbie's PC: CachyOS, 6 cores, 15 GB RAM, PipeWire 1.6.9.
- **Build:** the `linux-cef-release` preset (our code optimized; `libcef.so`
  is a release build either way). The first two lines of the log used the
  `linux-cef` debug build, before that preset existed. From 2026-10-20, CEF
  itself is an official build ([CEF.md](CEF.md#building-cef-with-aac));
  the lines before that used an unofficial one.
- **What plays:** `./build/linux-cef-release/scratterd --test-film`, the
  Widevine test film, left playing for a minute first.
- **Memory, CPU, wake-ups, GPU:** `sudo python3 tools/perf/footprint.py` in a
  second terminal (30 seconds), then `./build/linux-cef-release/amctl pause`
  and the same again for the paused numbers. Adding `--threads 5` names each
  process's threads behind the wake-ups without changing the numbers.
- **IPC:** `./build/linux-release/bench/ipc_ping_pong` (release build). On
  Windows, `build\windows-msvc-release\bench\ipc_ping_pong.exe`; the first
  run there (kero's PC, 2026-10-22, with a Chromium build compiling alongside)
  gave a median of 9.7 to 13.4 µs. The newer ones are under
  [Windows](#windows).
- **Our audio code alone:** `./build/linux-release/bench/audio_render`.
- **The catalog parser (#105):** `./build/linux-release/bench/catalog_parse`
  parses a 500-track playlist (about 470 KB of JSON) 2000 times and prints
  the median, and how many heap allocations happened outside the arena (the
  gate wants 0). See [the catalog parser](#the-catalog-parser) below.
- **The spectrum (#40):** `./build/linux-release/bench/spectrum_fft` times one
  update (push 30 ms of audio, Hann window, 2048-point FFT, 64 bands). On
  kero's PC (2026-11-21): 33 µs in `windows-msvc-release`, 0.11% of a core at
  33 updates a second, and 316 µs in the debug build. The daemon only does it
  while a window is connected: `scratterd` (Release, the tone through WASAPI)
  used 0.26% of a core over 30 s with no window and 0.36% with one.

What the memory columns mean. Every CEF process maps the same `libcef.so`, and
the parts of it in use sit in RAM once, shared by all of them, so Linux's counts
disagree:

- **RSS** is everything of one process that's in RAM, shared pages included.
  Adding up RSS counts the shared part of `libcef.so` once per process.
- **PSS** splits each shared page between the processes sharing it. Added up, it's
  what the whole thing really costs the machine: the number to hold against the
  goal. The kernel only shows it to whoever could attach a debugger, so the
  sandboxed processes need `sudo` (the script only reads `/proc`).
- **Own memory** (anonymous plus shared memory, what the soak test watches) is
  what the processes asked for themselves: heaps, buffers, caches. It leaves out
  code loaded from files, so it's a floor.

**wakeups/s** is how often a process's threads were switched onto a CPU each
second, from `/proc/PID/task/*/status`. In the daemon's thread list, two threads
are ours: the reactor (named `scratterd`) and PipeWire's audio thread
(`pw-data-loop` or `data-loop.0`); the rest are Chromium's.

## Budgets in CI

The numbers above come from robbie's PC and take a person to run. CI's
"Performance budgets" job runs [`tools/perf/check_budgets.py`](../tools/perf/check_budgets.py)
instead, on every change outside `src/pal/win32/`. It runs the four
benchmarks and the tone-only daemon (no CEF) from a release build and holds
each number against its baseline in
[`tools/perf/budgets.json`](../tools/perf/budgets.json). The job fails when:

- memory is more than 10% over its baseline;
- a count that must stay 0 (heap allocations in the catalog parser, late
  buffers) isn't 0.

Times are printed beside their baselines but never fail the job: the same
code's IPC round trip measured 7.6 us on one runner and 28.2 us on the next,
so no margin would both catch a slowdown and pass unchanged code.

The baselines were measured on the CI runner, not on robbie's PC, so they
don't compare with the tables here. A change that makes a number worse on
purpose raises its baseline in `budgets.json`, so reviewers see it.

## Baseline: 2026-10-19

`main` at 5928323, before any performance work.

| Measure | Baseline |
| --- | --- |
| Memory really used (PSS, all processes, playing) | 693 MB |
| Memory the processes own (anonymous + shared) | 498 MB |
| Processes | 14 (3 renderers) |
| CPU while playing, all processes | 9.8% of one core |
| Wake-ups per second while playing | 809 |
| Video memory | 0 MB |
| IPC round trip, median | 7.52 µs (2026-10-14) |
| Dropouts in 4 hours | 1 late buffer at the start, 0 dropped frames (2026-10-18) |

The paused numbers weren't taken that day; the first ones are in the log
below. Our own code is a few MB of the memory: the daemon playing a plain
tone without CEF uses about 4 MB. The rest is Chromium, which the daemon needs
for Widevine.

## Goals

Set 2026-10-19, from the baseline. They're meant to be hard but reachable with
Chromium inside the daemon. The spec's 115 MB and 0.5% stay as the long-term
design targets.

| Measure | Baseline | Goal | Now |
| --- | --- | --- | --- |
| Memory (PSS, playing) | 693 MB | under 500 MB | 424 MB |
| CPU while playing | 9.8% | under 5% | 3.6% ([#523](https://github.com/scratterapp/scratter/issues/523)) |
| CPU while paused | not measured | under 0.5% | 0.6% |
| Wake-ups per second while paused | not measured | under 50 | 36 |
| Video memory | 0 MB | stays 0 MB | 0 MB |
| IPC round trip, median | 7.52 µs | stays under 25 µs | 7.60 µs |
| Dropouts in 4 hours | 1 late buffer | stays at 0 after start-up | 5 late, 0 dropped (see below the log) |

"Now" is the latest line of the log. Chromium's chatter (see below the log)
can add several points to both CPU columns in a given run.

## Log

One line per change that moved a number, newest last.

| Date | Change | PSS | CPU playing | CPU paused | Wake-ups paused |
| --- | --- | --- | --- | --- | --- |
| 2026-10-19 | Baseline (`main` at 5928323, debug build) | 693 MB | 9.8% | | |
| 2026-10-19 | #26: one renderer instead of three, no extensions or background requests, the daemon's tick slows from 100 to 4 a second while paused (debug build) | 664 MB | 10.3% | 2.4% | 317 |
| 2026-10-19 | #26 measured again, just before the next line (debug build) | 667 MB | 14.4% | 8.5% | 1094 |
| 2026-10-19 | #29: our code built optimized (`linux-cef-release`). The daemon process went from 7.6% to 3.7% playing, its audio thread from 5.1% to 0.3% | 609 MB | 12.3% | 8.7% | 1156 |
| 2026-10-19 | #30: the sound output sleeps once a pause has faded out. The daemon's PipeWire thread goes from 47 wake-ups a second to none while paused | 676 MB | 4.7% | 0.6% | 36 |
| 2026-10-20 | `main` (with #30) measured again, just before the next line | 638 MB | 4.7% | | |
| 2026-10-20 | #31: Chromium's GPU process and audio service run inside the daemon. 12 processes to 9; the memory they own goes from 421 to 344 MB | 599 MB | 4.8% | | |
| 2026-10-20 | CEF rebuilt the official way (`is_official_build=true`, [CEF.md](CEF.md#building-cef-with-aac)): no developer checks, Chromium's own allocator settings for releases. Every process got smaller; the memory they own went from 344 to 256 MB | 422 MB | 2.7% | | |
| 2026-12-23 | `main` at b100910 measured again: the middle of three runs (421 to 426 MB, 3.6% each time), 256 MB owned. The CPU is higher than October's line, but not because of our code: see below the log | 424 MB | 3.6% | | |

Two runs of the same code can differ by a few points, mostly in Chromium's
network process: it used 2.6% in the first #29 run and 4.3% in the second.
That's why #26 was measured again right before #29, and why the daemon
process shows the change better than the total. Paused, both of those runs
were much busier than the first #26 run (8.5% against 2.4%), in the network
process and in Chromium's threads inside the daemon; the network process is
one of the ideas below. PSS came out 58 MB lower with #29, but the memory the
processes own didn't change (428 MB, then 431 MB). The difference is in pages
of shared files like `libcef.so`, which how we build our code shouldn't
affect. The #30 run was back at 676 MB with 424 MB owned, so it was noise.

Chromium's chatter didn't show up at all in the #30 run: the network process
woke twice a second and CEF's threads in the daemon fewer than 20 times,
against about 300 and 500 in the busy runs earlier that day. That, not #30,
is most of the drop in every column; #30 only changes the paused numbers. Its
own part is the daemon's PipeWire thread, which woke 47 times a second while
playing and now stops while paused instead of playing silence. Without #30
that run would have shown about 83 wake-ups a second paused instead of 36
(worked out from the thread list, not measured separately).

The 2026-12-23 line was measured on a quiet PC (load average under 0.5), with
the sound going to a PipeWire null sink instead of the speakers. The rest of
that night:

- **IPC:** medians of 7.51, 7.60 and 7.61 µs in three runs.
- **4-hour soak** (`tools/soak/soak.py`, `linux-cef-release`): played the whole
  time, 0 dropped frames, 5 late buffers. The late buffers all came before the
  film first repeated, 12 minutes in, when the PC was busy with other builds
  (load average up to about 17). The memory the processes own stayed flat
  (+2.1 MB an hour, the limit is 10), but part of it was swapped out, which the
  script didn't count in this run.

October's 2.7% and December's 3.6% CPU can't be compared
([#523](https://github.com/scratterapp/scratter/issues/523)). Later on 2026-12-23
the October commit (7bea9f2) and `main` (b62e34c) were built with the same CEF
and run in turn, three times each: October's code used 3.5% every time, `main`
3.6% every time. So about 0.1 points is our code at most, and the rest is
something around it. October's number was a single run, and since then the PC
got a new kernel and PipeWire, and the sound now goes to a null sink. Which of
those it is wasn't tested. To see what a change to our code costs, run the old
build again on the same day.

Don't measure memory on a PC that's swapping. PSS only counts what's in RAM:
with those builds running, `footprint.py` reported 89 MB for the same build that
uses 424 MB ([#524](https://github.com/scratterapp/scratter/issues/524)). A
daemon that has been swapped out doesn't come back by itself, so start a new
one once the PC is quiet.

## QtWebEngine

The Linux player on the system's QtWebEngine
([#426](https://github.com/scratterapp/scratter/issues/426)) instead of CEF, held
against the same [goals](#goals).

On robbie's PC, 2026-12-27, a full song at volume 0 with the window closed, `main`
at 1f537b9, two runs of 60 seconds each:

| | CPU playing | CPU paused | Wake-ups paused | PSS playing |
| --- | --- | --- | --- | --- |
| QtWebEngine | 12.0% | 0.04% | 10 | 704 and 716 MB |
| CEF, the same evening | 3.8% | 0.05% | 11 | 433 to 469 MB |

One line per change since. These are from a cloud container (4 cores, Arch's
qt6-webengine, no Widevine): a tone in a page as big as the player page, so they
only compare with each other.

| Date | Change | CPU playing | How fast the page's process grows |
| --- | --- | --- | --- |
| 2026-12-27 | `main` at 246144b, two runs | 13.4% and 13.7% | 4.4 MB a second |
| 2026-12-27 | The page's address no longer holds the whole page, which Chromium copied with every block of audio, and the blocks are 4096 frames instead of 1024. Two runs | 5.1% and 5.2% | 0.9 MB a second |

Then for 90 seconds, all three at once, now with the most the page's process owned
(anonymous plus shared memory) and what it kept coming back to:

| Date | Change | CPU playing | Most | Later |
| --- | --- | --- | --- | --- |
| 2026-12-27 | `main` at 246144b | 11.8% | 212 MB | 171 to 183 MB |
| 2026-12-27 | The line above | 3.9% | 101 MB | 32 to 49 MB (in a 9-minute run) |
| 2026-12-27 | JavaScript cleans up sooner | 4.1% | 44 MB | 30 to 44 MB |

None of the three keeps growing: it's garbage that Chromium hasn't cleaned up yet.

The last line's change also limits the downloads Chromium keeps in the daemon's
memory. The tone downloads nothing, so the table doesn't show it. After 48 MB in 150
pieces, then the last 24 pieces (7.7 MB) again:

| Limit | Daemon's own memory | Pieces downloaded twice |
| --- | --- | --- |
| None | 66 MB | 0 |
| 4 MB | 25 MB | 24 |
| 8 MB | 30 MB | 2 |
| 12 MB | 34 MB | 0 |
| 16 MB, the one in use | 39 MB | 0 |
| 24 MB | 47 MB | 0 |

16 MB holds about 8 minutes at 256 kbps, so most songs can repeat without being
downloaded again.

Then with an `<audio>` element playing a tone, into a real PipeWire at 256 frames a
step, two runs of 60 seconds each. These don't compare with the tables above, which
had no element and no sound server:

| Date | Change | CPU playing |
| --- | --- | --- |
| 2026-12-28 | The change above | 6.7% and 6.6% |
| 2026-12-28 | Chromium's silent output asks the page for 4096 frames at a time instead of 1024 | 4.7% and 5.2% |

These are from a cloud container, before the fixes to the worklet that came with the
same change, and without the daemon's own PipeWire stream, which keeps PipeWire at
1024 frames a step. After the fixes, three runs each in the same container, which was
busier: 6.3%, 6.6% and 6.2%, against 8.0%, 8.4% and 8.6% without the change. On
robbie's PC with Apple Music: 4.0% and 4.2% before the fixes and 4.1% to 4.3% with all
but the last of them, against 4.4% and 4.8% without the change.

## Windows

kero's laptop, 2026-12-24: Windows 11, Core i9-13900H (14 cores), 16 GB RAM,
RTX 4050, plugged in, the Balanced power plan. Windows has no PSS, and plays
through WebView2 rather than CEF, so the memory and CPU here don't compare with
the tables above.

**The whole player**, a release build of 2026-12-23 (`main` plus the pull requests
open then, #480 and #518 among them), signed in, with the window open. CPU and wake-ups (context switches) are over 36 seconds, for the
daemon and the 8 WebView2 processes it started. The first two lines are the same
song.

| | CPU, of one core | Wake-ups a second | Memory: working sets, added up | Memory: committed |
| --- | --- | --- | --- | --- |
| Playing a song (two runs) | 9.3% and 7.8% | 1764 and 1445 | 479 and 485 MB | 226 and 232 MB |
| Paused after it | 2.1% | 386 | 485 MB | 232 MB |
| Stopped, before any song | 1.7% | 283 | 357 MB | 182 MB |

- **Working sets** count memory that processes share once for each of them, so
  the sum is more than the player really costs. **Committed** memory is what they
  asked for themselves, in RAM or not.
- Our daemon's part while playing was 1.6 to 1.8% of a core and 7 MB committed. The
  page's process used the most, 3.6 to 4.0%.
- Paused and stopped were over the goals above (0.5%, 50 wake-ups):
  [#551](https://github.com/scratterapp/scratter/issues/551). The next table has
  them with the fix.
- The window (`am-ui`) isn't in the table: 0.2 to 0.5% of a core while playing
  and about 87 MB committed.

**With #561 and #562**, which let the page's audio and the sound output's thread
sleep while nothing plays. Measured the same evening, one run of 30 seconds each,
with a release build of `main` plus the other pull requests open then:

| | CPU, of one core | Wake-ups a second | Memory: working sets, added up | Memory: committed |
| --- | --- | --- | --- | --- |
| Playing a song | 11.6% | 1855 | 529 MB | 224 MB |
| Paused after it | 0.05% | 22 | 529 MB | 223 MB |
| Stopped, before any song | 0.6% | 5 | 447 MB | 182 MB |

- Paused is now under both goals. Stopped is under the one for wake-ups; its CPU
  was nearly all WebView2's browser process, about a minute after the start.
- Playing came out higher than in the first table. The PC was busier (24% load at
  the end of the run), and it's one run, so it doesn't show whether our code got
  slower.
- The song went on after the pause, and the log had no late buffers.

**Our own code alone**, `windows-msvc-release`, `main` at 026d3e6 with #547 to
#550. Three runs each, six for the IPC:

| Benchmark | Result |
| --- | --- |
| IPC round trip (`ipc_ping_pong`), median | 12.7 to 17.5 µs, against the 25 µs goal |
| Audio code (`audio_render`) | 0.10% of a core, 0 late buffers, 0 dropped frames |
| Catalog parser (`catalog_parse`), median | 0.91 to 0.92 ms, 0 allocations |
| Spectrum (`spectrum_fft`) | 33 to 36 µs an update, 0.11 to 0.12% of a core |

**4-hour soak** (`tools/soak/soak.py --songs`, 2026-12-29, `windows-msvc-release` at
b8ae9f1d, one 5-minute song over and over at volume 0): **failed on memory.** After the
first 15 minutes:

| | Start | End | Growth |
| --- | --- | --- | --- |
| All 9 processes, working sets | 513.2 MB | 564.1 MB | +14.0 MB an hour |
| All 9, private and shared memory (the one judged) | 299.9 MB | 349.8 MB | +12.9 MB an hour, limit 10 |
| WebView2's page (the renderer) | 111.1 MB | 154.4 MB | +12.2 MB an hour |
| `scratterd` itself | 40.9 MB | 41.8 MB | +0.2 MB an hour |

- Nearly all of it is in the page's process. One run doesn't show whether that's a leak
  or memory the browser would give back later.
- The song played the whole time, with 1 late buffer and 0 dropped frames. Open handles
  went from 3877 to 3915, 9 an hour.
- Other builds ran on the PC in the first 20 minutes or so.

The 50 window relaunches are in the window's own table below.

### kero's desktop

2026-12-24: Windows 10 (19045), Ryzen 7 3700X (8 cores), 32 GB RAM, RTX 3080 Ti,
the High performance power plan, with Discord, Chrome and other apps open. `main`
at cc537bd with #546's string split, a release build. Full Apple Music songs,
signed in, with the window closed; the daemon and the 9 processes under it.

CPU here is counted in processor cycles (`QueryProcessCycleTime`), because
Windows' process times showed next to nothing for work this short. So it doesn't
compare with the laptop's CPU above if that came from process times.

| | CPU, of one core | Wake-ups a second | Memory: working sets, added up | Memory: shared pages split |
| --- | --- | --- | --- | --- |
| Playing (three runs of 30 s) | 4.7 to 5.1% | 1254 to 1305 | 525 to 526 MB | 234 to 236 MB |
| Paused after it (two runs of 20 s) | 1.0% | 377 | 525 MB | 233 MB |
| Paused, with #561 and #562 (two runs of 20 s) | 0.1% | 15 to 17 | 509 MB | 220 MB |

- **Shared pages split** is the working set with each shared page divided by the
  number of processes sharing it, the nearest thing to PSS. Windows only counts
  up to 7 of them, so it reads a little high.
- Our daemon's part while playing was 1.0 to 1.1% of a core, and the page's process
  used the most, 2.0 to 2.1%.
- #561 and #562 weren't merged yet. The last line played a different song from the
  two above it.

**Our own code alone**, the same build, three runs each:

| Benchmark | Result |
| --- | --- |
| IPC round trip (`ipc_ping_pong`), median | 15.4 to 15.5 µs, against the 25 µs goal |
| Audio code (`audio_render`) | 0.11% of a core, 0 late buffers, 0 dropped frames |
| Catalog parser (`catalog_parse`), median | 0.76 to 0.78 ms, 0 allocations |
| Spectrum (`spectrum_fft`) | 45 to 46 µs an update, 0.15% of a core |

## The app window (am-ui)

Its own table, since the window comes and goes and its numbers don't add to the
daemon's. Measured with the window open and the mouse off it, CPU from
`/proc/<pid>/stat` over 30 s, memory from `/proc/<pid>/smaps_rollup` on Linux,
and from `Get-Process am-ui` (`TotalProcessorTime`, `WorkingSet64`,
`PrivateMemorySize64`) on Windows, which has no PSS.

| Date | Change | CPU idle | PSS | Where |
| --- | --- | --- | --- | --- |
| 2026-10-27 | #35: the first window, redrawn only after an event (debug build) | 0.0% (no frames drawn) | 102 MB | Cloud container: Xvfb and Mesa's software renderer, no GPU. Most of the memory is Mesa's LLVM; expect less with a real GPU driver |
| 2026-11-04 | #42: the same window on Windows, Release build, drawn with direct3d11, connected to `scratterd --clear-film` | 0.16% playing (one redraw a second), 0.10% paused | 63 MB working set, 72 MB private | kero's Windows 11 machine, 150% display scale. CPU from the process's processor time over 30 s. The debug build uses 1.7% playing |
| 2026-11-21 | #40: the spectrum, Release build, the tone, window maximized (2560×1600, 240 Hz screen) | 0.26% with the spectrum off, 4.95% with it on (33 frames a second). Following the screen's vsync instead took 26.5% at 240 frames, and a 60-frame cap 9.3%: about 1.5 ms of CPU per frame, the same as the once-a-second redraw | | kero's Windows 11 machine, RTX 4050. Measured while the window was being tried out, so the mouse was sometimes over it; expect the "on" number to vary by a point or two |

While writing #35, a version that also redrew once a second used 4.8% idle on
that software renderer. The clock tick now only runs while something plays
(`FramePacer::set_ticking`).

### Start-up, and closing it while music plays

The spec's phase 5 gate: open and close the window 50 times while the daemon
plays, with no glitch in the sound, and see how fast it starts. Measured with

```sh
cmake --preset linux-cef-release
cmake --build --preset linux-cef-release
python3 tools/relaunch/relaunch.py
```

which plays `--clear-film`, opens the window 50 times (every other one closed
cleanly, the rest with `kill -9`) and writes `relaunch-results/<date-time>/summary.txt`.
On Linux one more window stays open the whole time, because closing the last one
quits the daemon.

On Windows, from a Developer PowerShell:

```powershell
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release
py tools/relaunch/relaunch.py -- --tone --tone-length 600
py tools/relaunch/relaunch.py --song 617154366 --volume 0
```

A clean close there is `WM_CLOSE`, what the window's close button sends, and
`kill -9` is `TerminateProcess`. The release preset has no CEF, so this plays
the tone. For the films, point `--build` at a CEF build and leave out the
`--`; `build/windows-cef` is a debug build, so its start-up times are slower
than a release build's would be.
"Launch" is just before the script starts `am-ui`, so the times include loading
the program; "after main()" leaves that out. Times are medians, with the
slowest in brackets. "Glitches" are the daemon's late audio buffers and dropped
frames while the windows came and went.

Since #89 the script also prints how long `SDL_CreateRenderer` took, and the
gate is two of the times, not launch to the daemon's state: **our own
start-up** (main() to the first frame, less creating the renderer) has a
median budget of 60 ms, and **the connect** (from starting it to the
daemon's first state, timed on the connection thread, plus mapping the
telemetry page) one of 20 ms. "First frame to the daemon's state" is still
printed but isn't the connect: the two run side by side, so it's 0 when the
renderer is slow to make and a whole frame's drawing when it's quick (about
35 ms with the software renderer, robbie on #102). Creating the renderer is mostly the GPU driver making its device, which
depends on the machine and isn't ours to make faster; it and launch to the
first frame are logged here per machine instead.

| Date | Change | Launch to first frame | Launch to the daemon's state | Glitches | Where |
| --- | --- | --- | --- | --- | --- |
| 2026-11-07 | #43: the first measurement, Release build, 50 of 50 windows | 89 ms (127) | 128 ms (178) | 0 late, 0 dropped | Cloud container: SDL's offscreen driver and software renderer, no GPU, the tone (`--tone-length 600`) on a PipeWire null sink instead of the film. About 40 ms is creating the software renderer and about 40 ms is drawing the first frame, most of it rasterizing the fonts' glyphs. Not robbie's PC: a real GPU should be quicker at the drawing but slower to create the context |
| 2026-11-07 | #43 on robbie's PC, `linux-cef-release`, `--clear-film`, 50 of 50 windows | 94 ms (121) | 99 ms (127) | 0 late, 0 dropped | robbie's PC, Hyprland (Wayland). 90 ms of the first frame is after main(): making the window, its GPU renderer and the first frame with its fonts. The daemon's state follows about 5 ms later |
| 2026-11-12 | #43 on Windows, `windows-msvc-release`, the tone (`--tone-length 600`) through WASAPI shared mode, 50 of 50 windows | 216 ms (253) | 218 ms (253) | 0 late, 0 dropped | kero's PC, Windows 11, Realtek speakers. 207 ms of the first frame is after main(), so it's the window, its Direct3D renderer and the first frame, not the daemon: its state follows about 2 ms later. Over the 100 ms target; not looked into yet |
| 2026-11-22 | #89: the gate split, `windows-msvc-release`, the tone with `--no-audio`, 50 of 50 windows | 235 ms (255) | 235 ms (255) | 0 late, 0 dropped | kero's PC, Windows 11, RTX 4050 (direct3d11). After main() 224 ms, of which creating the renderer 171 ms (184): our own start-up 52.9 ms (90%: 59.6 ms, slowest 72.9) against the 60 ms budget, first frame to the daemon's state 0.0 ms (the connection is done before the first frame). The debug build (`windows-cef`) is about the same, 59 ms of our own. The renderer is the D3D11 device; on the laptop's Intel GPU it would take 45 to 85 ms, but SDL always uses adapter 0 (#89) |
| 2026-11-22 | The gate split on robbie's PC, `linux-cef-release`, `--clear-film`, 50 of 50 windows | 99 ms (181) | 104 ms (188) | 0 late, 0 dropped | robbie's PC. Our own start-up 11.1 ms, creating the renderer 83.5 ms, the connect 0.2 ms |
| 2026-12-23 | b100910 on robbie's PC, the same way but with SDL's offscreen driver, 50 of 50 windows | 94 ms (419) | 94 ms (420) | 0 late, 0 dropped | robbie's PC, sound to a PipeWire null sink. Our own start-up 4.1 ms, creating the renderer 82.5 ms, the connect 0.2 ms. No window on a screen, so not quite the same as the lines above |
| 2026-12-29 | b8ae9f1d on Windows, `windows-msvc-release`, a real song through WebView2 (`--song`, volume 0), 50 of 50 windows | 226 ms (240) | 227 ms (240) | 0 late, 0 dropped | kero's PC, Windows 11, RTX 4050 (direct3d11). Our own start-up 54.3 ms (90%: 63.9 ms, slowest 72.7), creating the renderer 161 ms, the connect 0.6 ms |
| 2026-12-24 | `main` at 026d3e6 with #547 to #550, `windows-msvc-release`, the tone with `--no-audio`, 50 of 50 windows | 225 ms (276) | 226 ms (276) | 0 late, 0 dropped | kero's PC, Windows 11, RTX 4050 (direct3d11). Our own start-up 50.2 ms (90%: 56.2 ms, slowest 71.7), creating the renderer 164.3 ms, the connect 0.5 ms |
| 2026-12-24 | `main` at cc537bd with #546's string split, `windows-msvc-release`, the tone with `--no-audio`, 50 of 50 windows | 235 ms (278) | 235 ms (278) | 0 late, 0 dropped | kero's desktop, Windows 10, RTX 3080 Ti (direct3d11). Our own start-up 55.2 ms (90%: 76.2 ms, slowest 96.2), creating the renderer 169.5 ms, the connect 0.5 ms |

The target was 5 ms in the spec's first draft, then a median under 100 ms
from launch to the daemon's state: about that on robbie's PC (99 ms, then
104 ms), but not on kero's Windows laptop (about 218 ms), where the GPU driver alone takes about
160 ms to make its device (#89). Since #89 the gate is our own start-up under
60 ms and the connect under 20 ms
([SPECIFICATION.md](SPECIFICATION.md), Phase 5). The part the 5 ms was meant
for, connecting to the daemon and reading its telemetry, is the time from the
first frame to the one with the daemon's state; the window, its GPU renderer
and the fonts are the rest. That's the place to look if start-up ever needs to
get quicker: SDL_CreateRenderer alone took about 40 ms in the cloud, 84 ms on
robbie's PC and 171 ms on kero's laptop.

## The catalog parser

The phase 4 gate ([SPECIFICATION.md](SPECIFICATION.md), section 6): a
500-track playlist parses in under 1.5 ms with no heap allocation outside the
arena. `bench/catalog_parse.cpp` makes the playlist in code
(`tests/catalog_samples.hpp`: every track has the attributes a real catalog
response has, most of which the parser skips) and replaces the global
`operator new` to count allocations while it parses.

| Date | Change | Median parse | Slowest | Allocations | Notes |
| --- | --- | --- | --- | --- | --- |
| 2026-11-25 | #105: the first parser, `linux-release` with Clang 20 | 0.33 ms (1.47 GB/s) | 0.81 ms | 0 | Cloud container, 4 cores of a 2.3 GHz Xeon. 111 KB in the arena for the 500 tracks. The debug build takes about 11 ms |

## Ideas to try next

Guesses, not measurements, roughly cheapest first:

- **Find what makes Chromium chatter in some runs.** In some runs the network
  process wakes about 300 times a second and three of CEF's threads in the
  daemon about 500 between them, playing and paused alike, which costs
  several points of CPU (`footprint.py --threads 5` shows it). In others,
  like the #30 run, they're nearly silent. A 3-second `strace` of the network
  process during a quiet run found nothing to explain it, so the next step is
  one during a busy run. One unchecked guess is the system reporting network
  changes over and over (`ip monitor` would show that). It isn't Shaka loading
  ahead: in a cloud Chromium (Shaka 4.11.2), Shaka downloaded a piece every
  4 seconds while playing and nothing at all once paused.
- **A smaller JavaScript heap** for the page, which runs in the renderer
  (167 MB).
- **Chromium's network service in the daemon**
  (`--enable-features=NetworkServiceInProcess2`), up to about 50 MB, at the
  cost of the sandbox around the code that reads data from the internet,
  which would then sit next to the Apple Music login.
