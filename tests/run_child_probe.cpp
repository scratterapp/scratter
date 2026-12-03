// Child process for test_run_child.cpp.
//
//   run_child_probe ["arg 1" ["arg 2" ...]]
//
// Exits with how many arguments it got, as long as argument i is exactly
// "arg i", the space included. Exits with 100 if one isn't, so a test can
// tell an argument that was split, joined or changed on the way.

#include <string>

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != "arg " + std::to_string(i)) {
            return 100;
        }
    }
    return argc - 1;
}
