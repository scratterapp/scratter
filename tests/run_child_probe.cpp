// run_child_probe [arg...]: exits with the argument count, or kProbeWrongArg if they aren't the
// first of kProbeArgs byte for byte.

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
