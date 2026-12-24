#pragma once

// The page that plays Apple Music songs (issue #4): MusicKit JS v3, one song
// at a time by catalog id. CEF serves it from memory at kPlayerUrl, on the
// same made-up https host as the test film (test_film_page.hpp says why it
// has to be https).
//
// docs/CEF.md, "The Apple Music player page", is the contract with the
// daemon: the functions below (amConfigure, amLoad, amPlay, amPause, amStop,
// amSeek, amSetUserToken) and the "am:" lines the page prints back
// (am:ready, am:track, am:state, am:ended, am:error, am:token). Any other
// line the page prints is only logged. The page never prints the developer
// token, and the Music-User-Token only as am:token, which the daemon never
// logs: every message from MusicKit goes through clean() first, which also
// cuts out anything shaped like a token.
//
// The page has no Apple ID sign-in of its own: the user signs in on a page in
// their browser (sign_in_server.hpp, #165). The daemon keeps the token in the
// keyring and hands it back with amSetUserToken() each time the page loads, so
// the keyring decides whether the page is signed in, never MusicKit's own copy
// in the page's storage. MusicKit renews the token by itself when it expires
// (POST .../renewMusicToken); the page then says am:token with the new one, so
// the daemon can keep that one instead (#300, checkRenewedToken).
//
// The daemon stops or skips a song on am:error, so the page prints at most one
// for each amLoad, and none for a song it has already moved on from
// (songError below). The daemon numbers each amLoad, and am:track, am:error and
// am:ended name the one they're about, so it can ignore what's left of an
// earlier load, even of the same song (#139, #204; sendTrack, sayError,
// configureFailed, onPlaybackState).
//
// Without an Apple ID sign-in MusicKit only plays Apple's 30-second preview,
// so am:track says "preview":true until there is one, and its duration_ms is
// the length of what actually plays. That length can arrive late, so a
// preview's am:track can come twice (sendTrack below).
//
// The daemon names the song after this one in its queue too, and the page adds
// it to MusicKit's queue once this one has loaded (playLater), so a Next to it
// starts it from there (changeToMediaAtIndex) without setQueue looking it up
// first, which is a few hundred milliseconds sooner (#329). The daemon's queue
// still decides: a Next to anything else, a failed change, or MusicKit moving
// past the song loads it with setQueue as before. Signed in, MusicKit plays the
// queued song by itself when one ends; the page says am:ended all the same, also
// if MusicKit moved on without an end (a seamless transition), and the daemon
// then asks for that song as usual (queueNext, changeToNext, onItemChanged).
//
// am:track carries the catalog id the daemon asked for, never MusicKit's id
// for the item: Apple can play an equivalent song under another id, and the
// daemon ignores an am:track that isn't for the song it loaded, or is for a
// load it has left.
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
// app's; it's spliced in between the first two pieces. The script is split
// twice more, since Visual Studio 2022 takes at most 16 KB in one string
// literal (C2026, and CI's newer one doesn't mind); the pieces join with nothing
// in between.
inline constexpr std::string_view kPlayerPage = R"html(<!doctype html>
<meta charset="utf-8">
<title>Apple Music player</title>
<script>
// MusicKit keeps the Music-User-Token, and more, in the page's localStorage
// and sessionStorage, which the browser writes into its profile. The page
// needs nothing kept: the daemon keeps the token in the keyring and hands it
// over at every load (amSetUserToken). So before MusicKit loads, both are
// replaced with stand-ins that keep everything in memory, gone with the page
// (#266). Plain objects with Storage's methods; MusicKit uses no more.
(() => {
  const memoryStorage = () => {
    const items = new Map();
    return {
      get length() { return items.size; },
      key: (index) => [...items.keys()][index] ?? null,
      getItem: (key) => items.get(String(key)) ?? null,
      setItem: (key, value) => { items.set(String(key), String(value)); },
      removeItem: (key) => { items.delete(String(key)); },
      clear: () => { items.clear(); },
    };
  };
  for (const name of ['localStorage', 'sessionStorage']) {
    Object.defineProperty(window, name,
                          { value: memoryStorage(), configurable: false, writable: false });
  }
})();
</script>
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

// Sends an am: line to the daemon: as a WebView2 message where the page runs
// in WebView2 (#200), as a console line otherwise (CEF reads those, and so do
// the Node tests).
const say = (line) => {
  if (window.chrome?.webview?.postMessage) {
    window.chrome.webview.postMessage(`am:${line}`);
  } else {
    console.log(`am:${line}`);
  }
};

