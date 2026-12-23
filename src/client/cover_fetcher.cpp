#include "client/cover_fetcher.hpp"

#include "net/http_client.hpp"

#include <chrono>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace am::client {

namespace {

// Whether the same request may well work a moment later.
bool worth_another_try(const net::HttpResponse& response) {
    switch (response.error) {
    case net::HttpError::None:
        return response.status == 408 || response.status == 429 || response.status >= 500;
    case net::HttpError::Network:
    case net::HttpError::TimedOut:
        return true;
    default:
        return false;
    }
}

} // namespace

struct CoverFetcher::Impl {
    Impl(CoverFetcherOptions o, WakeCallback w) : options(o), on_finished(std::move(w)) {}

    const CoverFetcherOptions options;
    const WakeCallback on_finished;

    // Guards everything below it, apart from `http`.
    mutable std::mutex mutex;
    std::unordered_map<net::RequestId, std::string> in_flight; // id to its address
    std::vector<FetchedCover> finished;
    bool http_failed = false; // HttpClient::create() failed; don't try again

    // Declared last, so it's destroyed first: its thread, which calls
    // done() with the members above, stops before they go.
    std::unique_ptr<net::HttpClient> http;

    // On the HTTP thread, once for each fetch.
    void done(const net::HttpResponse& response) {
        std::expected<CoverBytes, CoverRefusal> cover{std::unexpect, CoverRefusal::NotFetched};
        if (response.error == net::HttpError::TooLarge) {
            cover = std::unexpected(CoverRefusal::TooManyBytes);
        } else if (response.error == net::HttpError::None && response.status == 200) {
            const auto checked = check_cover_bytes(response.body);
            if (checked) {
                cover = CoverBytes{*checked, {response.body.begin(), response.body.end()}};
            } else {
                cover = std::unexpected(checked.error());
            }
        } else if (worth_another_try(response)) {
            cover = std::unexpected(CoverRefusal::NoAnswer);
        }
        {
            const std::lock_guard lock(mutex);
            const auto it = in_flight.find(response.id);
            if (it == in_flight.end()) {
                return;
            }
            finished.push_back({std::move(it->second), std::move(cover)});
            in_flight.erase(it);
        }
        if (on_finished) {
            on_finished();
        }
    }
};

CoverFetcher::CoverFetcher(CoverFetcherOptions options, WakeCallback on_finished)
    : impl_(std::make_unique<Impl>(options, std::move(on_finished))) {}

CoverFetcher::~CoverFetcher() {
    // The HTTP thread first, while the rest is still there for its callback.
    impl_->http.reset();
}

bool CoverFetcher::fetch(std::string url) {
    if (impl_->options.allowed == nullptr || !impl_->options.allowed(url)) {
        return false;
    }
    const std::lock_guard lock(impl_->mutex);
    if (impl_->in_flight.size() >= impl_->options.max_in_flight || impl_->http_failed) {
        return false;
    }
    if (!impl_->http) {
        net::HttpClient::Options http_options;
        http_options.max_body_bytes = kMaxCoverBytes;
        http_options.connect_timeout = std::chrono::seconds{10};
        Impl* const impl = impl_.get();
        auto http = net::HttpClient::create(
            [impl](const net::HttpResponse& response) { impl->done(response); }, http_options);
        if (!http) {
            impl_->http_failed = true;
            return false;
        }
        impl_->http = std::move(*http);
    }
    net::HttpRequest request{.url = url};
    request.timeout = std::chrono::seconds{20};
    // Under the lock, so done() can't look for the id before it's here.
    // get() never calls back from inside itself.
    const net::RequestId id = impl_->http->get(std::move(request));
    impl_->in_flight.emplace(id, std::move(url));
    return true;
}

bool CoverFetcher::has_room() const {
    const std::lock_guard lock(impl_->mutex);
    return !impl_->http_failed && impl_->in_flight.size() < impl_->options.max_in_flight;
}

std::vector<FetchedCover> CoverFetcher::take_finished() {
    const std::lock_guard lock(impl_->mutex);
    return std::exchange(impl_->finished, {});
}

} // namespace am::client
