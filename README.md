<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/scratter-wordmark-dark.svg">
    <img src="docs/assets/scratter-wordmark-light.svg" alt="Scratter" width="440">
  </picture>
</p>

<p align="center">A native Apple Music client for Linux and Windows.</p>

<p align="center">
  <a href="https://github.com/scratterapp/scratter/actions/workflows/ci.yml"><img src="https://github.com/scratterapp/scratter/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="MIT license"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-23-00599C.svg" alt="C++23">
  <img src="https://img.shields.io/badge/platforms-Linux%20%7C%20Windows-555.svg" alt="Linux and Windows">
</p>

<p align="center">
  <a href="#try-it">Try it</a> ·
  <a href="#why-two-programs">How it works</a> ·
  <a href="#under-the-hood">Under the hood</a> ·
  <a href="#where-it-stands">Status</a> ·
  <a href="#working-on-it">Contributing</a> ·
  <a href="https://github.com/scratterapp/scratter/issues/6">Roadmap</a>
</p>

> [!IMPORTANT]
> Scratter is an unofficial, independent project. It is **not affiliated with or
> endorsed by Apple Inc.** Apple Music is a trademark of Apple Inc. You need your own
> Apple Music subscription.

Scratter is a native Apple Music player for Linux and Windows. Playback runs in a
background process, and the window itself is plain C++ rather than a web page.
On Linux, closing the window quits everything, music included. On Windows the music
goes on, with an icon in the tray to bring the window back or quit; Ctrl+Q in the window
quits there too.

**Where it is today:**

- **Linux:** full songs play when you're signed in, through the system's QtWebEngine, with
  Widevine installed and a developer token.
- **Windows:** full songs play when you're signed in, through the system's WebView2, with
  a developer token.
- **No packaged release yet.** For now you build it from source, which is for developers.

<p align="center">
  <img src="docs/assets/now-playing.png" alt="The Scratter window playing Here Comes the Sun by The Beatles: the album cover on the left, and on the right the title, artist and album, the position bar with times at both ends, shuffle, previous, pause, next and repeat buttons, and the volume. The colors of the cover fill the background" width="720">
  <br>
  <sub>The now-playing view in the Sleeve theme, which takes its colors from the album cover.</sub>
</p>

<p align="center">
  <img src="docs/assets/home.png" alt="Home: a large playlist with Play and Show songs buttons, a row of recently played covers below it, and the floating player at the bottom" width="49%">
  <img src="docs/assets/playlist.png" alt="A playlist's songs on the left and the play queue on the right, with the playing song marked in both, and the floating player at the bottom" width="49%">
  <br>
  <sub>Home, and a playlist with the queue open. The covers and names in these two are made up.</sub>
</p>

## Try it

You'll need CMake 3.25+, Ninja and Clang on Linux, or MSVC on Windows.
[docs/SETUP.md](docs/SETUP.md) lists the exact packages for Arch, Ubuntu and Windows.

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

Open the window. It starts the daemon (`scratterd`, the background program that
plays the sound) if none is running. On Linux the daemon quits when you close the last
window; on Windows it keeps playing:

```sh
./build/linux-debug/am-ui
```

To see the daemon's messages, start it yourself first. With `--tone` it plays a
440 Hz test tone, so turn your volume down. Then open the window or use the remote
from a second terminal:

```sh
./build/linux-debug/scratterd --tone
./build/linux-debug/amctl pause
./build/linux-debug/amctl volume 30
./build/linux-debug/amctl status
```

On Windows, use the `windows-msvc-debug` preset from a Developer PowerShell for
VS 2022. Windows work starts at
[docs/windows/START_HERE.md](docs/windows/START_HERE.md).

### With Apple Music

Apple Music needs three more things on Linux, and only the last one on Windows:

- **A daemon built with QtWebEngine**, Qt's version of the Chrome engine. The daemon runs
  it hidden to unlock Apple Music's protected audio. Install 6.7 or newer from your
  distribution (`qt6-webengine` on Arch).
- **Widevine**, Google's DRM (copy protection) system. We never ship it, so install it
  yourself: `chromium-widevine` from the AUR on Arch, or Google Chrome. Without it only
  30-second previews play.