// A line the daemon only logs, sent like say() sends: WebView2 doesn't pass on
// the page's console lines.
const note = (line) => {
  if (window.chrome?.webview?.postMessage) {
    window.chrome.webview.postMessage(line);
  } else {
    console.log(line);
  }
};

// Widevine's CDM runs in a process of its own, which the browser starts the
// first time a page makes MediaKeys, and its first start can take seconds of
// CPU (#390). So the page makes some as soon as it loads, for the key system
// and configuration MusicKit asks for, and keeps them while it's up: by the
// time the first song plays, the CDM is ready. The daemon opens the page when
// the window connects, before any song. This sends nothing anywhere (no
// license request) and doesn't touch MusicKit or a token. A failure is only
// logged; MusicKit then starts the CDM itself, as before.
const kWidevineConfigs = [{
  initDataTypes: ['keyids', 'cenc'],
  distinctiveIdentifier: 'optional',
  persistentState: 'required',
  videoCapabilities: [{ contentType: 'video/mp4;codecs="avc1.42E01E"',
                        robustness: 'SW_SECURE_CRYPTO' }],
  audioCapabilities: [{ contentType: 'audio/mp4;codecs="mp4a.40.2"' }],
}];
let warmKeys = null; // the warm-up's MediaKeys, kept so the CDM stays up
const warmUp = (async () => {
  if (typeof globalThis.navigator?.requestMediaKeySystemAccess !== 'function') {
    note('widevine warm-up: this browser has no EME');
    return false;
  }
  try {
    const access =
      await navigator.requestMediaKeySystemAccess('com.widevine.alpha', kWidevineConfigs);
    warmKeys = await access.createMediaKeys();
  } catch (e) {
    note(`widevine warm-up failed: ${clean(e?.message ?? e)}`);
    return false;
  }
  note('widevine warm-up: ready');
  return true;
})();

let music = null;         // the MusicKit instance, once amConfigure has worked
let listening = null;     // the instance the page's listeners are on
let configures = 0;       // counts amConfigure calls, so a superseded one gives up
let unconfigured = null;  // why the last amConfigure failed: { kind, error }
let wanted = 'play';      // the play state the daemon last asked for
let songId = null;        // the song the daemon last asked for
let songLoad = '-';       // the daemon's number for that amLoad, which am:track, am:ended and am:error name
let waiting = false;      // an amLoad is waiting for amConfigure to finish
let item = null;          // MusicKit's item for songId, once it has loaded
let seekTo = null;        // an amSeek() from before the song had loaded
let moving = null;        // the amSeek() MusicKit hasn't finished yet, which play waits for
let element = null;       // the audio element this load plays through, once a seek has found it
let nextId = null;        // the song after songId in the daemon's queue, if there is one
let queued = null;        // nextId in MusicKit's queue: { id, index, item }
let endSent = false;      // am:ended has been printed for this load
let ready = false;        // the song has loaded and can play, pause and seek
let loads = 0;            // counts loads, so a superseded one gives up
let lastState = null;     // the last am:state line, so each is printed once
let trackSent = false;    // am:track has been printed for this load
let trackDone = false;    // ...with the length that actually plays
let errorSent = 0;        // the load an am:error was last printed for
let userToken = '';       // the Music-User-Token amSetUserToken() gave; '' signed out
let appliedToken = '';    // the one of those MusicKit has been given; '' none
let turn = Promise.resolve(); // done once the MusicKit calls so far that stop or change the song are
let stuck = 0;            // how many of those are past kCallLimitSeconds
let tokenApplied = Promise.resolve(); // the sign-in changes queued so far; a load waits for them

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

// Every am:error names the amLoad it's about, or "-" when it's about none, so
// the daemon can ignore one for a load it has left.
function sayError(number, kind, error) {
  const code = error?.errorCode ?? error?.code ?? '';
  const text = error?.description || error?.message || String(error ?? '');
  say(`error ${number} ${kind} ${clean(code ? `${code}: ${text}` : text)}`);
}

// An error about a song, from whichever part of MusicKit noticed it: the load,
// play(), a seek or MusicKit's own mediaPlaybackError. The daemon stops or skips
// the song on an am:error, so each load prints at most one, and only while it's
// still the current load: MusicKit can report one failure more than once, and
// can report the previous song's after amLoad has moved on.
function songError(mine, error, kind = errorKind(error)) {
  if (mine !== loads || errorSent === mine) return;
  errorSent = mine;
  sayError(songLoad, kind, error);
}

