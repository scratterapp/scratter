#pragma once

// The page that plays Apple Music songs (issue #4): MusicKit JS v3, one song
// at a time by catalog id. CEF serves it from memory at kPlayerUrl, on the
// same made-up https host as the test film (test_film_page.hpp says why it
// has to be https).
//
// docs/CEF.md, "The Apple Music player page", is the contract with the
// daemon: the functions below (amConfigure, amLoad, amPlay, amPause, amStop,
// amSeek) and the "am:" lines the page prints back (am:ready, am:track,
// am:state, am:ended, am:error). Any other line the page prints is only
// logged. The page never prints the developer token or a Music-User-Token:
// every message from MusicKit goes through clean() first, which also cuts
// out anything shaped like a token.
//
// The daemon stops or skips a song on am:error, so the page prints at most one
// for each amLoad, and none for a song it has already moved on from
// (songError below).
//
// Without an Apple ID sign-in MusicKit only plays Apple's 30-second preview,
// so am:track says "preview":true until there is one, and its duration_ms is
// the length of what actually plays. That length can arrive late, so a
// preview's am:track can come twice (sendTrack below).
//
// am:track carries the catalog id the daemon asked for, never MusicKit's id
// for the item: Apple can play an equivalent song under another id, and the
// daemon ignores an am:track that isn't for the song it loaded.
//
// MusicKit JS comes from Apple's CDN without an integrity hash: Apple serves
// it only at the moving v3 address and changes the file in place, so a hash
// would break the page on Apple's next update. The daemon keeps the browser
// to Apple's own sites instead.
//
// MusicKit's documented names and its runtime have differed between versions,
// so where they might, the page listens for both names (nowPlayingItemDidChange
// and mediaItemDidChange) and compares play states by name, never by number.
//
// tools/test_page/serve.py serves this page to an ordinary browser too, to try
// it by hand with a real token.

#include <string_view>

