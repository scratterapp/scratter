#pragma once

// Fetches cover pictures off the window's thread (#320). No headers of ours, never a token, which
// is why it has its own HttpClient.

#include "client/cover_image.hpp"

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

struct CoverFetcherOptions {
    std::size_t max_in_flight = 4;
    bool (*allowed)(std::string_view url) = &may_fetch_cover;
};

struct CoverBytes {
    ImageInfo info;
    std::vector<std::byte> bytes;
};

struct FetchedCover {
    std::string url;
    std::expected<CoverBytes, CoverRefusal> cover;
};

class CoverFetcher {
  public:
    // Called on the HTTP thread. Don't call back into the fetcher from it.
    using WakeCallback = std::function<void()>;

    CoverFetcher(CoverFetcherOptions options, WakeCallback on_finished);
    // Nothing calls back after this returns.
    ~CoverFetcher();
    CoverFetcher(const CoverFetcher&) = delete;
    CoverFetcher& operator=(const CoverFetcher&) = delete;
    CoverFetcher(CoverFetcher&&) = delete;
    CoverFetcher& operator=(CoverFetcher&&) = delete;

    bool fetch(std::string url);

    [[nodiscard]] bool has_room() const;

    [[nodiscard]] std::vector<FetchedCover> take_finished();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::client