// MusicKit renews the Music-User-Token by itself, and the daemon keeps the one
// in the keyring, so it has to hear of the new one (#300). Only once MusicKit
// has the daemon's latest: before that, what it holds is an earlier one.
function checkRenewedToken() {
  if (!music || !userToken || appliedToken !== userToken || !music.isAuthorized) return;
  const now = music.musicUserToken;
  if (typeof now !== 'string' || !now || now === userToken) return;
  userToken = now;
  appliedToken = now;
  say(`token ${now}`);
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
  say(`track ${songLoad} ${JSON.stringify({
    id: songId,
    title: a.name ?? item.title ?? '',
    artist: a.artistName ?? item.artistName ?? '',
    album: a.albumName ?? item.albumName ?? '',
    artwork_url: art.replace('{w}', '600').replace('{h}', '600'),
    duration_ms: playing > 0 ? playing : full,
    preview,
  })}`);
}

// Prints am:ended for the current load, once. Until the load's setQueue() has
// finished, MusicKit is still on the previous song, and an end now is that one's.
function sayEnded() {
  if (!ready || endSent) return;
  endSent = true;
  lastState = 'ended';
  say(`ended ${songLoad}`);
}

// MusicKit's song changed. Moving on to another item (the queued song) means
// this one is over, even without the ended state: a seamless transition has
// none.
function onItemChanged() {
  const now = nowPlaying();
  if (ready && item && now && now.id !== item.id) sayEnded();
  sendTrack();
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
    sayEnded();
  } else if (state === S.loading || state === S.waiting || state === S.stalled ||
             state === S.seeking) {
    sayState('buffering');
  }
}
)html"
                                                R"html(
// MusicKit's queue holds at most this many songs; at that, the page queues no
// more, and the next song loads with setQueue, which starts the queue over.
const kMostQueued = 100;

// Adds nextId to MusicKit's queue after the song that plays. A failure is only
// logged: the next song then loads with setQueue, which says why.
function queueNext(mine) {
  const id = nextId;
  const instance = music;
  if (!id || (instance.queue?.items?.length ?? kMostQueued) >= kMostQueued) return;
  instance.playLater({ song: id }).then(() => {
    if (mine !== loads || music !== instance) return; // the page has moved on
    const items = instance.queue?.items ?? [];
    queued = { id, index: items.length - 1, item: items.at(-1) };
  }, (e) => console.log(`next song ${id}: ${clean(e?.errorCode ?? '')} ${clean(e?.message ?? e)}`));
}

// Plays the queued song from MusicKit's queue, if it's songId and still there.
// True once MusicKit plays it; false if it can't, to load it with setQueue.
async function changeToNext(mine, next) {
  if (!next || next.id !== songId || !next.item || next.item.isPlayable === false ||
      music.queue?.item?.(next.index) !== next.item) {
    return false;
  }
  try {
    await music.changeToMediaAtIndex(next.index);
  } catch (e) {
    console.log(`next song ${next.id}: ${clean(e?.message ?? e)}`);
    return false;
  }
  // MusicKit moves past an item it can't play.
  if (mine !== loads || music.nowPlayingItemIndex !== next.index) return false;
  item = next.item;
  return true;
}

// MusicKit's stop() waits for the song before to have started, and setQueue()
// and changeToMediaAtIndex() stop first. So a start that never finishes hangs
// each of them for good, and every one after it, and only loading the page again
// ends that (#425). They also mix up each other's songs when they overlap. So
// load() makes one of these calls at a time, after any stop, and one that takes
// this long fails the load that waits, as a network error: the daemon then
// reloads the page. The time is the call's, not the load's, so skipping on
// doesn't start it over.
const kCallLimitSeconds = 15;

async function limited(call) {
  let late = false;
  const timer = setTimeout(() => {
    late = true;
    ++stuck;
    giveUp();
  }, kCallLimitSeconds * 1000);
  try {
    return await call();
  } finally {
    clearTimeout(timer);
    if (late) --stuck;
  }
}

// Fails the load that waits for a stuck call, if one does. Bumping `loads`
// makes an answer after all too late, like a superseded load's.
function giveUp() {
  if (!music || ready) return;
  songError(loads, new Error(`MusicKit did not answer in ${kCallLimitSeconds} seconds`),
            'network');
  ++loads;
}

