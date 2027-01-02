// simdjson On-Demand walks each object once, so helpers consume `od::value` by value.

#include "net/catalog_parser.hpp"

#include "net/music_api.hpp"

#include "net/http_client.hpp" // kBodyPadding

#include <simdjson.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <system_error>
#include <type_traits>
#include <utility>

namespace am::net {

namespace {

namespace od = simdjson::ondemand;
using common::LinearArena;

// HttpResponse::body is followed by kBodyPadding zero bytes; simdjson needs
// at least SIMDJSON_PADDING of them.
static_assert(kBodyPadding >= simdjson::SIMDJSON_PADDING);

using Status = std::expected<void, ParseError>;

// The items read so far of each list that isn't over, as its length is only known at its end. A
// list inside an item is over before that item is added, so one stack does for all of them.
class ItemStack {
  public:
    [[nodiscard]] std::size_t size() const noexcept { return used_; }

    template <typename T>
        requires std::is_trivially_copyable_v<T>
    [[nodiscard]] bool push(const T& item) noexcept {
        if (sizeof(T) > capacity_ - used_ && !reserve(std::max(capacity_ * 2, used_ + sizeof(T)))) {
            return false;
        }
        std::memcpy(bytes_.get() + used_, &item, sizeof(T));
        used_ += sizeof(T);
        return true;
    }

    // Moves what was pushed since size() was `start` to `out`, which has room for just that.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void pop_to(std::size_t start, std::span<T> out) noexcept {
        if (!out.empty()) {
            std::memcpy(out.data(), bytes_.get() + start, out.size_bytes());
        }
        used_ = start;
    }

    void clear() noexcept { used_ = 0; }

    // `capacity` is more than it has now.
    [[nodiscard]] bool reserve(std::size_t capacity) noexcept {
        std::unique_ptr<std::byte[]> bytes(new (std::nothrow) std::byte[capacity]);
        if (!bytes) {
            return false;
        }
        if (used_ > 0) {
            std::memcpy(bytes.get(), bytes_.get(), used_);
        }
        bytes_ = std::move(bytes);
        capacity_ = capacity;
        return true;
    }

