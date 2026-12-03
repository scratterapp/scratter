// Child process for test_run_child.cpp.
//
//   run_child_probe [arg...]
//
// Exits with how many arguments it got, as long as they are the first ones
// of kProbeArgs (run_child_probe.hpp), byte for byte. Exits with
// kProbeWrongArg if one isn't, or if there are more than kProbeArgs holds,
// so a test can tell an argument that was split, joined or changed on the way.

#include "run_child_probe.hpp"

#include <cstddef>

int main(int argc, char** argv) {
    const auto count = static_cast<std::size_t>(argc - 1);
    if (count > am::test::kProbeArgs.size()) {
        return am::test::kProbeWrongArg;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (argv[i + 1] != am::test::kProbeArgs[i]) {
            return am::test::kProbeWrongArg;
        }
    }
    return argc - 1;
}
