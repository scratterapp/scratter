// libFuzzer target for the sign-in page's HTTP reader
// (src/daemon/cef_host/sign_in_http.hpp, #289), which reads whatever connects
// to 127.0.0.1. Built like fuzz_ipc_framing.cpp, which says how to run it.

#include "daemon/cef_host/sign_in_http.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

using am::daemon::SignInHttpReader;
using State = SignInHttpReader::State;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    // The first byte says how big the pieces are, so what it makes of a
    // request can't depend on how the network cut it up.
    const std::size_t piece = std::size_t{data[0]} + 1;
    const std::string input(data + 1, data + size);
    const std::string_view bytes = input;

    SignInHttpReader whole;
    whole.take(bytes);
    SignInHttpReader pieces;
    for (std::size_t at = 0; at < bytes.size(); at += piece) {
        pieces.take(bytes.substr(at, piece));
    }
    if (whole.state() != pieces.state()) {
        std::abort();
    }
    if (whole.state() == State::Refused && whole.refusal().status != pieces.refusal().status) {
        std::abort();
    }
    if (whole.state() == State::Ready) {
        const auto one = whole.request();
        const auto two = pieces.request();
        if (one.method != two.method || one.path != two.path || one.host != two.host ||
            one.origin != two.origin || one.cookie != two.cookie || one.body != two.body ||
            !one.path.starts_with('/') || !bytes.ends_with(one.body) ||
            one.body.size() > am::daemon::kSignInBodyBytes) {
            std::abort();
        }
    }
    return 0;
}
