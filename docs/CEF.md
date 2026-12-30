# CEF: the hidden browser inside the daemon

The daemon plays Widevine-protected audio through CEF, an invisible Chromium
(issue #76). Only a CEF we build ourselves with AAC turned on can play Apple
Music, so this file is also the build recipe. How it runs:

```
scratterd --test-film
  └─ CEF (an invisible Chromium)
       └─ the built-in page plays Google's Widevine test film
            └─ CefAudioHandler gets the decoded audio
                 └─ ring buffer → drift controller → PipeWire → your speakers
```

`amctl pause`, the media keys and `playerctl` pause the film the same way they
pause the tone. Apple Music itself comes in #4, once there's a MusicKit key.

Files:

| File | What it is |
| --- | --- |
| `src/daemon/browser_host.hpp` | The `BrowserHost` class `main_daemon.cpp` uses, the hidden browser: CEF (on Windows only with `AM_WITH_CEF`, for debugging; WebView2 through `src/pal/interfaces/web_view.hpp` is being written there, #200, spec 3.1.1). No CEF types in it. |
| `src/daemon/cef_host/cef_host.cpp` | The CEF host: settings, the page, the audio handler. Built only with CEF on. |
| `src/daemon/cef_host/cef_host_off.cpp` | Stands in when CEF is off; `start()` says how to turn it on. |
| `src/daemon/browser_host/web_view_host.cpp` | Windows' host when CEF is off: WebView2 (#200) through the PAL web view. The player page, and its audio through a Web Audio tap (step 4, spec 3.1.2); the Apple ID sign-in, served to the user's own browser; no test films (they need CEF). |
| `src/daemon/browser_host/sign_in_page_host.hpp` | Serves the Apple ID sign-in page without CEF (#289), on `src/pal/interfaces/loopback_listener.hpp` and a thread of its own. Tested with a fake listener on every platform. |
| `src/daemon/browser_host/web_view_page.hpp` | The WebView2 host's logic without WebView2: which load's lines count, reloading the page or remaking the web view when they go. It refuses every popup. Tested with a fake view on every platform. |
| `src/daemon/cef_host/page_session.hpp` | What the page is doing, shared by both hosts: the page it's on, the scripts waiting for it, the page's lines, the wait before loading it again. |
| `src/daemon/cef_host/cef_helper_main.cpp` | The helper program CEF runs for its subprocesses. |
| `src/daemon/cef_host/test_film_page.hpp` | The built-in page, as a string. |
| `src/pal/interfaces/browser_files.hpp` | Where the profile folder and the installed Widevine are, per OS. |
| `src/pal/interfaces/cef_main_args.hpp` | CEF's startup arguments, which each OS builds differently. |
| `cmake/FindCEF.cmake` | Finds our CEF build and builds CEF's C++ wrapper. |

## Turning it on

CEF only exists on a machine that built it (hours of compiling, see
[below](#building-cef-with-aac)), so the daemon
builds without it unless you ask. The `AM_WITH_CEF` CMake option does that,
and the `linux-cef` preset turns the option on:

```sh
cmake --preset linux-cef
cmake --build --preset linux-cef
./build/linux-cef/scratterd --test-film
```

`cmake/FindCEF.cmake` looks in `third_party/cef/linux64`, the link the build
script leaves. The build copies `libcef.so` and CEF's resource files (`.pak`
files, ICU data, `locales/`) into `build/linux-cef/`, because CEF looks for them
next to the program. That's a few hundred MB, copied once.

Without CEF, `--test-film` stops with "this daemon was built without CEF" and
everything else works as before. CI builds both ways: the usual jobs without
CEF, and `linux-cef` jobs that download Google's prebuilt CEF of the same
version. That one can't decode AAC, but it compiles and links the same, so the
CEF code can't quietly stop building.

`linux-cef` builds our code for debugging. For listening, and for measuring,
use `linux-cef-release` instead (the same commands with that name, and
`./build/linux-cef-release/scratterd`): the same code with the compiler's
optimizations on, which takes about 4% of a CPU core less
([BENCHMARKS.md](BENCHMARKS.md)).

## Building CEF with AAC

Google's prebuilt CEF can't decode AAC, so we build our own with CEF's build
tool, `automate-git.py` (in the CEF repository's tools/automate folder). It
takes about 100 GB of disk and most of a night. The settings go in the
`GN_DEFINES` environment variable (fish syntax here):

```
set -x GN_DEFINES 'is_official_build=true proprietary_codecs=true ffmpeg_branding=Chrome use_sysroot=true symbol_level=0 is_cfi=false use_thin_lto=false chrome_pgo_phase=0'
python3 automate-git.py --download-dir=$HOME/cef-build/download --branch=7871 --x64-build --no-debug-build --minimal-distrib --build-target=cefsimple --no-chromium-history
```

- `proprietary_codecs` and `ffmpeg_branding=Chrome` turn AAC on.
- `is_official_build` builds CEF the way Google and CEF ship it: optimized,
  and without the checks meant for Chromium's own developers. Leaving it off
  cost about 180 MB and 2 points of CPU ([BENCHMARKS.md](BENCHMARKS.md)).
- `use_thin_lto=false`, `is_cfi=false` and `chrome_pgo_phase=0` switch off
  three extras official builds normally add: link-time optimization (needs far
  more RAM to link than a 16 GB machine has), a security check that depends on
  it, and profile-guided optimization (needs profile files a CEF checkout
  doesn't download). `symbol_level=0` leaves out debugging symbols.
- `--build-target=cefsimple` builds CEF's small sample app instead of
  `cefclient`, which needs GTK headers the build's sysroot doesn't have.

To change settings on an existing checkout, add `--no-update --force-config
--force-build --force-distrib` so it rebuilds without downloading again. The
result lands in `chromium/src/cef/binary_distrib/` under the download folder,
as a folder ending in `_linux64_minimal`; point `third_party/cef/linux64` at it
with `ln -s`, then delete `build/linux-cef*` so the new `libcef.so` gets copied
in.

### Our patch to Chromium (Windows)

A Windows build needs one small patch of ours,
`third_party/cef-patches/widevine-cdm-dir.patch`, so Chromium can register the
installed Widevine CDM there ([below](#pointing-cef-at-widevine-without-copying-it)).
It only adds Windows code, so a Linux build can skip it. `automate-git.py`
resets Chromium's files when it updates the checkout, so apply the patch after
that step and before building:

```
python3 automate-git.py <the options above> --no-build --no-distrib
git -C <download folder>/chromium/src apply <repo>/third_party/cef-patches/widevine-cdm-dir.patch
python3 automate-git.py <the options above> --no-update --force-build --force-distrib
```

On Windows, run these from `cmd` with `py -3` in place of `python3`, and set
`GN_DEFINES` without `use_sysroot=true`, which is Linux-only.

## CEF is several programs, not one

Chromium splits a browser into processes so a crash or an attack in one part
can't take the rest down. CEF keeps that:

| Process | What it does here |
| --- | --- |
| browser | The daemon itself. Runs CEF's UI thread and our `PageClient`. |
| renderer | Runs the page: HTML, JavaScript, Shaka Player. |
| GPU | Drawing. We turn the GPU off, and the little software drawing that's left runs on a thread of the daemon instead of in a process of its own (`--in-process-gpu`, about 75 MB saved). |
| audio service | Decodes and mixes the page's sound for the browser process. Also a thread of the daemon, for the same reason. |
| utility: CDM | Runs Google's Widevine library to decrypt the film. |
| zygote | A template process the others are copied from (Linux only, see below). |

Every one of these is started by running a program with `--type=renderer`,
`--type=utility` and so on. By default that program is the browser's own
executable, which would mean the daemon's `main()` has to check "am I really
a CEF subprocess?" before reading its own arguments. Instead we point
`CefSettings::browser_subprocess_path` at a separate, tiny program,
`scratterd-cef-helper`, whose `main()` does nothing but hand control to CEF.

## The "stack smashing detected" crash, and why the helper fixes it

In the #5 experiment two helper processes printed
`*** stack smashing detected ***` when playback stopped. It wasn't our code
writing past an array. It was this:

1. **Stack canaries.** GCC (with Arch's default flags) protects functions by
   putting a secret random number, the "canary", on the stack when a function
   starts, and checking it's still there when the function returns. If a buffer
   overflow had overwritten it, the check fails and glibc kills the program
   with "stack smashing detected".
2. **The zygote.** Starting a fresh Chromium process is slow, so on Linux
   Chromium starts one "zygote" process early and later makes renderers and
   utility processes by `fork()`ing it, which copies the process in an instant.
3. **The catch.** Copies would all share one canary, which makes guessing it
   easier for an attacker. So Chromium gives each forked child a new canary.
   But `main()` was already running when the zygote forked. It saved the old
   canary on its stack. When the child finishes and `main()` returns, the check
   compares the old value with the new one, they differ, and glibc reports
   stack smashing.

The fix is to tell the compiler not to put a canary in `main()`, which is what
CEF's own samples do: `NO_STACK_PROTECTOR int main(...)`. In the experiment,
`main()` was the probe's whole program (it had strings on the stack, which is
what makes GCC add a canary). Now the helper's `main()` is three lines and
carries the attribute. The daemon's own `main()` is never forked by the zygote,
so it doesn't need it.

## The sandbox

The renderer and the CDM run untrusted code (a web page, a closed-source
library), so Chromium locks them in a sandbox: they can't open files, start
programs or make most system calls. Widevine expects to run sandboxed too
(spec 3.1.1), so the daemon turns it on. The experiment ran with it off.

On Linux the sandbox uses **user namespaces**, a kernel feature that lets a
normal user give a process its own empty view of the system. Arch and CachyOS
allow it. If a machine doesn't (Ubuntu 23.10 and later restrict them with
AppArmor), Chromium falls back to `chrome-sandbox`, a helper next to the
daemon that must be owned by root with mode 4755, which we don't set up.

With neither, Chromium doesn't fail politely: it aborts the whole process, and
CEF runs inside the daemon (#144). So before starting CEF the daemon makes the
same choice Chromium would (`check_browser_sandbox()` in
`src/pal/interfaces/browser_files.hpp`), and if the sandbox can't start it
refuses the film or song with `Failed` and says why in its log, while the
tone or whatever was playing goes on. Fix it by allowing user namespaces, by
giving `chrome-sandbox` to root with mode 4755, or by starting the daemon with
`--no-sandbox`; the next load tries again.

CEF can only start once in a process (#138). If it gets as far as starting and
fails anyway (its log says why, for example another daemon using the same
profile folder), every later film or song gets `Failed` until the daemon is
restarted.

## Pointing CEF at Widevine without copying it

We never ship, copy or download the Widevine CDM. On Linux, Chromium looks for
a CDM it didn't come with through a small "hint" file in its profile folder,
`WidevineCdm/latest-component-updated-widevine-cdm`, normally written by its
own updater after downloading Widevine. The daemon writes that file itself:

```json
{"Path": "/usr/lib/chromium/WidevineCdm"}
```

The folder comes from `--widevine-dir`, or else from the first of a short list
of places browsers install it (`src/pal/linux/browser_files.cpp`). Chromium
reads the hint at startup and loads the CDM into the zygote before the sandbox
closes, which is why this has to happen before `CefInitialize()`.

Chromium's updater would also download Widevine and other components on its
own, so the daemon passes `--disable-component-update`. That makes keeping
Widevine current the system package's job: Google revokes old versions, and a
revoked one is refused every license (4.10.2934.0 was, in October 2026).

Windows Chromium ignores the hint file. There it registers Widevine only
through that same updater, which `--disable-component-update` turns off along
with the downloads. So our CEF build carries a patch
(`third_party/cef-patches/widevine-cdm-dir.patch`) that registers the folder
passed as `--widevine-cdm-dir`, the way Linux registers the hinted one, and
the daemon passes that switch on every platform (Linux ignores it). On
Windows the folder is usually the copy Chrome keeps next to its own program,
`Program Files\Google\Chrome\Application\<version>\WidevineCdm`
(`src/pal/win32/browser_files.cpp`). The patch doesn't touch the CDM or how
it checks the program loading it. On Linux, VMP turned out not to matter:
on 2026-12-02 an unsigned CEF (`linux-cef`, Chromium's system CDM) got a
license from Apple's server and played a whole signed-in song. On Windows
Apple's server refuses our unsigned build full songs (`MEDIA_LICENSE`, #127),
so Windows plays through WebView2 instead (#200, spec 3.1.1), and CEF stays
there behind `AM_WITH_CEF` for debugging.

The profile folder is `$XDG_RUNTIME_DIR/scratter/browser` (from the product
name), when that runtime folder is a tmpfs only this user can open, as
systemd-logind makes it, so nothing in it reaches the disk (#266). Otherwise
it's `~/.cache/scratter/browser`, with a warning, and each start deletes the
cookies and storage in its `Default/`. With the profile in memory, a start
deletes the whole profile older builds left in `~/.cache`. Neither delete
runs while that profile's `SingletonLock` names another running daemon, or a
process with files open in the profile; one left by a crash can name an
unrelated process, which doesn't count. The
folder holds cookies, the browser cache (capped at 32 MB), the hint file, and
`cef.log`, Chromium's own log, which is the first place to look when CEF
misbehaves. The player page also keeps MusicKit's `localStorage` and
`sessionStorage` in memory of its own, so the Music-User-Token never reaches
the profile.

That folder is the default daemon's. One run with `--name NAME` has
`browser-NAME` next to it (`src/daemon/cef_host/profile_dir.hpp`, #308), since
Chromium lets only one browser use a profile at a time. Each start of a named
daemon's CEF deletes the cookies and storage the last one left there.

## Serving the page without a web server

DRM only works on a "secure origin". A `file://` page isn't one ("EME use is
not allowed on unique origins", the experiment found), so the experiment ran a
little Python web server on localhost. The daemon does it in-process:
`CefRegisterSchemeHandlerFactory("https", "player.invalid", ...)` tells CEF
"when anyone asks for `https://player.invalid/...`, ask me, not the network".
`PageSchemeHandlerFactory` answers with the page from `test_film_page.hpp`.
`.invalid` is a name reserved so it can never be a real website.

## Threads

Before CEF, the daemon had two threads: the reactor (main) thread and
PipeWire's audio thread. CEF adds its own, and two of them matter here:

- **CEF's UI thread.** CEF normally wants the program's main thread for its
  message loop, but that's the reactor's. `multi_threaded_message_loop = true`
  makes CEF run its loop on a thread of its own. Everything in `PageClient`
  except the audio packets runs there. The reactor thread talks to it with
  `CefPostTask(TID_UI, ...)`: run this function over there.
- **CEF's audio thread.** `OnAudioStreamPacket()` runs about every 10 ms with
  512 frames, and copies them into the ring buffer with
  `AudioPath::write_planar()`. Same rule as the PipeWire callback: no
  allocating, locking or system calls.

So the ring buffer now has a different producer. With the tone, the reactor's
10 ms tick writes into it (`top_up()`). With the film, CEF's audio thread does,
and the tick leaves it alone. The ring buffer has room for exactly one
producer, so the daemon never runs both.

Signals: Chromium normally unblocks Ctrl-C and SIGTERM and installs its own
handlers. That would steal them from the daemon's `signalfd`
(`shutdown_signal.hpp`), so `disable_signal_handlers = true` tells it not to.
That setting only exists on Linux and macOS. On Windows, Chromium always adds a
console handler that ends the process on Ctrl-C, and Windows asks the newest
handler first. So right after starting CEF the daemon calls
`ShutdownSignal::reclaim()`, which puts its own handler back in front.

## Audio: planar to interleaved, at the sink's rate

CEF hands over audio **planar**: one array per channel, `data[0]` all left
samples, `data[1]` all right. The ring buffer and PipeWire use **interleaved**:
L R L R. `write_planar()` interleaves as it copies (a plain loop; the spec's
SIMD version can come later if a benchmark says it matters).

`GetAudioParameters()` asks Chromium for stereo at the sink's sample rate
(48 kHz on most machines) in 512-frame packets, so Chromium resamples the film
once and our resampler only does the small drift corrections it was built for.

One change to `AudioPath::render()` came with this: it now waits until the ring
buffer holds 4096 frames (about 85 ms) before it starts playing, and again
after it runs dry. The tone filled the ring before playback started, so it
never noticed. CEF's audio arrives in real time, about as fast as PipeWire
takes it, so without the wait the ring would sit near empty and every buffer
would be late. Frames that arrive when the ring is full are dropped and counted
in `dropped_frames()`.

Pausing needed one more rule. A page doesn't stop the moment it's told to
pause, and Chromium keeps its audio stream running for a while after, so
sound keeps arriving. At first the daemon kept it for later: on the first hand
test that overflowed the ring buffer (45056 frames dropped), and pressing play
replayed that stale sound, ran dry, cut out, and came back. Now `render()`
throws away whatever reaches the ring buffer while paused or stopped, and on
play waits for ~85 ms of fresh sound before it starts. The cost is skipping
about the last 0.1 s before the pause, which you don't notice. Since #1 the
sound also fades in over 10 ms on play and out over 10 ms on pause, so the jump
doesn't click.

## Play, pause, stop

amctl and the media keys change `AudioPath`'s state as before. With a page
playing, the daemon also calls `BrowserHost::set_state()`, which runs `amPlay()`,
`amPause()` or `amStop()` in the page, so the film stops producing audio
instead of overflowing the ring buffer.

## The Apple Music player page (#4)

Apple Music songs play through a second built-in page, `player_page.hpp`,
served on `player.invalid` like the test film. It loads MusicKit JS v3 and
plays one song at a time by catalog id. The daemon drives it the same way as
the film page: it runs functions in the page with `ExecuteJavaScript`, and the
page answers with `console.log` lines. In WebView2 (#200) it posts the same
lines with `window.chrome.webview.postMessage` instead. This section is the
contract between the two, so the page and the daemon side can be written apart.

`tests/player_page.test.js` holds the page to it without a browser: ctest runs
the page's script under Node with a fake MusicKit, in the orders the daemon's
calls and MusicKit's answers can come in, and checks the `am:` lines it prints.
`tests/seek_pauses.test.js` runs the same script together with the daemon's
playback code, on a made-up clock, and measures the silence after a seek. Both
are left out of the build where CMake finds no Node (18 or newer). What
MusicKit itself does is still for the hand test below.

MusicKit JS loads from Apple's CDN without an integrity hash. Apple serves it
only at the moving v3 address and changes the file in place, so a hash would
break the page on Apple's next update. The daemon keeps the browser to Apple's
own sites instead.

MusicKit's documented names and the ones it uses at runtime have differed
between versions. Where they might, the page listens for both
(`nowPlayingItemDidChange` and `mediaItemDidChange`), and it compares play
states by name, never by number.

`amctl load song ID` and the window send a `LoadTrackReq` with
`source = TrackSource::Catalog` and the catalog id. The daemon acks it at once
(within the 2 s every request gets), then starts the page; what happens next
reaches clients as a `TrackChangedEvent` or a `PlaybackStateEvent`.

### What the page offers

| Function | What it does |
| --- | --- |
| `amConfigure(developerToken)` | Sets up MusicKit with the developer token. Called once after each page load, before anything else, and again on the same page when a new token arrives after `am:error token`. If it fails it prints one `am:error` (`token` when MusicKit won't take the token, `network` when MusicKit JS didn't load). |
| `amLoad(catalogId, load, next)` | Loads the song and starts it in the play state last asked for. `load` is the daemon's number for this request (`Playback::song_load()`), counting from 1 and new for every `amLoad`, the same song's again too; the page's `am:track`, `am:ended` and `am:error` name it. `next` is the song after it in the daemon's play queue (`Playback::next_song_id()`), left out when the next item isn't a song, there is none, or Repeat One is on; see "The next song" below. All three are strings (`"1440833098"`, `"12"`): they can be bigger than a JavaScript number holds exactly. On a page whose `amConfigure()` failed, it answers with that same `am:error` again, naming this load. A page loaded again after its renderer died gets the same `amLoad`, number and all: it's still the load the daemon waits on. |
| `amNext(next)` | The song after the one loaded changed, because the queue was edited or shuffled, or Repeat One was turned on or off: `next` as in `amLoad`, left out when there is none now. |
| `amSimilar(load)` | Asks for songs like the one of `amLoad` number `load`, for autoplay. They come as `am:similar`, or not at all; for any other load it does nothing. See "Similar songs" below. |
| `amStation(id, number)` | Asks for some songs of Apple Music station `id`, for the daemon's queue. They come as `am:station` with that `number`, unless a newer `amStation()` came first. What plays isn't touched. Before `amConfigure` is done it waits for it. See "Stations" below. |
| `amDropStation(number)` | Nobody wants that `amStation()`'s answer any more (a new queue, a sign-out), so its frame goes away and no `am:station` comes. Nothing if it isn't the one being asked for. |
| `amPlay()`, `amPause()`, `amStop()` | As for the film page. MusicKit drops a `play()` or `pause()` within 250 ms of the last one and answers as if it had worked, so one that comes that soon waits until MusicKit takes it, unless another comes first (#787, #788). It also ignores a `pause()` while it's still starting a song, so the page pauses again once the song plays (#798). Or it keeps that `pause()` until the audio is there and pauses then, even after a later `play()`, so the page plays again (#814). |
| `amSeek(seconds)` | Jumps to `seconds` from the start of the song. Where the song has loaded, it moves MusicKit's audio element, which takes effect at once, and tells MusicKit with a `timeupdate` event: in a song's last half second the element also waits for the next song's sound, and MusicKit asks for that song's licence only when the clock moves (#821). Elsewhere, or if no element keeps the song's time, it uses MusicKit's `seekToTime()`, which takes about 250 ms: only that has MusicKit load the new spot, and an element moved there would wait for good (#627). An `amPlay()` before then waits for it, for 5 seconds at most, so the old spot isn't heard (#534). With another song queued, or in a song that was joined to the one before, `seekToTime()` throws away what has loaded and can fail with a playback error, and before a song has played it does nothing, so there the page loads the song again with `setQueue({ song, startTime })` (#652). A stopped song is loaded again too, as MusicKit starts it from 0 wherever it was moved to (#799). A seek to the end of the song (the length in `am:track`, at most 30 seconds for a preview) moves nothing, and the next `amPlay()` prints `am:ended` instead of playing. The page can't leave that to the audio element: with another song queued its `duration` is `Infinity`, so it never ends (#626), and without one the browser would start the song over. |
| `amSetUserToken(token)` | Signs MusicKit in with the saved Music-User-Token, so songs play in full, or out with `""`, so they play as previews. Called after `amConfigure()` on every load, and again when the keyring's sign-in changes. The keyring decides; MusicKit's own copy lives only in the page's in-memory storage (#266). MusicKit keeps playing a song it has already loaded as it was, so after a sign-in the daemon loads a preview again from the start, in the same play state, to play it in full (`Playback::on_signed_in`, #163), and after a sign-out it stops active full-song playback instead of letting it play on (`Playback::on_signed_out`, #263); an `amLoad` waits for a sign-out to finish. A sign-out whose `unauthorize()` fails, or hasn't finished in 5 seconds, drops MusicKit's token instead, so songs still play as previews (#242) and `am:ready`, loads and sign-ins don't wait forever (#243). Given the token the page just sent as `am:token`, it does nothing. |

Volume isn't here: the daemon sets it in its own audio path, after the page.

The daemon sends `amLoad()` and then the play state (`amPlay()` and the
others) straight after it, without waiting. So while a song is still loading,
`amPlay()` and `amPause()` only note what's wanted: playing the old queue then
would replay the song before for a moment.

#### The next song (#329)

Looking a song up (`setQueue({ song })`) takes about 200 ms the first time,
and starting it from there about 600 ms more before its first sound. So once a
song is heard, the page adds `next` to MusicKit's queue after it
(`playLater`). An `amLoad` of that song then plays it from MusicKit's queue
(`changeToMediaAtIndex`), which on the CEF build brought the median first
sound after Next from 905 ms to 532 ms (16 Nexts each, to songs not played
before). The daemon's queue still decides what plays, and MusicKit's only
ever holds the songs the daemon named, in order:

- An `amLoad` of any other song, a change that fails, an item MusicKit says it
  can't play or moves past, and an `amLoad` after `amSetUserToken()` or
  `amConfigure()` load the song with `setQueue` as before, which also starts
  MusicKit's queue over, as does a queue that has reached 100 songs.
- `amNext()` with another song takes the one queued before out of MusicKit's
  queue (`queue.remove`) and adds the new one; MusicKit then swaps the audio it
  had joined on. With no song, `queue.remove` would leave that audio, so the
  queued song stays until 4 seconds before the end, and `clearQueue()` then
  takes it out with its audio (#706). It's still `queue.remove` in a song's last
  4 seconds, and while MusicKit loads the queued song: up to 0.7 s of the
  removed song can be heard, or this one's end is cut.
- MusicKit can miss the licence of a song queued in the last 15 seconds, and
  waits for it at the end of this one. If the next song's first part has
  loaded, the page then says `am:ended`, and that song's `amLoad` starts it
  (#815). If it has not, MusicKit continues when the part arrives.
- A `playLater` that fails is only logged; the song's own `amLoad` reports
  the error.
- `changeToMediaAtIndex` plays the song at once, so a song that should stay
  paused loads with `setQueue` instead. If a pause, stop or seek only comes
  while MusicKit changes to it, the page loads it again with `setQueue`, from
  its start or the seek's spot: `seekToTime()` can do nothing before a song has
  been heard, or leave MusicKit silent for good (#711).
- `setQueue` doesn't end the start of a song that isn't ready yet, and MusicKit
  plays whichever song is ready last. If that's the one before, the page loads
  the right one again, once per `amLoad` (#813).
- Signed in, MusicKit plays the queued song by itself when one ends. The page
  says `am:ended` all the same, once, and also when MusicKit moved on to
  another item without the ended state (a seamless transition). When that's
  the song the daemon last named as `next`, the daemon doesn't stop its audio
  as a switch does (`Playback::play_on_into()`), and the `amLoad` finds the
  song already playing and leaves it alone, so nothing is cut off or started
  twice (#652). If MusicKit is on it but paused, stopped or at an end, or gave
  an error since, the page starts it as for a Next.
- `playLater` waits until the song before it is heard. MusicKit prepares the
  next song as soon as it's queued, and only once. If the song before it has
  a buffer by then, the next one's audio goes right behind it in the same
  buffer and there's no gap at all; if not, the next one starts from scratch
  at the end, after about 400 ms of silence (#652).

#### Similar songs (#469)

Autoplay adds songs like the last one before the queue runs out. Only
MusicKit's own autoplay finds such songs, and it puts them in MusicKit's
queue, where they'd play whatever the daemon's queue says. So the page only
borrows it:

- `Playback::tick()` calls `amSimilar()` once for each load, as soon as the
  last song in the queue plays in full (signed in, repeat off). The next song
  has to be there well before this one ends to follow it without a gap. If the
  user queues a song before the answer, it's dropped, and asked for again if
  that song goes.
- Once the song is heard, the page turns `autoplayEnabled` on, reads which
  songs were added, and turns it off again at once, which takes them out. It
  names them in `am:similar`.
- `Playback::add_similar()` puts them in the daemon's queue, marked
  `AddedBy::Autoplay`, without the ones that are in the queue already. If all
  of them are, it adds them again, except the song that plays. The first one
  reaches the page as `amNext()`, like any next song.
- An answer still on its way when autoplay goes off, because another song
  loaded or the user queued one, puts its songs in MusicKit's queue all the
  same. The page takes those out too, without naming them.

#### Stations (#484)

Only MusicKit can say which songs a station plays, and only by making the
station its queue, which would throw out the song that plays. So the page asks
a second MusicKit, in a hidden frame that's there only while it asks:

- The frame has storage in memory like the page's, but its own, and gets the
  same developer token and Music-User-Token. It never plays anything.
- `setQueue({ station, startPlaying: false })` gives two songs or so, and others
  each time, so it's called up to three times, or until there are 50. A live
  station has no songs.
- A sign-out ends it with none, and a new developer token starts it over.
- A developer token that ran out isn't tried, and when Apple refuses it the page says
  `am:error - token` before the empty `am:station`, so the daemon reads a new one.
- `Playback::take_station()` replaces the queue with the first ones, marked
  `AddedBy::Station`. After that `Playback::tick()` asks for more whenever fewer
  than three songs are left while a song plays. A station that had none is asked again when
  the next song loads.
- `PageSession` keeps the question until the page answers, so a page that goes
  away meanwhile is asked again once it's back.

### What the page prints back

Lines starting with `am:` are for the daemon, one event each, with the word
after `am:` saying which. Any other line is only logged, as today.

| Line | When |
| --- | --- |
| `am:ready` | MusicKit took the token and can load songs. |
| `am:track LOAD {"id":"…","title":"…","artist":"…","album":"…","artwork_url":"…","duration_ms":N,"preview":B}` | A song has loaded, the one amLoad number `LOAD` asked for. `id` is the catalog id passed to `amLoad`, even if Apple plays it under another. `artwork_url` has its `{w}` and `{h}` filled in. `preview` is `true` when only Apple's 30-second preview plays, because no one has signed in with an Apple ID yet. A preview's length can arrive late, often only once it plays, so its `am:track` can come twice: first with the whole song's `duration_ms`, then with the preview's. The daemon turns each into the `TrackChangedEvent`, unless `LOAD` isn't the load it waits on (#204). `LOAD` is never `-`. |
| `am:state playing`, `paused`, `stopped`, `buffering` | MusicKit's play state changed. |
| `am:ended LOAD` | The song amLoad number `LOAD` loaded played to its end. |
| `am:similar LOAD ID ID...` | The songs MusicKit would play after the one of `LOAD`: 1 to 50 catalog ids with a space between. The daemon ignores it unless `LOAD` is the song that plays, nothing comes after it, and autoplay is still on with repeat off. |
| `am:station NUMBER ID ID...` | Songs of the station `amStation()` number `NUMBER` asked for: up to 50 catalog ids with a space between, or none if the station has none to give or didn't answer in 15 seconds. The daemon ignores it unless `NUMBER` is the newest. |
| `am:error LOAD KIND text` | Something failed. `LOAD` is the number of the `amLoad` it's about, or `-` when it's about none (an `amConfigure` that failed with no `amLoad` waiting for it, or a developer token that Apple refused, or that ran out, for a station). `KIND` is one word: `token` (Apple refused the developer token, or it ran out; MusicKit's error for a refused load doesn't say so, so before an `other` or a `license`, or when MusicKit says it started a song and is silent, or stops one by itself (#767), the page asks Apple itself, for 5 seconds at most, and once the token's end time has passed it loads no song with it), `not-found` (no such song), `not-playable` (the song exists but can't play here, for example in this country), `network` (also when a MusicKit call the load waits for hasn't answered in 15 seconds, #425, when a song that should play hasn't for 15 seconds, when a request for the licence or a part of the song got no answer, and when the page can't reach Apple to ask about an unclear error, #810, or which token it refused, #828), `license` (Apple refused the Widevine license, which is the VMP question in spec 3.1.1), `sign-in` (MusicKit's error can be about either token, or it dropped the Music-User-Token and went silent, and Apple takes the developer token when the page asks; likely the user's sign-in, though a lapsed subscription looks the same, so nothing is signed out, #300), `too-many-requests` (Apple answered 429 less than 5 seconds before; MusicKit's errors don't say so, so the page looks at every answer MusicKit gets, #825), or `other`. `text` is MusicKit's own message, for the log. |
| `am:token TOKEN` | MusicKit renewed the Music-User-Token by itself (#300): `TOKEN` is the new one. The page compares after MusicKit's `userTokenDidChange` and each play state change, and says it once for each new token, only when MusicKit already had the daemon's latest. The daemon keeps it in the keyring and hands it back with `amSetUserToken()`; it's ignored unless someone is signed in with no sign-out on its way. |

The JSON after `am:track LOAD` is a single line. The page never prints the
developer token in any line, and the Music-User-Token only as `am:token`. That
line is never logged, and the daemon wipes it once it has read it
(`PageSession::page_line()`).

The daemon reads these lines with `parse_page_event()`
(`src/daemon/cef_host/page_events.hpp`). It refuses a line that isn't exactly
right, whole: an `am:track` without its load number, or with a missing or
repeated field, a catalog id that isn't a string of digits, or a duration
over a day. Fields it doesn't
know are skipped, so the page can send more later, but they still have to be
valid JSON. A cover art link is kept only if it's `https://` to Apple's covers
under `mzstatic.com`, with no spaces or control characters in it. The text
fields (`am:error`'s text, and the title, artist and album) go to the log,
MPRIS, SMTC and the window, so `printable_text()` cleans them: control
characters, C1 ones included, and bytes that aren't valid UTF-8 become `?`,
and a cut never splits a character.

### How the daemon drives it

- **Warming up (#390).** When a window (am-ui) first connects, the daemon
  starts the browser on the player page ahead of the first song, once per run
  (`src/daemon/browser_warm_up.hpp`). As it loads, the page asks for Widevine
  with MusicKit's configuration and makes MediaKeys, which it keeps
  (`warmUp` in `player_page.hpp`): that starts the CDM process, whose first
  start can take seconds of CPU, before any song. It sends no license request
  and doesn't configure MusicKit; the developer token is still read at the
  first song. Its outcome is a `widevine warm-up` log line. A daemon no window
  has connected to starts the browser at the first song, as below, and so does
  one whose warm-up failed.
- **Starting.** The first song starts CEF on the player page, unless it's up
  already; a film open by
  then makes the browser go from the film page to `player.invalid/player.html`
  (`PageClient::go_to()`) as soon as the switch is done, before the token is
  read, so the film can't play on meanwhile and the page loads in parallel. Going back to a film goes back the same way. Both
  pages are on `player.invalid`, so Chromium can keep the renderer it has; the
  films themselves never navigate, because a new renderer is what windowless
  CEF on Windows failed to set up.
- **The token.** The first song reads the developer token from the keyring on
  a thread of its own (`src/daemon/token_reader.hpp`), since a locked keyring
  asks for a password first and the daemon has audio and clients to keep
  going meanwhile. It's checked (an expired one is a log line, not a request
  to Apple), handed to `BrowserHost::set_developer_token()`, and the daemon's copy
  wiped (`net::wipe_secret()`). The host keeps one copy, to run
  `amConfigure()` again whenever the page loads (after a renderer crash, or
  coming back from a film), and wipes it on shutdown, or after
  `am:error token`, so the next song reads the keyring again. A token that
  arrives while a song-to-song switch fades out is kept for the new song, so
  a locked keyring doesn't ask for its password twice.
  In a build that downloads its tokens (`AM_TOKEN_URL`), a newer one waits for a
  song that has to be loaded anyway, once the page's token has 4 days or less
  left: the page is loaded again and configured with it before `amLoad()`. On the
  token's last day the page isn't told the next song, so that song is loaded, after
  a short gap (`src/daemon/token_swap.hpp`). With no usable token in the keyring, a
  song or a sign-in waits for a download first. Clients hear why a song isn't
  playing in a `PlaybackProblemEvent`, which `amctl watch` prints.
- **Starting before CEF is up.** A song asked for before CEF's context is
  ready picks the page the browser is created on, so it isn't lost behind the
  film the daemon started with.
- **Events.** `PageClient::OnConsoleMessage` parses each `am:` line and wakes
  the daemon's reactor. The daemon takes them with `BrowserHost::take_page_events()`
  after every pass of its event loop, not in the reactor's wake callback,
  which `ShutdownSignal` owns on Windows:
  - `am:track` for the load now playing becomes its title, artist, album, cover
    and length, for the media widget and a `TrackChangedEvent`. Before it
    arrives a song is only its catalog id, with length 0, so it can't be
    seeked yet. A preview's length is never more than 30 seconds, whatever
    `duration_ms` says, so a seek can't go past what the page can play
    (`song_length()` in `src/daemon/song_info.hpp`). A song doesn't loop the
    way the films do: its position stays at the end until `am:ended`. If that
    never comes (MusicKit can swallow the end state, #179), a song whose
    position has stood still in its last `kEndOfSongMargin` (half a second),
    Playing, for `kEndOfSongGrace` (3 seconds) is treated as ended:
    `Playback::tick()` does what `am:ended` does. A pause, seek or
    switch starts the wait over, and a late `am:ended` for that load is
    ignored.
  - `am:ended` moves the daemon's play queue on (#129, `play_queue.hpp`): the
    next item loads, in the play state the daemon had. So do `am:error
    not-found` and `am:error not-playable`, which skip the song, as Apple Music
    does. A song's first `am:error network` or `am:error token` loads the page
    again and asks for the song once more (#373, #765), after a refused
    token only if the keyring has a different one. After a second `network`
    error playback stops too, but the daemon loads the page and the song again
    every `kReconnectEvery` (10 seconds) for up to `kReconnectLimit` (5 minutes),
    with the page told to stop, and plays on from the same spot at the first
    `am:track` (#810). A request for the licence or a part of the song that got
    no answer counts as `network`, a refused licence doesn't. A song loaded with
    the page told to stop sends `am:track` only once Apple has answered, as its
    details can come from the browser's cache. After the last item, and on
    any other `am:error` (which would fail for every song after it too),
    playback stops: clients see a
    `PlaybackStateEvent` with Stopped, and the queue stays. Whatever loads
    next plays, though, a song, the tone or a film: a Stopped the song came
    to by itself doesn't carry over the way one someone asked for does. None
    of this changes the page's side: moving on is an `amLoad()` like any
    other, after the same switch as a `LoadTrackReq`. Play after such a stop
    asks the page for the song again, reading the keyring again first if the
    token was what failed, so Playing never shows over silence.
  - A page can also get stuck (#425). MusicKit's `stop()`, `setQueue()` and
    `changeToMediaAtIndex()` wait for the last song to have started, so if one
    start never finishes, every later song hangs too, and only loading the
    page again ends that. The page therefore makes one of these calls at a
    time, and one that takes 15 seconds (`limited()` in `player_page.hpp`)
    fails the load waiting for it with `am:error LOAD network`. Skipping on
    doesn't start that time over. A page that has hung can't say so: after
    `kPageSilence` (30 seconds) without any `am:` line while a song it was
    sent hasn't loaded, `Playback::tick()` does the same by itself. Waiting
    for the developer token doesn't count.
  - The events waiting when a switch starts are dropped, and the ones that
    arrive during it are ignored: an `am:ended` from the old song mustn't
    stop the new one. `am:error token` is the exception: the token is
    forgotten even then, since it's refused for every song. After a switch,
    `am:track`, `am:ended` and `am:error` count only when they name the
    `amLoad` the daemon is waiting on (#139, #204); one for an earlier load,
    or an error for none, is ignored, again except that `token` still
    forgets the token. A catalog id couldn't do this: it can't tell two
    loads of the same song apart (a queue with one song twice in a row, Play
    after the song stopped by itself, or a sign-in loading it again in full),
    so a late error from the first could stop or skip the second, and a
    preview's late second `am:track` could set the second's length.
    `Playback::judge()` does the matching, and `tests/test_playback.cpp`
    covers each of those orders.
  - `am:ready` and `am:state` are only logged: what clients see is the
    daemon's own play state, which the page follows.

### Which sites the browser may load

The page runs MusicKit JS, code Apple serves, with the developer token in
reach. So the browser loads only what `is_allowed_url()`
(`src/daemon/cef_host/page_policy.hpp`) allows for the page on show. Both
pages get `player.invalid`. The player page also gets anything under
`apple.com` and `mzstatic.com`; the test films get only the three hosts they
use (`cdn.jsdelivr.net`, `storage.googleapis.com` and
`proxy.uat.widevine.com`). Anyone can publish on the first two of those, so
they're never on the player page's list: a script there could otherwise hand
the token over in an address. "On show" is what CEF's `OnLoadStart` last said
for the main frame, not the frame's address, which the page could change with
`history.pushState()`. Chromium can send the film page's first requests before
`OnLoadStart` runs, so while the daemon is switching to a film, the film
page's one outside script (Shaka Player, at the exact address the page names,
pinned by its hash) waits for it, without a referrer, and is dropped if another
page comes instead. Any other request for a film host then is refused.
It's https only, on the usual port, plus
`data:` and `blob:`, which never leave the browser. One address of Apple's is refused while
the page has the user's sign-in: `webPlayerLogout`, with which MusicKit signs
the user out at Apple by itself after a refused song, also when only the
developer token was refused (#767). Sign out in the window still asks for it. Popups (`window.open()`,
`target="_blank"`) are refused outright. What the page logs goes through
`loggable()`, and a refused address is logged as its origin only
(`src/daemon/cef_host/page_log.hpp`), so neither a terminal escape nor a
token in a query reaches the log.

## When the renderer dies

The page runs in its own renderer process, and that process can end without
the daemon asking: it crashes, runs out of memory, or someone kills it. The
browser object in the daemon survives with nothing in it, so the audio just
stops. On Windows this happened 47 seconds into every test film while the
helper was linked with `/CETCOMPAT` (V8 and the CPU's shadow stack don't
agree; the root `CMakeLists.txt` opts the helper out).

CEF tells the browser process through
`CefRequestHandler::OnRenderProcessTerminated`, on the UI thread. `PageClient`
logs why ("the page's renderer crashed (code -1, RESULT_CODE_KILLED)") and
calls `Reload()` a moment later, which starts a new renderer (#60). Two things
make that work:

- **The page remembers where the film was.** It writes `film.currentTime` to
  `sessionStorage` once a second. Session storage belongs to the tab and lives
  in the browser process, so it outlives the renderer, and a reloaded page
  starts the film there and logs "carrying on from 24.0 s". A new daemon is a
  new session, so a fresh start begins at 0.
- **It backs off.** The first reload waits 1 second. If the page dies again
  within a minute of loading, the wait doubles: 2, 4, 8 seconds, up to a
  minute. A renderer that crashes the moment it loads would otherwise be
  restarted as fast as it can die.

The audio comes back by itself: CEF's audio handler picks up the new
renderer's stream without a second `OnAudioStreamStarted`. To try it, run
`--test-film`, then kill the renderer (`taskkill /F` on the helper whose
command line has `--type=renderer`, or `kill -9` on Linux) and watch the log
and `amctl status --json`'s `ring_buffer_fill`.

## Shutting down

`~BrowserHost()` asks CEF's UI thread to close the browser, waits up to 5 seconds
for `OnBeforeClose()`, then calls `CefShutdown()` from the reactor thread (CEF
must be shut down from the thread that started it). The daemon does this right
after the media keys go away and before the audio sink stops, so nothing
writes into the ring buffer once it's being freed.

## Hand test

On the machine with the AAC build, open a terminal:

```sh
git fetch origin
git switch --detach origin/main
cmake --preset linux-cef
cmake --build --preset linux-cef
./build/linux-cef/scratterd --test-film
```

Expect "using the Widevine CDM in ...", "CEF ... started (sandbox on)", then
"page: playing the Widevine test film, audio mp4a.40.2", and the film's
soundtrack from your speakers about a second later. Then, in a second terminal
window:

```sh
./build/linux-cef/amctl pause
./build/linux-cef/amctl play
./build/linux-cef/amctl volume 30
./build/linux-cef/amctl status
./build/linux-cef/amctl load clear-film    # the same film without encryption
./build/linux-cef/amctl load tone          # the 440 Hz tone; the page stops
./build/linux-cef/amctl load widevine-film # back to the Widevine film, from the start
```

Back in the first window, Ctrl-C should end with "stopped cleanly" and no
"stack smashing detected" anywhere above it.

An Apple Music song, with a developer token saved (`amapi token import`,
docs/SETUP.md):

```sh
./build/linux-cef/amctl load song 617154366 # "Get Lucky", Daft Punk
./build/linux-cef/amctl status              # position runs, "of 0:30" for a preview
./build/linux-cef/amctl seek 0:20
./build/linux-cef/amctl load clear-film     # back to the film page
```

Expect "reading the developer token from the keyring", `page: am:ready`,
`page: am:track 1 {...}`, then "playing "Get Lucky" by Daft Punk, ... (a
30-second preview: nobody has signed in with an Apple ID yet)", and the
preview from your speakers. When it ends, `page: am:ended 1` and the daemon
stops, or plays the next song if there's one in the queue (`amctl queue song
ID ID...`).

The film used to be Shaka's "Angel One" demo, licensed through
`cwip-shaka-proxy.appspot.com`; now it's "Tears of Steel" through Widevine's own
test server, the stream Android's ExoPlayer tests against. Both films start
with a few seconds that aren't encrypted, so if you hear 3 to 10 seconds and
then silence, the license was refused and nothing was decrypted. Look for
`page: the license server answered` in the output: until 2026-10-18 that was
`DRM_DEVICE_CERTIFICATE_REVOKED`, because the installed Widevine was too old
(issue #21). The page logs each
license request and what's in it (`page: license request: ...`), each license
that arrives (`page: license answer: ...`) and, if the film stops after an
error, loads it again from the same spot ("page: reloading the film").

`scratterd --clear-film` plays Google's unencrypted copy of the same film, to
test everything but Widevine.

