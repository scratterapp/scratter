#pragma once

// Plays a whole playlist or album from a click on it (Home, Search): asks
// UserLibrary for its songs, and hands over the queue once they're here.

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

    // `href` is its address from Apple (net::HomeItem::href).
    void ask(std::string_view href, std::string_view id, std::string_view name) {
        id_ = std::string{id};
        name_ = std::string{name};
        problem_.clear();
        asked_ = library_.fetch_item_songs(href);
    }

    // `name` was clicked but can't be asked for; `why` says so.
    void refuse(std::string_view name, std::string_view why) {
        asked_ = 0;
        id_.clear();
        name_ = std::string{name};
        problem_ = std::string{why};
    }

    // What was asked for last, once its songs are here. Comes out once. With
    // `shuffle` it starts with any of them: the daemon shuffles only the rest.
    [[nodiscard]] std::optional<Play> take(std::mt19937_64* shuffle) {
        if (asked_ == 0) {
            return std::nullopt;
        }
        const ItemSongs songs = library_.state().item_songs;
        if (songs.id == asked_ && songs.status == FetchStatus::Loading) {
            return std::nullopt;
        }
        const bool ours = songs.id == asked_; // not cleared or replaced meanwhile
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

    // Something else was played: one still waiting for its songs is off.
    void forget() { asked_ = 0; }

    [[nodiscard]] bool waiting() const { return asked_ != 0; }
    [[nodiscard]] bool waiting_for(std::string_view id) const { return asked_ != 0 && id_ == id; }
    // The id of the one asked for last, or empty.
    [[nodiscard]] const std::string& id() const { return id_; }
    // The name of the one asked for last, and why its songs didn't come.
    [[nodiscard]] const std::string& name() const { return name_; }
    [[nodiscard]] const std::string& problem() const { return problem_; }

  private:
    UserLibrary& library_;
    std::uint64_t asked_ = 0; // UserLibrary::fetch_item_songs()'s id; 0: nothing to wait for
    std::string id_;
    std::string name_;
    std::string problem_;
};

} // namespace am::client
