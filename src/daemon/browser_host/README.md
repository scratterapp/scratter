# browser_host

The daemon's hidden browser: the system's own, WebView2 on Windows (#200) and QtWebEngine on
Linux (#426, the `AM_WITH_QTWEBENGINE` CMake option). See `docs/SPECIFICATION.md` sections
3.1.1 and 3.1.2, and [`docs/PLAYER.md`](../../../docs/PLAYER.md) for the player page.

- `web_view_host.cpp` is the host for both, on the PAL web view
  (`src/pal/interfaces/web_view.hpp`). `web_view_page.hpp` is its logic, apart from the real
  web view so the tests can use a fake one.
- `browser_host_off.cpp` stands in for it in a Linux build without QtWebEngine.
- `player_page.hpp` is the Apple Music page (MusicKit JS, #4), which the daemon loads for
  `amctl load song ID`. `page_scripts.hpp` has the scripts run in it, `page_events.hpp` its
  `am:` lines, `page_log.hpp` what of them may be logged, `page_policy.hpp` the sites it may
  load, and `page_session.hpp` what it's doing (its waiting scripts, its reloads).
- `sign_in_server.hpp` is the Apple ID sign-in page the daemon serves on 127.0.0.1 for the
  user's own browser (#127, #165). `sign_in_http.hpp` reads and writes the HTTP for it, and
  `sign_in_page_host.hpp` runs it (#289).

Owners: @cocoa55 @kerelosgayed