  private:
    std::unique_ptr<std::byte[]> bytes_;
    std::size_t capacity_ = 0;
    std::size_t used_ = 0;
};

[[nodiscard]] ParseError from_simdjson(simdjson::error_code error) noexcept {
    switch (error) {
    case simdjson::UTF8_ERROR:
        return ParseError::NotUtf8;
    case simdjson::INCORRECT_TYPE:
    case simdjson::NUMBER_OUT_OF_RANGE:
    case simdjson::BIGINT_ERROR:
        return ParseError::WrongType;
    case simdjson::CAPACITY:
        return ParseError::TooLarge;
    case simdjson::MEMALLOC:
        return ParseError::OutOfMemory;
    default:
        return ParseError::NotJson;
    }
}

[[nodiscard]] std::unexpected<ParseError> fail(simdjson::error_code error) noexcept {
    return std::unexpected(from_simdjson(error));
}

// Null is treated as missing; unknown JSON type fails as NotJson instead of WrongType.
[[nodiscard]] std::expected<bool, ParseError> is_null(od::value& value) noexcept {
    od::json_type type{};
    if (const auto error = value.type().get(type)) {
        return fail(error);
    }
    if (type == od::json_type::unknown) {
        return std::unexpected(ParseError::NotJson);
    }
    return type == od::json_type::null;
}

template <typename OnField> Status for_each_field(od::object& object, const OnField& on_field) {
    for (auto result : object) {
        od::field field;
        if (const auto error = std::move(result).get(field)) {
            return fail(error);
        }
        std::string_view key;
        if (const auto error = field.unescaped_key().get(key)) {
            return fail(error);
        }
        if (Status status = on_field(key, field.value()); !status) {
            return status;
        }
    }
    return {};
}

// Null is treated as an empty object.
template <typename OnField> Status for_each_field(od::value value, const OnField& on_field) {
    const auto null = is_null(value);
    if (!null) {
        return std::unexpected(null.error());
    }
    if (*null) {
        return {};
    }
    od::object object;
    if (const auto error = value.get_object().get(object)) {
        return fail(error);
    }
    return for_each_field(object, on_field);
}

Status read_string(od::value value, LinearArena& arena, std::string_view& out) {
    const auto null = is_null(value);
    if (!null) {
        return std::unexpected(null.error());
    }
    if (*null) {
        out = {};
        return {};
    }
    std::string_view text;
    if (const auto error = value.get_string().get(text)) {
        return fail(error);
    }
    const auto copy = arena.copy_string(text);
    if (!copy) {
        return std::unexpected(ParseError::ArenaFull);
    }
    out = *copy;
    return {};
}

// Borrows from the parser buffer without copying into the arena.
Status peek_string(od::value value, std::string_view& out) {
    const auto null = is_null(value);
    if (!null) {
        return std::unexpected(null.error());
    }
    if (*null) {
        out = {};
        return {};
    }
    if (const auto error = value.get_string().get(out)) {
        return fail(error);
    }
    return {};
}

Status read_number(od::value value, std::uint64_t max, std::uint64_t& out) {
    const auto null = is_null(value);
    if (!null) {
        return std::unexpected(null.error());
    }
    if (*null) {
        out = 0;
        return {};
    }
    std::uint64_t number = 0;
    if (const auto error = value.get_uint64().get(number)) {
        return fail(error);
    }
    if (number > max) {
        return std::unexpected(ParseError::WrongType);
    }
    out = number;
    return {};
}

Status read_u32(od::value value, std::uint32_t& out) {
    std::uint64_t number = 0;
    if (Status status = read_number(value, std::numeric_limits<std::uint32_t>::max(), number);
        !status) {
        return status;
    }
    out = static_cast<std::uint32_t>(number);
    return {};
}

Status read_bool(od::value value, bool& out) {
    const auto null = is_null(value);
    if (!null) {
        return std::unexpected(null.error());
    }
    if (*null) {
        out = false;
        return {};
    }
    if (const auto error = value.get_bool().get(out)) {
        return fail(error);
    }
    return {};
}

Status read_duration(od::value value, std::uint64_t& micros) {
    constexpr std::uint64_t kMaxMillis = std::numeric_limits<std::uint64_t>::max() / 1000;
    std::uint64_t millis = 0;
    if (Status status = read_number(value, kMaxMillis, millis); !status) {
        return status;
    }
    micros = millis * 1000;
    return {};
}

[[nodiscard]] std::uint64_t to_catalog_id(std::string_view id) noexcept {
    std::uint64_t number = 0;
    const char* const end = id.data() + id.size();
    const auto [stop, error] = std::from_chars(id.data(), end, number);
    if (error != std::errc{} || stop != end) {
        return 0;
    }
    return number;
}

Status read_artwork(od::value value, LinearArena& arena, Artwork& artwork) {
    return for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "url") {
            return read_string(field, arena, artwork.url_template);
        }
        if (key == "width") {
            return read_u32(field, artwork.width);
        }
        if (key == "height") {
            return read_u32(field, artwork.height);
        }
        return {};
    });
}

// read_one returns whether to keep each item; null is treated as empty.
template <typename T, typename ReadOne>
Status read_array(od::value value, LinearArena& arena, ItemStack& stack, std::span<const T>& out,
                  const ReadOne& read_one) {
    out = {};
    const auto null = is_null(value);
    if (!null) {
        return std::unexpected(null.error());
    }
    if (*null) {
        return {};
    }
    od::array array;
    if (const auto error = value.get_array().get(array)) {
        return fail(error);
    }
    const std::size_t start = stack.size();
    std::size_t kept = 0;
    for (auto result : array) {
        od::value element;
        if (const auto error = std::move(result).get(element)) {
            return fail(error);
        }
        T item{};
        const auto keep = read_one(element, item);
        if (!keep) {
            return std::unexpected(keep.error());
        }
        if (!*keep) {
            continue;
        }
        if (!stack.push(item)) {
            return std::unexpected(ParseError::OutOfMemory);
        }
        ++kept;
    }
    if (kept == 0) {
        return {};
    }
    const auto items = arena.make_array<T>(kept);
    if (!items) {
        return std::unexpected(ParseError::ArenaFull);
    }
    stack.pop_to(start, *items);
    out = *items;
    return {};
}

