#pragma once

#include <catch2/catch_test_macros.hpp>

#include <systemd/sd-bus.h>

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace am::test {

// The media players on the session bus `bus`: the names under
// org.mpris.MediaPlayer2.
inline std::vector<std::string> media_players(sd_bus* bus) {
    char** names = nullptr;
    REQUIRE(sd_bus_list_names(bus, &names, nullptr) >= 0);
    std::vector<std::string> players;
    for (char** name = names; name != nullptr && *name != nullptr; ++name) {
        if (std::string_view(*name).starts_with("org.mpris.MediaPlayer2.")) {
            players.emplace_back(*name);
        }
        std::free(*name); // sd-bus hands over the list and each name in it
    }
    std::free(static_cast<void*>(names));
    return players;
}

} // namespace am::test
