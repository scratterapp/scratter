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
which opens Apple's sign-in window for `amctl auth sign-in` (#127, `SignInClient` in
`cef_host.cpp`, with its bookkeeping in `sign_in_window.hpp`, #154). Still to come: the VMP signature check.

Owners: @cocoa55 @kerelosgayed