// Library songs store their numeric catalog id in playParams.catalogId, not `id`.
Status read_play_params(od::value value, std::uint64_t& catalog_id) {
    return for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "catalogId") {
            std::string_view text;
            if (Status status = peek_string(field, text); !status) {
                return status;
            }
            catalog_id = to_catalog_id(text);
        }
        return {};
    });
}

Status read_song_attributes(od::value value, LinearArena& arena, Song& song,
                            std::uint64_t& play_params_catalog_id) {
    return for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "name") {
            return read_string(field, arena, song.title);
        }
        if (key == "artistName") {
            return read_string(field, arena, song.artist);
        }
        if (key == "albumName") {
            return read_string(field, arena, song.album);
        }
        if (key == "durationInMillis") {
            return read_duration(field, song.duration_micros);
        }
        if (key == "trackNumber") {
            return read_u32(field, song.track_number);
        }
        if (key == "discNumber") {
            return read_u32(field, song.disc_number);
        }
        if (key == "contentRating") {
            std::string_view rating;
            Status peeked = peek_string(field, rating);
            song.explicit_words = rating == "explicit";
            return peeked;
        }
        if (key == "artwork") {
            return read_artwork(field, arena, song.artwork);
        }
        if (key == "playParams") {
            return read_play_params(field, play_params_catalog_id);
        }
        return {};
    });
}

// Keeps songs and typeless entries; drops music videos.
std::expected<bool, ParseError> read_song(od::value value, LinearArena& arena, Song& song) {
    bool is_song = true;
    std::uint64_t play_params_catalog_id = 0;
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "id") {
            return read_string(field, arena, song.id);
        }
        if (key == "type") {
            std::string_view type;
            Status peeked = peek_string(field, type);
            is_song = type.empty() || type == "songs" || type == "library-songs";
            return peeked;
        }
        if (key == "attributes") {
            return read_song_attributes(field, arena, song, play_params_catalog_id);
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (song.id.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    const std::uint64_t id_number = to_catalog_id(song.id);
    song.catalog_id = id_number != 0 ? id_number : play_params_catalog_id;
    return is_song;
}

Status read_tracks(od::value value, LinearArena& arena, ItemStack& stack,
                   std::span<const Song>& tracks, std::string_view& next) {
    return for_each_field(value, [&](std::string_view key, od::value relationship) -> Status {
        if (key != "tracks") {
            return {};
        }
        return for_each_field(relationship,
                              [&](std::string_view field_key, od::value field) -> Status {
                                  if (field_key == "data") {
                                      return read_array<Song>(field, arena, stack, tracks,
                                                              [&](od::value v, Song& song) {
                                                                  return read_song(v, arena, song);
                                                              });
                                  }
                                  if (field_key == "next") {
                                      return read_string(field, arena, next);
                                  }
                                  return {};
                              });
    });
}

std::expected<bool, ParseError> read_album(od::value value, LinearArena& arena, ItemStack& stack,
                                           Album& album) {
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "id") {
            return read_string(field, arena, album.id);
        }
        if (key == "href") {
            return read_string(field, arena, album.href);
        }
        if (key == "attributes") {
            return for_each_field(field, [&](std::string_view attribute, od::value v) -> Status {
                if (attribute == "name") {
                    return read_string(v, arena, album.title);
                }
                if (attribute == "artistName") {
                    return read_string(v, arena, album.artist);
                }
                if (attribute == "releaseDate") {
                    return read_string(v, arena, album.release_date);
                }
                if (attribute == "artwork") {
                    return read_artwork(v, arena, album.artwork);
                }
                return {};
            });
        }
        if (key == "relationships") {
            return read_tracks(field, arena, stack, album.tracks, album.tracks_next);
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (album.id.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    album.catalog_id = to_catalog_id(album.id);
    return true;
}

// Prefers "standard" over "short".
Status read_description(od::value value, LinearArena& arena, std::string_view& description) {
    std::string_view standard;
    std::string_view brief;
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "standard") {
            return read_string(field, arena, standard);
        }
        if (key == "short") {
            return read_string(field, arena, brief);
        }
        return {};
    });
    description = standard.empty() ? brief : standard;
    return status;
}

