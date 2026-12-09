// Prints the browser sign-in page (sign_in_page_html(),
// src/daemon/cef_host/sign_in_server.hpp) as the daemon serves it, with a
// made-up developer token, for sign_in_page.test.js to run its scripts.

#include "daemon/cef_host/sign_in_server.hpp"

#include <cstdio>
#include <string>

int main() {
    const std::string page = am::daemon::sign_in_page_html("header.payload.signature");
    const std::size_t written = std::fwrite(page.data(), 1, page.size(), stdout);
    return written == page.size() && std::fflush(stdout) == 0 ? 0 : 1;
}
