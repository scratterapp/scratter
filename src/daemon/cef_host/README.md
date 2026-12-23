# cef_host

Headless CEF for the daemon: `CefApp`, `CefClient`, `CefAudioHandler` (copies the
page's decoded audio into the ring buffer) and the helper program for CEF's
subprocesses. See `docs/SPECIFICATION.md` sections 3.1.1 and 3.1.2, and
[`docs/CEF.md`](../../../docs/CEF.md) for how it fits
together.

Built only with the `AM_WITH_CEF` CMake option (the `linux-cef` preset). Without
it, `cef_host_off.cpp` stands in on Linux, and on Windows
`src/daemon/browser_host/web_view_host.cpp`, the WebView2 host (#200). `player_page.hpp` is the
Apple Music page (MusicKit JS, #4), which the daemon loads for `amctl load song ID`, and
`sign_in_server.hpp` is the Apple ID sign-in page the daemon serves on 127.0.0.1 for the
user's browser (#127, #165; `SignInHost` in `cef_host.cpp` runs it on a CefServer).
`sign_in_http.hpp` reads and writes the HTTP for it where there's no CefServer
(`src/daemon/browser_host/sign_in_page_host.hpp`, #289). What the
page is doing (the page it's on, its waiting scripts, its lines) is in `page_session.hpp`, which
the WebView2 host shares (#200). Still to come: the VMP signature check.

Owners: @cocoa55 @kerelosgayed
