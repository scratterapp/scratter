#include "daemon/browser_host/player_page.hpp"

#include <cstdio>

int main() {
    const std::size_t written =
        std::fwrite(am::daemon::kPlayerPage.data(), 1, am::daemon::kPlayerPage.size(), stdout);
    return written == am::daemon::kPlayerPage.size() && std::fflush(stdout) == 0 ? 0 : 1;
}
