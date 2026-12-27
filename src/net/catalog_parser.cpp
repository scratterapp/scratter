// Apple Music catalog responses into the arena (catalog_parser.hpp, #105).
//
// Apple's API speaks JSON:API: every response has `data`, an array of
// resources, and each resource has an `id`, a `type`, its `attributes` and
// its `relationships` to other resources (an album's tracks, say), which are
// resources again:
//
//   {"data": [{"id": "1440857781", "type": "albums",
//              "attributes": {"name": "...", "artistName": "...", ...},
//              "relationships": {"tracks": {"data": [{"id": ..., "type": "songs",
//                                                     "attributes": {...}}, ...],
//                                           "next":
//                                           "/v1/catalog/us/albums/.../tracks?offset=300"}}}]}
//
// simdjson's On-Demand API reads the body front to back without building a
// tree first: each object below is walked field by field, the fields we want
// are read and copied into the arena, and everything else is skipped over.
// Field order doesn't matter. A value can only be read once, and only while
// the walk is at it, which is why the helpers take an ondemand::value and use
// it up.

#include "net/catalog_parser.hpp"

#include "net/music_api.hpp"

#include "net/http_client.hpp" // kBodyPadding

#include <simdjson.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <new>
#include <optional>
#include <system_error>
#include <utility>

