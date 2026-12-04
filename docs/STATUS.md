# Status

What's built so far, moved here from `CLAUDE.md` so the rules there stay short.
The pinned roadmap issue (#6) on GitHub tracks what's next. Paths are relative to the
repo root.

Phase 1, Linux phase 2 and the daemon skeleton are done. `scratterd` (built as
`<AM_APP_NAME>d`, see `src/daemon/main_daemon.cpp`) runs: it starts stopped, and
plays a 440 Hz tone (from the start with `scratterd --tone`, #166, or on `amctl play`)
through ring buffer, drift controller and PipeWire, answers Hello, Ping, Play, Pause,
Stop, SetVolume, LoadTrack, Seek, Next, Previous, the queue requests and AuthEscalation over the IPC socket, publishes telemetry in shared memory, and
quits cleanly on Ctrl-C or SIGTERM. `amctl` (`tools/amctl/`) is a command-line
remote for it: `amctl pause`, `amctl volume 30`, `amctl load clear-film`, `amctl seek 1:23`, `amctl watch`,
`amctl status --json`, `amctl queue song ID ID...`, `amctl next`.
The daemon keeps a play queue (`src/daemon/play_queue.hpp`, #129): a song that ends
plays the next one, and Next and Previous (from amctl or the media keys) move through it.
What plays, the queue and the switches and seeks between items live in `Playback`
(`src/daemon/playback.hpp`, #143), which `tests/test_playback.cpp` drives without a daemon.
amctl can send every request the daemon handles, and `tests/test_daemon.cpp` fails if
the daemon learns one amctl lacks (`coverage()` in `tools/amctl/amctl_args.hpp`).
At startup the daemon reads the Apple ID sign-in (the Music-User-Token, #127) from the
keyring (`src/daemon/user_token.hpp`) and tells clients where it stands (AuthStatusEvent);
`amctl auth` and the window's sign-in chip show it and can sign out; a sign-out the
keyring refuses comes back as a problem (`AuthProblem`), and `amctl auth sign-out`
exits 1. With CEF, `amctl auth sign-in` (or the chip) has the player page open Apple's
sign-in in a window, the one the daemon ever shows, and saves the token it hands back
in the keyring; the player page gets it on every load after that (#127).
On Linux the daemon also shows up in the desktop's media widget over MPRIS, so the
media keys and `playerctl play-pause` pause it too, and clicking the player there
brings the window forward or starts it (#41). `cmake --install` puts in a launcher
entry and icon (`packaging/linux/`), or on Windows a Start Menu shortcut (`packaging/windows/`, #97). Built with CEF (the `linux-cef`
preset, off by default because CEF only exists where someone built it),
`scratterd --test-film` plays Google's Widevine test film through a headless
CEF from the start (`src/daemon/cef_host/`, issue #76), and `amctl load` switches
between the tone and the two films while it runs, starting CEF the first time (#38). The films
can be seeked in from amctl, the window's position bar and MPRIS (#39); the tone has no
length, except with `--tone-length`, which the tests use. `tests/test_daemon.cpp` starts the daemon
(with `--tone`, except where it checks the quiet start) and drives it, directly, through amctl and over MPRIS. `tools/relaunch/relaunch.py` is the
phase 5 gate: it opens and closes `am-ui` 50 times while the daemon plays and fails
if the sound skipped (#43), or if the window's own start-up or its connect to the
daemon went over budget (#89).

What's real so far: everything in `src/common/`, every
interface in `src/pal/interfaces/`, the Linux reactor, IPC
socket, shared memory, PipeWire sink, ALSA sink (the fallback when PipeWire is missing, and exclusive with `scratterd --exclusive`), keyring vault, MPRIS media controls and signal handling in
`src/pal/linux/`, their Windows counterparts in `src/pal/win32/` (IOCP reactor, named
pipe, file mapping, WASAPI sink (shared, and exclusive with `scratterd --exclusive`), DPAPI vault, SMTC media controls, console Ctrl-C) plus the Windows CEF host
(a CEF built with `third_party/cef-patches/widevine-cdm-dir.patch`, issue #8), and the
drift controller and resampler in `src/daemon/audio_engine/`.
Apple Music (#4) plays Apple's 30-second previews. `amctl load song ID` makes
the daemon read the developer token from the keyring, take the browser to the player page
(`src/daemon/cef_host/player_page.hpp`) and act on the `am:` lines it prints back
(`page_events.hpp`), with the browser kept to Apple's sites (`page_policy.hpp`); see
`docs/CEF.md`. The page plays songs through MusicKit JS v3, in full once someone has
signed in with an Apple ID (#127), and a sign-in or sign-out loads the current song again to match (#163). Still stubs: most of `am-ui`. It opens its window (SDL3 + Dear ImGui, drawn through
`SDL_Renderer`, so no platform code; issue #35), and its connection to the daemon is
real: `am_client_core` (`src/client/daemon_link.hpp`, `ui_state.hpp`) connects on its own
thread, sends commands, follows the state, reconnects, and reads the telemetry page. The
window shows it: a now-playing view with play/pause, stop and volume (#37), a spectrum strip the daemon fills from what it plays (#40), a library view of playlists that shows made-up sample data until the MusicKit key exists (`src/client/sample_library.hpp`), and a search pane in it that searches the Apple Music catalog with the saved developer token and asks the daemon for a song by its catalog id when it's clicked (`src/client/catalog_search.hpp`, #128). It configures,
builds and passes its tests on Linux and Windows. `src/net/http_client.hpp` is the HTTP
client for the Apple Music API (#104): libcurl on a thread of its own, tested against a
local server. `src/net/catalog_parser.hpp` (#105) turns Apple Music catalog
responses (songs, albums, playlists, search) into plain structs in the arena
(`src/common/arena_allocator.hpp`) with simdjson; it's tested and fuzzed against
hand-written samples in `tests/data/catalog/`. The developer token that every Apple Music API call needs is
read and checked by `src/net/developer_token.hpp` (a signed JWT; the MusicKit key itself never
enters our programs), and `amapi` (`tools/amapi/`) saves it in the keyring and runs a real
catalog search with it (`src/net/music_api.hpp`, then the catalog parser), the first caller
before the library views; see `docs/SETUP.md`. Catch2, SDL3, Dear ImGui and simdjson (via `FetchContent`, pinned by commit), libcurl
(`pkg-config` on Linux, `FetchContent` pinned to a release with Schannel and nghttp2 on Windows) and,
on Linux, PipeWire, ALSA (alsa-lib), libsecret and libsystemd's sd-bus (system packages via `pkg-config`), plus FreeType
for am-ui's text when `pkg-config` finds it, are the only
third-party dependencies wired into CMake so far. SDL3 needs the X11 and Wayland
development files to build its Linux video drivers (`docs/SETUP.md`).
