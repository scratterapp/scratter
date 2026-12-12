// The daemon's folder of cover art (src/daemon/cover_cache.hpp): which links
// and bytes it keeps, where, and which covers it drops when it's full.

#include "daemon/cover_cache.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

using am::daemon::cover_format;
using am::daemon::cover_stem;
using am::daemon::CoverCache;
using am::daemon::CoverError;
using am::daemon::CoverFormat;
using am::daemon::kMaxCoverBytes;

// A folder of its own under the system temp folder, deleted at the end.
class TempDir {
  public:
    TempDir() {
        std::random_device random;
        path_ = fs::temp_directory_path() / ("am_test_cover_cache." + std::to_string(random()));
        std::error_code error;
        fs::remove_all(path_, error);
        fs::create_directories(path_, error);
    }
    ~TempDir() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const fs::path& path() const { return path_; }

  private:
    fs::path path_;
};

std::vector<std::byte> bytes_of(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned v : values) {
        out.push_back(static_cast<std::byte>(v));
    }
    return out;
}

// The start of a JPEG and of a PNG, then a little more so they aren't bare
// signatures. Neither decodes; the cache doesn't decode.
std::vector<std::byte> jpeg() { return bytes_of({0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F'}); }
std::vector<std::byte> png() {
    return bytes_of({0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0x00, 0x00});
}

std::vector<std::byte> read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::vector<char> chars{std::istreambuf_iterator<char>(in),
                                  std::istreambuf_iterator<char>()};
    std::vector<std::byte> out;
    out.reserve(chars.size());
    for (const char c : chars) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

std::size_t files_in(const fs::path& folder) {
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : fs::directory_iterator(folder)) {
        ++count;
    }
    return count;
}

std::string cover_url(int n) {
    return "https://is1-ssl.mzstatic.com/image/thumb/Music/v4/" + std::to_string(n) +
           "/600x600bb.jpg";
}

constexpr std::string_view kUrl =
    "https://is1-ssl.mzstatic.com/image/thumb/Music/v4/a/600x600bb.jpg";

} // namespace

// Signatures only; anything shorter than one is nothing.
static_assert(cover_format(std::span<const std::byte>{}) == std::nullopt);

TEST_CASE("cover_format knows a JPEG and a PNG by their first bytes", "[cover_cache]") {
    CHECK(cover_format(jpeg()) == CoverFormat::Jpeg);
    CHECK(cover_format(png()) == CoverFormat::Png);
    CHECK(cover_format(bytes_of({0xFF, 0xD8})) == std::nullopt); // cut short
    CHECK(cover_format(bytes_of({'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'})) ==
          std::nullopt); // WebP isn't taken
    CHECK(cover_format(bytes_of({'<', 'h', 't', 'm', 'l', '>'})) == std::nullopt);
}

TEST_CASE("cover_stem is 16 hex digits that follow the link", "[cover_cache]") {
    const std::string stem = cover_stem(kUrl);
    CHECK(stem.size() == 16);
    CHECK(stem.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(cover_stem(kUrl) == stem);
    CHECK(cover_stem(cover_url(1)) != cover_stem(cover_url(2)));
    // FNV-1a's own test value: the empty string hashes to the offset basis.
    CHECK(cover_stem("") == "cbf29ce484222325");
}

TEST_CASE("A stored cover is found again, with its bytes", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path());
    CHECK_FALSE(covers.find(kUrl).has_value());

    const auto stored = covers.store(kUrl, jpeg());
    REQUIRE(stored.has_value());
    CHECK(stored->parent_path() == dir.path());
    CHECK(stored->filename() == fs::path(cover_stem(kUrl) + ".jpg"));
    CHECK(read_file(*stored) == jpeg());

    const auto found = covers.find(kUrl);
    REQUIRE(found.has_value());
    CHECK(*found == *stored);
    // No .part file is left behind.
    CHECK(files_in(dir.path()) == 1);
}

TEST_CASE("A PNG cover gets .png, and replaces the link's JPEG", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path());
    REQUIRE(covers.store(kUrl, jpeg()).has_value());
    const auto stored = covers.store(kUrl, png());
    REQUIRE(stored.has_value());
    CHECK(stored->extension() == ".png");
    CHECK(covers.find(kUrl) == stored);
    CHECK(files_in(dir.path()) == 1);
}

