# Development setup

Today the build needs a compiler, CMake, Ninja and git, plus the PipeWire and
libsecret development files on Linux, and the X11 and Wayland ones for the app
window. The first configure downloads Catch2 (the test framework), SDL3 and Dear
ImGui, so it needs internet, and building SDL3 adds about two minutes to the first
build. The libraries listed under
"Later" aren't wired into CMake yet; they're what the spec calls for, so install them
when you start on the matching module. System libraries come through `pkg-config`
and small source libraries through `FetchContent` (decided on the roadmap, #6).

After cloning, turn on the commit hook once. It refuses a commit message with AI
attribution, which CI would otherwise only find after the push. It needs Python 3:

```sh
git config core.hooksPath .githooks
```

## Arch Linux

Needed now:

```sh
sudo pacman -S --needed base-devel git cmake ninja clang pipewire alsa-lib libsecret systemd-libs curl
sudo pacman -S --needed libx11 libxext libxrandr libxcursor libxi libxss libxtst libxkbcommon wayland wayland-protocols mesa libdecor freetype2 libjpeg-turbo libpng
```

The second line is for the app window (`am-ui`): SDL3 is built from source with
the rest of the project and looks for these to build its X11 and Wayland drivers.
Arch packages include their headers, so there are no separate `-dev` packages.
`libdecor` draws the title bar on Wayland desktops that leave that to the app
(GNOME); without it the window has no title bar there. `freetype2` draws the
window's text with hinting, so small letters stay sharp; without it am-ui still
builds and falls back to ImGui's own, softer rasterizer. `libjpeg-turbo` and
`libpng` decode the album covers (SDL_image, also built from source, uses them
and no decoder of its own); the build stops without them. On Ubuntu the
equivalent is `libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev
libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols
libegl-dev libgl-dev libdecor-0-dev libfreetype-dev libjpeg-dev libpng-dev`.

Optional: `nodejs` (18 or newer; the same package name on Ubuntu, and from
nodejs.org on Windows) lets ctest run the Apple Music player page's script with
a fake MusicKit (`player_page_js`, `tests/player_page.test.js`). Without it, or
with an older Node, configure says so and leaves that one test out. GitHub's CI
runners have it.

`pipewire` ships the headers and the `libpipewire-0.3` pkg-config file the audio sink
builds against, `alsa-lib` provides the ALSA fallback and direct `hw:` exclusive sink,
`libsecret` does the same for the login-keyring vault, and
`systemd-libs` (already installed on any systemd Arch) for sd-bus, which the
media keys and rtkit priority elevation use (`pkgconf` comes with `base-devel`). `curl` brings libcurl for the
HTTP client in `src/net/`. On Ubuntu, which CI uses, the equivalent is
`pkg-config libpipewire-0.3-dev libasound2-dev libsecret-1-dev libsystemd-dev libcurl4-openssl-dev`. The
vault tests also need a keyring daemon running (GNOME Keyring or KWallet, which
your desktop normally starts); without one they skip. The media keys tests need a
D-Bus session bus, which every desktop login has; without one they skip.

Later, by module:

| Module | Packages |
| --- | --- |
| Real-time thread priority (runtime daemon) | `rtkit` |
| Tooling | `lldb` (debugger), `playerctl` (testing MPRIS) |

SDL3 and Dear ImGui aren't installed from pacman: CMake fetches them (versions in
`cmake/Dependencies.cmake`). Playing songs needs QtWebEngine too, see
[below](#playing-songs-on-linux).

Build:

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

To see the window without a desktop, or let a script click through it,
`tools/try_window/try_window.py` opens it on a hidden screen and saves screenshots:

```sh
sudo pacman -S --needed xorg-server-xvfb xdotool imagemagick
tools/try_window/try_window.py "key space" "shot paused"
```

On Ubuntu the packages are `xvfb xdotool imagemagick`. ctest runs it too when they're
installed.

To use it like a normal desktop app (launcher entry, taskbar icon, clicking
the player in the media widget opens the window), install it into your home
folder:

```sh
cmake --install build/linux-debug --prefix ~/.local
```

That puts `scratterd`, `am-ui` and `amctl` in `~/.local/bin`, `scratter.desktop` in
`~/.local/share/applications` and the icon under `~/.local/share/icons/hicolor`
(`packaging/linux/`). Delete those to uninstall.

On Arch, `packaging/linux/PKGBUILD` makes a package instead, with playback through the
system's QtWebEngine. It builds the release tag that `pkgver` stands for (`0.1.0` is `v0.1.0`,
`0.1.0beta1` is `v0.1.0-beta.1`), so it works once that tag is on GitHub. Whole songs also need
Widevine, from `chromium-widevine` in the AUR; without it only previews play. Run it from a copy,
since makepkg writes its files next to it:

