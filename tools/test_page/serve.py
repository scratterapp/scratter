#!/usr/bin/env python3
"""Serves the daemon's built-in pages to an ordinary browser.

The daemon's pages (src/daemon/cef_host/test_film_page.hpp and
player_page.hpp) only exist inside the daemon, at https://player.invalid. This
copies them out of those files and serves them on http://localhost:8000, so a
browser such as Helium can run the exact same pages. For the film, its console
shows the same "license request: ..." lines to compare with the daemon's
(issue #21). Browsers only allow DRM on secure origins, and localhost counts as
one.

    python3 tools/test_page/serve.py

then open http://localhost:8000/test-film.html (add ?clear for the
unencrypted copy), or http://localhost:8000/player.html for Apple Music. On the
player page, click the page once (browsers only play sound after a click),
then call what the daemon would, in the browser's console:

    amConfigure('<developer token>')    wait for am:ready
    amLoad('1440833098', '1')           then amPause(), amSeek(10), amPlay(), amStop()

Ctrl-C stops it.
"""

import http.server
import pathlib
import re
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PAGES = {
    "test-film.html": ROOT / "src/daemon/cef_host/test_film_page.hpp",
    "player.html": ROOT / "src/daemon/browser_host/player_page.hpp",
}
PORT = 8000


def app_name():
    """AM_APP_NAME from the root CMakeLists.txt, as the C++ build sees it."""
    text = (ROOT / "CMakeLists.txt").read_text()
    return re.search(r'set\(AM_APP_NAME "([^"]+)"\)', text).group(1)


def page_html(header):
    """The page's HTML: its raw string, with AM_APP_NAME spliced in where the
    C++ joins two halves around it."""
    source = header.read_text()
    html = source.split('R"html(', 1)[1].rsplit(')html"', 1)[0]
    return html.replace(')html" AM_APP_NAME R"html(', app_name())


def main():
    folder = pathlib.Path(tempfile.mkdtemp(prefix="scratter-page-"))
    for name, header in PAGES.items():
        (folder / name).write_text(page_html(header))

    def handler(*args, **kwargs):
        return http.server.SimpleHTTPRequestHandler(*args, directory=str(folder), **kwargs)

    print(f"open http://localhost:{PORT}/test-film.html or http://localhost:{PORT}/player.html "
          "in the browser, then its console (Ctrl+Shift+J). Ctrl-C stops this.")
    with http.server.ThreadingHTTPServer(("127.0.0.1", PORT), handler) as server:
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
