<div align="center">

<h1>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/scratter-wordmark-dark.svg">
    <img src="docs/assets/scratter-wordmark-light.svg" alt="Scratter" width="440">
  </picture>
</h1>

**A native Apple Music player for Linux and Windows, split into a headless C++23 daemon and a GPU-rendered desktop UI.**

[![CI](https://github.com/scratterapp/scratter/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/scratterapp/scratter/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg)
![Linux and Windows](https://img.shields.io/badge/platforms-Linux%20%7C%20Windows-555.svg)

[Features](#features) · [How it works](#how-it-works) · [Build & Run](#build--run) · [Performance](#performance) · [Under the hood](#under-the-hood) · [Contributing](#contributing)

</div>

---

Most third-party Apple Music clients wrap the entire app inside Electron, which makes the interface feel like a web page and ties your music to a single browser window.

Scratter splits playback from the interface, the same way `mpd` and `ncmpcpp` do. A background daemon (`scratterd`) owns audio playback, the play queue, and your Apple Music session. A lightweight native window (`am-ui`, built with SDL3 and Dear ImGui) attaches to it in under 100 ms on Linux, and closing or restarting the window doesn't interrupt your music.

<p align="center">
  <img src="docs/assets/now-playing.png" alt="The Scratter window playing Here Comes the Sun by The Beatles: the album cover on the left, and on the right the title, artist and album, the position bar with times at both ends, shuffle, previous, pause, next and repeat buttons, and the volume. The colors of the cover fill the background" width="720">
  <br>
  <em>Now playing in the Sleeve theme, tinted from the album cover.</em>
</p>

| Home | Playlist & Queue |
| :---: | :---: |
| ![Home: a large playlist with Play and Show songs buttons, a row of recently played covers below it, and the floating player at the bottom](docs/assets/home.png) | ![A playlist's songs on the left and the play queue on the right, with the playing song marked in both, and the floating player at the bottom](docs/assets/playlist.png) |

<p align="center"><sub>The covers and names in these two are made up.</sub></p>

---

## Features

* **Persistent background playback:** Close the window and the music keeps playing from the system tray. Reopen it in about 94 ms on Linux, with no skips in the sound.
* **Native GPU interface:** Plain C++23 with SDL3 and Dear ImGui: library browsing, playlists, catalog search, play queue, live spectrum, and the adaptive Sleeve theme.
* **Direct system audio:** Plays straight to **PipeWire** on Linux and **WASAPI** (shared or `--exclusive`) on Windows through a lock-free real-time audio path.
* **Desktop integration:** Media keys, album art, and desktop widgets through **MPRIS** on Linux and **SMTC** on Windows, plus a tray icon.
* **Scriptable CLI (`amctl`):** Control playback, volume, sign-in, and track loading from your terminal, keybindings, or status bar.
* **Safe browser sign-in:** Sign in with your Apple ID in your own browser, on a one-time local page. Scratter never sees your password and keeps your Music User Token in the system's secure storage (`libsecret` on Linux, DPAPI on Windows).

> **Project status:** Scratter is in active development, and full Apple Music songs play on both Linux and Windows. There is no packaged release yet, so for now you build it from source. On Windows, memory still grows when music plays for hours ([#861](https://github.com/scratterapp/scratter/issues/861)). See what's next in the [roadmap, issue #6](https://github.com/scratterapp/scratter/issues/6).

---

## How it works

Scratter runs as three small programs that share one codebase behind a Platform Abstraction Layer (`src/pal/`):

* **`scratterd`** is the headless background daemon. It owns the play queue, real-time audio output, media controls, sign-in, and a hidden system browser engine (QtWebEngine on Linux, WebView2 on Windows) that is only there to play Apple Music's protected audio.
* **`am-ui`** is the native desktop window. It sends compact binary commands to the daemon over a local socket (`SOCK_SEQPACKET` on Linux, a named pipe on Windows) and reads live playback state from a read-only page of shared memory, updated up to 120 times a second.
* **`amctl`** is a command-line remote for scripts, status bars, and playback with no window.

Audio never leaves the daemon, and the browser engine never plays to your speakers directly. Decoded audio goes into a lock-free ring buffer that feeds PipeWire or WASAPI.

---

## Build & Run

You'll need **CMake 3.25+**, **Ninja**, and **Clang** on Linux, or **MSVC (VS 2022)** on Windows. [docs/SETUP.md](docs/SETUP.md) lists the exact packages for Arch, Ubuntu, and Windows. The commands below are for Linux. Windows uses the `windows-msvc-debug` preset and starts at [docs/windows/START_HERE.md](docs/windows/START_HERE.md).

### Quick test (no Apple Music setup required)

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

Launch the window. It starts `scratterd` if it isn't running:

```bash
./build/linux-debug/am-ui
```

To try the audio and `amctl` with a 440 Hz test tone, close everything with Ctrl+Q first, and turn your volume down:

```bash
./build/linux-debug/scratterd --tone

# In a second terminal:
./build/linux-debug/amctl volume 30
./build/linux-debug/amctl pause
./build/linux-debug/amctl status
```

> **Linux tray note:** Closing the window leaves the music running when your desktop has a tray (KDE Plasma, XFCE, Waybar, or GNOME with the AppIndicator extension). Without a tray, closing the window quits the daemon too. Ctrl+Q always quits everything.

### Full Apple Music playback

Full songs need an Apple Music subscription and an Apple Music developer token in your keyring. Scratter doesn't come with a token, and [docs/SETUP.md](docs/SETUP.md#the-apple-music-developer-token) explains how to import one. Linux also needs:

* **QtWebEngine 6.8+** (`qt6-webengine` on Arch)
* **Widevine** (`chromium-widevine` from the AUR on Arch, or Google Chrome). Scratter never ships it. Without it, only 30-second previews play.

Windows uses the system's Edge WebView2 runtime, with nothing more to install.

```bash
cmake --preset linux-release -B build/qt -DAM_WITH_QTWEBENGINE=ON
cmake --build build/qt

./build/qt/am-ui                      # opens the window and starts scratterd

# In a second terminal:
./build/qt/amctl auth sign-in         # prints a local sign-in page for your browser
./build/qt/amctl load song 617154366  # plays a song by its catalog ID
```

---

## Performance

Measured on Linux with Apple Music playing. The method, the Windows numbers, and the history are in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

| Metric | Measured | Target |
| --- | ---: | ---: |
| Sound glitches while the window opened and closed 50 times | **0** | 0 |
| Window attach time (median of 50 launches) | **94 ms** | < 100 ms |
| Control IPC round trip (median) | **7.6 µs** | < 25 µs |
| CPU while playing (all processes) | **4.1 to 4.3%** of one core | < 5% |
| CPU while paused | **0.04%** | < 0.5% |
| Memory while playing (all processes), soon after the start | **401 to 420 MB** | < 500 MB |
| Memory of the daemon alone, playing a test tone | **about 4 MB** | |

Almost all of the memory is the browser engine, and it grows in a long session. Making it smaller is a main focus right now.

---

## Under the hood

<details>
<summary><b>Audio, IPC, telemetry, and parsing</b></summary>

<br>

* **Lock-free audio transport** (`src/common/spsc_ring_buffer.hpp`): A single-producer, single-consumer ring buffer with only two shared atomic counters, tested with 100 million frames under ThreadSanitizer. After the stream starts, our audio callback does no heap allocations, locks, or system calls.
* **Clock-drift recovery** (`src/daemon/audio_engine/`): A moving average smooths the buffer's fill level and drives a PI controller (clamped to ±1000 ppm). A 16-tap windowed-sinc polyphase resampler then absorbs the difference between the browser's clock and the sound card's.
* **Binary IPC** (`src/common/ipc_protocol.hpp`): Padding-free structs checked at compile time, with a fixed 32-byte header protected by CRC32C. CI fuzzes the parser with 10 million mutated inputs under AddressSanitizer.
* **Live telemetry** (`src/common/telemetry_shm.hpp`): One page of shared memory behind a sequence lock (SeqLock) over atomic 64-bit words. The window reads the position and buffer health without waking the daemon.
* **Single-threaded reactor** (`src/pal/`): `epoll` on Linux and I/O completion ports on Windows handle the daemon's commands and shutdown on one thread, and D-Bus for MPRIS too, so the control side needs no locks.
* **Fast catalog parsing** (`src/net/`): libcurl and simdjson with an arena allocator parse 500 tracks in under 1.5 ms. CI fuzzes this parser too.

</details>

The full design is in [docs/SPECIFICATION.md](docs/SPECIFICATION.md) and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

---

## Project boundaries

* **Playback only:** No downloading, recording, or exporting of decrypted audio, and no way around the DRM.
* **No bundled DRM or browser engine:** Scratter uses the Widevine and the browser engine already on your system and never ships them.
* **No borrowed identity:** You sign in through your own browser with Apple's MusicKit. Scratter doesn't pretend to be another app or reuse the token of Apple's web player.

---

## Contributing

Scratter is built by [@cocoa55](https://github.com/cocoa55) (Linux) and [@kerelosgayed](https://github.com/kerelosgayed) (Windows). See [docs/COLLABORATION.md](docs/COLLABORATION.md) to pick up an issue, and [CLAUDE.md](CLAUDE.md) for the build, test, lint, and real-time audio rules.

* **Architecture & design:** [Overview](docs/OVERVIEW.md) · [Architecture](docs/ARCHITECTURE.md) · [Specification](docs/SPECIFICATION.md) · [Rationale](docs/RATIONALE.md) · [Player bridge](docs/PLAYER.md)
* **Setup & metrics:** [Build setup](docs/SETUP.md) · [Windows guide](docs/windows/START_HERE.md) · [Benchmarks](docs/BENCHMARKS.md) · [Release checklist](docs/release-checklist.md)
* **Policies:** [Privacy](PRIVACY.md) · [Legal](LEGAL.md) · [Security](SECURITY.md)

---

<sub>Scratter is an independent, unofficial project under the [MIT license](LICENSE). It is **not affiliated with or endorsed by Apple Inc.** Apple Music is a trademark of Apple Inc., and you need your own Apple Music subscription. Apple's [Media Services terms](https://www.apple.com/legal/internet-services/itunes/us/terms.html) say that you may access its services only using Apple's software. Scratter is not Apple's software.</sub>
