#pragma once

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

namespace am::test {

inline std::string base64url(std::string_view bytes) {
    constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    std::uint32_t bits = 0;
    int bit_count = 0;
    for (const char c : bytes) {
        bits = (bits << 8U) | static_cast<unsigned char>(c);
        bit_count += 8;
        while (bit_count >= 6) {
            bit_count -= 6;
            out.push_back(kAlphabet[(bits >> static_cast<unsigned>(bit_count)) & 0x3FU]);
        }
    }
    if (bit_count > 0) {
        out.push_back(kAlphabet[(bits << static_cast<unsigned>(6 - bit_count)) & 0x3FU]);
    }
    return out;
}

inline std::string dotted(std::initializer_list<std::string_view> pieces) {
    std::string out;
    for (bool first = true; const std::string_view piece : pieces) {
        if (!first) {
            out += '.';
        }
        out += piece;
        first = false;
    }
    return out;
}

// Shaped like a developer token, with a signature nobody made.
inline std::string make_token(std::string_view header, std::string_view payload) {
    return dotted({base64url(header), base64url(payload), "sig"});
}

inline std::string made_up_token(std::chrono::sys_seconds from, std::chrono::sys_seconds until,
                                 std::string_view team, std::string_view key = "ABC123DEFG") {
    return make_token(R"({"alg":"ES256","kid":")" + std::string(key) + R"("})",
                      R"({"iss":")" + std::string(team) + R"(","iat":)" +
                          std::to_string(from.time_since_epoch().count()) + R"(,"exp":)" +
                          std::to_string(until.time_since_epoch().count()) + "}");
}

} // namespace am::test