TEST_CASE("store refuses links that aren't Apple's covers", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path());
    for (const std::string_view url :
         {"http://is1-ssl.mzstatic.com/x.jpg", // not https
          "https://example.com/x.jpg", "https://mzstatic.com.evil/x.jpg", "file:///etc/passwd",
          ""}) {
        CAPTURE(url);
        const auto stored = covers.store(url, jpeg());
        REQUIRE_FALSE(stored.has_value());
        CHECK(stored.error() == CoverError::NotCoverUrl);
        CHECK_FALSE(covers.find(url).has_value());
    }
    CHECK(files_in(dir.path()) == 0);
}

TEST_CASE("store refuses what isn't a JPEG or PNG, and what's too big", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path());

    const auto html = covers.store(kUrl, bytes_of({'<', 'h', 't', 'm', 'l', '>'}));
    REQUIRE_FALSE(html.has_value());
    CHECK(html.error() == CoverError::NotAnImage);

    const auto empty = covers.store(kUrl, {});
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error() == CoverError::NotAnImage);

    std::vector<std::byte> big = jpeg();
    big.resize(kMaxCoverBytes + 1);
    const auto too_big = covers.store(kUrl, big);
    REQUIRE_FALSE(too_big.has_value());
    CHECK(too_big.error() == CoverError::TooLarge);

    big.resize(kMaxCoverBytes); // exactly the limit is fine
    CHECK(covers.store(kUrl, big).has_value());
    CHECK(files_in(dir.path()) == 1);
}

TEST_CASE("store fails cleanly when the folder isn't there", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path() / "missing");
    const auto stored = covers.store(kUrl, jpeg());
    REQUIRE_FALSE(stored.has_value());
    CHECK(stored.error() == CoverError::WriteFailed);
    CHECK(files_in(dir.path()) == 0);
}

TEST_CASE("Past `keep` covers, the ones used longest ago go", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path(), 3);

    // Three covers, each made to look a minute older than the next, so the
    // order doesn't hang on the file system's clock resolution.
    const auto now = fs::file_time_type::clock::now();
    for (int n = 0; n < 3; ++n) {
        const auto stored = covers.store(cover_url(n), jpeg());
        REQUIRE(stored.has_value());
        fs::last_write_time(*stored, now - std::chrono::minutes(10 - n));
    }
    // Using cover 0 makes it the newest, so cover 1 is now the oldest.
    REQUIRE(covers.find(cover_url(0)).has_value());

    REQUIRE(covers.store(cover_url(3), jpeg()).has_value());
    CHECK(files_in(dir.path()) == 3);
    CHECK(covers.find(cover_url(0)).has_value());
    CHECK_FALSE(covers.find(cover_url(1)).has_value());
    CHECK(covers.find(cover_url(2)).has_value());
    CHECK(covers.find(cover_url(3)).has_value());
}

TEST_CASE("Eviction leaves files that aren't covers alone", "[cover_cache]") {
    const TempDir dir;
    const CoverCache covers(dir.path(), 1);
    std::ofstream(dir.path() / "notes.txt") << "not a cover";
    REQUIRE(covers.store(cover_url(0), jpeg()).has_value());
    REQUIRE(covers.store(cover_url(1), jpeg()).has_value());
    CHECK(fs::exists(dir.path() / "notes.txt"));
    CHECK_FALSE(covers.find(cover_url(0)).has_value());
    CHECK(covers.find(cover_url(1)).has_value());
    CHECK(files_in(dir.path()) == 2);
}