namespace am::net {

namespace {

namespace od = simdjson::ondemand;
using common::LinearArena;

// HttpResponse::body is followed by kBodyPadding zero bytes; simdjson needs
// at least SIMDJSON_PADDING of them.
static_assert(kBodyPadding >= simdjson::SIMDJSON_PADDING);

using Status = std::expected<void, ParseError>;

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

// True for null, which Apple may send for a field it has no value for. We
// treat it the same as a missing field. A value that's no JSON type at all
// ('1', say) is an error here, not a wrong type later.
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

// Calls on_field(key, value) for each field of an object, in the order they
// come, and stops at the first error.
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

// The same for an object that's a field's value. A null is the same as an
// empty object.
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

// A string, copied into the arena.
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

// A string we only look at, not keep: it points into the parser's buffer.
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

// A whole number from 0 to `max`.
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

// true or false; null is false.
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

// "durationInMillis", into microseconds.
Status read_duration(od::value value, std::uint64_t& micros) {
    constexpr std::uint64_t kMaxMillis = std::numeric_limits<std::uint64_t>::max() / 1000;
    std::uint64_t millis = 0;
    if (Status status = read_number(value, kMaxMillis, millis); !status) {
        return status;
    }
    micros = millis * 1000;
    return {};
}

// The id as a number, if it's all digits and fits (catalog ids are).
[[nodiscard]] std::uint64_t to_catalog_id(std::string_view id) noexcept {
    std::uint64_t number = 0;
    const char* const end = id.data() + id.size();
    const auto [stop, error] = std::from_chars(id.data(), end, number);
    if (error != std::errc{} || stop != end) {
        return 0;
    }
    return number;
}

// {"url": "https://.../{w}x{h}bb.jpg", "width": 3000, "height": 3000, ...}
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

// Reads an array of resources into the arena with read_one(value, item),
// which returns whether to keep the item. A null array is an empty one.
template <typename T, typename ReadOne>
Status read_array(od::value value, LinearArena& arena, std::span<const T>& out,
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
    // On-Demand reads front to back, so it can't know how many items there
    // are until it's been through them once. count_elements() does that pass
    // over the array (skipping, not reading) and rewinds, so the items can go
    // into one array in the arena, side by side.
    std::size_t count = 0;
    if (const auto error = array.count_elements().get(count)) {
        return fail(error);
    }
    if (count == 0) {
        return {};
    }
    const auto items = arena.make_array<T>(count);
    if (!items) {
        return std::unexpected(ParseError::ArenaFull);
    }
    std::size_t kept = 0;
    for (auto result : array) {
        od::value element;
        if (const auto error = std::move(result).get(element)) {
            return fail(error);
        }
        // count_elements() and this loop see the same array, so this can't
        // happen; but a write past the end would land in the arena's own
        // block, where ASan can't see it, so check anyway.
        if (kept == items->size()) {
            return std::unexpected(ParseError::NotJson);
        }
        T& item = (*items)[kept];
        const auto keep = read_one(element, item);
        if (!keep) {
            return std::unexpected(keep.error());
        }
        if (*keep) {
            ++kept;
        } else {
            item = T{};
        }
    }
    out = items->first(kept);
    return {};
}

// "playParams": {"id": "i.xyz", "catalogId": "1440857786", ...}. Library
// songs carry their numeric catalog id here rather than in the resource's own
// `id`.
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

// One resource from a list of tracks: kept if it's a song (or says nothing
// about its type), left out if it's a music video or anything else.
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

// "relationships": {"tracks": {"data": [...], "next": "..."}, ...}
Status read_tracks(od::value value, LinearArena& arena, std::span<const Song>& tracks,
                   std::string_view& next) {
    return for_each_field(value, [&](std::string_view key, od::value relationship) -> Status {
        if (key != "tracks") {
            return {};
        }
        return for_each_field(
            relationship, [&](std::string_view field_key, od::value field) -> Status {
                if (field_key == "data") {
                    return read_array<Song>(field, arena, tracks, [&](od::value v, Song& song) {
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

std::expected<bool, ParseError> read_album(od::value value, LinearArena& arena, Album& album) {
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
            return read_tracks(field, arena, album.tracks, album.tracks_next);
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

// "description": {"standard": "...", "short": "..."}: the standard one if
// there is one.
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

std::expected<bool, ParseError> read_playlist(od::value value, LinearArena& arena,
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
            return read_tracks(field, arena, playlist.tracks, playlist.tracks_next);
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

// The kind a resource's type names, or nullopt for one Home can't show.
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

// An album, playlist or station; anything else is left out.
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

// {"<name>": {"data": [...], ...}, ...}: the resources under `name`.
template <typename T, typename ReadOne>
Status read_named_list(od::value value, std::string_view name, LinearArena& arena,
                       std::span<const T>& out, const ReadOne& read_one) {
    return for_each_field(value, [&](std::string_view key, od::value list) -> Status {
        if (key != name) {
            return {};
        }
        return for_each_field(list, [&](std::string_view part, od::value data) -> Status {
            return part == "data" ? read_array<T>(data, arena, out, read_one) : Status{};
        });
    });
}

// An artist whose page can be asked for; one with another kind of id is left
// out. The songs and albums are only read into a `page`.
std::expected<bool, ParseError> read_artist(od::value value, LinearArena& arena, Artist& artist,
                                            ArtistPage* page) {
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
                field, "top-songs", arena, page->top_songs,
                [&](od::value v, Song& song) { return read_song(v, arena, song); });
        }
        if (key == "relationships" && page != nullptr) {
            return read_named_list<HomeItem>(
                field, "albums", arena, page->albums,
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

// {"id": "...", "attributes": {"title": {"stringForDisplay": "..."}},
//  "relationships": {"contents": {"data": [...]}}}
std::expected<bool, ParseError> read_recommendation(od::value value, LinearArena& arena,
                                                    Recommendation& group) {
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
                    return read_array<HomeItem>(data, arena, group.items,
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

// The object every response is. Something that isn't JSON at all (an HTML
// error page from a proxy, say) is NotJson; JSON that isn't an object is
// WrongType.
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

// {"data": [...]}: every resource in it, read by read_one. Fails with
// NoResource when there's no `data` or it's empty.
template <typename T, typename ReadOne>
std::expected<std::span<const T>, ParseError> read_data(od::document& doc, LinearArena& arena,
                                                        const ReadOne& read_one) {
    od::object root;
    if (Status status = root_object(doc, root); !status) {
        return std::unexpected(status.error());
    }
    std::span<const T> items;
    Status status = for_each_field(root, [&](std::string_view key, od::value field) -> Status {
        if (key == "data") {
            return read_array<T>(field, arena, items, read_one);
        }
        return {};
    });
    if (!status) {
        return std::unexpected(status.error());
    }
    // Nothing may follow the document: trailing bytes mean it isn't the
    // JSON we think it is.
    if (!doc.at_end()) {
        return std::unexpected(ParseError::NotJson);
    }
    if (items.empty()) {
        return std::unexpected(ParseError::NoResource);
    }
    return items;
}

// {"data": [...], "next": "..."}: a paginated list. Unlike read_data(), an
// empty `data` array is valid (e.g. a user with no playlists or an empty
// playlist), while a missing or null `data` is still NoResource.
template <typename T> struct Page {
    std::span<const T> items;
    std::string_view next;
};

template <typename T, typename ReadOne>
std::expected<Page<T>, ParseError> read_page(od::document& doc, LinearArena& arena,
                                             const ReadOne& read_one) {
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
            return read_array<T>(field, arena, page.items, read_one);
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

// A page of `kind`; anything else in it is left out.
std::expected<Page<HomeItem>, ParseError> read_items(od::document& doc, LinearArena& arena,
                                                     HomeItemKind kind) {
    return read_page<HomeItem>(doc, arena,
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
    od::document doc; // the body being parsed; reused, so it's here and not on the stack

    // Starts a parse of `body`.
    Status open(std::span<const std::byte> body) noexcept {
        if (body.empty()) {
            return std::unexpected(ParseError::NotJson);
        }
        if (body.size() > max_body_bytes) {
            return std::unexpected(ParseError::TooLarge);
        }
        // The bytes after the body are the padding (see the header).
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
    // All of the parser's own memory, now, so a parse never allocates.
    if (const auto error = impl->parser.allocate(max_body_bytes)) {
        return fail(error);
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
    return read_data<Song>(impl_->doc, arena,
                           [&](od::value v, Song& song) { return read_song(v, arena, song); });
}

std::expected<Album, ParseError> CatalogParser::parse_album(std::span<const std::byte> body,
                                                            LinearArena& arena) noexcept {
    if (Status status = impl_->open(body); !status) {
        return std::unexpected(status.error());
    }
    const auto albums = read_data<Album>(
        impl_->doc, arena, [&](od::value v, Album& album) { return read_album(v, arena, album); });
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
        read_data<Playlist>(impl_->doc, arena, [&](od::value v, Playlist& playlist) {
            return read_playlist(v, arena, playlist);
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
        read_data<ArtistPage>(impl_->doc, arena, [&](od::value v, ArtistPage& page) {
            return read_artist(v, arena, page.artist, &page);
        });
    if (!artists) {
        return std::unexpected(artists.error());
    }
    return artists->front();
}

// The songs, albums, artists or playlists (`kind`) of {"data": [...]}, into `results`.
static Status read_group(std::string_view kind, od::value group, LinearArena& arena,
                         SearchResults& results) {
    return for_each_field(group, [&](std::string_view key, od::value v) -> Status {
        if (key != "data") {
            return {};
        }
        if (kind == "songs") {
            return read_array<Song>(v, arena, results.songs,
                                    [&](od::value e, Song& s) { return read_song(e, arena, s); });
        }
        if (kind == "albums") {
            return read_array<Album>(v, arena, results.albums, [&](od::value e, Album& a) {
                return read_album(e, arena, a);
            });
        }
        if (kind == "artists") {
            return read_array<Artist>(v, arena, results.artists, [&](od::value e, Artist& a) {
                return read_artist(e, arena, a, nullptr);
            });
        }
        return read_array<Playlist>(v, arena, results.playlists, [&](od::value e, Playlist& p) {
            return read_playlist(e, arena, p);
        });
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
    // {"results": {"songs": {"data": [...]}, "albums": {...}, ...}}
    SearchResults results;
    bool found = false;
    Status status = for_each_field(root, [&](std::string_view key, od::value field) -> Status {
        if (key != "results") {
            return {};
        }
        found = true;
        return for_each_field(field, [&](std::string_view kind, od::value group) -> Status {
            // Only the four kinds we read; anything else Apple adds there is
            // skipped, whatever its type.
            if (kind != "songs" && kind != "albums" && kind != "playlists" && kind != "artists") {
                return {};
            }
            return read_group(kind, group, arena, results);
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
    // {"results": {"songs": [{"chart": "most-played", "data": [...]}], "albums": [...], ...}}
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
                if (Status read = read_group(kind, chart, arena, results); !read) {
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
    const auto page = read_page<Playlist>(impl_->doc, arena, [&](od::value v, Playlist& playlist) {
        return read_playlist(v, arena, playlist);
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
    const auto page = read_page<Song>(
        impl_->doc, arena, [&](od::value v, Song& song) { return read_song(v, arena, song); });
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
    const auto page =
        read_page<Recommendation>(impl_->doc, arena, [&](od::value v, Recommendation& group) {
            return read_recommendation(v, arena, group);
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
    const auto page = read_items(impl_->doc, arena, HomeItemKind::Album);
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
    const auto page = read_items(impl_->doc, arena, HomeItemKind::Station);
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
    const auto page = read_page<HomeItem>(impl_->doc, arena, [&](od::value v, HomeItem& item) {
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
        impl_->doc, arena,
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
