// Tests for amapi (tools/amapi/), run as its own process: exit codes, and
// what it says when it's given the wrong thing. Everything here stops before
// amapi opens the keyring, so no test touches the real one; saving and
// reading a token is CredentialVault's job and test_credential_vault's.
//
// Linux only for now: it starts amapi with posix_spawn, like test_daemon
// starts amctl.

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct Run {
    int exit_code = -1;
    std::string output; // stdout and stderr together
};

fs::path scratch_dir() {
    const fs::path dir = fs::temp_directory_path() / ("test_amapi-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    return dir;
}

std::string read_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_text(const fs::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// Runs amapi with `args`, `input` on its stdin, and returns what it printed.
Run run_amapi(std::vector<std::string> args, std::string_view input = {}) {
    const fs::path dir = scratch_dir();
    const fs::path in_path = dir / "stdin";
    const fs::path out_path = dir / "output";
    write_text(in_path, input);

    args.insert(args.begin(), AM_AMAPI_PATH);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, in_path.c_str(), O_RDONLY, 0);
    ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, out_path.c_str(),
                                       O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    pid_t pid = -1;
    const int spawned = ::posix_spawn(&pid, AM_AMAPI_PATH, &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);

    Run run;
    int status = 0;
    if (spawned == 0 && ::waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
        run.exit_code = WEXITSTATUS(status);
    }
    run.output = read_text(out_path);
    fs::remove_all(dir);
    return run;
}

// A token with a made-up signature, shaped the way Apple's are. base64url of
// {"alg":"ES256","kid":"ABC123DEFG"} and {"iss":"TEAM456XYZ","iat":...,"exp":...}.
constexpr std::string_view kHeader = "eyJhbGciOiJFUzI1NiIsImtpZCI6IkFCQzEyM0RFRkcifQ";
// iat 1000000000, exp 1010000000: long expired.
constexpr std::string_view kExpiredPayload =
    "eyJpc3MiOiJURUFNNDU2WFlaIiwiaWF0IjoxMDAwMDAwMDAwLCJleHAiOjEwMTAwMDAwMDB9";

std::string expired_token() {
    return std::string(kHeader) + "." + std::string(kExpiredPayload) + ".c2lnbmF0dXJl";
}

} // namespace

TEST_CASE("amapi says how to use it when the arguments are wrong", "[amapi]") {
    for (const std::vector<std::string>& args : {std::vector<std::string>{},
                                                 {"play"},
                                                 {"token"},
                                                 {"token", "import"},
                                                 {"token", "status", "extra"},
                                                 {"search"},
                                                 {"search", "x", "--limit", "0"},
                                                 {"search", "x", "--limit", "26"},
                                                 {"search", "x", "--storefront", "USA"},
                                                 {"search", "x", "--storefront"}}) {
        const Run run = run_amapi(args);
        INFO(run.output);
        CHECK(run.exit_code == 2);
        CHECK(run.output.find("usage:") != std::string::npos);
    }
}

TEST_CASE("amapi won't take the token as a file name, and doesn't print it", "[amapi]") {
    const std::string token = expired_token();
    const Run run = run_amapi({"token", "import", token});
    INFO(run.output);
    CHECK(run.exit_code == 1);
    CHECK(run.output.find(kHeader) == std::string::npos);
    CHECK(run.output.find("stdin") != std::string::npos);

    // Anything starting like a JWT header counts, even cut short.
    const Run partial = run_amapi({"token", "import", "eyJhbGciOiJFUzI1"});
    CHECK(partial.exit_code == 1);
    CHECK(partial.output.find("eyJhbGciOiJFUzI1") == std::string::npos);
}

TEST_CASE("amapi refuses a private key, junk, or a file that isn't there", "[amapi]") {
    const fs::path dir = scratch_dir();
    const fs::path key = dir / "AuthKey.p8";
    write_text(key, "-----BEGIN PRIVATE KEY-----\nMIGTAgEAMBMG\n-----END PRIVATE KEY-----\n");
    const Run from_key = run_amapi({"token", "import", key.string()});
    INFO(from_key.output);
    CHECK(from_key.exit_code == 1);
    CHECK(from_key.output.find("private key") != std::string::npos);
    CHECK(from_key.output.find("MIGTAgEAMBMG") == std::string::npos);

    const Run junk = run_amapi({"token", "import", "-"}, "not a token\n");
    CHECK(junk.exit_code == 1);
    CHECK(junk.output.find("not a developer token") != std::string::npos);

    const Run empty = run_amapi({"token", "import", "-"}, "\n");
    CHECK(empty.exit_code == 1);
    CHECK(empty.output.find("empty") != std::string::npos);

    const Run huge = run_amapi({"token", "import", "-"}, std::string(20000, 'a'));
    CHECK(huge.exit_code == 1);
    CHECK(huge.output.find("too big") != std::string::npos);

    const Run missing = run_amapi({"token", "import", (dir / "nothing-here").string()});
    CHECK(missing.exit_code == 1);
    CHECK(missing.output.find("can't open") != std::string::npos);
    fs::remove_all(dir);
}

TEST_CASE("amapi refuses an expired token before it reaches the keyring", "[amapi]") {
    const Run run = run_amapi({"token", "import", "-"}, expired_token() + "\n");
    INFO(run.output);
    CHECK(run.exit_code == 1);
    CHECK(run.output.find("expired on 2002-01-02") != std::string::npos);
    CHECK(run.output.find(kHeader) == std::string::npos);
}
