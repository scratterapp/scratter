// Reads a developer token from stdin and checks it as the app checks a downloaded one, for
// tools/token_service/worker.test.mjs. The argument is the team ID the token has to name.

#include "net/token_update.hpp"

#include <chrono>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const std::string file{std::istreambuf_iterator<char>(std::cin), {}};
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const auto update = am::net::take_update(file, {.team_id = argv[1], .now = now});
    if (!update) {
        const auto why = am::net::to_string(update.error());
        std::fprintf(stderr, "%.*s\n", static_cast<int>(why.size()), why.data());
        return 1;
    }
    return 0;
}
