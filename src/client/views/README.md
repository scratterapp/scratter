# views

Dear ImGui views for `am-ui` (Library, Search, Queue, Spectrum). See `docs/SPECIFICATION.md`
section 3.4.2.

- `waiting_view.cpp`: what the window shows while the daemon isn't connected.
- `now_playing.cpp`: what's playing, the position, play/pause and volume.
- `spectrum.cpp`: the spectrum's 64 bars along the bottom of the now-playing view.
- `library_view.cpp`: the signed-in user's playlists down the side
  (`../user_library.hpp`), the open one's songs, and a player bar along the
  bottom. "Search" in its side bar opens the search pane in the middle instead.
- `library_sleeve.cpp`: the same view in the Sleeve theme: pills along the top, the
  open page over the whole window, and the player floating over its lower end. A
  theme's `Layout` (`../theme.hpp`) says which of the two draws.
- `backdrop.cpp`: what's behind every view in the Sleeve theme: the playing cover's
  colors (`../cover_colors.hpp`), fading over to the next song's.
- `search_view.cpp`: the search pane: a search box, then the artists, songs, albums
  and playlists the Apple Music catalog has (`../catalog_search.hpp` does the
  searching). Clicking a song asks the daemon to play it by its catalog id.
- `artist_view.cpp`: an artist's page, over the search pane: their top songs and
  albums. "Back to Search" returns to the results.
- `queue_view.cpp`: the queue pane: the daemon's play queue, the song that
  plays lit up, with names from what the library and search loaded
  (`../queue_text.hpp`). "Queue" in the library's side bar opens it. "Clear" at
  its top takes out every song but the one that plays.
- `autoplay_button.cpp`: the infinity sign at the top of the queue pane: whether
  similar songs are added before the queue runs out.
- `settings_view.cpp`: the settings pane: the theme, the equalizer, the Apple ID
  and the version.
- `equalizer_panel.cpp`: the equalizer in it: a switch, presets and ten sliders.
- `mini_view.cpp`: the mini player (Ctrl+M): a small window kept on top, over
  whichever of the two was open (`../mini_window.hpp` resizes it and back).
- `screen.hpp`: which of the two fills the window; each view can switch to the other.
- `drawing.cpp`: what they share: the app label, round buttons, chips, small
  capitals, the made-up covers and text cut to fit.

Each view draws with the colors and fonts in `../theme.hpp` instead of its own.
Owners: @cocoa55 @kerelosgayed