namespace am::daemon {

inline constexpr std::string_view kPlayerUrl = "https://player.invalid/player.html";

// AM_APP_NAME (the root CMakeLists.txt) is the name MusicKit shows Apple as the
// app's; it's spliced in between the two halves.
inline constexpr std::string_view kPlayerPage = R"html(<!doctype html>
<meta charset="utf-8">
<title>Apple Music player</title>
<script src="https://js-cdn.music.apple.com/musickit/v3/musickit.js" async></script>
<script>
const kAppName = ')html" AM_APP_NAME R"html(';

// One line, at most 300 characters, with anything shaped like a token (a JWT,
// or a long unbroken run of letters and digits) cut out, so no token can reach
// the daemon's log.
const clean = (text) => String(text)
  .replace(/eyJ[\w-]*\.[\w-]*\.[\w-]*/g, '[token]')
  .replace(/[\w+/=-]{100,}/g, '[token]')
  .replace(/\s+/g, ' ').trim().slice(0, 300);

const say = (line) => console.log(`am:${line}`);

let music = null;         // the MusicKit instance, once amConfigure has worked
let listening = null;     // the instance the page's listeners are on
let configures = 0;       // counts amConfigure calls, so a superseded one gives up
let unconfigured = null;  // why the last amConfigure failed: { kind, error }
let wanted = 'play';      // the play state the daemon last asked for
let songId = null;        // the song the daemon last asked for
let item = null;          // MusicKit's item for songId, once it has loaded
let seekTo = null;        // an amSeek() from before the song had loaded
let ready = false;        // the song has loaded and can play, pause and seek
let loads = 0;            // counts loads, so a superseded one gives up
let lastState = null;     // the last am:state line, so each is printed once
let trackSent = false;    // am:track has been printed for this load
let trackDone = false;    // ...with the length that actually plays
let errorSent = 0;        // the load an am:error was last printed for

// Sorts a MusicKit error into one of the contract's kinds by its code.
function errorKind(error) {
  const code = String(error?.errorCode ?? error?.code ?? error?.name ?? '').toUpperCase();
  if (/TOKEN|UNAUTHORIZED|AUTHORIZATION|CONFIGURATION|ACCESS_DENIED/.test(code)) return 'token';
  if (/NOT_FOUND/.test(code)) return 'not-found';
  if (/CONTENT|RESTRICTED|UNSUPPORTED|SUBSCRIPTION|GEO|UPSELL/.test(code)) return 'not-playable';
  if (/MEDIA_LICENSE|MEDIA_KEY|MEDIA_CERTIFICATE|MEDIA_SESSION|WIDEVINE|LICENSE/.test(code)) {
    return 'license';
  }
  if (/NETWORK|SERVICE_UNAVAILABLE|SERVER|TIMEOUT/.test(code)) return 'network';
  return 'other';
}

function sayError(kind, error) {
  const code = error?.errorCode ?? error?.code ?? '';
  const text = error?.description || error?.message || String(error ?? '');
  say(`error ${kind} ${clean(code ? `${code}: ${text}` : text)}`);
}

// An error about a song, from whichever part of MusicKit noticed it: the load,
// play(), a seek or MusicKit's own mediaPlaybackError. The daemon stops or skips
// the song on an am:error, so each load prints at most one, and only while it's
// still the current load: MusicKit can report one failure more than once, and
// can report the previous song's after amLoad has moved on.
function songError(load, error, kind = errorKind(error)) {
  if (load !== loads || errorSent === load) return;
  errorSent = load;
  sayError(kind, error);
}

function sayState(state) {
  if (state === lastState) return;
  lastState = state;
  say(`state ${state}`);
}

const nowPlaying = () => music?.nowPlayingItem ?? music?.player?.nowPlayingItem ?? null;

// Seconds MusicKit says the loaded audio lasts: 30 or so for a preview.
const playingSeconds = () =>
  Number(music?.currentPlaybackDuration ?? music?.player?.currentPlaybackDuration) || 0;

// Prints am:track for the loaded song, once MusicKit knows how long it plays. A
// preview's length only arrives after the song has loaded, sometimes only once
// it plays, and until then MusicKit gives the whole song's. So a preview waits
// for it; 2 seconds after the load (fallback) it prints what it has anyway, so a
// song loaded while paused still gets a title and can be seeked, and prints
// am:track again with the preview's length once that arrives.
function sendTrack(fallback = false) {
  if (!item || !ready || trackDone) return;
  const a = item.attributes ?? {};
  const preview = !music.isAuthorized;
  const full = Number(a.durationInMillis ?? item.playbackDuration) || 0;
  const playing = Math.round(playingSeconds() * 1000);
  // A preview's length has arrived once it's clearly shorter than the song.
  const known = !preview || (playing > 0 && (full <= 0 || playing < full - 1000));
  if (!known && (!fallback || trackSent)) return;
  const art = a.artwork?.url ?? item.artwork?.url ?? item.artworkURL ?? '';
  trackSent = true;
  trackDone = known;
  say(`track ${JSON.stringify({
    id: songId,
    title: a.name ?? item.title ?? '',
    artist: a.artistName ?? item.artistName ?? '',
    album: a.albumName ?? item.albumName ?? '',
    artwork_url: art.replace('{w}', '600').replace('{h}', '600'),
    duration_ms: playing > 0 ? playing : full,
    preview,
  })}`);
}

// Turns MusicKit's play state into the contract's am:state and am:ended.
function onPlaybackState(state) {
  const S = MusicKit.PlaybackStates;
  if (state === S.playing) {
    sayState('playing');
  } else if (state === S.paused) {
    sayState('paused');
  } else if (state === S.stopped || state === S.none) {
    sayState('stopped');
  } else if (state === S.ended || state === S.completed) {
    if (lastState !== 'ended') { lastState = 'ended'; say('ended'); }
  } else if (state === S.loading || state === S.waiting || state === S.stalled ||
             state === S.seeking) {
    sayState('buffering');
  }
}

// Loads songId and leaves it in the play state last asked for.
async function load() {
  const mine = ++loads;
  ready = false;
  item = null;
  trackSent = false;
  trackDone = false;
  lastState = null;
  let queue = null;
  try {
    queue = await music.setQueue({ song: songId });
  } catch (e) {
    songError(mine, e);
    return;
  }
  if (mine !== loads) return; // a newer load took over
  item = queue?.items?.[0] ?? music.queue?.items?.[0] ?? nowPlaying();
  ready = true;
  setTimeout(() => { if (mine === loads) sendTrack(true); }, 2000);
  if (seekTo !== null) {
    const at = seekTo;
    seekTo = null;
    try { await music.seekToTime(at); } catch (e) { songError(mine, e); }
    if (mine !== loads) return;
  }
  if (wanted === 'play') {
    play();
  } else {
    sayState(wanted === 'stop' ? 'stopped' : 'paused');
  }
  sendTrack();
}

async function play() {
  const mine = loads;
  try { await music.play(); } catch (e) { songError(mine, e); }
}

// --- What the daemon calls (docs/CEF.md) ---------------------------------

// Resolves true once MusicKit JS has loaded, false if it hasn't in 15 seconds.
const musicKitLoaded = () => new Promise((resolve) => {
  if (typeof MusicKit !== 'undefined') { resolve(true); return; }
  document.addEventListener('musickitloaded', () => resolve(true), { once: true });
  setTimeout(() => resolve(typeof MusicKit !== 'undefined'), 15000);
});

// The daemon runs amConfigure again on a page that's already configured when a
// new token arrives after am:error token. Until it's done the page is as if new:
// no instance, and any load in progress gives up, to be redone at the end.
// The kind of a MusicKit.configure() failure. A token it can't use comes back
// without an errorCode, only the message "Invalid token.", and the daemon has
// to hear that as token to forget the token and read a new one.
function configureErrorKind(error) {
  if (error?.errorCode) return errorKind(error);
  return /token/i.test(String(error?.message ?? error ?? '')) ? 'token' : 'other';
}

// A failed amConfigure is printed once, and again for every amLoad after it
// (window.amLoad), so a song asked for on an unconfigured page still gets its
// am:error instead of silence.
function configureFailed(mine, kind, error) {
  if (mine !== configures) return;
  unconfigured = { kind, error };
  sayError(kind, error);
}

window.amConfigure = async (developerToken) => {
  const mine = ++configures;
  music = null;
  unconfigured = null;
  ready = false;
  ++loads;
  if (!(await musicKitLoaded())) {
    configureFailed(mine, 'network',
                    new Error('MusicKit JS did not load; is the internet reachable?'));
    return;
  }
  let configured = null;
  try {
    configured = await MusicKit.configure({
      developerToken,
      app: { name: kAppName, build: '1' },
    });
  } catch (e) {
    configureFailed(mine, configureErrorKind(e), e);
    return;
  }
  if (mine !== configures) return;
  // configure() may hand back the instance the listeners are already on.
  if (listening !== configured) {
    listening = configured;
    configured.addEventListener('playbackStateDidChange', (e) => {
      if (music === configured) onPlaybackState(e?.state);
    });
    const itemChanged = () => { if (music === configured) sendTrack(); };
    configured.addEventListener('nowPlayingItemDidChange', itemChanged);
    configured.addEventListener('mediaItemDidChange', itemChanged);
    configured.addEventListener('playbackDurationDidChange', itemChanged);
    configured.addEventListener('playbackTimeDidChange', itemChanged);
    configured.addEventListener('mediaPlaybackError', (e) => {
      // Until the current load's setQueue() has finished, MusicKit is still on
      // the previous song, and an error now is about that one. A failure of the
      // load itself comes from setQueue().
      if (music === configured && ready) songError(loads, e?.error ?? e);
    });
  }
  music = configured;
  say('ready');
  if (songId !== null) load(); // an amLoad that came before amConfigure
};

// catalogId is a string: ids can be bigger than a JavaScript number holds.
window.amLoad = (catalogId) => {
  songId = String(catalogId);
  seekTo = null;
  if (music) {
    load();
  } else if (unconfigured) {
    songError(++loads, unconfigured.error, unconfigured.kind);
  }
  // Otherwise amConfigure is still running, and loads the song when it's done.
};

window.amPlay = () => {
  wanted = 'play';
  if (music && ready) play();
};

window.amPause = () => {
  wanted = 'pause';
  if (music && ready) music.pause();
};

window.amStop = () => {
  wanted = 'stop';
  seekTo = null;
  if (music && ready) music.stop();
};

// amSeek(83.5) jumps to 1:23.5 from the start of the song.
window.amSeek = (seconds) => {
  if (music && ready) {
    const mine = loads;
    music.seekToTime(seconds).catch((e) => songError(mine, e));
  } else {
    seekTo = seconds;
  }
};
</script>
)html";

} // namespace am::daemon