- **An Apple Music developer token** in your keyring. Anything that talks to the
  Apple Music API needs one. Scratter doesn't come with one, and we don't distribute ours:
  it's signed from the project's MusicKit key and passed on privately. If you have
  one, [docs/SETUP.md](docs/SETUP.md#the-apple-music-developer-token) explains how to
  import it.

Then build it and open the window, which shows search and your library. `amctl` can do
the same:

```sh
cmake --preset linux-release -B build/qt -DAM_WITH_QTWEBENGINE=ON
cmake --build build/qt
./build/qt/am-ui                      # starts the daemon; use amctl from a second terminal
./build/qt/amctl auth sign-in         # prints a page to open in your browser
./build/qt/amctl load song 617154366  # "Get Lucky", Daft Punk
```

## Why two programs

Apple Music protects its songs with DRM (Google's Widevine on Linux and Windows), and
the only practical way to play them outside Apple's own apps is through a real browser
engine. Most third-party players solve that by building the whole app inside a browser
(Electron), which costs hundreds of megabytes of memory and makes the app feel like a
web page.

Scratter uses the browser for **only** the part that needs it. It is two programs that
work together, the same way `mpd` (a music daemon) and `ncmpcpp` (a window for it) do:

- **`scratterd`, the daemon.** A background program with no window. Inside it runs a
  hidden browser whose only job is to unlock the protected audio: the system's
  QtWebEngine on Linux and its Edge WebView2 runtime on Windows
  (see [Hidden browser](#hidden-browser-srcdaemoncef_host-srcdaemonbrowser_host)). The
  daemon takes the unlocked sound and plays it through the system's own audio
  (PipeWire on Linux, WASAPI on Windows). It also owns the play queue, the media keys
  and the desktop's media controls (MPRIS on Linux, SMTC on Windows: the system
  services that let media keys and a desktop media widget control a player), and keeps
  your Apple Music sign-in in the system keyring.
- **`am-ui`, the window.** A light native window (SDL3 + Dear ImGui) that only shows
  things and sends commands. If it crashes, the music keeps going, and a new window
  reattaches to the daemon in under 100 ms on Linux.

There's also **`amctl`**, a command-line remote for the daemon, which the tests and
scripts use so nothing ever needs a window.

## How it fits together

```mermaid
flowchart LR
    subgraph ui["am-ui (the window)"]
        win["Library, search,<br/>now playing"]
    end

    cli["amctl<br/>(command line)"]
    keys["Media keys and desktop widget<br/>(MPRIS on Linux, SMTC on Windows)"]

    subgraph daemon["scratterd (the daemon, no window)"]
        ctrl["Command handler"]
        cef["Hidden browser (QtWebEngine on Linux,<br/>WebView2 on Windows)<br/>Widevine unlocks the audio"]
        ring["Ring buffer<br/>(lock-free queue of sound)"]
        sink["Sound output<br/>PipeWire / WASAPI"]
        tele["Telemetry page<br/>(shared memory)"]
    end

    speakers(["Speakers or headphones"])

    win -- "commands over a local socket<br/>(play, pause, seek, queue, sign-in)" --> ctrl
    cli -- "same commands" --> ctrl
    keys --> ctrl
    ctrl --> cef
    cef -- "decoded audio" --> ring
    ring --> sink --> speakers
    sink -. "position, buffer health" .-> tele
    tele -. "read many times a second,<br/>no messages needed" .-> win
```

The two programs talk in three ways:

1. **Commands** (play, pause, seek, volume, load a track) go from the window to the
   daemon as small binary messages over a Unix socket on Linux or a named pipe on
   Windows.
2. **Audio** never leaves the daemon. The hidden browser hands decoded sound to a
   lock-free ring buffer, and the sound card's thread pulls it out without ever
   waiting on a lock, so the music doesn't stutter when something else is busy.
3. **Live status** (where the song is, whether the buffer is healthy) is written by the
   daemon into a page of shared memory that the window reads directly, without
   sending the daemon any messages.

Everything that differs between Linux and Windows lives behind one set of interfaces
in `src/pal/` (the Platform Abstraction Layer). The rest of the code is the same on
both systems.

## Under the hood

The full design is in [docs/SPECIFICATION.md](docs/SPECIFICATION.md) section 3.

### Hidden browser (`src/daemon/cef_host/`, `src/daemon/browser_host/`)

The system's own browser engine plays the protected stream for us, with the GPU off:
QtWebEngine on Linux, which decodes AAC with the system's FFmpeg, and Microsoft's
WebView2 on Windows. We ship neither, and we never ship the Widevine CDM.

The page inside it is our own player page with Apple's MusicKit JS. Signed out, it
plays Apple's 30-second previews; signed in, it plays full songs. The page taps its
decoded audio through Web Audio and hands it to our ring buffer, so nothing plays
out loud from the browser itself.

CEF (`AM_WITH_CEF`), the Chromium Embedded Framework, is the second option, for
development. Only it plays Google's Widevine test films. Its
`CefAudioHandler::OnAudioStreamPacket` hands us the decoded audio directly, and we
rebuild it so it can decode AAC ([docs/CEF.md](docs/CEF.md)). On Windows, Apple's
license server refuses full songs to it, because our build isn't signed for
Widevine's Verified Media Path ([#200](https://github.com/scratterapp/scratter/issues/200)).

### Ring buffer (`src/common/spsc_ring_buffer.hpp`)

A lock-free single-producer, single-consumer queue between the browser and the
sound card: the browser's thread writes, the audio thread reads, and they only share two
atomic counters. It aims to hold about 85 ms of audio (4096 frames at 48 kHz), or
170 ms (8192 frames) for QtWebEngine and WebView2, whose audio arrives with longer gaps. The
Phase 1 gate pushed 100 million frames through it across two CPU cores under
ThreadSanitizer.

### Drift controller and resampler (`src/daemon/audio_engine/`)

The browser produces audio on the system clock and the sound card consumes it on
its own crystal, typically 10 to 200 parts per million apart. Left alone, the ring
buffer would slowly fill up or run dry. On every callback an exponential moving
average smooths the buffer's fill level and a PI controller turns the error into a
playback ratio, clamped to ±1000 ppm, which is too small to hear. A 16-tap
windowed-sinc polyphase resampler plays at that ratio. The test injects a +150 ppm
skew for a simulated hour and checks the fill stays within ±3% of target.

### Sound output (`src/pal/linux/`, `src/pal/win32/`)

PipeWire on Linux, WASAPI on Windows (shared mode, or exclusive with
`--exclusive`). After the stream starts, our callback never allocates memory, takes
a lock or makes a system call, so nothing it does can make the sound skip. On pause
it fades out and then stops the stream, so the audio thread sleeps instead of
playing silence.

### Control channel (`src/common/ipc_protocol.hpp`, `ipc_messages.hpp`)

This is how the window and `amctl` send commands. Every message is a fixed 32-byte
header (magic number, length, sequence id, timestamp, version, opcode, flags and a
CRC32C checksum of the header) and up to 64 KiB of payload. It goes over a
`SOCK_SEQPACKET` Unix socket on Linux and a message-mode named pipe on Windows, so
each message arrives whole. Payloads are padding-free structs checked at compile
time. CI fuzzes the frame parser with 10 million mutated inputs under
AddressSanitizer. The median round trip is 7.5 µs.

### Telemetry page (`src/common/telemetry_shm.hpp`)

One page of shared memory that the daemon writes up to 120 times a second and the
window maps read-only, which is how the window shows the song position without
asking. A sequence lock (SeqLock) lets the reader detect and retry a half-written
copy while the writer never waits. The payload is stored as atomic 64-bit words, so
even a torn read is well-defined.

### Reactor (`src/pal/linux/`, `src/pal/win32/`)

`epoll` on Linux, I/O completion ports on Windows. The daemon's socket, its shutdown
signal and D-Bus (for MPRIS) all run on this one thread, so the control side of the
daemon needs no locks.

### Media controls

MPRIS over sd-bus on Linux and SMTC on Windows let the media keys and the desktop's
media widget control the daemon, with or without a window.

### Sign-in

You sign in with your Apple ID in your own web browser, not in a window of ours. The
daemon serves a one-time page on `127.0.0.1`, answers only connections from your own
user account, and saves the Music-User-Token Apple gives back (the token that turns
previews into full songs). The token goes in the
Secret Service keyring (libsecret) on Linux and DPAPI on Windows, and never goes over
the control channel. After a restart, full songs play with nothing to open.

This works on Linux and Windows. In a daemon built with CEF, CEF's own server serves the
page; without CEF, a small server of ours does.

### Catalog and library (`src/net/`, `src/client/`)

The window searches Apple's catalog and lists your playlists itself, using libcurl
on its own thread. Answers are parsed with simdjson into an arena allocator, so 500
tracks take under 1.5 ms. CI fuzzes that parser too.

## Performance

Measured on robbie's PC (CachyOS, 6 cores) with the optimized CEF build playing the
Widevine test film. QtWebEngine uses more memory and CPU: its numbers, how to measure,
and every change that moved a number are in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

| Measure | First measured (2026-10-19) | Now | Goal |
| --- | --- | --- | --- |
| Memory really used, all processes, playing | 693 MB | 422 MB | under 500 MB |
| CPU while playing, all processes | 9.8% of one core | 2.7% | under 5% |
| CPU while paused | not measured | 0.6% | under 0.5% |
| Video memory used by the daemon | 0 MB | 0 MB | stays 0 MB |
| Window command round trip (median) | 7.5 µs | 7.5 µs | under 25 µs |
| Open the window to showing the daemon's state (median of 50) | | 99 ms | under 100 ms |
| Sound glitches while the window opened and closed 50 times | | 0 | 0 |

Almost all of the memory is Chromium, which Widevine needs. The daemon playing
the plain test tone, without a browser, uses about 4 MB. On Windows the window
currently takes about 216 ms to show the daemon's state (kero's PC), which
hasn't been looked into yet.

## Where it stands

| Part | Linux | Windows |
| --- | --- | --- |
| Daemon plays sound through the ring buffer | Yes (PipeWire) | Yes (WASAPI, shared and exclusive) |
| Hidden browser plays Google's Widevine test film | With CEF only (`AM_WITH_CEF`) | With CEF only (`AM_WITH_CEF`) |
| Commands over the local socket, `amctl` remote | Yes | Yes |
| Shared-memory telemetry | Yes | Yes |
| Media keys and desktop media widget | Yes (MPRIS) | Yes (SMTC) |
| Secure sign-in storage | Yes (Secret Service keyring) | Yes (DPAPI) |
| App window: now playing, play/pause, previous/next, stop, volume, seek, spectrum | Yes | Yes |
| Close and reopen the window 50 times without a skip in the sound | Yes | Yes |
| Launcher entry and app icon | Yes | Yes (Start Menu shortcut, named in the media flyout) |
| Tray icon, to control playback with the window closed | Not yet | Yes |
| Apple Music songs through MusicKit JS, a play queue | Yes (QtWebEngine) | Yes (WebView2) |
| Catalog search in the window | Yes | Yes |
| Sign in with an Apple ID in your browser | Yes | Yes |
| Full songs when signed in, not 30-second previews | Yes, with Widevine installed | Yes, through WebView2 |
| Your playlists in the window, played as a queue | Yes | Yes |
| Previous and next from the media keys and desktop widget | Yes (MPRIS) | Yes (SMTC) |
| Album artwork | In the window and the desktop widget | Same |
| Gapless albums | Not started | Not started |

Progress through the roadmap phases in [the spec's section 6](docs/SPECIFICATION.md).
Each phase ends in a test gate:

| Phase | What it is | State |
| --- | --- | --- |
| 1 | Lock-free ring buffer, shared memory, the control channel | Done on both |
| 2 | Real-time audio output and the clock-drift loop | Done on both |
| 3 | Hidden browser, Widevine, sign-in, real music | Gate passed on Linux with CEF: sign in once, restart, a full song plays with no window. On Windows, WebView2 plays full songs into our audio path and you can sign in; its gate ([#200](https://github.com/scratterapp/scratter/issues/200)) is still to run |
| 4 | Network and catalog engine, media controls | Done on both, with Apple Music track info in MPRIS and SMTC |
| 5 | The detachable window | Window, library, search, spectrum and the 50-relaunch gate done |

The biggest open item on Windows is the gate in [#200](https://github.com/scratterapp/scratter/issues/200).
After that comes re-running the 4-hour soak and the 50-relaunch gate with Apple Music instead of the
test films. The live list of what's done and what's next is the pinned
**[roadmap issue #6](https://github.com/scratterapp/scratter/issues/6)**.

## Glossary

| Word | What it means here |
| --- | --- |
| Daemon | A program that runs in the background with no window. Ours is `scratterd`. |
| QtWebEngine | Qt's version of the Chrome engine, from your distribution. On Linux the daemon runs it hidden. |
| WebView2 | Microsoft's Edge engine, as a runtime already on the system. On Windows the daemon runs it hidden. |
| CEF | Chromium Embedded Framework: the Chrome engine as a library. The daemon can use it instead, for development. |
| MusicKit JS | Apple's JavaScript library for playing Apple Music. It runs in our player page, inside the hidden browser. |
| Music-User-Token | What Apple gives back after you sign in with your Apple ID. It's what turns previews into full songs. |
| Widevine | Google's DRM system. Apple Music uses it on Linux and Windows. The browser engine talks to it; we never touch the keys. |
| PipeWire / WASAPI | The system sound services on Linux and Windows. |
| MPRIS / SMTC | How Linux and Windows let a desktop media widget and the media keys control a player. |
| IPC | Inter-process communication: the messages between the window and the daemon. |
| Ring buffer | A fixed-size circular queue. One thread writes sound in, another reads it out, and neither waits for the other. |
| PAL | Platform Abstraction Layer (`src/pal/`): the only place where Linux and Windows code differ. |

## Repository layout

```
src/common/       shared building blocks: ring buffer, IPC messages, telemetry page
src/pal/          platform layer: interfaces/, linux/, win32/
src/daemon/       scratterd: audio engine, hidden browser (cef_host/, browser_host/), commands
src/client/       am-ui: the window (library, search, now playing) and its link to the daemon
src/net/          Apple Music web API client: libcurl, the catalog parser, developer token
tools/            amctl, a script that drives the window, the 50-relaunch test, soak and performance tools
tests/            Catch2 tests, one executable per file, plus fuzzers
docs/             the full documentation (list below)
packaging/        Linux launcher entry, icons and Arch package, Windows icon and installer
```

## Working on it

Two people build Scratter in parallel: robbie ([@cocoa55](https://github.com/cocoa55))
owns the Linux side and kero ([@kerelosgayed](https://github.com/kerelosgayed)) owns the
Windows side. Shared code is reviewed by both.

**New here?** [docs/COLLABORATION.md](docs/COLLABORATION.md) covers how to pick up an
issue and work it. [CLAUDE.md](CLAUDE.md) holds the commands to build, test and lint
and the few rules no check enforces (who owns what, the audio callback, scope); it's
for everyone, not just Claude.

### Where to go next

| I want to... | Read |
| --- | --- |
| Understand what the system does, start to finish | [docs/OVERVIEW.md](docs/OVERVIEW.md) |
| See the process and data boundaries | [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) |
| Read the full technical design and the phase gates | [docs/SPECIFICATION.md](docs/SPECIFICATION.md) |
| Know why this exists next to Cider and the official app | [docs/RATIONALE.md](docs/RATIONALE.md) |
| Install the build tools | [docs/SETUP.md](docs/SETUP.md) |
| Pick up an issue and work it | [docs/COLLABORATION.md](docs/COLLABORATION.md), then the [roadmap](https://github.com/scratterapp/scratter/issues/6) |
| Build our CEF or work on the hidden browser | [docs/CEF.md](docs/CEF.md) |
| Measure or improve performance | [docs/BENCHMARKS.md](docs/BENCHMARKS.md) |
| Work on the Windows side | [docs/windows/START_HERE.md](docs/windows/START_HERE.md) |
| Report a security problem | [SECURITY.md](SECURITY.md) |

## What Scratter will never do

- **Playback only.** No recording, saving or exporting of decrypted audio,
  and no way around the DRM. The browser engine unlocks the audio inside the daemon and
  it goes straight to your speakers.
- **We never ship the Widevine module.** It comes from Google and stays wherever it's
  already installed on your machine (on Arch, the `chromium-widevine` AUR package).
- **No borrowed identity.** No pretending to be another app, and no reusing the token
  Apple's web player uses.
- **No binaries until the legal side is settled.** Our CEF build has an AAC decoder, and
  AAC is patented, so we don't plan to release that build. Linux plays through the
  system's QtWebEngine instead, and Windows through the system's WebView2.
  [docs/release-checklist.md](docs/release-checklist.md) lists everything that has to be
  true first.

[PRIVACY.md](PRIVACY.md) says what Scratter keeps and who it talks to.
[LEGAL.md](LEGAL.md) has the full notice, and [SECURITY.md](SECURITY.md) explains how to
report a security problem. Scratter is released under the [MIT license](LICENSE).