std::expected<bool, ParseError> read_playlist(od::value value, LinearArena& arena, ItemStack& stack,
                                              Playlist& playlist) {
    bool is_playlist = true;
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "id") {
            return read_string(field, arena, playlist.id);
        }
        if (key == "href") {
            return read_string(field, arena, playlist.href);
        }
        if (key == "type") {
            std::string_view type;
            Status peeked = peek_string(field, type);
            is_playlist = type.empty() || type == "playlists" || type == "library-playlists";
            return peeked;
        }
        if (key == "attributes") {
            return for_each_field(field, [&](std::string_view attribute, od::value v) -> Status {
                if (attribute == "name") {
                    return read_string(v, arena, playlist.name);
                }
                if (attribute == "curatorName") {
                    return read_string(v, arena, playlist.curator);
                }
                if (attribute == "description") {
                    return read_description(v, arena, playlist.description);
                }
                if (attribute == "artwork") {
                    return read_artwork(v, arena, playlist.artwork);
                }
                if (attribute == "dateAdded") {
                    return read_string(v, arena, playlist.added);
                }
                if (attribute == "canEdit") {
                    return read_bool(v, playlist.can_edit);
                }
                return {};
            });
        }
        if (key == "relationships") {
            return read_tracks(field, arena, stack, playlist.tracks, playlist.tracks_next);
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (playlist.id.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    return is_playlist;
}

[[nodiscard]] std::optional<HomeItemKind> home_item_kind(std::string_view type) noexcept {
    if (type == "albums" || type == "library-albums") {
        return HomeItemKind::Album;
    }
    if (type == "playlists" || type == "library-playlists") {
        return HomeItemKind::Playlist;
    }
    if (type == "stations") {
        return HomeItemKind::Station;
    }
    return std::nullopt;
}

std::expected<bool, ParseError> read_home_item(od::value value, LinearArena& arena,
                                               HomeItem& item) {
    std::optional<HomeItemKind> kind;
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "id") {
            return read_string(field, arena, item.id);
        }
        if (key == "href") {
            return read_string(field, arena, item.href);
        }
        if (key == "type") {
            std::string_view type;
            Status peeked = peek_string(field, type);
            kind = home_item_kind(type);
            return peeked;
        }
        if (key == "attributes") {
            return for_each_field(field, [&](std::string_view attribute, od::value v) -> Status {
                if (attribute == "name") {
                    return read_string(v, arena, item.name);
                }
                if (attribute == "artistName" || attribute == "curatorName") {
                    return read_string(v, arena, item.by);
                }
                if (attribute == "artwork") {
                    return read_artwork(v, arena, item.artwork);
                }
                if (attribute == "dateAdded") {
                    return read_string(v, arena, item.added);
                }
                if (attribute == "isLive") {
                    return read_bool(v, item.is_live);
                }
                return {};
            });
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (!kind) {
        return false; // a kind we can't show, whatever else it lacks
    }
    if (item.id.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    item.kind = *kind;
    return true;
}

template <typename T, typename ReadOne>
Status read_named_list(od::value value, std::string_view name, LinearArena& arena, ItemStack& stack,
                       std::span<const T>& out, const ReadOne& read_one) {
    return for_each_field(value, [&](std::string_view key, od::value list) -> Status {
        if (key != name) {
            return {};
        }
        return for_each_field(list, [&](std::string_view part, od::value data) -> Status {
            return part == "data" ? read_array<T>(data, arena, stack, out, read_one) : Status{};
        });
    });
}

// Drops non-numeric ids; reads views/albums only when page != nullptr.
std::expected<bool, ParseError> read_artist(od::value value, LinearArena& arena, ItemStack& stack,
                                            Artist& artist, ArtistPage* page) {
    bool is_artist = true;
    bool has_id = false;
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "id") {
            std::string_view id;
            Status peeked = peek_string(field, id);
            has_id = !id.empty();
            artist.id = to_catalog_id(id);
            return peeked;
        }
        if (key == "type") {
            std::string_view type;
            Status peeked = peek_string(field, type);
            is_artist = type.empty() || type == "artists";
            return peeked;
        }
        if (key == "attributes") {
            return for_each_field(field, [&](std::string_view attribute, od::value v) -> Status {
                if (attribute == "name") {
                    return read_string(v, arena, artist.name);
                }
                if (attribute == "artwork") {
                    return read_artwork(v, arena, artist.artwork);
                }
                return {};
            });
        }
        if (key == "views" && page != nullptr) {
            return read_named_list<Song>(
                field, "top-songs", arena, stack, page->top_songs,
                [&](od::value v, Song& song) { return read_song(v, arena, song); });
        }
        if (key == "relationships" && page != nullptr) {
            return read_named_list<HomeItem>(
                field, "albums", arena, stack, page->albums,
                [&](od::value v, HomeItem& item) -> std::expected<bool, ParseError> {
                    const auto keep = read_home_item(v, arena, item);
                    if (!keep) {
                        return keep;
                    }
                    return *keep && item.kind == HomeItemKind::Album;
                });
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (!has_id) {
        return std::unexpected(ParseError::NoResource);
    }
    return is_artist && artist.id != 0;
}

std::expected<bool, ParseError> read_recommendation(od::value value, LinearArena& arena,
                                                    ItemStack& stack, Recommendation& group) {
    Status status = for_each_field(value, [&](std::string_view key, od::value field) -> Status {
        if (key == "id") {
            return read_string(field, arena, group.id);
        }
        if (key == "attributes") {
            return for_each_field(field, [&](std::string_view attribute, od::value v) -> Status {
                if (attribute != "title") {
                    return {};
                }
                return for_each_field(v, [&](std::string_view part, od::value text) -> Status {
                    return part == "stringForDisplay" ? read_string(text, arena, group.title)
                                                      : Status{};
                });
            });
        }
        if (key == "relationships") {
            return for_each_field(field, [&](std::string_view name, od::value v) -> Status {
                if (name != "contents") {
                    return {};
                }
                return for_each_field(v, [&](std::string_view part, od::value data) -> Status {
                    if (part != "data") {
                        return {};
                    }
                    return read_array<HomeItem>(data, arena, stack, group.items,
                                                [&](od::value e, HomeItem& item) {
                                                    return read_home_item(e, arena, item);
                                                });
                });
            });
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (group.id.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    return !group.items.empty();
}

// Non-JSON (e.g. HTML error page) is NotJson; non-object JSON is WrongType.
Status root_object(od::document& doc, od::object& root) {
    od::json_type type{};
    if (const auto error = doc.type().get(type)) {
        return fail(error);
    }
    if (type == od::json_type::unknown) {
        return std::unexpected(ParseError::NotJson);
    }
    if (const auto error = doc.get_object().get(root)) {
        return fail(error);
    }
    return {};
}

// Fails with NoResource if `data` is missing or empty.
template <typename T, typename ReadOne>
std::expected<std::span<const T>, ParseError> read_data(od::document& doc, LinearArena& arena,
                                                        ItemStack& stack, const ReadOne& read_one) {
    od::object root;
    if (Status status = root_object(doc, root); !status) {
        return std::unexpected(status.error());
    }
    std::span<const T> items;
    Status status = for_each_field(root, [&](std::string_view key, od::value field) -> Status {
        if (key == "data") {
            return read_array<T>(field, arena, stack, items, read_one);
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    // Reject trailing bytes after the root object.
    if (!doc.at_end()) {
        return std::unexpected(ParseError::NotJson);
    }
    if (items.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    return items;
}

// Allows an empty `data` array; missing or null `data` is still NoResource.
template <typename T> struct Page {
    std::span<const T> items;
    std::string_view next;
};

template <typename T, typename ReadOne>
std::expected<Page<T>, ParseError> read_page(od::document& doc, LinearArena& arena,
                                             ItemStack& stack, const ReadOne& read_one) {
    od::object root;
    if (Status status = root_object(doc, root); !status) {
        return std::unexpected(status.error());
    }
    Page<T> page;
    bool has_data = false;
    Status status = for_each_field(root, [&](std::string_view key, od::value field) -> Status {
        if (key == "data") {
            const auto null = is_null(field);
            if (!null) {
                return std::unexpected(null.error());
            }
            if (*null) {
                return {};
            }
            has_data = true;
            return read_array<T>(field, arena, stack, page.items, read_one);
        }
        if (key == "next") {
            return read_string(field, arena, page.next);
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (!doc.at_end()) {
        return std::unexpected(ParseError::NotJson);
    }
    if (!has_data) {
        return std::unexpected(ParseError::NoResource);
    }
    return page;
}

std::expected<Page<HomeItem>, ParseError> read_items(od::document& doc, LinearArena& arena,
                                                     ItemStack& stack, HomeItemKind kind) {
    return read_page<HomeItem>(doc, arena, stack,
                               [&](od::value v, HomeItem& item) -> std::expected<bool, ParseError> {
                                   const auto keep = read_home_item(v, arena, item);
                                   if (!keep) {
                                       return keep;
                                   }
                                   return *keep && item.kind == kind;
                               });
}

} // namespace

std::string_view to_string(ParseError error) noexcept {
    switch (error) {
    case ParseError::NotJson:
        return "not one whole JSON document";
    case ParseError::NotUtf8:
        return "not UTF-8";
    case ParseError::WrongType:
        return "a field has the wrong type";
    case ParseError::NoResource:
        return "no resource in the response";
    case ParseError::TooLarge:
        return "the response is too large";
    case ParseError::ArenaFull:
        return "the arena is full";
    case ParseError::OutOfMemory:
        return "out of memory";
    }
    return "unknown error";
}

struct CatalogParser::Impl {
    explicit Impl(std::size_t max_bytes) noexcept : parser(max_bytes), max_body_bytes(max_bytes) {}

    od::parser parser;
    std::size_t max_body_bytes;
    od::document doc; // reused across calls
    ItemStack stack;  // so is this

    Status open(std::span<const std::byte> body) noexcept {
        stack.clear(); // an error can leave some
        if (body.empty()) {
            return std::unexpected(ParseError::NotJson);
        }
        if (body.size() > max_body_bytes) {
            return std::unexpected(ParseError::TooLarge);
        }
        const simdjson::padded_string_view json(reinterpret_cast<const char*>(body.data()),
                                                body.size(), body.size() + kBodyPadding);
        if (const auto error = parser.iterate(json).get(doc)) {
            return fail(error);
        }
        return {};
    }
};

std::expected<CatalogParser, ParseError>
CatalogParser::create(std::size_t max_body_bytes) noexcept {
    if (max_body_bytes == 0) {
        return std::unexpected(ParseError::TooLarge);
    }
    std::unique_ptr<Impl> impl(new (std::nothrow) Impl(max_body_bytes));
    if (!impl) {
        return std::unexpected(ParseError::OutOfMemory);
    }
    // The parser's own memory, now, so a parse doesn't allocate. Apple's songs are about 1 KB each
    // and become a seventh of that. Only a body of much shorter items makes the stack grow.
    if (const auto error = impl->parser.allocate(max_body_bytes)) {
        return fail(error);
    }
    if (!impl->stack.reserve(max_body_bytes / 6 + sizeof(Song))) {
        return std::unexpected(ParseError::OutOfMemory);
    }
    return CatalogParser(std::move(impl));
}

std::expected<CatalogParser, ParseError>
CatalogParser::create_for(std::size_t body_bytes, std::size_t max_body_bytes) noexcept {
    // At least 1: an empty body is for the parse to complain about.
    return create(std::min(std::max(body_bytes, std::size_t{1}), max_body_bytes));
}

CatalogParser::CatalogParser(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
CatalogParser::CatalogParser(CatalogParser&&) noexcept = default;
CatalogParser& CatalogParser::operator=(CatalogParser&&) noexcept = default;
CatalogParser::~CatalogParser() = default;

std::expected<std::span<const Song>, ParseError>
CatalogParser::parse_songs(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    return read_data<Song>(impl_->doc, arena, impl_->stack,
                           [&](od::value v, Song& song) { return read_song(v, arena, song); });
}

std::expected<std::span<const std::uint64_t>, ParseError>
CatalogParser::parse_song_ids(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page = read_page<std::uint64_t>(
        impl_->doc, arena, [](od::value v, std::uint64_t& id) -> std::expected<bool, ParseError> {
            id = 0;
            Status status = for_each_field(v, [&](std::string_view key, od::value field) -> Status {
                if (key != "id") {
                    return {};
                }
                std::string_view text;
                Status peeked = peek_string(field, text);
                id = to_catalog_id(text);
                return peeked;
            });
            if (!status) {
                return std::unexpected(status.error());
            }
            if (id == 0) {
                return std::unexpected(ParseError::NoResource);
            }
            return true;
        });
    if (!page) {
        return std::unexpected(page.error());
    }
    return page->items;
}

std::expected<Album, ParseError> CatalogParser::parse_album(std::span<const std::byte> body,
                                                            LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto albums =
        read_data<Album>(impl_->doc, arena, impl_->stack, [&](od::value v, Album& album) {
            return read_album(v, arena, impl_->stack, album);
        });
    if (!albums) {
        return std::unexpected(albums.error());
    }
    return albums->front();
}

std::expected<Playlist, ParseError> CatalogParser::parse_playlist(std::span<const std::byte> body,
                                                                  LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto playlists =
        read_data<Playlist>(impl_->doc, arena, impl_->stack, [&](od::value v, Playlist& playlist) {
            return read_playlist(v, arena, impl_->stack, playlist);
        });
    if (!playlists) {
        return std::unexpected(playlists.error());
    }
    return playlists->front();
}

std::expected<ArtistPage, ParseError> CatalogParser::parse_artist(std::span<const std::byte> body,
                                                                  LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto artists =
        read_data<ArtistPage>(impl_->doc, arena, impl_->stack, [&](od::value v, ArtistPage& page) {
            return read_artist(v, arena, impl_->stack, page.artist, &page);
        });
    if (!artists) {
        return std::unexpected(artists.error());
    }
    return artists->front();
}

static Status read_group(std::string_view kind, od::value group, LinearArena& arena,
                         ItemStack& stack, SearchResults& results) {
    return for_each_field(group, [&](std::string_view key, od::value v) -> Status {
        if (key != "data") {
            return {};
        }
        if (kind == "songs") {
            return read_array<Song>(v, arena, stack, results.songs,
                                    [&](od::value e, Song& s) { return read_song(e, arena, s); });
        }
        if (kind == "albums") {
            return read_array<Album>(v, arena, stack, results.albums, [&](od::value e, Album& a) {
                return read_album(e, arena, stack, a);
            });
        }
        if (kind == "artists") {
            return read_array<Artist>(
                v, arena, stack, results.artists,
                [&](od::value e, Artist& a) { return read_artist(e, arena, stack, a, nullptr); });
        }
        return read_array<Playlist>(
            v, arena, stack, results.playlists,
            [&](od::value e, Playlist& p) { return read_playlist(e, arena, stack, p); });
    });
}

std::expected<SearchResults, ParseError>
CatalogParser::parse_search(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    od::object root;
    if (Status status = root_object(impl_->doc, root); !status) {
        return std::unexpected(status.error());
    }
    SearchResults results;
    bool found = false;
    Status status = for_each_field(root, [&](std::string_view key, od::value field) -> Status {
        if (key != "results") {
            return {};
        }
        found = true;
        return for_each_field(field, [&](std::string_view kind, od::value group) -> Status {
            // Skip unknown result kinds regardless of type.
            if (kind != "songs" && kind != "albums" && kind != "playlists" && kind != "artists") {
                return {};
            }
            return read_group(kind, group, arena, impl_->stack, results);
        });
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (!impl_->doc.at_end()) {
        return std::unexpected(ParseError::NotJson);
    }
    if (!found) {
        return std::unexpected(ParseError::NoResource);
    }
    return results;
}

std::expected<SearchResults, ParseError>
CatalogParser::parse_charts(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    od::object root;
    if (Status status = root_object(impl_->doc, root); !status) {
        return std::unexpected(status.error());
    }
    SearchResults results;
    bool found = false;
    Status status = for_each_field(root, [&](std::string_view key, od::value field) -> Status {
        if (key != "results") {
            return {};
        }
        found = true;
        return for_each_field(field, [&](std::string_view kind, od::value charts) -> Status {
            if (kind != "songs" && kind != "albums" && kind != "playlists") {
                return {};
            }
            const auto null = is_null(charts);
            if (!null) {
                return std::unexpected(null.error());
            }
            if (*null) {
                return {};
            }
            od::array array;
            if (const auto error = charts.get_array().get(array)) {
                return fail(error);
            }
            bool first = true;
            for (auto element : array) {
                od::value chart;
                if (const auto error = std::move(element).get(chart)) {
                    return fail(error);
                }
                if (!std::exchange(first, false)) {
                    continue;
                }
                if (Status read = read_group(kind, chart, arena, impl_->stack, results); !read) {
                    return read;
                }
            }
            return {};
        });
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    if (!impl_->doc.at_end()) {
        return std::unexpected(ParseError::NotJson);
    }
    if (!found) {
        return std::unexpected(ParseError::NoResource);
    }
    return results;
}

std::expected<PlaylistPage, ParseError>
CatalogParser::parse_playlist_list(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page =
        read_page<Playlist>(impl_->doc, arena, impl_->stack, [&](od::value v, Playlist& playlist) {
            return read_playlist(v, arena, impl_->stack, playlist);
        });
    if (!page) {
        return std::unexpected(page.error());
    }
    return PlaylistPage{.playlists = page->items, .next = page->next};
}

std::expected<SongPage, ParseError> CatalogParser::parse_song_list(std::span<const std::byte> body,
                                                                   LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page =
        read_page<Song>(impl_->doc, arena, impl_->stack,
                        [&](od::value v, Song& song) { return read_song(v, arena, song); });
    if (!page) {
        return std::unexpected(page.error());
    }
    return SongPage{.songs = page->items, .next = page->next};
}

std::expected<std::span<const Recommendation>, ParseError>
CatalogParser::parse_recommendations(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page = read_page<Recommendation>(
        impl_->doc, arena, impl_->stack, [&](od::value v, Recommendation& group) {
            return read_recommendation(v, arena, impl_->stack, group);
        });
    if (!page) {
        return std::unexpected(page.error());
    }
    return page->items;
}

std::expected<AlbumPage, ParseError>
CatalogParser::parse_album_list(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page = read_items(impl_->doc, arena, impl_->stack, HomeItemKind::Album);
    if (!page) {
        return std::unexpected(page.error());
    }
    return AlbumPage{.albums = page->items, .next = page->next};
}

std::expected<std::span<const HomeItem>, ParseError>
CatalogParser::parse_stations(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page = read_items(impl_->doc, arena, impl_->stack, HomeItemKind::Station);
    if (!page) {
        return std::unexpected(page.error());
    }
    return page->items;
}

std::expected<std::span<const HomeItem>, ParseError>
CatalogParser::parse_recently_played(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page =
        read_page<HomeItem>(impl_->doc, arena, impl_->stack, [&](od::value v, HomeItem& item) {
            return read_home_item(v, arena, item);
        });
    if (!page) {
        return std::unexpected(page.error());
    }
    return page->items;
}

std::expected<std::string_view, ParseError>
CatalogParser::parse_storefront(std::span<const std::byte> body, LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto page = read_page<std::string_view>(
        impl_->doc, arena, impl_->stack,
        [&](od::value v, std::string_view& id) -> std::expected<bool, ParseError> {
            const Status status = for_each_field(v, [&](std::string_view key, od::value field) {
                return key == "id" ? read_string(field, arena, id) : Status{};
            });
            if (!status) {
                return std::unexpected(status.error());
            }
            return valid_storefront(id);
        });
    if (!page) {
        return std::unexpected(page.error());
    }
    if (page->items.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    return page->items.front();
}

} // namespace am::net
