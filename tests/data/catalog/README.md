# Sample catalog responses

Apple Music API responses for the catalog parser's tests and fuzzer
(`src/net/catalog_parser.hpp`, #105). They're written by hand in the shape of
the examples in Apple's public API documentation, not captured from an
account, so nothing personal or licensed is in them; the names, ids and URLs
are made up.

- `album.json`: GET /v1/catalog/us/albums/{id}, with three tracks on two discs.
- `playlist.json`: GET /v1/catalog/us/playlists/{id}, two songs and a music
  video, with a `next` page of tracks.
- `songs.json`: GET /v1/catalog/us/songs?ids=..., two songs.
- `search.json`: GET /v1/catalog/us/search?types=songs,albums,playlists.
- `artist.json`: GET /v1/catalog/us/artists/{id}?views=top-songs&include=albums, two
  top songs and two albums.
- `search-empty.json`: a search with no matches.
- `charts.json`: GET /v1/catalog/us/charts?types=songs,albums,playlists, with two
  charts of songs and none of playlists.
- `recommendations.json`: GET /v1/me/recommendations, a group of playlists, a
  mixed one, one with only music videos and one with nothing in it.
- `not-found.json`: what Apple sends with a 404.

The 500-track playlist for the benchmark is made in code
(`tests/catalog_samples.hpp`), not kept here.
