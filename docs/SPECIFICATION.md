> **Naming note:** the project is called Scratter. The name lives in `AM_APP_NAME` in the
> root `CMakeLists.txt` and reaches code as `am::common::kAppName` / `kDaemonName` in
> `src/common/app_name.hpp`; it must never contain "Apple". The daemon binary is
> `scratterd`. Runtime names such as the socket, the shared-memory page and the MPRIS
> bus name are built from those constants.

# System Architecture and Technical Specification: `scratterd` & `am-ui`

- **Document ID:** SYS-SPEC-AM-001
    
- **Architecture Revision:** 2.0 (Consolidated Production Baseline)
    
- **Language & Standard:** ISO C++20 / C++23 (`-std=c++23`, `-fno-exceptions` on real-time paths, `-fno-rtti`)
    
- **Target Platforms:** Linux (`x86_64` / `aarch64`, Kernel 6.1+) and Windows 10/11 (`x86_64`, Build 19041+)
    
- **Architecture Paradigm:** Decoupled Resident Media Daemon (`scratterd`) + Detachable Native Immediate-Mode Client (`am-ui`)
    

## 1. Abstract & System Problem Statement

Existing desktop clients for Apple Music suffer from severe architectural inefficiencies caused by monolithic WebView or Electron packaging. Wrapping both the User Interface and the Encrypted Media Extensions (EME) playback engine inside a persistent, multi-process Chromium visual tree conflates media transport with presentation rendering. On Linux, open-source Electron wrappers exhibit high idle memory footprints, compositor frame-pacing stutter, and fragile build dependencies; on Windows, the official WinUI/WebView2 hybrid client introduces significant cold-start latency, excessive background thread wakeups, and opaque audio routing through the Windows Audio Session API (WASAPI) shared mixer.

This specification defines a decoupled, dual-binary native architecture modeled after the classic Unix daemon/client split (`mpd` and `ncmpcpp`):

1. **`scratterd` (Resident Media & DRM Daemon):** A headless background service that encapsulates an off-screen Chromium Embedded Framework (CEF) runtime strictly for Widevine L3 EME license negotiation and stream decryption, tapping decoded 32-bit float Pulse-Code Modulation (PCM) frames directly into a lock-free Single-Producer Single-Consumer (SPSC) ring buffer that feeds the native OS audio subsystem (`PipeWire` on Linux; Low-Latency `WASAPI` on Windows) and exposes OS media transport controls (`MPRIS v2` / `SMTC`).
    
