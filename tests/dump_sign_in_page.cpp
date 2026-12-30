#include "daemon/browser_host/sign_in_server.hpp"

#include <cstdio>
#include <string>

int main() {
    const std::string page =
        am::daemon::sign_in_page_html("header.payload.signature", "test-nonce");
    const std::size_t written = std::fwrite(page.data(), 1, page.size(), stdout);
    return written == page.size() && std::fflush(stdout) == 0 ? 0 : 1;
}
