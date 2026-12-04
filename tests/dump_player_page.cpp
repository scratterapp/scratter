// Prints the Apple Music player page (src/daemon/cef_host/player_page.hpp) as
// the daemon serves it, AM_APP_NAME spliced in, for player_page.test.js to run
// its script.

#include "daemon/cef_host/player_page.hpp"

#include <cstdio>

int main() {
    const std::size_t written =
        std::fwrite(am::daemon::kPlayerPage.data(), 1, am::daemon::kPlayerPage.size(), stdout);
    return written == am::daemon::kPlayerPage.size() && std::fflush(stdout) == 0 ? 0 : 1;
}
