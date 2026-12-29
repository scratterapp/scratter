#!/usr/bin/env python3
"""Serves the daemon's built-in player page to an ordinary browser.

The page (src/daemon/browser_host/player_page.hpp) only exists inside the
daemon, at https://player.invalid. This copies it out of that file and serves it
on http://localhost:8000, so a browser such as Helium can run the exact same
page. Browsers only allow DRM on secure origins, and localhost counts as one.

    python3 tools/test_page/serve.py

then open http://localhost:8000/player.html, click the page once (browsers only
play sound after a click), and call what the daemon would, in the browser's
console:

    amConfigure('<developer token>')    wait for am:ready
    amLoad('1440833098', '1')           then amPause(), amSeek(10), amPlay(), amStop()

Ctrl-C stops it.
"""

import http.server
import pathlib
import re
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PAGE = ROOT / "src/daemon/browser_host/player_page.hpp"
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
    (folder / "player.html").write_text(page_html(PAGE))

    def handler(*args, **kwargs):
        return http.server.SimpleHTTPRequestHandler(*args, directory=str(folder), **kwargs)

    print(f"open http://localhost:{PORT}/player.html "
          "in the browser, then its console (Ctrl+Shift+J). Ctrl-C stops this.")
    with http.server.ThreadingHTTPServer(("127.0.0.1", PORT), handler) as server:
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