```sh
mkdir -p build/arch && cp packaging/linux/PKGBUILD build/arch/ && cd build/arch
makepkg -si
```

To try the package before there's a tag, `packaging/linux/check-package.sh` builds it from your
last commit, runs the Qt player's tests, and installs, opens and removes it, all in Docker
containers (about 5 minutes). A package that passes is left in `build/`. The "Arch package" job
on GitHub does the same when a pull request changes the package, the build or the Qt player, and
for the package in a release.

Swap `linux-debug` for `linux-asan` (AddressSanitizer + UBSan) or `linux-tsan`
(ThreadSanitizer) to run the same tests under a sanitizer. `linux-fuzz` also
builds the libFuzzer targets; it needs `clang` and its sanitizer runtimes
(`compiler-rt` on Arch). The preset uses plain `clang++`. On Ubuntu 24.04 that's
clang 18, which can't compile `std::expected`, so add
`-DCMAKE_CXX_COMPILER=clang++-20 -DCMAKE_C_COMPILER=clang-20` to the configure step
there (CI does). Set the C compiler too whenever you pick a C++ one: SDL3 is C, and
under a sanitizer its code and ours must come from the same compiler.

## Playing songs on Linux

`AM_WITH_QTWEBENGINE` builds the daemon on the system's QtWebEngine (6.8 or newer, #426).
It's off by default, and without it the daemon only plays its test tone. It uses the system's FFmpeg for AAC and the Widevine already installed on
the system; without Widevine only previews play. Keep Widevine
updated: Google revokes old versions every few months, and a revoked one gets no
licenses. On Arch:

```sh
sudo pacman -S --needed qt6-webengine
cmake --preset linux-release -B build/qt -DAM_WITH_QTWEBENGINE=ON
cmake --build build/qt
build/qt/scratterd
```

