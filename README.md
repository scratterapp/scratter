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
  <a href="#how-it-fits-together">How it works</a> ·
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
background process, so closing the window doesn't stop the music, and the window
itself is plain C++ rather than a web page.

> [!WARNING]
> **Early development, for developers only.** Signed in, Scratter plays full songs
> from your library, your playlists and search, on Linux and on Windows (through
> WebView2). Signing in on Windows isn't there yet: the WebView2 build can't run
> the sign-in page
> ([#289](https://github.com/scratterapp/scratter/issues/289)), so it uses a sign-in saved
> earlier, and without one it plays 30-second previews. You need your own
> build (on Linux, with our CEF build) and an Apple Music developer token. Nothing
> is packaged or released. See [Where it stands](#where-it-stands).

<p align="center">
  <img src="docs/assets/now-playing.png" alt="The Scratter window playing the test tone: a square stand-in cover in the middle, the title under it, the position bar with times at both ends, previous, pause, next and stop buttons, and the volume" width="720">
  <br>
  <sub>The now-playing view, playing the built-in test tone. The cover is a stand-in
  until the window loads real ones (<a href="https://github.com/scratterapp/scratter/issues/320">#320</a>).
  Songs from a playlist say which playlist they're playing from in the top corner.</sub>
</p>

## Why two programs

Apple Music protects its songs with DRM (Google's Widevine on Linux and Windows), and
the only practical way to play them outside Apple's own apps is through a real browser
engine. Most third-party players solve that by building the whole app inside a browser
(Electron), which costs hundreds of megabytes of memory and makes the app feel like a
web page.

Scratter uses the browser for **only** the part that needs it. It is two programs that
work together, the same way `mpd` (a music daemon) and `ncmpcpp` (a window for it) do:

- **`scratterd`, the daemon.** A background program with no window. Inside it runs a
  hidden, stripped-down browser whose only job is to unlock the protected audio: CEF
  (the Chromium Embedded Framework) on Linux, and on Windows the Edge WebView2 runtime
  already on the system (see [Hidden browser](#hidden-browser-srcdaemoncef_host-srcdaemonbrowser_host)). The
  daemon takes the unlocked sound and plays it through the system's own audio
  (PipeWire on Linux, WASAPI on Windows). It also owns the play queue, the media keys
  and the desktop's media controls, and keeps your Apple Music sign-in in the system
  keyring.
- **`am-ui`, the window.** A light native window (SDL3 + Dear ImGui) that only shows
  things and sends commands. Close it and the music keeps going. Open it again and it
  reattaches to the daemon in under 100 ms.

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
        cef["Hidden browser (CEF; WebView2 on Windows)<br/>Widevine unlocks the audio"]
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

CEF plays the protected stream for us. It runs windowless, with the GPU off,
extensions off and a single renderer process. The Widevine CDM is loaded from
wherever the system already has it; we never ship it. Chromium's own audio output
is replaced by `CefAudioHandler::OnAudioStreamPacket`, which hands us decoded float
PCM in memory. Stock CEF does this for protected audio without patches; we only
rebuild CEF so it can decode AAC ([docs/CEF.md](docs/CEF.md)).

The page inside it is our own player page with Apple's MusicKit JS. Signed out, it
plays Apple's 30-second previews; signed in, it plays full songs.

On Windows, Apple's license server refuses full songs to our CEF, because our build
isn't signed for Widevine's Verified Media Path. So on Windows the daemon plays
through WebView2 instead: Microsoft's Edge runtime, which is signed and already on
the system, so we don't ship it. Our page taps its decoded audio through Web Audio
and hands it to the same ring buffer, so nothing plays out loud from WebView2 itself
([#200](https://github.com/scratterapp/scratter/issues/200)). Signing in there needs
a sign-in page that doesn't run on CEF
([#289](https://github.com/scratterapp/scratter/issues/289)), so until then Windows
can't sign in itself: a sign-in already in the keyring still plays full songs,
otherwise it plays previews. The WebView2 build doesn't play the Widevine test
films; Windows builds with CEF (`AM_WITH_CEF`) still do, for debugging.

### Ring buffer (`src/common/spsc_ring_buffer.hpp`)

A lock-free single-producer, single-consumer queue between the browser and the
<<<<<<< HEAD
sound card: the browser's thread writes, the audio thread reads, and they only share two
atomic counters. It aims to hold about 85 ms of audio (4096 frames at 48 kHz). The
=======
sound card: the CEF thread writes, the audio thread reads, and they only share two
atomic counters. It aims to hold about 85 ms of audio (4096 frames at 48 kHz), or
170 ms (8192 frames) for WebView2 on Windows, whose audio arrives with longer gaps. The
>>>>>>> 32e25ee (Spec: the WebView2 source uses a ~170 ms audio target)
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
media widget control the daemon even with the window closed.

### Sign-in

You sign in with your Apple ID in your own web browser, not in a window of ours (on
Linux for now; Windows waits on
[#289](https://github.com/scratterapp/scratter/issues/289)). The
daemon serves a one-time page on `127.0.0.1`, answers only connections from your own
user account, and saves the Music-User-Token Apple gives back. The token goes in the
Secret Service keyring (libsecret) on Linux and DPAPI on Windows, and never goes over
the control channel. After a restart, full songs play with nothing to open.

### Catalog and library (`src/net/`, `src/client/`)

The window searches Apple's catalog and lists your playlists itself, using libcurl
on its own thread. Answers are parsed with simdjson into an arena allocator, so 500
tracks take under 1.5 ms. CI fuzzes that parser too.

## Performance

Measured on robbie's PC (CachyOS, 6 cores) with the optimized build playing the
Widevine test film. How to measure, and every change that moved a number, are in
[docs/BENCHMARKS.md](docs/BENCHMARKS.md).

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
the plain test tone, without CEF, uses about 4 MB. On Windows the window
currently takes about 216 ms to show the daemon's state (kero's PC), which
hasn't been looked into yet.

## Where it stands

| Part | Linux | Windows |
| --- | --- | --- |
| Daemon plays sound through the ring buffer | Yes (PipeWire) | Yes (WASAPI, shared and exclusive) |
| Hidden browser plays Google's Widevine test film | Yes | With CEF only (`AM_WITH_CEF`), not WebView2 |
| Commands over the local socket, `amctl` remote | Yes | Yes |
| Shared-memory telemetry | Yes | Yes |
| Media keys and desktop media widget | Yes (MPRIS) | Yes (SMTC) |
| Secure sign-in storage | Yes (Secret Service keyring) | Yes (DPAPI) |
| App window: now playing, play/pause, previous/next, stop, volume, seek, spectrum | Yes | Yes |
| Close and reopen the window 50 times without a skip in the sound | Yes | Yes |
| Launcher entry and app icon | Yes | Icon only |
| Apple Music songs through MusicKit JS, a play queue | Yes | Yes (WebView2) |
| Catalog search in the window | Yes | Yes |
| Sign in with an Apple ID in your browser | Yes | Not yet ([#289](https://github.com/scratterapp/scratter/issues/289)) |
| Full songs when signed in, not 30-second previews | Yes | Yes, through WebView2, with a sign-in saved earlier; signing in on Windows waits on [#289](https://github.com/scratterapp/scratter/issues/289) |
| Your playlists in the window, played as a queue | Yes | Yes, with a sign-in saved earlier |
| Previous and next from the media keys and desktop widget | In review ([#309](https://github.com/scratterapp/scratter/issues/309)) | Yes (SMTC) |
| Album artwork | In the desktop widget; the window shows a stand-in ([#320](https://github.com/scratterapp/scratter/issues/320)) | Same |
| Gapless albums | Not started | Not started |
| Packaged releases | None | None |

Progress through the roadmap phases in [the spec's section 6](docs/SPECIFICATION.md).
Each phase ends in a test gate:

| Phase | What it is | State |
| --- | --- | --- |
| 1 | Lock-free ring buffer, shared memory, the control channel | Done on both |
| 2 | Real-time audio output and the clock-drift loop | Done on both |
| 3 | Hidden browser, Widevine, sign-in, real music | Gate passed on Linux: sign in once, restart, a full song plays with no window. On Windows, WebView2 plays into our audio path; sign-in ([#289](https://github.com/scratterapp/scratter/issues/289)) comes before its gate ([#200](https://github.com/scratterapp/scratter/issues/200)) |
| 4 | Network and catalog engine, media controls | Done on both, with Apple Music track info in MPRIS and SMTC |
| 5 | The detachable window | Window, library, search, spectrum and the 50-relaunch gate done |

The biggest open item on Windows is signing in without CEF: full songs from your
library, playlists and search already play through WebView2 with a saved sign-in.
What's left is the sign-in page
([#289](https://github.com/scratterapp/scratter/issues/289)) and then the gate in
[#200](https://github.com/scratterapp/scratter/issues/200). After that comes
re-running the 4-hour soak and the 50-relaunch gate with Apple Music instead of the
test films. The live list of what's done and what's next is the pinned
**[roadmap issue #6](https://github.com/scratterapp/scratter/issues/6)**.

## Try it

You'll need CMake 3.25+, Ninja and Clang on Linux, or MSVC on Windows.
[docs/SETUP.md](docs/SETUP.md) lists the exact packages for Arch, Ubuntu and Windows.

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

Start the daemon in one terminal. With `--tone` it plays a 440 Hz test tone, so
turn your volume down first; without it the daemon starts stopped, and
`amctl play` plays the tone. Then open the window or use the remote from a
second terminal:

```sh
./build/linux-debug/scratterd --tone
./build/linux-debug/am-ui
./build/linux-debug/amctl pause
./build/linux-debug/amctl volume 30
./build/linux-debug/amctl status
```

On Windows, use the `windows-msvc-debug` preset from a Developer PowerShell for
VS 2022. Windows work starts at
[docs/windows/START_HERE.md](docs/windows/START_HERE.md).

### With Apple Music

Apple Music needs two more things:

- **A daemon built with CEF** (the `linux-cef` preset), using our CEF build with
  AAC. The recipe is in [docs/CEF.md](docs/CEF.md). The hidden browser also plays
  Google's Widevine test film (`amctl load widevine-film`).
- **An Apple Music developer token** in your keyring. The project's MusicKit key
  signs it, and we pass it on privately; [docs/SETUP.md](docs/SETUP.md#the-apple-music-developer-token)
  explains how to import it.

Then the window shows search and your library, and `amctl` can do the same:

```sh
./build/linux-cef/amctl auth sign-in        # prints a page to open in your browser
./build/linux-cef/amctl auth                # signed in: songs play in full
./build/linux-cef/amctl load song 617154366 # "Get Lucky", Daft Punk
./build/linux-cef/amctl next
```

## Glossary

| Word | What it means here |
| --- | --- |
| Daemon | A program that runs in the background with no window. Ours is `scratterd`. |
| CEF | Chromium Embedded Framework: the Chrome engine as a library. We run it hidden, inside the daemon. |
| WebView2 | Microsoft's Edge engine, as a runtime already on the system. On Windows the daemon runs it hidden instead of CEF. |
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
tools/            amctl, the 50-relaunch test, soak and performance tools
tests/            Catch2 tests, one executable per file, plus fuzzers
docs/             the full documentation (list below)
packaging/        Linux launcher entry and icons, Windows icon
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
- **No binaries until the legal side is settled.** Our CEF is built with AAC support,
  and the patent licensing for that has to be sorted out before anything is released.
  [docs/release-checklist.md](docs/release-checklist.md) lists everything that has to be
  true first.

[LEGAL.md](LEGAL.md) has the full notice, and [SECURITY.md](SECURITY.md) explains how to
report a security problem. Scratter is released under the [MIT license](LICENSE).
