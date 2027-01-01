#pragma once

#include "client/library.hpp"
#include "client/user_library.hpp"

#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace am::client {

class ItemPlayer {
  public:
    // `library` must outlive this.
    explicit ItemPlayer(UserLibrary& library) : library_(library) {}

    struct Play {
        std::string id;
        std::string name;
        PlaylistQueue queue;
    };

    void ask(std::string_view href, std::string_view id, std::string_view name) {
        id_ = std::string{id};
        name_ = std::string{name};
        problem_.clear();
        asked_ = library_.fetch_item_songs(href);
    }

    void refuse(std::string_view name, std::string_view why) {
        asked_ = 0;
        id_.clear();
        name_ = std::string{name};
        problem_ = std::string{why};
    }

    // Something under `id` was sent to the daemon already: id() and name() are
    // about that from now on.
    void sent(std::string_view id, std::string_view name) {
        asked_ = 0;
        id_ = std::string{id};
        name_ = std::string{name};
        problem_.clear();
    }

    // With `shuffle` it starts at any song: the daemon shuffles only the ones after it.
    [[nodiscard]] std::optional<Play> take(std::mt19937_64* shuffle) {
        if (asked_ == 0) {
            return std::nullopt;
        }
        const ItemSongs songs = library_.state().item_songs;
        if (songs.id == asked_ && songs.status == FetchStatus::Loading) {
            return std::nullopt;
        }
        const bool ours = songs.id == asked_;
        asked_ = 0;
        if (!ours || songs.status == FetchStatus::Idle) {
            return std::nullopt;
        }
        if (songs.status == FetchStatus::Failed || !songs.songs) {
            problem_ = songs.message;
            return std::nullopt;
        }
        const std::vector<net::Song>& tracks = songs.songs->tracks;
        PlaylistQueue queue = build_playlist_queue(
            tracks, shuffle != nullptr ? random_playable_row(tracks, *shuffle) : std::nullopt);
        if (queue.items.empty()) {
            problem_ = "none of its songs can be played";
            return std::nullopt;
        }
        return Play{.id = id_, .name = name_, .queue = std::move(queue)};
    }

    void forget() {
        asked_ = 0;
        problem_.clear();
    }

    [[nodiscard]] bool waiting() const { return asked_ != 0; }
    [[nodiscard]] bool waiting_for(std::string_view id) const { return asked_ != 0 && id_ == id; }
    [[nodiscard]] const std::string& id() const { return id_; }
    [[nodiscard]] const std::string& name() const { return name_; }
    [[nodiscard]] const std::string& problem() const { return problem_; }

  private:
    UserLibrary& library_;
    std::uint64_t asked_ = 0;
    std::string id_;
    std::string name_;
    std::string problem_;
};

} // namespace am::client