// Loads songId and leaves it in the play state last asked for.
async function load() {
  const mine = ++loads;
  ready = false;
  moving = null;
  element = null;
  item = null;
  trackSent = false;
  trackDone = false;
  lastState = null;
  endSent = false;
  const next = queued;
  queued = null;
  // A sign-out finishes first, so the song doesn't load still signed in.
  await tokenApplied;
  if (mine !== loads) return;
  if (stuck) {
    giveUp();
    return;
  }
  // Changing to it plays it; the play state asked for comes after this amLoad
  // (amStop came before it), so it's applied once it has started.
  const change = turn.then(() => mine === loads && limited(async () => {
    if (await changeToNext(mine, next)) return true;
    if (mine !== loads) return false;
    const queue = await music.setQueue({ song: songId });
    if (mine === loads) item = queue?.items?.[0] ?? music.queue?.items?.[0] ?? nowPlaying();
    return false;
  }));
  turn = change.catch(() => {});
  let started = false;
  try {
    started = await change;
  } catch (e) {
    songError(mine, e);
    return;
  }
  if (mine !== loads) return; // a newer load took over
  ready = true;
  queueNext(mine);
  setTimeout(() => { if (mine === loads) sendTrack(true); }, 2000);
  if (started && wanted !== 'play') {
    // Left where a load in this state leaves a song: at its start, not playing.
    music.pause();
    if (seekTo === null) seekTo = 0;
  }
  if (seekTo !== null) {
    const at = seekTo;
    seekTo = null;
    try { await music.seekToTime(at); } catch (e) { songError(mine, e); }
    if (mine !== loads) return;
  }
  if (wanted === 'play') {
    if (!started) play();
  } else {
    sayState(wanted === 'stop' ? 'stopped' : 'paused');
  }
  sendTrack();
}

async function play() {
  const mine = loads;
  try { await music.play(); } catch (e) { songError(mine, e); }
}

// Gives MusicKit the daemon's Music-User-Token, or signs it out if there's
// none, whatever MusicKit kept in the page's storage from before. A sign-out
// whose unauthorize() fails or takes over 5 seconds drops MusicKit's token
// instead, so the page plays previews as the keyring says, not songs in full
// (#242, #243).
async function applyUserToken() {
  if (!music) return; // amConfigure is starting over, and applies it when it's done
  const instance = music;
  try {
    if (userToken) {
      instance.musicUserToken = userToken;
      appliedToken = userToken;
    } else if (instance.isAuthorized) {
      // MusicKit can take forever (a network stall), and am:ready, loads and
      // sign-ins wait for this, so it gets 5 seconds (#243).
      let late = false;
      let timer = null;
      const unauthorizing = instance.unauthorize();
      const timeout = new Promise((_, reject) => {
        timer = setTimeout(() => {
          late = true;
          reject(new Error('unauthorize() did not finish in 5 seconds'));
        }, 5000);
      });
      try {
        await Promise.race([unauthorizing, timeout]);
      } catch (e) {
        console.log(`user token: ${clean(e?.message ?? e)}`);
      } finally {
        clearTimeout(timer);
      }
      if (late) {
        // When it does finish it drops any token given since, so that token
        // is applied again then. Only a token, and only on this instance: a
        // sign-out again could undo a sign-in whose token the daemon hasn't
        // given yet, or try again every 5 seconds forever.
        const reapply = () => { if (music === instance && userToken) queueUserToken(); };
        unauthorizing.then(reapply, reapply);
      }
      if (instance.isAuthorized) instance.musicUserToken = '';
      if (instance.isAuthorized) console.log('user token: MusicKit is still signed in');
    }
  } catch (e) {
    console.log(`user token: ${clean(e?.message ?? e)}`);
  }
}

// Queues applyUserToken() behind the changes before it, so a sign-in can't
// land before an earlier sign-out's unauthorize() has finished and be undone
// by it. Each one applies the token amSetUserToken() gave last.
function queueUserToken() {
  tokenApplied = tokenApplied.then(applyUserToken);
  return tokenApplied;
}
)html"
                                                R"html(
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
// am:error instead of silence. It's about a load only if an amLoad was waiting
// for it; songLoad alone may be a load from before, on a page that's being
// configured again. That load's one am:error is this one. The daemon only
// configures a live page again right before an amLoad (a new developer token,
// then load_song), so that amLoad waits and a failure names it. One with no
// amLoad after it would print "-", which the daemon ignores: it would show
// Playing over a page with no MusicKit.
function configureFailed(mine, kind, error) {
  if (mine !== configures) return;
  unconfigured = { kind, error };
  if (waiting) {
    waiting = false;
    songError(loads, error, kind);
  } else {
    sayError('-', kind, error);
  }
}

