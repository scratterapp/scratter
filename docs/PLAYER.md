# The hidden browser and the player page

Apple Music songs play in a browser page nobody sees (#4). The daemon runs it in the system's own
browser: WebView2 on Windows (#200) and QtWebEngine on Linux (#426). Neither is ours, and we never
ship, copy or download one, nor the Widevine module they decrypt with.

```
scratterd
  └─ the hidden browser (WebView2 or QtWebEngine)
       └─ the player page plays the song with MusicKit JS
            └─ a Web Audio tap takes the decoded audio
                 └─ ring buffer → drift controller → PipeWire, ALSA or WASAPI → your speakers
```

| File | What it is |
| --- | --- |
| `src/daemon/browser_host.hpp` | The `BrowserHost` class `main_daemon.cpp` uses. |
| `src/daemon/browser_host/web_view_host.cpp` | The host, on the PAL web view. |
| `src/daemon/browser_host/browser_host_off.cpp` | Stands in for it in a Linux build without QtWebEngine; `start()` says how to turn it on. |
| `src/daemon/browser_host/web_view_page.hpp` | The host's logic without a real web view: which load's lines count, loading the page again or remaking the web view when they go. It refuses every popup. |
| `src/daemon/browser_host/page_session.hpp` | What the page is doing: the scripts waiting for it, its lines, the wait before loading it again. |
| `src/daemon/browser_host/player_page.hpp` | The page, as a string. |
| `src/daemon/browser_host/sign_in_page_host.hpp` | Serves the Apple ID sign-in page to the user's own browser (#289), on `src/pal/interfaces/loopback_listener.hpp` and a thread of its own. |
| `src/pal/interfaces/web_view.hpp` | The web view, which `src/pal/win32/webview2_view.cpp` and `src/pal/linux/qt_web_view.cpp` implement. |

## Turning it on

Windows always has it. On Linux it's a CMake option, which needs QtWebEngine 6.8 or newer
([SETUP.md](SETUP.md) says what to install):

```sh
cmake --preset linux-release -DAM_WITH_QTWEBENGINE=ON
cmake --build --preset linux-release
```

Without it the daemon plays only the test tone, and answers a song or a sign-in with
`NotSupported`.

## Without a browser (#187)

On Linux, `AM_WITH_NATIVE_PLAYER` builds a player of the daemon's own instead. It asks Apple for
the song, the installed Widevine unlocks it and FFmpeg decodes it. The same `BrowserHost` class
stands in front, and it says what happens with the page's events, so the rest of the daemon works
as with the page.

It's unfinished. It plays a song from its start to its end, and plays, pauses, stops and skips. It
can't seek, join the next song without a gap, play previews, sign in, or find similar songs and
stations yet. Sign in with a QtWebEngine build first: both read the same keyring.

| File in `src/daemon/native_player/` | What it is |
| --- | --- |
| `native_host.cpp` | `BrowserHost` for this player. |
| `song_worker.cpp` | One thread that asks Apple, downloads a part ahead, unlocks, decodes and writes. |
| `song_feed.hpp` | Writes the sound at the speed you hear it, so the drift controller can settle (#85). |
| `song_reader.cpp`, `aac_decoder.cpp` | Read the song's parts and decode them. |

Nothing of a song, a licence or a token reaches the disk or a log. At a song's end the daemon's log
says what the file said about where the sound starts and ends.

## The sandbox and Widevine on Linux

Chromium runs web pages and Widevine in a sandbox, which on Linux needs **user namespaces**, a
kernel feature that lets a normal user give a process its own empty view of the system. Arch and
CachyOS allow it; Ubuntu 23.10 and later restrict it with AppArmor. Without it Chromium aborts the
whole process, and QtWebEngine runs inside the daemon (#144). So the daemon checks first
(`user_namespaces_work()` in `src/pal/linux/browser_sandbox.cpp`), and if it can't work it refuses
the song with `Failed` and says why in its log, while whatever was playing goes on.

Widevine comes from the system's Chromium or Chrome folder, or else it's the newest copy that
another browser keeps, such as Brave or Firefox (`src/pal/linux/browser_files.cpp`). Keeping the
system's copy current is its package's job: Google revokes old versions, and a revoked one is
refused every license.

Nothing the browser keeps reaches the disk: its profile is off the record. The player page also
keeps MusicKit's `localStorage` and `sessionStorage` in memory of its own.

## The Apple Music player page (#4)

The page is `player_page.hpp`, served from memory at `https://player.invalid/player.html`: DRM only
works on a secure origin, and `.invalid` is a name reserved so it can never be a real website. It
loads MusicKit JS v3 and plays one song at a time by catalog id. The daemon runs functions in the
page, and the page answers with lines it posts back
(`window.chrome.webview.postMessage`, which `src/pal/linux/qt_web_view_script.hpp` gives the page in
QtWebEngine). This section is the contract between the two.

`tests/player_page.test.js` holds the page to it without a browser: ctest runs
the page's script under Node with a fake MusicKit, in the orders the daemon's
calls and MusicKit's answers can come in, and checks the `am:` lines it prints.
`tests/seek_pauses.test.js` runs the same script together with the daemon's
playback code, on a made-up clock, and measures the silence after a seek. Both
are left out of the build where CMake finds no Node (18 or newer). What
MusicKit itself does still needs a person with an Apple ID and ears.

MusicKit JS loads from Apple's CDN without an integrity hash. Apple serves it
only at the moving v3 address and changes the file in place, so a hash would
break the page on Apple's next update. The daemon keeps the browser to Apple's
own sites instead.

MusicKit's documented names and the ones it uses at runtime have differed
between versions. Where they might, the page listens for both
(`nowPlayingItemDidChange` and `mediaItemDidChange`), and it compares play
states by name, never by number.

`amctl load song ID` and the window send a `LoadTrackReq` with
`source = TrackSource::Catalog` and the catalog id. The daemon acks it at once
(within the 2 s every request gets), then starts the page; what happens next
reaches clients as a `TrackChangedEvent` or a `PlaybackStateEvent`.

### What the page offers

| Function | What it does |
| --- | --- |
| `amConfigure(developerToken)` | Sets up MusicKit with the developer token. Called once after each page load, before anything else, and again on the same page when a new token arrives after `am:error token`. If it fails it prints one `am:error` (`token` when MusicKit won't take the token, `network` when MusicKit JS didn't load). |
| `amLoad(catalogId, load, next)` | Loads the song and starts it in the play state last asked for. `load` is the daemon's number for this request (`Playback::song_load()`), counting from 1 and new for every `amLoad`, the same song's again too; the page's `am:track`, `am:ended` and `am:error` name it. `next` is the song after it in the daemon's play queue (`Playback::next_song_id()`), left out when the next item isn't a song, there is none, or Repeat One is on; see "The next song" below. All three are strings (`"1440833098"`, `"12"`): they can be bigger than a JavaScript number holds exactly. On a page whose `amConfigure()` failed, it answers with that same `am:error` again, naming this load. A page loaded again after its renderer died gets the same `amLoad`, number and all: it's still the load the daemon waits on. |
| `amNext(next)` | The song after the one loaded changed, because the queue was edited or shuffled, or Repeat One was turned on or off: `next` as in `amLoad`, left out when there is none now. |
| `amSimilar(load)` | Asks for songs like the one of `amLoad` number `load`, for autoplay. They come as `am:similar`, or not at all; for any other load it does nothing. See "Similar songs" below. |
| `amStation(id, number)` | Asks for some songs of Apple Music station `id`, for the daemon's queue. They come as `am:station` with that `number`, unless a newer `amStation()` came first. What plays isn't touched. Before `amConfigure` is done it waits for it. See "Stations" below. |
| `amDropStation(number)` | Nobody wants that `amStation()`'s answer any more (a new queue, a sign-out), so its frame goes away and no `am:station` comes. Nothing if it isn't the one being asked for. |
| `amPlay()`, `amPause()`, `amStop()` | Set the play state. MusicKit drops a `play()` or `pause()` within 250 ms of the last one and answers as if it had worked, so one that comes that soon waits until MusicKit takes it, unless another comes first (#787, #788). It also ignores a `pause()` while it's still starting a song, so the page pauses again once the song plays (#798). Or it keeps that `pause()` until the audio is there and pauses then, even after a later `play()`, so the page plays again (#814). |
| `amSeek(seconds)` | Jumps to `seconds` from the start of the song. Where the song has loaded, it moves MusicKit's audio element, which takes effect at once, and tells MusicKit with a `timeupdate` event: in a song's last half second the element also waits for the next song's sound, and MusicKit asks for that song's licence only when the clock moves (#821). Elsewhere, or if no element keeps the song's time, it uses MusicKit's `seekToTime()`, which takes about 250 ms: only that has MusicKit load the new spot, and an element moved there would wait for good (#627). An `amPlay()` before then waits for it, for 5 seconds at most, so the old spot isn't heard (#534). With another song queued, or in a song that was joined to the one before, `seekToTime()` throws away what has loaded and can fail with a playback error, and before a song has played it does nothing, so there the page loads the song again with `setQueue({ song, startTime })` (#652). A stopped song is loaded again too, as MusicKit starts it from 0 wherever it was moved to (#799). Loading it again waits for a `play()` MusicKit hasn't answered yet, for 5 seconds at most, or that would start the song from 0 (#799). A seek to the end of the song (the length in `am:track`, at most 30 seconds for a preview) moves nothing, and the next `amPlay()` prints `am:ended` instead of playing. The page can't leave that to the audio element: with another song queued its `duration` is `Infinity`, so it never ends (#626), and without one the browser would start the song over. |
| `amSetUserToken(token)` | Signs MusicKit in with the saved Music-User-Token, so songs play in full, or out with `""`, so they play as previews. Called after `amConfigure()` on every load, and again when the keyring's sign-in changes. The keyring decides; MusicKit's own copy lives only in the page's in-memory storage (#266). MusicKit keeps playing a song it has already loaded as it was, so after a sign-in the daemon loads a preview again from the start, in the same play state, to play it in full (`Playback::on_signed_in`, #163), and after a sign-out it stops active full-song playback instead of letting it play on (`Playback::on_signed_out`, #263); an `amLoad` waits for a sign-out to finish. A sign-out whose `unauthorize()` fails, or hasn't finished in 5 seconds, drops MusicKit's token instead, so songs still play as previews (#242) and `am:ready`, loads and sign-ins don't wait forever (#243). Given the token the page just sent as `am:token`, it does nothing. |

Volume isn't here: the daemon sets it in its own audio path, after the page.

The daemon sends `amLoad()` and then the play state (`amPlay()` and the
others) straight after it, without waiting. So while a song is still loading,
`amPlay()` and `amPause()` only note what's wanted: playing the old queue then
would replay the song before for a moment.

#### The next song (#329)

Looking a song up (`setQueue({ song })`) takes about 200 ms the first time,
and starting it from there about 600 ms more before its first sound. So once a
song is heard, the page adds `next` to MusicKit's queue after it
(`playLater`). An `amLoad` of that song then plays it from MusicKit's queue
(`changeToMediaAtIndex`), so its first sound comes sooner. The daemon's queue still decides what plays, and MusicKit's only
ever holds the songs the daemon named, in order:

- An `amLoad` of any other song, a change that fails, an item MusicKit says it
  can't play or moves past, and an `amLoad` after `amSetUserToken()` or
  `amConfigure()` load the song with `setQueue` as before, which also starts
  MusicKit's queue over, as does a queue that has reached 100 songs.
- `amNext()` with another song takes the one queued before out of MusicKit's
  queue (`queue.remove`) and adds the new one; MusicKit then swaps the audio it
  had joined on. With no song, `queue.remove` would leave that audio, so the
  queued song stays until 4 seconds before the end, and `clearQueue()` then
  takes it out with its audio (#706). It's still `queue.remove` in a song's last
  4 seconds, and while MusicKit loads the queued song: up to 0.7 s of the
  removed song can be heard, or this one's end is cut.
- A second change while MusicKit still swaps that audio waits until the first
  one's song has begun to load, for 3 seconds at most and not in a song's last 4.
  Without the wait, MusicKit can keep the newest song in its queue and never load
  it, and it then starts up to 3 seconds late (#815).
- MusicKit asks for the next song's licence once, in the last 15 seconds. If the
  next song has just changed, that can be the old one's, and MusicKit has stopped
  listening to `timeupdate` by then. So in that time the page calls MusicKit's
  check itself (`onTimeUpdate()`, not public) each time the clock moves. The check
  only asks for that licence, and skips one it has asked for (#815). If MusicKit
  still waits at the end of this song and the next one's first part has loaded,
  the page says `am:ended`, and that song's `amLoad` starts it. If the part hasn't
  loaded, MusicKit continues when it arrives.
- A `playLater` that fails is only logged; the song's own `amLoad` reports
  the error.
- `changeToMediaAtIndex` plays the song at once, so a song that should stay
  paused loads with `setQueue` instead. If a pause, stop or seek only comes
  while MusicKit changes to it, the page loads it again with `setQueue`, from
  its start or the seek's spot: `seekToTime()` can do nothing before a song has
  been heard, or leave MusicKit silent for good (#711).
- `setQueue` doesn't end the start of a song that isn't ready yet, and MusicKit
  plays whichever song is ready last. If that's the one before, the page loads
  the right one again, once per `amLoad` (#813).
- Signed in, MusicKit plays the queued song by itself when one ends. The page
  says `am:ended` all the same, once, and also when MusicKit moved on to
  another item without the ended state (a seamless transition). When that's
  the song the daemon last named as `next`, the daemon doesn't stop its audio
  as a switch does (`Playback::play_on_into()`), and the `amLoad` finds the
  song already playing and leaves it alone, so nothing is cut off or started
  twice (#652). If MusicKit is on it but paused, stopped or at an end, or gave
  an error since, the page starts it as for a Next.
- `playLater` waits until the song before it is heard. MusicKit prepares the
  next song as soon as it's queued, and only once. If the song before it has
  a buffer by then, the next one's audio goes right behind it in the same
  buffer and there's no gap at all; if not, the next one starts from scratch
  at the end, after about 400 ms of silence (#652).

#### Similar songs (#469)

Autoplay adds songs like the last one before the queue runs out. Only
MusicKit's own autoplay finds such songs, and it puts them in MusicKit's
queue, where they'd play whatever the daemon's queue says. So the page only
borrows it:

- `Playback::tick()` calls `amSimilar()` once for each load, as soon as the
  last song in the queue plays in full (signed in, repeat off). The next song
  has to be there well before this one ends to follow it without a gap. If the
  user queues a song before the answer, it's dropped, and asked for again if
  that song goes.
- Once the song is heard, the page turns `autoplayEnabled` on, reads which
  songs were added, and turns it off again at once, which takes them out. It
  names them in `am:similar`.
- `Playback::add_similar()` puts them in the daemon's queue, marked
  `AddedBy::Autoplay`, without the ones that are in the queue already. If all
  of them are, it adds them again, except the song that plays. The first one
  reaches the page as `amNext()`, like any next song.
- An answer still on its way when autoplay goes off, because another song
  loaded or the user queued one, puts its songs in MusicKit's queue all the
  same. The page takes those out too, without naming them.

#### Stations (#484)

Only MusicKit can say which songs a station plays, and only by making the
station its queue, which would throw out the song that plays. So the page asks
a second MusicKit, in a hidden frame that's there only while it asks:

- The frame has storage in memory like the page's, but its own, and gets the
  same developer token and Music-User-Token. It never plays anything.
- `setQueue({ station, startPlaying: false })` gives two songs or so, and others
  each time, so it's called up to three times, or until there are 50. A live
  station has no songs.
- A sign-out ends it with none, and a new developer token starts it over.
- A developer token that ran out isn't tried, and when Apple refuses it the page says
  `am:error - token` before the empty `am:station`, so the daemon reads a new one.
- `Playback::take_station()` replaces the queue with the first ones, marked
  `AddedBy::Station`. After that `Playback::tick()` asks for more whenever fewer
  than three songs are left while a song plays. A station that had none is asked again when
  the next song loads.
- `PageSession` keeps the question until the page answers, so a page that goes
  away meanwhile is asked again once it's back.

### What the page prints back

Lines starting with `am:` are for the daemon, one event each, with the word
after `am:` saying which. Any other line is only logged, as today.

| Line | When |
| --- | --- |
| `am:ready` | MusicKit took the token and can load songs. |
| `am:track LOAD {"id":"…","title":"…","artist":"…","album":"…","artwork_url":"…","duration_ms":N,"preview":B}` | A song has loaded, the one amLoad number `LOAD` asked for. `id` is the catalog id passed to `amLoad`, even if Apple plays it under another. `artwork_url` has its `{w}` and `{h}` filled in. `preview` is `true` when only Apple's 30-second preview plays, because no one has signed in with an Apple ID yet. A preview's length can arrive late, often only once it plays, so its `am:track` can come twice: first with the whole song's `duration_ms`, then with the preview's. The daemon turns each into the `TrackChangedEvent`, unless `LOAD` isn't the load it waits on (#204). `LOAD` is never `-`. |
| `am:state playing`, `paused`, `stopped`, `buffering` | MusicKit's play state changed. |
| `am:ended LOAD` | The song amLoad number `LOAD` loaded played to its end. |
| `am:similar LOAD ID ID...` | The songs MusicKit would play after the one of `LOAD`: 1 to 50 catalog ids with a space between. The daemon ignores it unless `LOAD` is the song that plays, nothing comes after it, and autoplay is still on with repeat off. |
| `am:station NUMBER ID ID...` | Songs of the station `amStation()` number `NUMBER` asked for: up to 50 catalog ids with a space between, or none if the station has none to give or didn't answer in 15 seconds. The daemon ignores it unless `NUMBER` is the newest. |
| `am:error LOAD KIND text` | Something failed. `LOAD` is the number of the `amLoad` it's about, or `-` when it's about none (an `amConfigure` that failed with no `amLoad` waiting for it, or a developer token that Apple refused, or that ran out, for a station). `KIND` is one word: `token` (Apple refused the developer token, or it ran out; MusicKit's error for a refused load doesn't say so, so before an `other` or a `license`, or when MusicKit says it started a song and is silent, or stops one by itself (#767), the page asks Apple itself, for 5 seconds at most, and after a 401 once more, 1 second later, as some of Apple's servers give one for a good token (#406), and once the token's end time has passed it loads no song with it), `not-found` (no such song), `not-playable` (the song exists but can't play here, for example in this country), `network` (also when a MusicKit call the load waits for hasn't answered in 15 seconds, #425, when a song that should play hasn't for 15 seconds, when a request for the licence or a part of the song got no answer, and when the page can't reach Apple to ask about an unclear error, #810, or which token it refused, #828), `license` (Apple refused the Widevine license, which is the VMP question in spec 3.1.1), `sign-in` (MusicKit's error can be about either token, or it dropped the Music-User-Token and went silent, and Apple takes the developer token when the page asks; likely the user's sign-in, though a lapsed subscription looks the same, so nothing is signed out, #300), `too-many-requests` (Apple answered 429 less than 5 seconds before; MusicKit's errors don't say so, so the page looks at every answer MusicKit gets, #825), or `other`. `text` is MusicKit's own message, for the log. |
| `am:token TOKEN` | MusicKit renewed the Music-User-Token by itself (#300): `TOKEN` is the new one. The page compares after MusicKit's `userTokenDidChange` and each play state change, and says it once for each new token, only when MusicKit already had the daemon's latest. The daemon keeps it in the keyring and hands it back with `amSetUserToken()`; it's ignored unless someone is signed in with no sign-out on its way. |

The JSON after `am:track LOAD` is a single line. The page never prints the
developer token in any line, and the Music-User-Token only as `am:token`. That
line is never logged, and the daemon wipes it once it has read it
(`PageSession::page_line()`).

The daemon reads these lines with `parse_page_event()`
(`src/daemon/browser_host/page_events.hpp`). It refuses a line that isn't exactly
right, whole: an `am:track` without its load number, or with a missing or
repeated field, a catalog id that isn't a string of digits, or a duration
over a day. Fields it doesn't
know are skipped, so the page can send more later, but they still have to be
valid JSON. A cover art link is kept only if it's `https://` to Apple's covers
under `mzstatic.com`, with no spaces or control characters in it. The text
fields (`am:error`'s text, and the title, artist and album) go to the log,
MPRIS, SMTC and the window, so `printable_text()` cleans them: control
characters, C1 ones included, and bytes that aren't valid UTF-8 become `?`,
and a cut never splits a character.

### How the daemon drives it

- **Warming up (#390).** When a window (am-ui) first connects, the daemon
  starts the browser on the player page ahead of the first song, once per run
  (`src/daemon/browser_warm_up.hpp`). As it loads, the page asks for Widevine
  with MusicKit's configuration and makes MediaKeys, which it keeps
  (`warmUp` in `player_page.hpp`): that starts the CDM process, whose first
  start can take seconds of CPU, before any song. It sends no license request
  and doesn't configure MusicKit; the developer token is still read at the
  first song. Its outcome is a `widevine warm-up` log line. A daemon no window
  has connected to starts the browser at the first song, as below, and so does
  one whose warm-up failed.
- **Starting.** The first song starts the browser on the player page, unless it's
  up already. A song asked for before the page has loaded waits for it.
- **The token.** The first song reads the developer token from the keyring on
  a thread of its own (`src/daemon/token_reader.hpp`), since a locked keyring
  asks for a password first and the daemon has audio and clients to keep
  going meanwhile. It's checked (an expired one is a log line, not a request
  to Apple), handed to `BrowserHost::set_developer_token()`, and the daemon's copy
  wiped (`net::wipe_secret()`). The host keeps one copy, to run
  `amConfigure()` again whenever the page loads (after a renderer crash), and wipes it on shutdown, or after
  `am:error token`, so the next song reads the keyring again. A token that
  arrives while a song-to-song switch fades out is kept for the new song, so
  a locked keyring doesn't ask for its password twice.
  In a build that downloads its tokens (`AM_TOKEN_URL`), a newer one waits for a
  song that has to be loaded anyway, once the page's token has 4 days or less
  left: the page is loaded again and configured with it before `amLoad()`. On the
  token's last day the page isn't told the next song, so that song is loaded, after
  a short gap (`src/daemon/token_swap.hpp`). With no usable token in the keyring, a
  song or a sign-in waits for a download first. Clients hear why a song isn't
  playing in a `PlaybackProblemEvent`, which `amctl watch` prints.
- **Events.** The web view hands over each `am:` line (`on_page_line()`) and
  wakes the daemon's reactor, where `PageSession::page_line()` parses it. The daemon takes them with `BrowserHost::take_page_events()`
  after every pass of its event loop, not in the reactor's wake callback,
  which `ShutdownSignal` owns on Windows:
  - `am:track` for the load now playing becomes its title, artist, album, cover
    and length, for the media widget and a `TrackChangedEvent`. Before it
    arrives a song is only its catalog id, with length 0, so it can't be
    seeked yet. A preview's length is never more than 30 seconds, whatever
    `duration_ms` says, so a seek can't go past what the page can play
    (`song_length()` in `src/daemon/song_info.hpp`). A song's
    position stays at the end until `am:ended`. If that never comes (MusicKit
    can swallow the end state, #179), a song whose position has stood still in
    its last `kEndOfSongMargin` (half a second), Playing, for `kEndOfSongGrace`
    (3 seconds) is treated as ended: `Playback::tick()` does what `am:ended`
    does. A pause, seek or
    switch starts the wait over, and a late `am:ended` for that load is
    ignored.
  - `am:ended` moves the daemon's play queue on (#129, `play_queue.hpp`): the
    next item loads, in the play state the daemon had. So do `am:error
    not-found` and `am:error not-playable`, which skip the song, as Apple Music
    does. A song's first `am:error network` or `am:error token` loads the page
    again and asks for the song once more (#373, #765), after a refused
    token only if the keyring has a different one. After a second `network`
    error playback stops too, but the daemon loads the page and the song again
    every `kReconnectEvery` (10 seconds) for up to `kReconnectLimit` (5 minutes),
    with the page told to stop, and plays on from the same spot at the first
    `am:track` (#810). A request for the licence or a part of the song that got
    no answer counts as `network`, a refused licence doesn't. A song loaded with
    the page told to stop sends `am:track` only once Apple has answered, as its
    details can come from the browser's cache. After the last item, and on
    any other `am:error` (which would fail for every song after it too),
    playback stops: clients see a
    `PlaybackStateEvent` with Stopped, and the queue stays. Whatever loads
    next plays, though, a song or the tone: a Stopped the song came
    to by itself doesn't carry over the way one someone asked for does. None
    of this changes the page's side: moving on is an `amLoad()` like any
    other, after the same switch as a `LoadTrackReq`. Play after such a stop
    asks the page for the song again, reading the keyring again first if the
    token was what failed, so Playing never shows over silence.
  - A page can also get stuck (#425). MusicKit's `stop()`, `setQueue()` and
    `changeToMediaAtIndex()` wait for the last song to have started, so if one
    start never finishes, every later song hangs too, and only loading the
    page again ends that. The page therefore makes one of these calls at a
    time, and one that takes 15 seconds (`limited()` in `player_page.hpp`)
    fails the load waiting for it with `am:error LOAD network`. Skipping on
    doesn't start that time over. A page that has hung can't say so: after
    `kPageSilence` (30 seconds) without any `am:` line while a song it was
    sent hasn't loaded, `Playback::tick()` does the same by itself. Waiting
    for the developer token doesn't count.
  - The events waiting when a switch starts are dropped, and the ones that
    arrive during it are ignored: an `am:ended` from the old song mustn't
    stop the new one. `am:error token` is the exception: the token is
    forgotten even then, since it's refused for every song. After a switch,
    `am:track`, `am:ended` and `am:error` count only when they name the
    `amLoad` the daemon is waiting on (#139, #204); one for an earlier load,
    or an error for none, is ignored, again except that `token` still
    forgets the token. A catalog id couldn't do this: it can't tell two
    loads of the same song apart (a queue with one song twice in a row, Play
    after the song stopped by itself, or a sign-in loading it again in full),
    so a late error from the first could stop or skip the second, and a
    preview's late second `am:track` could set the second's length.
    `Playback::judge()` does the matching, and `tests/test_playback.cpp`
    covers each of those orders.
  - `am:ready` and `am:state` are only logged: what clients see is the
    daemon's own play state, which the page follows.

### Which sites the browser may load

The page runs MusicKit JS, code Apple serves, with the developer token in
reach. So the browser loads only what `is_allowed_url()`
(`src/daemon/browser_host/page_policy.hpp`) allows for the page on show:
`player.invalid`, and anything under `apple.com` and `mzstatic.com`. Hosts where
anyone can publish are never on the list: a script there could otherwise hand
the token over in an address.
It's https only, on the usual port, plus
`data:` and `blob:`, which never leave the browser. One address of Apple's is refused while
the page has the user's sign-in: `webPlayerLogout`, with which MusicKit signs
the user out at Apple by itself after a refused song, also when only the
developer token was refused (#767). Sign out in the window still asks for it. Popups (`window.open()`,
`target="_blank"`) are refused outright. What the page logs goes through
`loggable()`, and a refused address is logged as its origin only
(`src/daemon/browser_host/page_log.hpp`), so neither a terminal escape nor a
token in a query reaches the log.

## Audio

The web view hands over planar audio (one array per channel) at the sink's sample rate, on its
audio thread, and `AudioPath::write_planar()` interleaves it into the ring buffer. The same rule as
for the PipeWire callback holds there: no allocating, locking or system calls of ours. The ring
buffer has room for one producer: with the tone that's the reactor's 10 ms tick (`top_up()`), with a
song it's the web view, and the daemon never runs both.

`AudioPath::render()` waits for a target amount of sound before it starts, and again after it runs
dry, because a page's audio arrives about as fast as the sound card takes it. A page doesn't stop
the moment it's told to pause, so `render()` throws away what arrives while paused or stopped, and
waits for fresh sound on play. Frames that arrive when the ring is full are dropped and counted in
`dropped_frames()`.

## When the renderer dies

The page runs in a process of its own, which can crash, run out of memory or be killed. The web view
says so (`on_process_gone()`), and the daemon loads the page again (#60), or makes a new web view if
the whole browser went. The first wait is 1 second. If the page dies again within a minute of
loading, the wait doubles, up to a minute, so a page that crashes as it loads isn't restarted as fast
as it can die. To try it, kill the helper process whose command line has `--type=renderer` and watch
the log and `amctl status --json`'s `ring_buffer_fill`.

## Trying it

With a developer token saved ([SETUP.md](SETUP.md)):

```sh
amctl load song 617154366 # "Get Lucky", Daft Punk
amctl status              # position runs, "of 0:30" for a preview
amctl seek 0:20
```

Expect `page: am:ready`, then `page: am:track 1 {...}` in the daemon's log and the song from your
speakers: 30 seconds of it if nobody has signed in with an Apple ID. When it ends,
`page: am:ended 1`, and the daemon stops or plays the next song in the queue
(`amctl queue song ID ID...`).
