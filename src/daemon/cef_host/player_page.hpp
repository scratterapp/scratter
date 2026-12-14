#pragma once

// The page that plays Apple Music songs (issue #4): MusicKit JS v3, one song
// at a time by catalog id. CEF serves it from memory at kPlayerUrl, on the
// same made-up https host as the test film (test_film_page.hpp says why it
// has to be https).
//
// docs/CEF.md, "The Apple Music player page", is the contract with the
// daemon: the functions below (amConfigure, amLoad, amPlay, amPause, amStop,
// amSeek, amSetUserToken, amSignIn, amCancelSignIn) and the "am:" lines the page prints back
// (am:ready, am:track, am:state, am:ended, am:error, am:sign-in). Any other
// line the page prints is only logged. The page never prints the developer
// token, and prints the Music-User-Token only in am:sign-in ok, which the
// daemon never logs: every message from MusicKit goes through clean() first,
// which also cuts out anything shaped like a token.
//
// The Apple ID sign-in (#127): amSignIn() runs MusicKit's authorize(), which
// opens Apple's sign-in in a window of its own (the host shows it) and
// resolves with the Music-User-Token once the user has signed in. The daemon
// keeps the token in the keyring and hands it back with amSetUserToken() each
// time the page loads, so the keyring decides whether the page is signed in,
// never MusicKit's own copy in the page's storage.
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
// again before "What the daemon calls", since MSVC takes at most 16 KB in one
// string literal (C2026); the pieces join with nothing in between.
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
let signInWanted = false; // amSignIn() came before amConfigure had finished
let signingIn = false;    // an amSignIn() hasn't printed its am:sign-in yet
let authorizing = false;  // ...and has started MusicKit's authorize()
let signIns = 0;          // counts sign-ins amCancelSignIn ended, so each gives up
let stopAuthorize = null; // stops the running sign-in's wait for authorize()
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

// Loads songId and leaves it in the play state last asked for.
async function load() {
  const mine = ++loads;
  ready = false;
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
  // Changing to it plays it; the play state asked for comes after this amLoad
  // (amStop came before it), so it's applied once it has started.
  const started = await changeToNext(mine, next);
  if (mine !== loads) return;
  if (!started) {
    let queue = null;
    try {
      queue = await music.setQueue({ song: songId });
    } catch (e) {
      songError(mine, e);
      return;
    }
    if (mine !== loads) return; // a newer load took over
    item = queue?.items?.[0] ?? music.queue?.items?.[0] ?? nowPlaying();
  }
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

// Prints the running sign-in's one am:sign-in, which lets the next one start.
function endSignIn(line) {
  signingIn = false;
  authorizing = false;
  stopAuthorize = null;
  say(line);
}

// Runs MusicKit's sign-in and prints how it ended. authorize() rejects with
// AUTHORIZATION_ERROR when the sign-in window is closed or the user declines,
// and that's the only way to tell those apart from other failures.
async function signIn() {
  signInWanted = false;
  const mine = signIns;
  // A sign-out still running finishes first, as for a load, or its late
  // unauthorize() would undo this sign-in (#195); so does one queued while
  // it waits.
  for (let applied = tokenApplied; ; applied = tokenApplied) {
    await applied;
    if (mine !== signIns) return; // amCancelSignIn ended it
    if (applied === tokenApplied) break;
  }
  if (!music) {
    // amConfigure started over meanwhile, and signs in when it's done.
    if (unconfigured) {
      endSignIn('sign-in failed the player page could not set up MusicKit');
    } else {
      signInWanted = true;
    }
    return;
  }
  // The instance this sign-in runs on: amConfigure can start over before
  // authorize() answers, and leave the page with none for a while.
  const instance = music;
  authorizing = true;
  let token = null;
  // MusicKit waits forever when window.open gives it no window (blocked, or
  // refused by the host), so a missing window ends the sign-in here.
  let noWindow = null;
  const blocked = new Promise((_, reject) => { noWindow = reject; });
  const open = window.open;
  const wrapper = (...args) => {
    const w = open.apply(window, args);
    if (!w) noWindow(new Error('the sign-in window did not open'));
    return w;
  };
  // Puts the host's window.open back, unless a newer sign-in has wrapped it.
  const unwrap = () => { if (window.open === wrapper) window.open = open; };
  window.open = wrapper;
  // amCancelSignIn ends the sign-in at once: MusicKit can answer late, or
  // never if its window was never created (#188).
  stopAuthorize = () => {
    unwrap();
    noWindow(new Error('cancelled'));
  };
  try {
    token = await Promise.race([instance.authorize(), blocked]);
  } catch (e) {
    if (mine !== signIns) return; // amCancelSignIn ended it
    const code = String(e?.errorCode ?? e?.code ?? e?.name ?? '').toUpperCase();
    if (/AUTHORIZATION|UNAUTHORIZED|CANCEL/.test(code)) {
      endSignIn('sign-in cancelled');
    } else {
      endSignIn(`sign-in failed ${clean(e?.description || e?.message || e || '')}`);
    }
    return;
  } finally {
    unwrap();
  }
  if (mine !== signIns) return; // amCancelSignIn ended it as authorize() answered
  // The daemon decides whether it's a token (is_user_token_text), and hands
  // it back with amSetUserToken once the keyring has it.
  token = typeof token === 'string' && token ? token : instance.musicUserToken;
  if (typeof token !== 'string' || !token) {
    endSignIn('sign-in failed MusicKit gave no token');
    return;
  }
  endSignIn(`sign-in ok ${token}`);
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
  if (signInWanted) {
    signInWanted = false;
    endSignIn('sign-in failed the player page could not set up MusicKit');
  }
}

window.amConfigure = async (developerToken) => {
  const mine = ++configures;
  music = null;
  queued = null;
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
  if (signInWanted) signIn();  // an amSignIn that came before amConfigure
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

// amSetUserToken("<token>") signs MusicKit in with a saved Music-User-Token;
// amSetUserToken("") signs it out. Songs loaded after it play in full or as
// previews to match; MusicKit leaves the song it has loaded as it is, so on
// sign-in the daemon loads a preview again (#163) and on sign-out it stops
// active full-song playback (#263).
window.amSetUserToken = (token) => {
  userToken = String(token ?? '');
  queued = null; // queued under the sign-in before
  if (music) queueUserToken();
};

// amSignIn() opens Apple's sign-in and answers with am:sign-in. One runs at a
// time: the daemon only starts one, and cancels it before it starts another,
// so a second while one runs answers failed at once and leaves the first to
// answer for itself.
window.amSignIn = () => {
  if (signingIn) {
    say('sign-in failed a sign-in is already running');
  } else if (music) {
    signingIn = true;
    signIn();
  } else if (unconfigured) {
    say('sign-in failed the player page could not set up MusicKit');
  } else {
    signingIn = true;
    signInWanted = true; // amConfigure is still running, and signs in when it's done
  }
};

// amCancelSignIn() forgets an amSignIn that was waiting for amConfigure or a
// sign-out. One in authorize() ends at once with am:sign-in cancelled, which
// the daemon drops; it closes the window itself, and MusicKit's answer after
// that is ignored. Either way the next amSignIn can run straight away.
window.amCancelSignIn = () => {
  signInWanted = false;
  if (!signingIn) return;
  ++signIns;
  if (authorizing) {
    stopAuthorize();
    endSignIn('sign-in cancelled');
  } else {
    signingIn = false;
  }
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