window.amConfigure = async (developerToken) => {
  const mine = ++configures;
  music = null;
  queued = null;
  appliedToken = '';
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
      if (music !== configured) return;
      onPlaybackState(e?.state);
      checkRenewedToken(); // in case a renewal came with no event of its own
    });
    configured.addEventListener('userTokenDidChange', () => {
      if (music === configured) checkRenewedToken();
    });
    const itemChanged = () => { if (music === configured) sendTrack(); };
    configured.addEventListener('nowPlayingItemDidChange', () => {
      if (music === configured) onItemChanged();
    });
    configured.addEventListener('mediaItemDidChange', () => {
      if (music === configured) onItemChanged();
    });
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
  await queueUserToken();
  if (mine !== configures) return;
  waiting = false;
  say('ready');
  if (songId !== null) load(); // an amLoad that came before amConfigure
};

// catalogId, number and next are strings: they can be bigger than a JavaScript
// number holds. number is the daemon's for this amLoad, never reused. next is
// the song after this one in the daemon's queue, or missing. (Not called load:
// that name is the function below, which this calls.)
window.amLoad = (catalogId, number, next) => {
  songId = String(catalogId);
  songLoad = String(number);
  nextId = next ? String(next) : null;
  seekTo = null;
  waiting = false;
  if (music) {
    load();
  } else if (unconfigured) {
    songError(++loads, unconfigured.error, unconfigured.kind);
  } else {
    waiting = true; // amConfigure is still running, and loads the song when it's done
  }
};

window.amPlay = () => {
  wanted = 'play';
  if (music && ready && !moving) play();
};

window.amPause = () => {
  wanted = 'pause';
  if (music && ready) music.pause();
};

window.amStop = () => {
  wanted = 'stop';
  seekTo = null;
  if (!music || !ready) return;
  const instance = music;
  const stopping = limited(() => instance.stop())
    .catch((e) => console.log(`stop: ${clean(e?.message ?? e)}`));
  turn = Promise.all([turn, stopping]); // neither rejects
};

// amSetUserToken("<token>") signs MusicKit in with a saved Music-User-Token;
// amSetUserToken("") signs it out. Songs loaded after it play in full or as
// previews to match; MusicKit leaves the song it has loaded as it is, so on
// sign-in the daemon loads a preview again (#163) and on sign-out it stops
// active full-song playback (#263).
window.amSetUserToken = (token) => {
  const given = String(token ?? '');
  // The daemon handing back the one the page just renewed: nothing changes.
  if (given && given === userToken && given === appliedToken &&
      music?.musicUserToken === given) {
    return;
  }
  userToken = given;
  queued = null; // queued under the sign-in before
  if (music) queueUserToken();
};

// The audio element MusicKit plays the song through, or null if none is seen to
// keep the song's time. Their clocks agree within 1.5 seconds: MusicKit's is in
// whole seconds and a little late. Once found it's kept for the load, as
// MusicKit's clock is further behind right after a seek.
function songElement() {
  element ??= [...document.querySelectorAll('audio, video')].find((e) =>
    e.readyState > 0 && Math.abs(e.currentTime - music.currentPlaybackTime) < 1.5) ?? null;
  return element;
}

// amSeek(83.5) jumps to 1:23.5 from the start of the song (#534). It moves the
// audio element, which is at once: seekToTime() waits about 250 ms first.
// Without the element it has to be seekToTime(), which plays on from the old
// spot if it's told to play before it has moved, so amPlay() waits for it. For
// 5 seconds at most: a seek that's never answered mustn't leave the player
// silent.
const kSeekLimitMillis = 5000;

window.amSeek = (seconds) => {
  if (music && ready && songElement()) {
    moving = null;
    element.currentTime = seconds;
  } else if (music && ready) {
    const mine = loads;
    const seek = {};
    moving = seek;
    const moved = () => {
      if (moving !== seek) return; // a newer seek or load took over, or it took too long
      moving = null;
      if (wanted === 'play') play();
    };
    const timer = setTimeout(moved, kSeekLimitMillis);
    music.seekToTime(seconds).catch((e) => songError(mine, e)).then(() => {
      clearTimeout(timer);
      moved();
    });
  } else {
    seekTo = seconds;
  }
};
</script>
)html";

} // namespace am::daemon
