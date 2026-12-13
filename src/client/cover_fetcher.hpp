#pragma once

// Fetches cover pictures for am-ui (#320), off the window's thread. The
// window's cover cache (views/cover_art.hpp) decides which to fetch and
// decodes what comes back; this only gets the bytes.
//
//   CoverFetcher fetcher{{}, wake};
//   fetcher.fetch("https://is1-ssl.mzstatic.com/.../96x96bb.jpg"); // returns at once
//   for (FetchedCover& cover : fetcher.take_finished()) { ... }   // once a frame
//
// A cover fetch is a plain GET with no headers of ours: never the developer
// token or the Music-User-Token, which is why this has an HttpClient of its
// own rather than going through net/music_api.hpp. Only Apple's cover
// addresses are fetched (common::is_cover_art_url), and an answer is kept
// only when it passes check_cover_bytes() (cover_image.hpp): the HttpClient
// stops a body at kMaxCoverBytes, and a body that isn't a JPEG or PNG of at
// most kMaxCoverSide a side is dropped on the HTTP thread, before the window
// sees it.
//
// Nothing starts until the first fetch(): no curl and no thread for a window
// that never shows a cover.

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
    // Fetches out at once; more wait for the window to ask again.
    std::size_t max_in_flight = 4;
    // Which addresses may be fetched. Apple's covers; the tests add the
    // local server.
    bool (*allowed)(std::string_view url) = &common::is_cover_art_url;
};

// A cover checked by check_cover_bytes(), and its bytes.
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
    // Called on the HTTP thread when a fetch finished. Keep it short and
    // don't call back into the fetcher from it.
    using WakeCallback = std::function<void()>;

    CoverFetcher(CoverFetcherOptions options, WakeCallback on_finished);
    // Stops the HTTP thread. Nothing calls back after this returns.
    ~CoverFetcher();
    CoverFetcher(const CoverFetcher&) = delete;
    CoverFetcher& operator=(const CoverFetcher&) = delete;
    CoverFetcher(CoverFetcher&&) = delete;
    CoverFetcher& operator=(CoverFetcher&&) = delete;

    // Starts fetching `url`, unless max_in_flight are out already, the
    // address isn't allowed, or the HTTP client couldn't start. True when it
    // started; its answer comes out of take_finished() later.
    bool fetch(std::string url);

    // Whether fetch() would start one now.
    [[nodiscard]] bool has_room() const;

    // The fetches that finished since the last call, in no set order.
    [[nodiscard]] std::vector<FetchedCover> take_finished();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::client