2. **`am-ui` (Detachable Native Frontend):** A stateless, hardware-accelerated Dear ImGui client (drawn through SDL3's renderer: `OpenGL`/`Vulkan` on Linux, `Direct3D` on Windows) coupled with an asynchronous `libcurl` + `simdjson` metadata engine. `am-ui` communicates with `scratterd` over a zero-copy-aligned local Control Plane and reads real-time playback telemetry from a lock-free shared-memory page, allowing the GUI process to terminate and relaunch in less than 100 milliseconds (Phase 5) without interrupting active audio playback.
    

### Quantitative Target Benchmarks vs. Monolithic Electron Baselines

|**Metric**|**Monolithic Electron Client (Baseline)**|**scratterd + am-ui (Target Specification)**|**Architectural Mechanism**|
|---|---|---|---|
|**Resident Set Size (RSS) — Active GUI**|650 MB – 1,200 MB|Less than 160 MB combined (`scratterd` + `am-ui`)|Headless windowless CEF (GPU rasterizer disabled during steady state) + immediate-mode vertex buffer UI.|
|**Resident Set Size (RSS) — Headless Playback**|N/A (Closing window kills playback or hides full DOM)|Less than 115 MB (`scratterd` only)|Complete termination of `am-ui` process, freeing all VRAM textures, font atlases, and catalog metadata caches.|
|**UI Cold-Attach Latency**|1,800 ms – 4,200 ms|Our own start-up (`main()` to the first frame, less the GPU driver creating its renderer) under 60 ms, and the connect plus telemetry attach under 20 ms, both medians (was 5 ms for all of it, then 100 ms from launch; see Phase 5). Launch to the daemon's state is about 99 ms on robbie's Linux PC and 235 ms on kero's Windows laptop, most of it the driver|Instant `AF_UNIX` / Named Pipe handshake and `mmap` telemetry attach; the window itself (GPU context, fonts) is most of the time.|
|**Control IPC Round-Trip Latency**|2 ms – 15 ms (JSON over IPC / WebSockets)|Less than 25 microseconds (p99)|32-byte naturally aligned binary frames over kernel `SOCK_SEQPACKET` / `IOCP` pipes.|
|**Catalog JSON Deserialization**|12 ms – 45 ms (`V8 JSON.parse` + GC pauses)|Less than 0.8 ms (zero GC pauses)|`simdjson` On-Demand SIMD vector parsing directly over reusable `libcurl` ring buffers.|
|**Audio Callback Jitter**|Unbounded (Subject to JS/IPC congestion)|Wait-free ($O(1)$ bounded, zero syscalls)|Cache-line isolated SPSC ring buffer in `mlock`ed physical RAM with adaptive PI clock-drift resampling.|

These are design targets, written before anything was measured. With Chromium inside the daemon for Widevine, the measured baseline on 2026-10-19 was 693 MB and about 10% of one CPU core while playing. [`BENCHMARKS.md`](BENCHMARKS.md) has the measurements, the nearer goals and the progress towards them.

## 2. High-Level Process & Data Flow Topology

Plaintext

```
+===================================================================================================+
|                                    USER SPACE: DETACHABLE CLIENT                                  |
|  Process: am-ui (Stateless Native Frontend & Catalog Engine)                                      |
|                                                                                                   |
|  +----------------------------------------+          +-----------------------------------------+  |
|  | Dear ImGui Presentation Engine         |          | Asynchronous Metadata Engine            |  |
|  | - SDL3 + SDL_Renderer:                 |          | - libcurl multi API on its own thread   |  |
|  |   OpenGL/Vulkan, Direct3D (Windows)    |          | - simdjson On-Demand (AVX2 / NEON)      |  |
|  | - Event-driven frame throttling        |          | - Arena-allocated catalog models        |  |
|  +-------------------+--------------------+          +--------------------+--------------------+  |
|                      |                                                    |                       |
|                      +-------------------------+--------------------------+                       |
|                                                |                                                  |
|  +---------------------------------------------v-----------------------------------------------+  |
|  | Platform Event Reactor (Linux: epoll + timerfd / Windows: IOCP + wait timeout)              |  |
|  +-------------------+----------------------------------------------------+--------------------+  |
+======================|====================================================|=======================+
                       |                                                    |
        [1] Control Plane IPC (Bidirectional)                [2] Telemetry Plane (Read-Only Attach)
        - Linux: AF_UNIX (SOCK_SEQPACKET)                    - Linux: POSIX shm_open + mmap
        - Win32: Named Pipes (FILE_FLAG_OVERLAPPED)          - Win32: CreateFileMappingW + MapViewOfFile
        - Payload: 32B Aligned Header + TLV Binary           - Synchronization: Lock-Free SeqLock (120Hz)
                       |                                                    ^
+======================v====================================================|=======================+
|                                    USER SPACE: RESIDENT DAEMON                                    |
|  Process: scratterd (Session State, Headless EME Decryption, Real-Time Audio Sink)              |
|                                                                                                   |
|  +---------------------------------------------------------------------------------------------+  |
|  | Daemon Control Reactor & Session Coordinator                                                |  |
|  | - Command Dispatcher (Play, Pause, Seek, Queue Mutation, Auth Escalation)                   |  |
|  | - OS Media Bridge: MPRIS v2 (Linux sd-bus) / SMTC (Windows WinRT)                           |  |
|  | - Credential Vault Manager: libsecret (Linux) / DPAPI + CredMan (Windows)                   |  |
|  +-------------------+----------------------------------------------------+--------------------+  |
|                      | (CEF Task Posting)                                 | (SeqLock Publisher)   |
|  +-------------------v--------------------+                               |                       |
|  | Headless CEF Runtime (Windowless)      |                               |                       |
|  | - MusicKit JS Core + EME Bridge        |                               |                       |
|  | - Widevine L3 CDM (com.widevine.alpha) |                               |                       |
|  | - Stream Ceiling: 256 kbps AAC-LC      |                               |                       |
|  | - CefAudioHandler::OnAudioStreamPacket |                               |                       |
|  +-------------------+--------------------+                               |                       |
|                      |                                                    |                       |
|                      | [3] In-Process Audio Data Plane (32-bit Float PCM) |                       |
|                      | - mlock() / VirtualLock() pinned pages             |                       |
|                      | - 64B cache-line isolated SPSC Ring Buffer         |                       |
|                      v                                                    |                       |
|  +------------------------------------------------------------------------+--------------------+  |
|  | Real-Time Audio Consumer & Clock-Drift Resampler (RT Priority: rtkit / MMCSS "Pro Audio")   |  |
|  | - Delay-Locked Loop (DLL) + PI Controller monitoring SPSC fill watermark                    |  |
|  | - SIMD Polyphase Sinc Resampler (compensates CPU monotonic vs. DAC crystal skew)            |  |
|  | - Fast Radix-2 FFT Tap (writes 64-band spectrum + PTS to Shared Memory Telemetry Page)      |  |
|  +---------------------------------------------+-----------------------------------------------+  |
+================================================|==================================================+
                                                 |
                                  [4] Native OS Audio Subsystem
                                  - Linux: PipeWire (pw_stream) / ALSA fallback (later)
                                  - Win32: WASAPI Shared Low-Latency (IAudioClient3)
                                           + Optional WASAPI Exclusive Bypass
                                                 |
                                                 v
                                    [ Physical Hardware DAC ]
```

## 3. Subsystem Deep Dives

### 3.1 Daemon Runtime & Headless DRM Playback Core (`scratterd`)

#### 3.1.1 Off-Screen CEF Configuration & EME Attestation

`scratterd` hosts a minimal Chromium Embedded Framework (CEF) instance configured strictly for headless audio execution:

- **Windows plays through WebView2 instead (#200):** On Windows, Apple's license server refuses full songs to our CEF build (`MEDIA_LICENSE`, #127), because Widevine's VMP check needs the browser's binaries signed and ours aren't. So on Windows the daemon plays through WebView2, Microsoft's Edge runtime, which is VMP-signed (being written: `webview2_view.cpp` is still a stub). It's the system's Evergreen WebView2 runtime, kept current by Edge's updater, and never shipped by us; only the SDK (headers and the static loader, from the `Microsoft.Web.WebView2` NuGet package, pinned by URL and SHA-256 in `cmake/WebView2.cmake`) is a build dependency. Its Widevine is Edge's own copy, so there's no `--widevine-dir`, CEF patch or Chrome CDM to find, and AAC comes from Edge's licensed decoders, so a Windows release doesn't need our AAC CEF build. WebView2 sits behind the PAL web view (`src/pal/interfaces/web_view.hpp`, `src/pal/win32/webview2_view.cpp`), so `<windows.h>` and COM stay in `src/pal/win32/`, while the shared `BrowserHost` turns its page lines into page events and its audio into `write_planar()`. It runs on a thread of its own (a COM STA with a message loop), in a top-level window that's never shown, with the controller left visible (a controller hidden from the start never starts playing) and `--disable-background-timer-throttling --disable-renderer-backgrounding --disable-backgrounding-occluded-windows`. The page is served from memory on `https://player.invalid/` through `AddWebResourceRequestedFilter`, `page_policy.hpp` is checked in `NavigationStarting` and `WebResourceRequested`, the page posts its `am:` lines with `chrome.webview.postMessage`, and Apple's sign-in popup comes from `NewWindowRequested`. The user data folder is `%LOCALAPPDATA%\scratter\browser-wv2`. CEF stays buildable on Windows behind `AM_WITH_CEF`, for debugging. The rest of this section is about CEF.
    
- **Initialization Flags:** `CefSettings.windowless_rendering_enabled = true`, `CefSettings.no_sandbox = false` (maintaining CDM process sandboxing required by Widevine), and command-line flags `--disable-gpu`, `--disable-gpu-compositing`, `--renderer-process-limit=1` (no spare renderers, see `docs/BENCHMARKS.md`), `--disable-extensions`, `--disable-background-networking`, `--autoplay-policy=no-user-gesture-required`, `--disable-component-update` (only the Widevine CDM already installed on the machine is used) and `--password-store=basic`.
    
- **Render Throttling:** Because `windowless_rendering_enabled` requires a `CefRenderHandler`, the daemon implements a stub handler that provides a `1x1` dummy view rectangle and sets `CefBrowserHost::SetWindowlessFrameRate(1)`, eliminating Chromium compositor CPU overhead during steady-state playback.
    
- **Widevine CDM (never distributed):** The project does not ship, bundle, download on the user's behalf, or commit the Widevine CDM (`libwidevinecdm.so` / `widevinecdm.dll`). Google licenses it, and only licensees may redistribute it. The daemon loads a CDM already on the user's machine, such as the copy Chrome or Chromium installs, or a path the user sets, and reports a clear error if it finds none.
    
- **CEF build with AAC (built by us):** Apple Music streams AAC, and the prebuilt CEF downloads can't decode it (Chromium leaves patented codecs out unless asked). The #5 experiment confirmed this with CEF 150.0.22. So the daemon uses a CEF we build from source with `proprietary_codecs=true` and `ffmpeg_branding="Chrome"`, the same CEF branch as the prebuilt one otherwise. `docs/CEF.md` has the build command and settings (an official build, `is_official_build=true`); it takes several hours and about 100 GB of disk, so users never run it. Releases aren't planned to bundle it, because of the patents below: the plan for Linux is the system's QtWebEngine, with this CEF kept for development (#426). A Windows build is a separate run of the same steps, for debugging only: Windows releases play through WebView2 (above). That build plays Widevine-protected AAC (confirmed on robbie's machine, 2026-10-16). Shipping a binary with an AAC decoder would need its patents licensed first (`docs/release-checklist.md`).
    
- **VMP (open question):** Verified Media Path signing applies on Windows and macOS. CEF builds, ours included, aren't VMP-signed, and the only public signing route found so far is castLabs (EVS for their Electron fork, commercial certification for custom Chromium builds). On Linux an unsigned CEF got a Widevine license and protected audio with the system CDM in the #5 experiment, and on 2026-12-02 Apple's license server accepted it too: a signed-in song played in full (#127). On Windows, Apple's license server does refuse it (`MEDIA_LICENSE`, #127), which is why Windows plays through WebView2 (above). Never fake, strip or bypass a VMP signature.
    
- **License negotiation:** During startup, `scratterd` serves its player page from memory at `https://player.invalid/` via a `CefSchemeHandlerFactory` registered for that https host (`src/daemon/cef_host/`). `.invalid` is a reserved name that can never be a real site, and https makes it a secure origin without any network request: Chromium refuses EME on `file://` and other opaque origins ("EME use is not allowed on unique origins"). This page loads MusicKit JS v3 and negotiates `com.widevine.alpha` EME sessions at Security Level L3, streaming **256 kbps AAC-LC** (44.1 kHz or 48 kHz stereo).
    

#### 3.1.2 `CefAudioHandler` Producer Stage

Instead of allowing Chromium's internal Audio Service to open an OS audio stream, `scratterd` overrides `CefClient::GetAudioHandler()`:

1. **`GetAudioParameters`:** Configures Chromium to deliver audio in standard native device rates (48,000 Hz, 2-channel stereo, 512 frames per packet = ~10.67 ms).
    
2. **`OnAudioStreamPacket`:** Invoked directly on Chromium's real-time audio worker thread with `const float** data` (planar 32-bit IEEE-754 float in range `[-1.0f, 1.0f]`), `int frames`, and `int64_t pts`.
    
3. **Planar-to-Interleaved Vectorization:** The callback interleaves `data[0][i]` (Left) and `data[1][i]` (Right) using AVX2 (`_mm256_unpacklo_ps` / `_mm256_unpackhi_ps`) or ARM NEON (`vzipq_f32`) intrinsics directly into the contiguous write span exposed by the in-process SPSC ring buffer.
    

**Windows (WebView2, #200): the Web Audio tap ("route 2"; step 4 of #200, not written yet).** WebView2 has no audio handler, so the page hands over the decoded audio itself, and the PAL web view gives it to the host through `on_audio()`, planar float in the shape `write_planar()` takes:

1. The page creates `new AudioContext({ sampleRate: <the sink's rate> })`, so the browser resamples, as CEF does. It routes MusicKit's media element through `createMediaElementSource` into an `AudioWorkletNode` connected to nothing that plays, so nothing plays out loud from WebView2.
2. The web view gives the page an `ICoreWebView2SharedBuffer` used as a single-producer, single-consumer ring (`PostSharedBufferToScript`, so no JSON per block), and the page hands it straight on to the worklet (`postMessage` with the buffer in the transfer list). The worklet writes each 128-frame planar float block into the ring itself, on the renderer's audio thread, so the blocks no longer go through the page's main thread, which MusicKit keeps busy for a quarter of a second now and then (#316).
3. The worklet can't reach the native side, so when the ring needs a poke it asks the page's main thread, which pokes with a small `postMessage`. If WebView2 won't let the buffer go to the worklet (the transfer throws), the page keeps it, and the worklet sends its blocks to the main thread through its `MessagePort` for the main thread to copy into the ring and poke, as the first version did.
4. The web view's thread drains that ring into `on_audio()` on every poke and, while audio is coming, on a timer every 10 ms whether pokes come or not, so while the timer runs, a poke a busy main thread holds up doesn't hold up the audio. The timer stops after 100 empty drains in a row (about 1.5 s on Windows' ~15.6 ms timer tick), and only the next poke starts it again; that poke comes through the main thread, so after a pause a busy main thread can still delay the drain's restart, with the blocks waiting in the ring (~680 ms of room) meanwhile. The host passes it to `AudioPath::write_planar()`, so the ring buffer below, the drift controller, exclusive mode, the spectrum and the fades are unchanged. The film page gets the same bridge.

All of this is on the producer side, as CEF's audio thread is, so the audio callback rule doesn't change. The decoded audio only ever goes to our own output; it's never recorded, saved or exported. A future WebView2 runtime could start zeroing Web Audio for protected media (today it doesn't, for Widevine L3); we'd hear it at once as silence, and the fallback would be letting WebView2 play out loud by itself, without our audio path.


#### 3.1.3 Cache-Aligned Lock-Free SPSC Ring Buffer

The ring buffer bridges the CEF audio producer thread and the OS audio consumer thread without mutexes, condition variables, or kernel syscalls.

The buffer is `LockFreeSpscAudioBuffer` in `src/common/spsc_ring_buffer.hpp`: power-of-two frame capacity, producer and consumer indexes on cache lines of their own, each side caching the other's index so the common case touches one line, and a reservation of up to two spans so a write that wraps needs no copy.

#### 3.1.4 Asynchronous Clock-Drift Compensation (DLL + PI Resampler)

Because Chromium pushes packets on the system monotonic clock (`CLOCK_MONOTONIC` / `QueryPerformanceCounter`) while the OS audio callback pulls samples timed by the physical audio interface's crystal oscillator, `scratterd` implements a closed-loop adaptive resampler on the consumer side:

1. **Target Watermark:** `AudioPath` sizes the ring capacity and the target watermark in milliseconds from the sink sample rate at setup (#340, #358). Higher rates (96, 192, and 384 kHz) keep the same time cushion as 44.1 and 48 kHz. The ring capacity is the smallest power of two holding at least 340 ms, clamped to $[2^{14}, 2^{17}]$ frames. That gives $16,384$ frames up to 48 kHz (128 KiB locked), $32,768$ up to 96 kHz (256 KiB), $65,536$ up to 192 kHz (512 KiB), and $131,072$ up to 384 kHz (1 MiB). By default, the consumer pre-buffers to $W_{\text{target}} = 85\text{ ms}$ ($4,080$ frames at 48 kHz, $3,748$ at 44.1 kHz, $8,160$ at 96 kHz, and $16,320$ at 192 kHz).

   **The web view source (3.1.2, #316) uses $W_{\text{target}} = 170\text{ ms}$ instead** ($8,160$ frames at 48 kHz, $7,497$ at 44.1 kHz, $16,320$ at 96 kHz, and $32,640$ at 192 kHz). Its `on_audio()` deliveries have holes of 90 to 135 ms, even with no network and more often under load, followed by the backlog all at once. An 85 ms cushion runs dry in those holes. Replaying the measured deliveries against a 170 ms target gave no underruns at 44.1, 48, 96, and 192 kHz. The daemon asks `BrowserHost::audio_target()` for the target, and CEF keeps 85 ms. `AudioPath::target_for()` clamps the target to $[1, \text{capacity} / 2]$, so a 135 ms backlog landing on top of a full 170 ms target still fits in the ring (~305 ms total, under the 340 ms minimum capacity). Start, seek, and resume wait ~170 ms on the web view source instead of ~85 ms.
    
2. **Error Signal Filtering:** The producer tracks a single atomic timestamp `due` in `DeliverySchedule` (`src/daemon/audio_engine/drift_controller.hpp`), updated after `commit_write(n)` at time $t$ as $\text{due} = \min(\max(\text{due}, t) + n / f_s,\; t + 20\text{ ms})$ (#341). On every hardware audio callback at time $\text{now}$, `render()` reads `std::chrono::steady_clock::now()` (vDSO `clock_gettime` on Linux, `QueryPerformanceCounter` on Windows) and subtracts the early portion of recent deliveries before computing the fill error:

   $$e[n] = \text{fill}[n] - \max(0,\; \text{due} - \text{now}) \cdot f_s - W_{\text{target}}$$

   That removes packet-versus-callback sawtooth aliasing (such as 480-frame packets against 480-frame callbacks, or 512 against 512 and 1024), while the 20 ms cap stops a burst backlog after a hole from looking early forever.

   The cap has two costs. First, the ring settles above $W_{\text{target}}$ by the average early portion. With a producer clock faster than the sink's (`skew_ppm > 0`), `due` climbs to the cap and stays there, so the ring holds 20 ms less half a packet more: 15 ms (720 frames at 48 kHz) with 10 ms packets. With a slower one it's half a packet (5 ms). That much more delay comes with it, and it still fits: 170 ms, a 135 ms backlog and 20 ms make 325 ms, under the 340 ms minimum capacity. Second, 20 ms doesn't cover QtWebEngine's 4,096-frame blocks (85 ms). Their sawtooth is only partly subtracted: against 1,024-frame callbacks the smoothed error still reaches about 7% of the target (nearly 9% without the schedule) and the ratio still swings, though nothing runs dry, and the ring holds about 2.5 ms more. A cap longer than those blocks isn't the answer: at 100 ms the ring holds up to 58 ms more, and the error grows with a slow producer.

   The error $e[n]$ then goes through a single-pole Exponential Moving Average (EMA) low-pass filter ($\alpha = 0.005$) to strip remaining arrival jitter while isolating secular clock drift.
    
3. **Proportional-Integral (PI) Ratio Control:** The smoothed error $\bar{e}[n]$ drives a PI controller computing the resampling ratio $\rho[n]$:
    
    $$\rho[n] = 1.0 + K_p \cdot \bar{e}[n] + K_i \sum_{k=0}^{n} \bar{e}[k]$$
    
    where $\rho[n]$ is clamped strictly to $[0.9990, 1.0010]$ ($\pm 1000\text{ ppm}$, completely inaudible pitch deviation) and feeds a 16-tap polyphase windowed-sinc SIMD interpolator.
    

4. **Implementation notes** (`src/daemon/audio_engine/`): `DriftController::for_rate()` scales the 48 kHz reference gains ($K_p = 3 \times 10^{-6}$ and $K_i = 3 \times 10^{-10}$ per callback, chosen by simulation to settle without oscillating for callbacks of 128 to 1024 frames) by $48000 / f_s$. That keeps the closed-loop gain the same across sample rates. The integral stops growing once $K_i \sum \bar{e}$ alone reaches the clamp (anti-windup). The resampler blends the two nearest rows of a 256-phase table of Blackman-windowed sinc coefficients (cutoff 0.9 × Nyquist), and delays the audio by 8 frames. Fill is measured at one point in a sawtooth (packets in, callbacks out), so its average starts up to half a packet plus half a callback off target. The test gives the controller 60 simulated seconds to drain that before applying the ±3% limit.

### 3.2 Zero-Copy Control Plane IPC & Telemetry Shared Memory

#### 3.2.1 Wire Framing & Alignment Invariants

All Control Plane communication between `am-ui` and `scratterd` uses a fixed 32-byte naturally aligned binary header followed by a deterministic payload. Compiler-specific packed attributes (`__attribute__((packed))` or `#pragma pack(1)`) are strictly prohibited to prevent unaligned memory access undefined behavior (UB) and split-cache-line loads.

The header, the opcodes and the `static_assert`s that pin its layout are in `src/common/ipc_protocol.hpp`. It's in the namespace `am::common`, next to `encode_header()` and `validate_frame()`.

**Message bodies.** The payload after the header is a fixed-size, trivially copyable struct per opcode (the queue lists below are the one exception), sent as its raw little-endian bytes with no padding (checked by `static_assert`s). They live in `src/common/ipc_messages.hpp`, with `encode_message()` (header plus body in one buffer, `payload_bytes` filled in) and `decode_body<T>()`, which refuses a payload whose length isn't exactly `sizeof(T)` and any enum or range field this build doesn't accept. Bodies defined so far:

| Opcode | Body | Bytes | Fields |
| --- | --- | --- | --- |
| `HelloReq`, `HelloAck` | `HelloBody` | 32 | `name`: sender's name, UTF-8, zero-padded (not necessarily zero-terminated). No version field: the header's `version` already rejects a mismatched peer. |
| `Ping`, `Pong` | none | 0 | Header-only. The daemon answers each `Ping` with a `Pong` whose header `seq_id` is the `Ping`'s, so the client can match them. |
| `PlayReq`, `PauseReq`, `StopReq` | none | 0 | Header-only frames. Any payload is refused. When nothing is loaded (`TrackSource::None`), all three answer `CommandAck` and stay `Stopped` (no-op). |
| `NextTrackReq`, `PreviousTrackReq`, `QueueGetReq` | none | 0 | Header-only. `QueueGetReq` asks for the whole queue: `CommandAck`, then a `QueueListEvent` to the asker only. Next and Previous move through the play queue (below). When nothing is loaded (empty queue), both Next and Previous answer `CommandNak` / `Failed`, with nothing changed. Next on the last item stops playback (unless repeat is All or One; see Repeat below), as the media widget's Next does there, and answers `CommandAck`; the queue stays as it is. If it was already stopped, nothing changes, and the sender alone gets a `PlaybackStateEvent` after the ack. Previous restarts the current item if it's more than 3 s in, and goes to the item before otherwise; on the first item it restarts it, unless repeat is All, where it wraps to the last item (see Repeat below). |
| `SetVolumeReq` | `SetVolumeBody` | 1 | `volume_percent`: 0 to 100. The daemon starts with the volume it had last time (*Settings*, below) |
| `SetRepeatModeReq` | `SetRepeatModeBody` | 1 | `mode` (u8, `RepeatMode`: 0 Off, 1 All, 2 One; anything else is `BadRequest`). What the play queue does at its end (below). `CommandAck` once it's set, and setting the mode it already has is an Ack too. A change is broadcast to every client as a `PlaybackStateEvent`, like `SetVolumeReq`, and the mode shows on the telemetry page (`repeat_mode`, 3.2.2). It succeeds when nothing is loaded (`TrackSource::None`) too. The daemon starts with the mode it had last time (*Settings*, below). A client sends it only to a daemon that knows it (a daemon from before this opcode drops the connection on an opcode it doesn't know). |
| `SetAutoplayReq` | `SetAutoplayBody` | 1 | `on` (u8: 0 or 1; anything else is `BadRequest`). Turns autoplay on or off (*Autoplay and stations*, below). `CommandAck` once it's set, and setting what it already is is an Ack too. A change is broadcast to every client as a `PlaybackStateEvent`, like `SetRepeatModeReq`. It isn't on the telemetry page. A daemon that can't do it answers `CommandNak` / `NotSupported` and says so in `PlaybackStateEvent`; a client sends this only after an `autoplay` there that isn't 0. |
| `PlayStationReq` | `PlayStationBody` | 64 | `id` (64 bytes, zero-padded ASCII): the station's Apple Music id, `ra.` then letters, digits and `-._` only (`is_station_id()`; anything else is `BadRequest`). `CommandAck` means the daemon has started asking Apple for the station's songs, and a `StationResultEvent` to the asker follows (*Autoplay and stations*, below). `NotSupported` from a daemon that can't play stations. |
| `StationResultEvent` | `CommandResultBody` | 16 | How a `PlayStationReq` that got an Ack ended, to its asker only, once: `request_seq_id` and `request_opcode` are the request's, and `status` is Ok when the queue has the station's first songs, or Failed when there are none to play or something newer took its place. An event of its own because answers come in the order the requests did, and this one can take seconds. |
| `SetEqualizerReq`, `EqualizerEvent` | `EqualizerBody` | 24 | `on` (u8: 0 or 1), 1 reserved zero byte, `gains` (ten i16 at offset 2, tenths of a dB from -120 to 120, for the bands at 31, 62, 125, 250, 500, 1000, 2000, 4000, 8000 and 16000 Hz in that order), 2 reserved zero bytes; anything out of range is `BadRequest`. The request sets all of it at once, so half the bands never move without the rest. Off keeps the gains, so turning it on again brings back what was set. `CommandAck` once it's set, and setting what it already is is an Ack too. The daemon sends the event to every client after a change, and to each one right after `HelloAck`. It isn't on the telemetry page. The daemon starts with how it was last time (*Settings*, below). Presets are only the clients': they send ten gains. A daemon from before this opcode drops the connection on it, as with `SetRepeatModeReq`, and a client from before it does the same on the event. |
| `SeekReq` | `SeekBody` | 8 | `position_micros` (u64): where to jump to, from the start of the track, at most 2^63 - 1. Always absolute; the sender works out a relative jump from the last position it heard. The daemon clamps a position past the end to the end, and answers a seek on the tone (no length) or when nothing is loaded (`TrackSource::None`) with `CommandNak` / `NotSupported`. |
| `CommandAck`, `CommandNak` | `CommandResultBody` | 16 | `request_seq_id` (u64, the request's `seq_id`), `request_opcode` (u8), `status` (u8: 0 Ok, 1 BadRequest, 2 NotSupported, 3 Failed; Ack carries Ok, Nak the others), 6 reserved zero bytes |
| `PlaybackStateEvent` | `PlaybackStateBody` | 16 | `position_micros` (u64), `state` (u8, the telemetry page's `PlaybackState`), `volume_percent` (u8), `repeat_mode` (u8 at offset 10, `RepeatMode`: 0 Off, 1 All, 2 One; anything else is refused with BadValue; an older daemon sends 0, which reads as Off), `shuffle` (u8 at offset 11: 0 off, 1 on; anything else is BadValue; an older daemon sends 0), `autoplay` (u8 at offset 12, `AutoplayState`: 0 Unsupported, 1 Off, 2 On; anything else is BadValue; an older daemon sends 0), 3 reserved zero bytes |
| `LoadTrackReq` | `LoadTrackBody` | 16 | `catalog_id` (u64: the Apple Music catalog id, at least 1, for Catalog; 0 for the test sources), `source` (u8: 0 Tone, 1 ClearFilm, 2 WidevineFilm, 3 Catalog; 4 None is refused), `added_by` (u8 at offset 9, `AddedBy`: 0 User, 1 Autoplay, 2 Station; anything else is BadValue; an older daemon sends 0), 6 reserved zero bytes. `added_by` says something only in a `QueueListEvent`: in a request the daemon ignores it, and what a client adds is the user's. A body with a catalog id on the wrong source, or with `None`, is `BadRequest`. The play queue becomes this one item. A daemon built without CEF answers the films and songs with `CommandNak` / `NotSupported`. The player page's side is in `docs/CEF.md`. |
| `TrackChangedEvent` | `TrackChangedBody` | 1304 | `catalog_id` (u64, as in `LoadTrackBody`), `duration_micros` (u64, 0 for the tone, for `None`, or when not known yet), `source` (u8: 0 Tone, 1 ClearFilm, 2 WidevineFilm, 3 Catalog, 4 None when nothing is loaded yet), 3 reserved zero bytes, `queue_index` (u32 at offset 20, which item of the play queue this is; `kNoQueueIndex`, 0xFFFFFFFF, when nothing is loaded or while a replace or load is still switching; a client checks any other value against the queue's count), then four zero-padded UTF-8 fields: `title` (256 bytes), `artist` (256), `album` (256), each cut at a character boundary, and `artwork_url` (512, an https:// link, left empty rather than cut if it doesn't fit). When `source` is `None`, `catalog_id` and `duration_micros` must be 0, `queue_index` must be `kNoQueueIndex` and the four text fields must be empty; the decoder refuses anything else (BadValue). For the other sources any of the text fields can be empty. The same fields the daemon gives the desktop's media controls. Sent after each switch (including the queue moving on, Next and Previous) and right after `HelloAck`; it's how clients hear the queue index moved. |
| `RaiseWindowEvent` | none | 0 | Header-only. The daemon sends it to every connected window (a client whose `HelloReq` name is `kWindowPeerName`, "am-ui") when the desktop asks to raise the player (MPRIS `Raise`). The window brings itself to the front. With no window connected the daemon starts one instead (`src/pal/interfaces/process_launch.hpp`). |
| `QuitReq` | none | 0 | Header-only. Quits Scratter: `CommandAck`, then a `QuitEvent` to every client, and the daemon stops the sound, cleans up and ends, as on SIGTERM. The queue isn't kept. A daemon that can't do it answers `NotSupported`, and one from before this opcode drops the connection. |
| `WindowClosingReq` | none | 0 | Header-only. A window (a client whose `HelloReq` name is `kWindowPeerName`) sends it when the user closes it, and leaves once it's answered. If it was the last window and the daemon has no tray icon to bring it back, the daemon quits as for `QuitReq`; otherwise it plays on. From any other client, or before its `HelloReq`, it changes nothing. A window that crashes or loses its connection doesn't send it, so the music goes on and a new window picks it up. A daemon that can't do it answers `NotSupported`, and one from before this opcode drops the connection. |
| `QuitEvent` | none | 0 | Header-only. Someone asked to quit Scratter, with `QuitReq`, by closing the last window, or in the desktop's media controls (MPRIS `Quit`), and the daemon is about to end. The window closes. A daemon that ends for another reason (Quit in its tray icon's menu on Windows, Ctrl-C, SIGTERM, a crash) doesn't send it, so the window stays open and says that the daemon stopped. |
| `QueueReplaceReq`, `QueueAppendReq`, `QueuePlayNextReq`, `QueueListEvent` | queue list | 16 + 16 × `count` | A `QueueListHead`: `count` (u32, 1 to `kMaxQueueItems` = 4095 for requests, or 0 to 4095 for `QueueListEvent`, what fits in one 64 KiB payload), `current_index` (u32, below `count`, or `kNoQueueIndex` when `count` is 0), `revision` (u32, `QueueListEvent` only; 0 in requests, ignored), 4 reserved zero bytes; then `count` `QueueItem`s, each a `LoadTrackBody` (16 bytes). The one payload whose length varies: `encode_queue_message()` and `decode_queue_list()` replace `encode_message()` and `decode_body<T>()`, and the decoder refuses a non-queue-list opcode (BadValue), a length that isn't exactly the head plus `count` items (WrongSize), and an empty list on a request (or on `QueueListEvent` without `kNoQueueIndex`), an index past the end or an item `decode_body<LoadTrackBody>()` refuses (BadValue). Replace: the new queue, playing from item `current_index` in the play state it had, as for `LoadTrackReq`. Append: items added at the end, `current_index` sent as 0 and ignored; what plays is unchanged if anything is loaded, or switches to item 0 (as for `QueueReplaceReq`) if the queue was empty; if the queue would pass `kMaxQueueItems`, nothing is added and the answer is `CommandNak` / `Failed`. Play next (#466): the same as Append in every way, except that the items go right after the one playing. It has no use for a revision, as "after what's playing" can't go stale. List: the whole queue (empty with `current_index` set to `kNoQueueIndex` when nothing is loaded), the item playing (or the one a switch is on its way to) and the revision, only to the client that sent `QueueGetReq`. |
| `QueueRemoveReq` | `QueueRemoveBody` | 16 | `index` (u32, which item), `revision` (u32, of the `QueueListEvent` the client got the index from), 8 reserved zero bytes. Takes one item out of the queue (*Editing the queue*, below). Taken only if `revision` is the queue's current one. If the queue has changed since, the answer is `CommandNak` / `Failed`, nothing changes, and the client asks for the list again. With the current revision, an index past the end is `BadRequest`; one of 4095 or more never decodes, so it's `BadRequest` whatever the revision. |
| `QueueMoveReq` | `QueueMoveBody` | 16 | `from` (u32, which item), `to` (u32, where it is afterwards, counted in the queue as it then is), `revision` (u32), 4 reserved zero bytes. Moves one item; what plays keeps playing, even if it's the one moved. `revision` and an index past the end are treated as for `QueueRemoveReq`. `from` equal to `to` is an Ack that changes nothing. |
| `QueuePlayItemReq` | `QueuePlayItemBody` | 16 | `index` (u32, which item), `revision` (u32), 8 reserved zero bytes. Plays that item of the queue as it is: the order, shuffle and the revision don't change, where a `QueueReplaceReq` with the same items would shuffle them again and lose the original order. A `TrackChangedEvent` carries the new `queue_index`, and the play state carries over, both as for Next. The item already playing starts again. `revision` and an index past the end are treated as for `QueueRemoveReq`. If the item can't be started (the browser it needs won't start, say), the answer is `NotSupported` or `Failed`, as for Next. |
| `QueueClearReq` | none | 0 | Header-only. Takes every item out of the queue except the one playing (the current index, or the item a switch is on its way to), which goes on as it was (#677). There's no revision: "all but what's playing" can't go stale. With one item or none it's an Ack that changes nothing. |
| `QueueShuffleReq` | `QueueShuffleBody` | 8 | `on` (u8: 0 or 1; anything else is `BadRequest`), 7 reserved zero bytes. Turns shuffle on or off (*Shuffle*, below). `CommandAck` once it's set, and setting what it already is is an Ack too. A change is broadcast to every client as a `PlaybackStateEvent`, like `SetRepeatModeReq`, and shows on the telemetry page (`shuffle`, 3.2.2). It succeeds when nothing is loaded too. |
| `QueueChangedEvent` | `QueueStatusBody` | 16 | `count` (u32, 0 to 4095; 0 when nothing is loaded), `revision` (u32, one more with every change, wrapping), 8 reserved zero bytes. To every client after each change to the items or their order (so after a `LoadTrackReq` too), and to each client right after `HelloAck`, after its `TrackChangedEvent`. It doesn't carry the items: a whole queue is up to 64 KiB, and sending that to every client on every change can fill the socket or pipe of one that's slow to read, which the daemon treats as stuck and disconnects. A client that shows the queue sends `QueueGetReq` when the revision isn't the one it has, with at most one in flight: it waits for the `QueueListEvent` (two unread lists can fill a Windows pipe the same way) and asks again if that list's revision is already behind. A client that missed events, or was disconnected and came back, starts again from the `QueueChangedEvent` after `HelloAck`. |
| `AuthEscalationReq` | `AuthEscalationBody` | 8 | `action` (u8: 0 Query, 1 SignIn, 2 SignOut), 7 reserved zero bytes. Query changes nothing; SignIn starts the Apple ID sign-in (3.3.3); SignOut forgets the saved Music-User-Token and stops active full-song catalog playback (emitting `PlaybackStateEvent` / updating telemetry, while keeping the queue and leaving non-catalog sources unaffected; #263). Answered with `CommandAck` or `CommandNak`. After the Ack, a Query gets an `AuthStatusEvent` straight away; for SignIn and SignOut the Ack means they've started, and every client gets an `AuthStatusEvent` as they go and when they're done, whatever the outcome. In each state: Query is always Ack; from Unavailable with the problem VaultRefused (a keyring that wouldn't hand the token over) it also reads the vault again: the asker gets Checking, then every client gets the result. SignIn from SignedOut starts; from SigningIn it's Ack, then the state as it is to the asker, as for a Query, and (from a daemon whose sign-in is a page in the user's browser) a new `SignInPageEvent` to the asker once the page is ready; from SignedIn it's Ack, then the state, as for a Query; from Checking or Unavailable it's `CommandNak` / `Failed`, and so it is when CEF won't start; a daemon built without CEF answers `NotSupported`. SignOut from SignedIn starts; from SignedOut it's Ack, then the state, as for a Query; from SigningIn it closes the sign-in (its window, or the page in the user's browser stops being served) and ends SignedOut (if the page had already signed in and the token is on its way into the vault, it's taken out again first, and the event comes once that's done: SignedOut, or SignedIn with VaultRefused if the vault won't let it go; never SignedIn on the way); from Checking or Unavailable it's `Failed`. The daemon never opens the sign-in by itself. |
| `AuthStatusEvent` | `AuthStatusBody` | 8 | `state` (u8: 0 Checking, the vault is still being read; 1 SignedOut, songs play as previews; 2 SigningIn, Apple's sign-in is open; 3 SignedIn, a Music-User-Token is saved and songs play in full; 4 Unavailable, no vault to keep a token in, or with VaultRefused one that wouldn't be read), `problem` (u8: 0 None; 1 VaultRefused, the vault couldn't be read or written and the state is as before; 2 SignInCancelled; 3 SignInFailed; 4 TokenRefused, Apple stopped taking the saved token and it's forgotten; no daemon sends it today, 3.3.3), 6 reserved zero bytes. `problem` says why the last attempt didn't do what was asked, and stays on every event (after `HelloAck`, for a Query) until the next attempt starts; a value a client doesn't know means "it failed" and doesn't make the body invalid. Sent right after `HelloAck`, to every client when the vault check at startup is done, and as each `AuthEscalationReq` is answered or done. The token itself never goes over IPC: `scratterd` writes it to the OS vault for the player page, and `am-ui` reads it read-only directly from the OS vault for library API calls. |
| `PlaybackProblemEvent` | `PlaybackProblemBody` | 8 | `problem` (u8), 7 reserved bytes, sent as zero, which a client ignores. Why the song asked for last isn't playing: 0 None; 1 GettingAccess, the song waits while the daemon looks for a developer token (a sign-in that waits for one doesn't send it, `AuthStatusEvent`'s SigningIn covers that); 2 NoConnection, neither Apple Music nor the token's address could be reached; 3 ServiceFailed, the token's address or Apple answered, but not in a way that gives the daemon a token it can use; 4 ClockWrong, the computer's clock is so far off that Apple's player takes a good token for an expired one; 5 AccessRefused, Apple refused the developer token; 6 KeyringLocked, there's a keyring but it wouldn't open (a dismissed password prompt); 7 NoKeyring; 8 NoToken, none is saved and this build has no address to download one from (#406); 9 SongFailed, anything else; 10 SignInRefused, Apple refused the song but takes the developer token, so it's likely the sign-in, though a lapsed subscription looks the same (3.3.3). A value a client doesn't know reads as SongFailed and doesn't make the body invalid. Sent to every client when it changes, and to each one after `HelloAck`, between its `EqualizerEvent` and its `AuthStatusEvent`. It goes back to None when a song starts, when another one is asked for, and when what was wrong is over, though the daemon doesn't start the song again by itself then. Pause and Stop don't change it: a song in GettingAccess still waits, and is loaded paused or stopped once there's a token. A song that's skipped because only that one can't play isn't a problem here. Opcode 0x83 was set aside as `EmeErrorEvent` before and never sent, so a client from before this event ignores it. |
| `SignInPageEvent` | `SignInPageBody` | 128 | `url` (128 bytes, zero-padded ASCII): the sign-in page's address, `http://127.0.0.1:<port>/<path>`, with a port from 1025 to 65535 (digits, no leading zero) and a path of letters, digits and `-._~/` only; no other scheme or host, no `@`, `%`, `\`, query or fragment, and nothing but zero bytes after the address (`is_sign_in_page_url()`; anything else is BadValue). Sent by a daemon whose sign-in is a page in the user's own browser rather than a window of its own (the CEF daemon, 3.3.3), only to the client whose SignIn started it, once the page is ready: after the SigningIn `AuthStatusEvent`, since the page may first wait for the developer token to be read from the vault. `am-ui` opens it in the user's browser; `amctl auth sign-in` prints it. A SignIn while SigningIn gets that asker a new address too, so a closed tab or a window that went away can open the page again; the new address replaces any not loaded yet, and a page already loaded keeps working. The asker disconnecting doesn't end the sign-in; it ends when the page hands over a token, on a SignOut, when an address is loaded twice (`SignInFailed`), or after a time the daemon picks (`SignInCancelled`). The page itself lets the user try again if Apple's sign-in is closed or fails. If the page can't be served there is no address, and the attempt ends SignedOut with `SignInFailed`. The path holds a secret, so the daemon answers only programs running as its own user and each address works once (3.3.3); the address is never logged, and the page sends the Music-User-Token straight to the daemon, never through a client. |

**The play queue** (#129, #181). The daemon keeps a list of items and the index of the one that plays. It may start empty (when nothing is loaded yet, `TrackSource::None`, `count` 0, `current_index` `kNoQueueIndex`) until a client loads or replaces it; after that it's only empty again if its only item is removed. When a song ends the next item plays; after the last one the daemon stops and keeps the queue, unless the repeat mode says otherwise (below). An item can be a test source too, which the tests use; those loop on their own whatever the repeat mode, so only Next moves on from them. The same song can be in the queue twice, so clients follow the index, not the catalog id. Previous, on purpose: after the last song has ended (the position is back at 0) it goes to the item before rather than restarting the one that ended, and on the first item it restarts it, where MPRIS would have the player stop; restarting is what the media keys of most players do. **Repeat** (#318). `SetRepeatModeReq` sets one of three modes, shown on the telemetry page. *Off* keeps today's end-of-queue behavior (the Next row above and the rules in this section). *All*: a song ending on the last item plays the first, and Next on the last item goes to the first item. *One*: a song that ends on its own plays again from the start. Next moves on as under *All*, going from the last item to the first (so a queue of one starts again), since pressing Next means you want a song, not the end of the queue; Previous moves as under *Off*. Only a song ending on its own repeats. Under *All*, Previous on the first item wraps to the last item, as Apple Music does, but only when the position is 3 s or less; past 3 s Previous restarts the current item as it does in every mode. The mode is the daemon's, not the queue's: replacing or appending to the queue leaves it as it is. It's kept across restarts (*Settings*, below). Clients hear the queue changed through a small `QueueChangedEvent` and fetch the items with `QueueGetReq` (above).

**Editing the queue** (#466). `QueuePlayNextReq`, `QueueRemoveReq` and `QueueMoveReq` change it song by song. Each change adds one to the revision. "The item playing" is the current index, or the item a switch is on its way to, whether it's playing, paused or stopped. When an edit or shuffle changes its index, nothing switches, so there's no `TrackChangedEvent`: clients get the new index as the `current_index` of the list they fetch. Removing the item that's playing goes to the next one, in the play state it had. A song that had stopped by itself, at the end of the queue say, stays stopped too, where Next would play. If it was the last item, the daemon stops, on the new last item, whatever the repeat mode. Removing the only item empties the queue: `TrackSource::None`, stopped, as at the start. Nobody asked for either stop, so what's loaded next plays, unless playback was already stopped before.

**Shuffle** (#468). `QueueShuffleReq` turns it on or off, and the daemon keeps both the original order and the shuffled one. The queue clients see, and that every index counts in, is the order it plays in. Turning it on keeps the current item where it is and shuffles what comes after it. Turning it off goes back to the original order, from the current item. Either way what plays goes on, and a change of order adds one to the revision. While it's on:

- A new queue (`QueueReplaceReq`) plays the chosen item first, then the rest shuffled.
- Appended items go to the end of both orders. Play next puts them right after the current item in both.
- A removed item leaves both orders. A move only changes the shuffled one.

Like the repeat mode it's the daemon's, not the queue's, so a new queue leaves it as it is, and it's kept across restarts with the volume and the repeat mode.

A daemon from before `QueuePlayNextReq`, `QueueMoveReq` and `QueuePlayItemReq` had opcodes drops the connection on those three, as with `SetRepeatModeReq`, so a client sends them only to a daemon that knows them.

**Autoplay and stations** (#469, #484). *Stations aren't built yet: until they are, the daemon answers `PlayStationReq` with `NotSupported`.* Both add songs that Apple picks to the end of the play queue, a few at a time. They're ordinary items (`TrackSource::Catalog`) in every way, so Next, Previous, editing and shuffle treat them as appended ones, and each time some are added the revision goes up by one. Only `added_by` tells them apart, for clients that want to show it.

- **Autoplay** is for when the queue is about to run out. While it's on and repeat is off, the daemon adds songs like the one playing before the last item ends. With repeat on the queue never runs out, so nothing is added. Turning it off keeps the songs it already added. It needs a sign-in; without one the setting stays and nothing is added.
- **A station** replaces the queue with its first songs, as `QueueReplaceReq` does, once the daemon has them. Until then, and if there are none, the queue and what plays stay as they were. The daemon adds more before the last item ends, whatever the repeat mode, until a new queue or station takes its place, a `QueueClearReq`, or a sign-out. If no more come, the queue ends as any other does. A newer `PlayStationReq`, `QueueReplaceReq` or `LoadTrackReq` takes the place of one still being asked for.

A daemon from before `SetAutoplayReq`, `PlayStationReq` and `QueueClearReq` had opcodes drops the connection on those three, as with `SetRepeatModeReq`, so a client sends them only to a daemon that knows them.

**Settings** (#385). The daemon keeps the volume, the repeat mode, shuffle, autoplay and the equalizer in `settings.ini` in the settings folder (section 4), one `key=value` a line: `volume` (0 to 100), `repeat` (`off`, `all` or `one`), `shuffle` (`on` or `off`), `autoplay` (`on` or `off`), `equalizer` (`on` or `off`) and `equalizer_gains` (ten numbers with commas between, as in `EqualizerBody`). It reads them at start, before any client connects, and writes them a second after the last change and when it quits, to a new file that then takes the old one's place. With no folder, no file, or a value that makes no sense, a setting starts at its default (100, Off, off, off, off, all 0); keys it doesn't know are skipped. None of that stops the daemon. A daemon started under another name (`--name`) reads and keeps no settings.

The other opcodes get bodies when the code that needs them is written. Until the first release, adding opcodes or bodies keeps `kProtocolVersion` at 3 (raised from 2 in #252, so a peer built before #249 can't misread an empty queue); after it, any change to an existing body's layout or meaning bumps it.

- **Integrity Validation:** `header_crc32c` is computed in 4 CPU cycles using SSE4.2 (`_mm_crc32_u64` / `_mm_crc32_u32`) on `x86_64` or ARMv8 CRC32 instructions (`__crc32cd`).
    
- **Message Boundary Guarantees:**
    
    - **Linux:** Uses `socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)` bound to `$XDG_RUNTIME_DIR/scratterd.sock` (permissions `0600`). The daemon holds a `flock()` on `scratterd.lock` next to it for as long as it runs, so two daemons starting together can't both take the name. The daemon refuses to start unless `$XDG_RUNTIME_DIR` is a directory owned by the current user with no group or other access (`0700`), and both ends check the other's uid with `SO_PEERCRED`, dropping a peer that runs as another user. `SOCK_SEQPACKET` enforces atomic record boundaries in the kernel—each `recvmsg()` returns exactly one complete frame, eliminating userspace stream-reassembly state machines.
        
    - **Windows:** Uses `CreateNamedPipeW(L"\\\\.\\pipe\\scratterd.<SID>", PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, ...)`, where `<SID>` is the current user's security identifier: Windows has one pipe namespace for the whole machine, so each user gets a pipe of their own. `PIPE_TYPE_MESSAGE` provides the exact Windows equivalent of `SOCK_SEQPACKET`. The pipe's DACL keeps other users out of the daemon, but any user can create the name first, so the UI checks that the process serving the pipe runs as the current user (see "Security" in `src/pal/interfaces/ipc_channel.hpp`).
        

#### 3.2.2 Shared Memory Telemetry Plane (`SeqLock`)

Polling playback cursor position, buffer health, or FFT audio spectrum over IPC sockets at 120 Hz wastes syscalls and context switches. Instead, `scratterd` exposes a single 4096-byte shared-memory page (`<daemon>_telemetry_v2`, made per-user by each platform; see section 4) mapped read-write in the daemon and read-only (`PROT_READ` / `FILE_MAP_READ`) in `am-ui`.

Synchronization uses a **Sequence Lock (`SeqLock`)**. The writer is wait-free; readers retry on a torn copy. The implementation is `src/common/telemetry_shm.hpp`.

1. The daemon (one writer thread) stores `seq + 1` (odd) to the atomic `seq_counter`, writes the snapshot, then stores `seq + 2` (even) with `memory_order_release`.

2. The `am-ui` render loop loads `seq1 = seq_counter.load(std::memory_order_acquire)`. If `seq1` is odd, a write is in progress and the attempt fails. Otherwise it copies the 320-byte `TelemetrySnapshot`, loads `seq2`, and accepts the copy only if `seq2 == seq1`. A failed attempt is not retried in a loop: if the daemon dies mid-write the counter stays odd forever, so am-ui makes one attempt per frame and keeps drawing the last good snapshot.

3. **The payload is not a plain struct in shared memory.** Copying a plain struct while another thread writes it is a data race, which is undefined behavior in C++ even when the torn copy is discarded, and ThreadSanitizer reports it. The page stores the snapshot as 40 `std::atomic<uint64_t>` words. The writer stores each word with `memory_order_release` and the reader loads each with `memory_order_acquire`. That keeps the odd counter store from sinking below the payload stores, and keeps the reader's second counter load from rising above the payload loads, without standalone fences (which ThreadSanitizer does not model). On x86-64 these compile to plain `mov`s; on ARM64 to `stlr`/`ldar`. See Hans Boehm, "Can Seqlocks Get Along With Programming Language Memory Models?" (2012).

4. Lock-free atomics are address-free, so the same layout works between processes through a read-only mapping. All reader methods are `const`.

The snapshot's fields, and the page that holds it, are `TelemetrySnapshot` and `TelemetryPage` in `src/common/telemetry_shm.hpp`; their `static_assert`s pin the sizes. `repeat_mode` (u8, `RepeatMode`: 0 Off, 1 All, 2 One, at offset 39, in what used to be `reserved_pad`) is the play queue's repeat mode (3.2.1, "The play queue"); it's still 320 bytes and no other offset moved. `shuffle` (u8: 0 off, 1 on, at offset 296, the first byte of what used to be `reserved_tail`) says whether the queue is shuffled, the same way.

### 3.3 Asynchronous Metadata & Session Engine

#### 3.3.1 HTTP/2 Pipeline (`libcurl` multi handle on its own thread)

Catalog searches, album views, and playlist fetches execute inside `am-ui` (and token refresh/playback reporting inside `scratterd`) without blocking the window's thread. `src/net/http_client.hpp` (issue #104):

1. One `HttpClient` owns a persistent `CURLM*` handle and runs it on a thread of its own with `curl_multi_poll()`. Any thread calls `get()`, which queues the request and wakes the thread with `curl_multi_wakeup()`; `cancel()` works the same way. Each request's answer comes back through one callback on the HTTP thread, which parses it there (or copies it) and wakes the window the way `DaemonLink` does.

2. HTTP/2 multiplexing (`CURLPIPE_MULTIPLEX`, `CURLOPT_PIPEWAIT`) where libcurl has it: the Linux system libcurl does, and the Windows build (`FetchContent`, Schannel) builds nghttp2 for it. `HttpResponse::http_version` says which version each answer came over. Connections, DNS answers and TLS sessions (a `CURLSH*` share) are reused between requests.

3. TLS verification of the certificate and host name is always on, with no option to turn it off. Only `https://` is allowed, except plain `http://` to this machine for the tests; no redirects; a total and a connect timeout per request; a maximum body size. Request headers carry the developer and user tokens, so nothing logs them.

4. Response bodies stream into reusable buffers with 64 zero bytes (`SIMDJSON_PADDING`) after the end, so the parser (3.3.2) reads them in place.

Why a thread rather than the reactor: the first plan registered curl's sockets with `pal::Reactor` (`CURLMOPT_SOCKETFUNCTION`, `curl_multi_socket_action()`). The Windows reactor is IOCP, which reports finished operations, not readiness, and the window thread has no reactor, so that needs a new readiness API in `src/pal/` first. A thread costs one thread and no platform code. Callers only see `get()`, `cancel()` and the callback, so it can move onto a reactor later without them changing. (Decided on the roadmap, #6, 2026-11-22.)

#### 3.3.2 Zero-Allocation JSON Deserialization (`simdjson` On-Demand)

Apple Music's REST API returns deeply nested JSON-API payloads (`data[].relationships.tracks.data[].attributes`). Using DOM parsers (`nlohmann::json`) causes thousands of small heap allocations per query.

- A single `simdjson::ondemand::parser` instance is allocated once at startup and reused across all HTTP completions.
    
- The parser iterates over the raw network buffer in-place using AVX2 / AVX-512 / ARM NEON instructions, extracting string views (`std::string_view`) that are copied directly into a contiguous **Per-View Linear Arena Allocator**. When the user navigates to a different album view in `am-ui`, the entire arena is reset in $O(1)$ time by resetting a single pointer offset.
    

#### 3.3.3 Ephemeral OAuth / 2FA Escalation & Native Credential Vault

To satisfy Apple’s SRP-6a password exchange, 2FA verification, and anti-bot JS challenges without keeping a visible browser running:

1. **Cold Boot Vault Check:** On startup, `scratterd` queries the OS credential store for the `Developer-Token` and `Music-User-Token`. (Today it reads the `Music-User-Token` at startup and the developer token when a song first plays; `src/daemon/user_token.hpp` and `token_reader.hpp`.) Where the developer token comes from is not decided yet (see the open decisions in `CLAUDE.md`). A build given an address (`AM_TOKEN_URL`) downloads it from there at start and twice a day, and saves it here if it's our team's, lasts at most 14 days, and Apple's `/v1/test` accepts it. It replaces a saved one that has 5 days or less left and ends sooner, or that Apple refuses (`src/daemon/token_updater.hpp`). Developer keys and tokens are never committed or shipped.
    
    - **Linux:** Communicates over D-Bus with `org.freedesktop.secrets` (`libsecret-1`) storing tokens encrypted in the user's login keyring (GNOME Keyring / KWallet).
        
    - **Windows:** Encrypts tokens using Windows Data Protection API (`CryptProtectData` bound to `CRYPTPROTECT_UI_FORBIDDEN` under the current user SID) and stores the blob in Windows Credential Manager (`CredWriteW`).
        
2. **Browser-Page Escalation (#165):** If the vault has no Music-User-Token, `scratterd` says `SignedOut` in its `AuthStatusEvent`, and songs play as Apple's previews. If Apple refuses a song in a way that could be about a saved one, and `/v1/test` says the developer token is fine, the song stops with `PlaybackProblemEvent`'s SignInRefused, and the client asks the user to sign out and in again. The daemon keeps the token and stays `SignedIn`: Apple's 401 and 403 can also mean a lapsed subscription or a privacy setting, and forgetting a good sign-in is worse (#300). Either way it doesn't open anything by itself: a client's `AuthEscalationReq` SignIn has the CEF daemon serve a sign-in page in the user's own browser, and the daemon never shows a window. (A window of its own would be an X11 window even under Wayland, since CEF's windows go through XWayland, where any X11 app can read the keys typed into it, the Apple ID password included, and under Wayland it didn't close after the sign-in. The browser protects the password only as far as it runs on Wayland, as current Firefox and Chromium do by default.) The daemon serves one page on `127.0.0.1` with CefServer, on a random port from 49152 up, and sends its address to the asker (`SignInPageEvent`, 3.2.1): `am-ui` opens it, `amctl auth sign-in` prints it. The page runs MusicKit's `authorize()` when the user clicks its button (a popup needs a click), which opens Apple's sign-in (`authorize.music.apple.com`) in the browser, and posts the token back; if Apple's sign-in is closed or fails, the user can click again. Another local user can read a browser's command line, and with it the address, and could load it first and post a token for an Apple ID of their own, so the server:

    - answers only connections from programs running as the daemon's own user, and from 127.0.0.1, or ::1 once it listens there too (the OS says which user owns each end of a loopback connection, and each is looked up only among its own address family's);
    - puts at least 128 random bits in the path, as unpadded base64url;
    - takes each address once: the first load uses up the secret, sets an HttpOnly, SameSite=Strict cookie and redirects to a path without the secret, and a second load ends the attempt with `SignInFailed`, so whoever loses the race sees it fail; a new address (a SignIn while SigningIn) stops the server taking any earlier one not loaded yet;
    - answers only requests whose `Host` is exactly `127.0.0.1:<port>`, or `<kAppName>.localhost:<port>` while it listens on `::1` too (below), against DNS rebinding: no plain `localhost`, `[::1]`, other subdomain or trailing dot;
    - takes the token only in a POST body carrying that cookie and the `Origin` of the host the cookie was set on, never in a URL;
    - sends `Referrer-Policy: strict-origin`, because Apple needs the opener's origin but not its path;
    - stops when the attempt ends, and never logs the address or the token;
    - keeps the token out of the browser's profile (#297): the page replaces `localStorage` and `sessionStorage` with stand-ins in memory before MusicKit loads, and once the token is posted it leaves with `location.replace()` for a page without MusicKit, so the copy in memory goes too and session restore can't bring it back.
    
    CEF's own server serves the page in the CEF daemon. A daemon without CEF gets it from `src/pal/interfaces/loopback_listener.hpp` (#289), one connection at a time on a thread of its own, with a deadline for each whole request.

    **The name Apple shows (#162, not written yet):** Apple's consent screen names the app after the page's address, so today it says `127.0.0.1`. From `http://<kAppName>.localhost:<port>/` it says that name instead (seen with a real sign-in on Linux), and browsers open `*.localhost` on this PC without DNS. `SignInPageEvent` doesn't change: the address sent is still `http://127.0.0.1:<port>/<secret>`, so older clients keep working, and the server moves the browser over itself:

    1. Loading that address uses up its secret, as above, and answers with a small page that holds a second one-time secret.
    2. The page loads an image from `/ping` on `<kAppName>.localhost:<port>`. If that works it goes to that host's `/<second secret>`; on an error or after a short wait, to the same path on `127.0.0.1:<port>`. A browser that can't open the name stays on `127.0.0.1`, and Apple's screen says that, as now.
    3. The second secret works once too: it sets the cookie and redirects, as the first does today, and a second load ends the attempt.

    A browser may try `::1` first for such a name (Chromium does), and another user's program there could answer with a sign-in page of its own. So the server uses the name only while it has the port on both `127.0.0.1` and `::1` (`LoopbackListener::has_ipv6()`); without `::1` it skips all of this and works as today. The CEF daemon stays on `127.0.0.1` alone.
    
3. **Token Hand-off & Teardown:** Once the user has signed in, Apple's sign-in hands the Music-User-Token back to MusicKit in the browser page, which posts it to the daemon. The page says the sign-in is being saved until `scratterd` has committed the token to the OS vault, and only then that the user is signed in and can close the tab; if the vault won't keep it, the page says that instead. Meanwhile the server serves only that page, for up to two minutes, and stops a moment after the answer. Once the token is in the vault, `scratterd` says `SignedIn`, and from then on hands it to the player page (`amSetUserToken`) on every load, so the next start plays full songs with nothing to open at all. A sign-in not finished within 10 minutes ends `SignedOut` with `SignInCancelled`; one whose address was loaded twice, or whose page couldn't be served, `SignedOut` with `SignInFailed`; a vault that won't keep the token, `SignedOut` with `VaultRefused`.
    

### 3.4 Desktop Media Integration & Native Frontend (`am-ui`)

#### 3.4.1 Native OS Media Transport Bridges (Hosted in `scratterd`)

Because `scratterd` can play without `am-ui`, OS media integration resides inside `scratterd`:

- **Linux (`MPRIS v2`):** Implemented via `sd-bus` (`libsystemd` C API) claiming bus name `org.mpris.MediaPlayer2.<kAppName>` on the session D-Bus. Implements `org.mpris.MediaPlayer2` and `org.mpris.MediaPlayer2.Player` interfaces, publishing track metadata, artwork URLs, and playback status signals (`PropertiesChanged`), and routing hardware media keys (`PlayPause`, `Next`, `Previous`, `Seek`) directly into the daemon's command dispatcher. `Quit` works like a `QuitReq` (3.2.1): it ends the daemon and closes the window.
    
- **Windows (`SMTC`):** Implemented via `Windows.Media.SystemMediaTransportControls` through the raw WinRT ABI with WRL (C++/WinRT throws, and the project builds without exceptions), attached to a hidden top-level window owned by `scratterd` on a thread of its own that pumps its messages (`GetForWindow` refuses a message-only `HWND_MESSAGE` window with `E_INVALIDARG`), providing native Windows 11 media flyout integration, thumbnail streaming via `RandomAccessStreamReference`, and hardware media key hooks.
    
- **Tray icon (#319):** `scratterd` also puts an icon in the desktop's tray (`src/pal/interfaces/tray_icon.hpp`), so playback can be controlled with `am-ui` closed. Hovering shows the song and the artist, or "Nothing playing"; its menu has Play or Pause, Next, Previous, Open (start `am-ui`, or bring it forward, like MPRIS `Raise`) and Quit (stop the daemon cleanly, like Ctrl-C), and clicking the icon is Open too. The menu goes through the same playback commands as the media keys. It shows by default; if there's no tray, the daemon logs it and carries on. Windows uses `Shell_NotifyIconW` on a hidden top-level window of its own, which re-adds the icon when Explorer restarts (`TaskbarCreated`); Linux has none yet (a StatusNotifierItem would be the usual way).
- **Closing the window (#803):** The window tells `scratterd` (`WindowClosingReq`, 3.2.1). With a tray icon, playback goes on. Without one, as on Linux, `scratterd` quits when its last window closes, because nothing on the screen would be left to stop the music with. What counts is that the platform has a tray (`TrayIcon::open()` worked), not that its icon can be seen: on Windows the icon can be missing until Explorer starts (`TaskbarCreated`), and playback goes on then too.
- **Started by the window (#407):** When `am-ui` finds no `scratterd`, it starts the one next to it in the background, with no console window and its output in a log file (`src/pal/interfaces/daemon_launch.hpp`), so opening the app is enough. The daemon outlives a window that crashes. If it can't start or stops straight away, the window says so and where the log is; exit code 3 (another daemon is already running) counts as success if the window can then connect to it. If not, that daemon is still on its way out, and the window tries again once a second, 19 times at most. What it prints is added to the running daemon's log on Linux, which is kept as `.old` only once that daemon is gone. A window that's closing starts no daemon. It does this once, when it opens: a daemon that quits later (from its tray icon, say) stays gone until the user presses the window's button. Ctrl+Q in the window ends both (#803). On Linux the log is `scratterd.log` in the app's state folder (`$XDG_STATE_HOME`, else `~/.local/state`).
- **Starting at login (#444, not written on either platform yet):** `src/pal/interfaces/login_start.hpp` checks, adds and removes a login entry that starts `scratterd` without opening the window, on Windows through `am-ui`. There is one entry per user, named after `common::kAppName`. Both platforms return `function_not_supported` for now.
    - **Turned off elsewhere:** The user can switch the entry off without the app, and then `login_start_enabled()` says false. `enable_login_start()` switches it back on, so it's only called when the user asks for it, never to repair the entry in the background. The entry isn't checked against the running program: after the app moves, it starts the old path until `enable_login_start()` writes it again.
    - **Windows:** Windows gives a console program a console window, and a `Run` value has nowhere to ask for `CREATE_NO_WINDOW`, so `program` has to be a window program. The entry therefore starts `am-ui` (a window program in release builds) with an option, not written yet, that starts `scratterd` hidden with its log and quits without opening a window. Task Manager and Settings leave the `Run` value alone and keep their switch in a value of the same name under `HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run` (`StartupFolder` for a shortcut). Microsoft doesn't document it. No value there means on; in what's been seen, an even first byte (`02`) means on and an odd one (`03`) off. Enabling and disabling both delete it. The arguments are UTF-8 turned into UTF-16, and they and the program are quoted the way `launch_ui()` does it (`src/pal/win32/child_process.hpp`). Windows takes at most 260 characters in a `Run` value, so a longer command fails with `invalid_argument`.
    - **Linux:** The entry can start `scratterd` directly. A relative `$XDG_CONFIG_HOME` is ignored, as the XDG spec asks, and `~/.config` is used. An entry with `Hidden=true` or `X-GNOME-Autostart-enabled=false` is off. Enabling writes the whole file again, without either key, and disabling deletes it. In `Exec=`, the program and each argument go in double quotes with `"`, `` ` ``, `$` and `\` escaped, then every `\` doubled again because the value is a desktop-file string, and `%` written as `%%` so it isn't read as a field code. The Desktop Entry spec allows no `=` in the program's path, so one fails with `invalid_argument`.
    - **Working directory:** Not set on either platform (a `Run` value can't), so the program it starts must not depend on it.
    

#### 3.4.2 Stateless Immediate-Mode Frontend (`am-ui`)

- **Render Loop Discipline:** To prevent typical game-loop GPU waste, `am-ui` operates an **Adaptive Event-Driven Render Loop**:
    
    - **Idle / Minimized:** Unmaps the high-frequency spectrum widget and blocks inside `SDL_WaitEventTimeout(250ms)` (0.1% CPU, 0% GPU).
        
    - **Active Window (No Spectrum):** Renders on user input events (two frames per event, so ImGui can settle hover and layout) or 1 Hz progress bar ticks while playing. With nothing playing it sleeps until the next event. `src/client/frame_pacer.hpp` holds these rules.
        
    - **Active Window (Spectrum/Lyrics Enabled):** Draws every 30 ms, about 33 frames a second, which is as often as the daemon updates the bands (`FramePacer::kSpectrumFrameMs`); VSync caps it on a slower screen. Following a 240 Hz screen's VSync cost about 26% of a core on Windows for frames that showed nothing new. Each frame reads the `SeqLock` shared memory telemetry page in less than 50 nanoseconds.
        

## 4. Cross-Platform OS Abstraction Layer (PAL)

All OS-specific syscalls are strictly isolated behind C++20 Concepts and static polymorphism (`std::conditional_t` platform traits) rather than virtual inheritance on hot paths.

Where both platforms can store the same members, there is a simpler form of the same idea: the class is declared once in `src/pal/interfaces/` and each platform's `.cpp` defines its member functions, so the linker picks the implementation. `ShmMapping` (`shm_mapping.hpp`) works this way. The shared-memory name is plain (`<daemon>_telemetry_v2`, built from `AM_APP_NAME`) and each platform makes it per-user: Linux uses `/<daemon>_telemetry_v2.<uid>` and refuses an object some other user owns, Windows uses `Local\<daemon>_telemetry_v2` (per session). Errors are `std::error_code`, as in the Reactor and IpcChannel interfaces.

|**Subsystem Capability**|**Linux Implementation (src/pal/linux/)**|**Windows Implementation (src/pal/win32/)**|
|---|---|---|
|**Event Reactor**|`epoll_create1(EPOLL_CLOEXEC)` + `eventfd` (cross-thread wakeup) + `timerfd_create(CLOCK_MONOTONIC)`|`CreateIoCompletionPort` (IOCP) + `PostQueuedCompletionStatus` (cross-thread wakeup) + the timer deadline folded into the `GetQueuedCompletionStatusEx` timeout|
|**Control IPC Transport**|`AF_UNIX` with `SOCK_SEQPACKET \| SOCK_NONBLOCK` in `$XDG_RUNTIME_DIR`|Named Pipes (`\\.\pipe\scratterd.<SID>`) with `PIPE_TYPE_MESSAGE \| FILE_FLAG_OVERLAPPED`|
|**Shared Memory Telemetry**|`shm_open()` + `ftruncate()` + `mmap(PROT_READ, MAP_SHARED)`|`CreateFileMappingW(INVALID_HANDLE_VALUE, ...)` + `MapViewOfFile(FILE_MAP_READ)`|
|**Primary Audio Sink**|`PipeWire` (`pw_stream` native graph node) with dynamic quantum negotiation; `ALSA` (`snd_pcm_open`) fallback on `"default"` / `SCRATTER_ALSA_DEVICE` (issue #7)|`WASAPI Shared Low-Latency` (`IAudioClient3::InitializeSharedAudioStream` at minimum periodicity, typically 2–10 ms)|
|**Bit-Perfect Bypass Sink**|Direct hardware `ALSA` (`hw:X,Y`) with `SND_PCM_NO_AUTO_*` bypassing user-space mixing (issue #7)|`WASAPI Exclusive Mode` (`AUDCLNT_SHAREMODE_EXCLUSIVE`, a 150 ms queue topped up on a timer; issue #577)|
|**Real-Time Thread Priority**|`org.freedesktop.RealtimeKit1` (`MakeThreadRealtime`) or `sched_setscheduler(SCHED_FIFO)`|Multimedia Class Scheduler Service (`AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx)`)|
|**Physical RAM Pinning**|`mlock(ptr, len)` (faults pages in up front)|`VirtualLock(ptr, len)` (after adjusting `SetProcessWorkingSetSizeEx`)|
|**Credential Vault**|`libsecret-1` (`org.freedesktop.secrets` over D-Bus)|DPAPI (`CryptProtectData`) + Windows Credential Manager (`wincred.h`)|
|**Settings Folder** (`settings_files.hpp`, #385)|`$XDG_STATE_HOME/<app>`, else `~/.local/state/<app>`, mode 0700|`%LOCALAPPDATA%\<app>\settings`|
|**Start at Login** (`login_start.hpp`, #444, not written on either platform yet)|An XDG autostart entry, `$XDG_CONFIG_HOME/autostart/<app>.desktop`, else `~/.config/autostart/<app>.desktop`|A value under `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, or a shortcut in the Startup folder|
|**Desktop Media Controls**|`sd-bus` (`org.mpris.MediaPlayer2.Player`)|WinRT `SystemMediaTransportControls` (raw ABI with WRL) + `ITaskbarList3`|
|**Window, Input & Graphics (`am-ui` only)**|Not in the PAL. `am-ui` uses SDL3, which picks Wayland or X11 and draws through `SDL_Renderer` with OpenGL or Vulkan|Not in the PAL. The same SDL3 code; `SDL_Renderer` draws with Direct3D 11 or 12|

The window and graphics row is the exception to this section: SDL3 already hides the platform, so `am-ui` has no platform code and needs no PAL interface (issue #35). Dear ImGui draws through its `imgui_impl_sdl3` and `imgui_impl_sdlrenderer3` backends. If a measurement ever shows `SDL_Renderer` is too slow, or a view needs custom shaders, a hand-written Vulkan or DirectX backend can replace it; that touches only `src/client/main_client.cpp`.

## 5. Repository Layout & Entry-Point Architecture ("Where to Start")

To maintain strict compilation firewalls (ensuring `am-ui` never compiles or links against `libcef`), the project is structured as a multi-target CMake workspace:

The tree itself is the layout: each file says what it is in its first comment, and `tools/check_rules/check_rules.py` checks the rules below. A few folders have a README (`src/daemon/audio_engine/`, `src/daemon/cef_host/`, `src/client/views/`).

Layout rules that follow from this tree:

- Platform code lives only under `src/pal/linux/` and `src/pal/win32/`, behind a contract in `src/pal/interfaces/`. `src/daemon/`, `src/client/`, `src/common/`, `src/net/` and `tools/` contain no platform conditionals. The OS media bridges (Section 3.4.1) run inside `scratterd` but are implemented as `media_controls.hpp` plus `mpris_controls.cpp` / `smtc_controls.cpp`, not as a daemon subdirectory.
- `am_common` stays a header-only `INTERFACE` library while every file in it is a header.
- CEF is linked only into `scratterd`; `am-ui` never links it.
- The `am-ui` window and graphics backend live inside SDL3 (Section 4), so `am-ui` has no platform code and nothing of it goes into `am_pal`, which the daemon links.


### Exact Bootstrap Order (Where to Write the First Line of Code)

Do **not** begin with CEF or ImGui. Build from the core invariants outward so every layer is testable in isolation:

1. **Step 1 (`src/common/spsc_ring_buffer.hpp` & `src/common/telemetry_shm.hpp`):** Implement the cache-aligned SPSC ring buffer and the `SeqLock` telemetry structure. Validate them immediately with a standalone multi-threaded test under ThreadSanitizer (`-fsanitize=thread`).
    
2. **Step 2 (`src/common/ipc_protocol.hpp`, `src/pal/interfaces/ipc_channel.hpp`, `src/pal/interfaces/reactor.hpp`, then `src/pal/linux/unix_seqpacket_ipc.cpp` + `epoll_reactor.cpp` and `src/pal/win32/named_pipe_ipc.cpp` + `iocp_reactor.cpp`):** Implement the 32-byte `FrameHeader`, hardware CRC32C check, and the `AF_UNIX` (`SOCK_SEQPACKET`) / Named Pipe reactor loop. Write a CLI ping-pong benchmark verifying sub-25µs round-trip latency.
    
3. **Step 3 (`src/pal/interfaces/audio_sink.hpp`, `src/pal/linux/pipewire_sink.cpp`, `src/pal/win32/wasapi_sink.cpp`):** Implement the `PipeWire` and `WASAPI` real-time audio consumers reading a synthetic 440 Hz sine wave from the `LockFreeSpscAudioBuffer`. Verify zero dropouts and validate the PI clock-drift resampler against synthetic producer jitter.
    
4. **Step 4 (`src/daemon/cef_host/`):** Integrate headless CEF + `CefAudioHandler` to replace the synthetic sine wave producer with decoded MusicKit JS PCM frames.
    
5. **Step 5 (`src/net/` & `src/client/`):** Bring up the `libcurl` + `simdjson` reactor and attach the Dear ImGui frontend.
    

## Non-goals

These are out of scope on purpose, to keep the project a player. Don't add them, and decline PRs that do:

- Recording, saving, exporting or piping decrypted audio anywhere other than the OS audio output. PCM stays in RAM.
- Removing, bypassing or weakening DRM, extracting keys, or faking a VMP signature.
- Shipping or bundling the Widevine CDM.
- Getting around Apple Music account limits, such as the one-stream-per-device rule, or sharing accounts.
- Bulk catalog scraping or ignoring Apple's rate limits (`429`).

## 6. Phased Implementation Roadmap & Verification Plan

### Phase 1: Lock-Free Primitives, Shared Memory & Control IPC

- **Deliverables:** `am_common` and `am_pal` libraries (`Reactor`, `LockFreeSpscAudioBuffer`, `SeqLock` shared memory, and `FrameHeader` IPC transport on Linux and Windows).
    
- **Verification Gate:**
    
    - Zero warnings under `-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror`.
        
    - 100 million SPSC frames transferred across two pinned CPU cores under ThreadSanitizer (`TSan`) with zero data races and bitwise-identical output verification.
        
    - `libFuzzer` harness feeding mutated byte streams into the IPC frame parser for 10 million iterations under AddressSanitizer (`ASan`) and UndefinedBehaviorSanitizer (`UBSan`) with zero crashes or out-of-bounds reads.
        

### Phase 2: Native Real-Time Audio Engine & Clock-Drift Loop

- **Deliverables:** `PipeWire` (`Linux`) and `WASAPI Shared/Exclusive` (`Windows`) audio sinks, `mlock`/`VirtualLock` memory pinning, `rtkit`/`MMCSS` real-time thread elevation, SIMD planar-to-interleaved conversion, and the PI-controlled polyphase resampler.
    
- **Verification Gate:**
    
    - Inject a synthetic $+150\text{ ppm}$ producer clock skew into the SPSC ring buffer over a simulated 60-minute run; verify that the PI controller stabilizes the ring buffer fill level within $\pm 3\%$ of the 85 ms target watermark with zero underruns or overruns. The WebView2 source's 170 ms target (3.1.4) is held to the same limit, with the $+375\text{ ppm}$ skew measured on that source.
        
    - Verify via `strace -f -e trace=all` (Linux) or ETW (Windows) that **our audio callback code** makes no system calls, takes no locks, allocates no memory and incurs **zero page faults** (`minflt=0, majflt=0`) after stream initialization. The OS audio thread that calls it is not ours and still makes its own syscalls to sleep and wake each cycle (PipeWire's data thread does `epoll_wait`, `read` and `write`); the rule covers only what our callback adds on top.
        

### Phase 3: Headless CEF Runtime, Widevine L3 & OAuth Vault

- **Deliverables:** Windowless `scratterd` daemon hosting MusicKit JS, VMP signature check, ephemeral OAuth/2FA browser escalation, `libsecret`/`DPAPI` credential persistence, and `CefAudioHandler::OnAudioStreamPacket` feeding the SPSC ring buffer.
    
- **Verification Gate:**
    
    - Successful cold-boot authentication capturing `Music-User-Token` into the OS keyring, followed by a daemon restart that authenticates and begins streaming a licensed 256 kbps AAC-LC track completely headlessly.
        
    - Sustained 4-hour playback soak test verifying flat RSS memory usage (zero memory leaks in the CEF-to-SPSC bridge).
        
    - Before building on `CefAudioHandler`, confirm that CEF delivers EME-protected audio to `OnAudioStreamPacket` without patching Chromium. If it only works with a patch that defeats a protection, stop and rethink the design. (#5 part 1: confirmed for protected Opus with stock CEF; turning on AAC is a build setting, not a patch. Part 2 repeats it with a real Apple Music track.)
        

### Phase 4: Reactor Metadata Engine & OS Media Bridges

- **Deliverables:** a `libcurl` multi handle on its own thread (3.3.1), `simdjson` On-Demand catalog parsers with linear arena allocation, plus `MPRIS v2` (`sd-bus`) and `SMTC` (`WinRT`) controllers inside `scratterd`.
    
- **Verification Gate:**
    
    - Parse a 500-track Apple Music playlist JSON payload in less than 1.5 ms with zero individual heap allocations outside the linear arena (`bench/catalog_parse.cpp`, #105; results in `docs/BENCHMARKS.md`).
        
    - Confirm `playerctl play-pause`, `playerctl next`, and KDE/GNOME/Windows 11 media applets accurately reflect track metadata and control playback when no UI client is running.
        

### Phase 5: Detachable `am-ui` Frontend & Production Profiling

- **Deliverables:** Hardware-accelerated Dear ImGui client (SDL3 + `SDL_Renderer`), adaptive idle frame throttling, 64-band FFT spectrum visualizer reading the `SeqLock` telemetry page, and an attach/detach lifecycle quick enough that the window appears within a blink.
    
- **Verification Gate:**
    
    - Kill and relaunch `am-ui` 50 consecutive times during active track playback; verify zero audible glitches in `scratterd` (0 late audio buffers, 0 dropped frames), and that, at the median, `am-ui`'s own start-up (`main()` to the first frame, less the time `SDL_CreateRenderer` takes) is under 60 ms and the connect (from starting it to the daemon's first state, timed on `am-ui`'s connection thread, plus mapping the telemetry page) takes less than 20 ms. Launch to the first frame and the renderer's creation are measured and logged per machine in [`BENCHMARKS.md`](BENCHMARKS.md), not held to a budget. `tools/relaunch/relaunch.py` runs the whole gate.
    - The first draft asked for 5 ms. That was never realistic: creating the window and its GPU context alone takes tens of milliseconds on any desktop, before anything is drawn, and the IPC connect and telemetry attach it was meant for take about 5 ms of the total. 100 ms is about the length of a blink, which is what a listener notices. [`BENCHMARKS.md`](BENCHMARKS.md) has the measured numbers.
    - The second draft asked for a median under 100 ms from `execve()` to the daemon's state. Linux met it (about 99 ms); Windows took about 218 ms, of which about 160 ms is the GPU driver creating the Direct3D 11 device inside `SDL_CreateRenderer`, and no SDL renderer was faster (#89). That part depends on the machine, not on our code, so the gate now budgets only what we control: our own start-up, and the connect and telemetry attach.