`AM_WITH_NATIVE_PLAYER` is a player of the daemon's own, without a browser (#187). It's
unfinished ([PLAYER.md](PLAYER.md) says what it can't do yet), and needs the same installed
Widevine. It needs the system's FFmpeg
libraries (Arch: `ffmpeg`; Ubuntu: `libavformat-dev libavcodec-dev libavutil-dev
libswresample-dev`), and its first configure downloads the header for the Widevine interface,
never Widevine itself. It can't be on together with `AM_WITH_QTWEBENGINE`.
`amapi licence <song id>` tries every step up to the song's licence and says how each one went.

```sh
cmake --preset linux-debug -B build/native -DAM_WITH_NATIVE_PLAYER=ON
cmake --build build/native
```

## The Apple Music developer token

Anything that talks to the Apple Music API needs a developer token: a long
line of text starting with `eyJ`, signed from the project's MusicKit key and
good for up to six months. Whoever holds the key signs one with
`tools/musickit_token/musickit_token.py` and passes it on privately. The key (the `.p8` file) never goes into Scratter, the keyring or
the repo, and nor does the token (`.gitignore` skips `*.token` and `*.p8`).

Save it in your keyring once. `-` reads it from stdin, so it never sits on
the command line or in your shell history. Copy it from your password
manager and pipe the clipboard in with `wl-paste` (`wl-clipboard` on Arch;
`xclip -o -selection clipboard` on X11), or run `amapi token import -`, paste
it, press Enter, then Ctrl-D.

```sh
wl-paste | build/linux-debug/amapi token import -
build/linux-debug/amapi token status
build/linux-debug/amapi search daft punk
```

`amapi token import <file>` works too, if you have it in a file. `status`
says when it runs out and starts warning two weeks before; `search` warns
too. When it does, sign a new one and import it again; `amapi token remove`
deletes it. The token lives under the `developer-token` name of our
`CredentialVault` (Seahorse shows it as "scratter developer-token").

A build can also download its token by itself (#406), given an address that
answers with one and the Apple team ID the token has to name.
[`tools/token_service/`](../tools/token_service/README.md) is the service for
that address: it signs a new token for each request. The app downloads one only when
the saved one won't do: there's none, it has 5 days or less left, or Apple
doesn't confirm it.

```sh
cmake --preset linux-debug -DAM_TOKEN_URL=https://example.org/token -DAM_TOKEN_TEAM=ABCDE12345
```

Both are empty by default, and then nothing is downloaded. The address
has to start with `https://`. An imported token is kept until its last 5 days,
unless Apple refuses it. Before you give an address to a build other people get, do
the real-song test in the [release checklist](release-checklist.md#blockers).

## Windows 10/11

The spec targets Windows 10 build 19041 or later, x86_64.

Needed now, from an admin PowerShell:

```powershell
winget install --id Git.Git
winget install --id Kitware.CMake
winget install --id Ninja-build.Ninja
winget install --id Microsoft.VisualStudio.2022.Community --override "--add Microsoft.VisualStudio.Workload.NativeDesktop --includeRecommended"
```

The "Desktop development with C++" workload brings MSVC and a Windows 10/11 SDK
(10.0.19041 or newer). The VS Build Tools edition works too
(`Microsoft.VisualStudio.2022.BuildTools`, workload `Microsoft.VisualStudio.Workload.VCTools`).

WASAPI, DPAPI, Named Pipes, IOCP, DirectX 11 and C++/WinRT (SMTC) all ship with the
Windows SDK. CMake fetches SDL3 and ImGui itself, as on Linux, and libcurl too
(`src/net/CMakeLists.txt`): Windows has no system copy, so it's built with Schannel,
Windows' own TLS, and uses the Windows certificate store. nghttp2 is built with it, for HTTP/2,
and zlib, for gzip answers. CMake also
downloads the WebView2 SDK from NuGet (`cmake/WebView2.cmake`); the WebView2 runtime
itself is the one Windows already has.

Build, from **Developer PowerShell for VS 2022** (so `cl.exe` is on the path):

```powershell
cmake --preset windows-msvc-debug
cmake --build --preset windows-msvc-debug
ctest --preset windows-msvc-debug
```

Swap `windows-msvc-debug` for `windows-msvc-asan` to run the same tests under
MSVC's AddressSanitizer (#276). MSVC has no UBSan or ThreadSanitizer, and no leak
checking on Windows. Its runtime, `clang_rt.asan_dynamic-x86_64.dll`, is next to
`cl.exe`, so run the programs from the Developer PowerShell too.

To start it from the Start Menu like a normal app, build Release (a GUI
program, so no console window opens with it) and install it:

```powershell
cmake --preset windows-msvc-release
cmake --build --preset windows-msvc-release
cmake --install build\windows-msvc-release
```

That puts `scratterd.exe` and `am-ui.exe` in `%LOCALAPPDATA%\Programs\Scratter`
(no admin rights needed; `--prefix` puts them elsewhere) and a `Scratter`
shortcut with the app icon in your Start Menu (`packaging/windows/`). The shortcut also
carries the app's AppUserModelID, which is how the media flyout shows "Scratter" and its
icon; install again to refresh a shortcut made before that. Set
`AM_START_MENU_DIR` to another folder for the shortcut, or to nothing for none.
Delete the folder and the shortcut to uninstall. Opening the window starts
`scratterd` if it isn't running, with its log in `%LOCALAPPDATA%\scratter\scratterd.log`.

To make an installer for someone else's PC, get Inno Setup 6 (`winget install
JRSoftware.InnoSetup`), run the first command above again so CMake finds it, then:

```powershell
cmake --build --preset windows-msvc-release --target installer
```

That writes `ScratterSetup.exe` to `build\windows-msvc-release`: one file, one Install
button, and the window opens when it's done. It installs to the same folder without admin
rights, gets Microsoft's WebView2 runtime if the PC doesn't
have it, and adds an entry under Installed apps to uninstall, which asks before it removes
the saved sign-in (`packaging/windows/installer.iss`). It isn't signed, so Windows warns
about it.
