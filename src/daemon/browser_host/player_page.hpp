#pragma once

#include <string_view>

namespace am::daemon {

inline constexpr std::string_view kPlayerUrl = "https://player.invalid/player.html";

// AM_APP_NAME (the root CMakeLists.txt) is the name MusicKit shows Apple as the
// app's; it's spliced in between the first two pieces. The script is split
// eight times more, since Visual Studio 2022 takes at most 16 KB in one string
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
function keepStorageInMemory(target) {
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
    Object.defineProperty(target, name,
                          { value: memoryStorage(), configurable: false, writable: false });
  }
}
keepStorageInMemory(window);

// When Apple last answered 429. MusicKit's errors don't say so: one for a song it can't get the
// sound of looks like a song that can't play here, or there's none (#825). MusicKit keeps the
// fetch it finds as it loads, so this comes before it too.
let tooManyAt = -Infinity;
const browserFetch = window.fetch;
window.fetch = async (...request) => {
  const answer = await browserFetch(...request);
  if (answer.status === 429) tooManyAt = performance.now();
  return answer;
};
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

// Sends an am: line to the daemon, as a message in WebView2's way (#200), which
// our QtWebEngine web view offers too. The Node tests have none and read the
// console.
const say = (line) => {
  if (window.chrome?.webview?.postMessage) {
    window.chrome.webview.postMessage(`am:${line}`);
  } else {
    console.log(`am:${line}`);
  }
};

// A line the daemon only logs, sent like say() sends: the page's console lines
// don't reach it.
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
(async () => {
  if (typeof globalThis.navigator?.requestMediaKeySystemAccess !== 'function') {
    note('widevine warm-up: this browser has no EME');
    return;
  }
  try {
    const access =
      await navigator.requestMediaKeySystemAccess('com.widevine.alpha', kWidevineConfigs);
    warmKeys = await access.createMediaKeys();
  } catch (e) {
    note(`widevine warm-up failed: ${clean(e?.message ?? e)}`);
    return;
  }
  note('widevine warm-up: ready');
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
let starting = null;      // MusicKit's answer to the last play()
let lastPlay = null;      // a play() MusicKit hasn't answered, also when another song loads
let answered = false;     // MusicKit has answered it, so this load's song has started
let loadedAt = null;      // the amSeek() spot this load started from, if there was one
let correctedLoad = null; // the amLoad number that MusicKit played another song for (#813)
let songEnd = 0;          // the song's length as the daemon has it, in ms; 0 before am:track
let atEnd = false;        // the last amSeek() was to the song's end
let seeking = 0;          // how many seekToTime() calls MusicKit hasn't answered
let element = null;       // the audio element this load plays through, once a seek has found it
let nextId = null;        // the song after songId in the daemon's queue, if there is one
let queued = null;        // nextId in MusicKit's queue: { id, index, item }
let queueing = false;     // a playLater() for this load hasn't answered yet
let joined = false;       // MusicKit went on to this load's song by itself
let underway = false;     // this load has been heard, so the next song can be queued
let cleared = false;      // MusicKit's queue was emptied near this song's end (takeOutNext)
let startsOver = false;   // stopped, so MusicKit starts the song from 0 and forgets where it was moved
let stops = 0;            // stop() calls that haven't answered yet
const lateStarts = new Set(); // songs MusicKit would start at an old amSeek()'s spot
let developer = '';       // the developer token amConfigure() gave last
let station = null;       // the amStation() not answered yet: { id, number, frame, timer }
let similarFor = null;    // the amLoad number amSimilar() asked for, until am:similar
let asking = false;       // MusicKit's autoplay is on, to hear which songs it adds
let clearing = false;     // ...and is being turned off, which takes them out again
let hadQueued = 0;        // how many songs MusicKit's queue had before them
let endSent = false;      // am:ended has been printed for this load
let stopped = false;      // amStop(), or an error after the end, came, and nothing played or loaded since
let wasPlaying = false;   // wanted was 'play' before the last amStop()
let held = false;         // amPause() or amStop() came while a load was under way
let ready = false;        // the song has loaded and can play, pause and seek
let loads = 0;            // counts loads, so a superseded one gives up
let lastState = null;     // the last am:state line, so each is printed once
let trackDone = false;    // am:track has been printed with the length that actually plays
let errorSent = 0;        // the load an am:error was last printed for
let stopLoad = 0;         // the load amStop() began, which says nothing when it fails...
let stopLoadFailed = false; // ...as amPlay() then loads the song once more
let userToken = '';       // the Music-User-Token amSetUserToken() gave; '' signed out
let appliedToken = '';    // the one of those MusicKit has been given; '' none
let turn = Promise.resolve(); // done once the MusicKit calls so far that stop or change the song are
let stuck = 0;            // how many of those are past kCallLimitSeconds
let tokenApplied = Promise.resolve(); // the sign-in changes queued so far; a load waits for them
)html"
                                                R"html(
const errorCode = (error) =>
  String(error?.errorCode ?? error?.code ?? error?.name ?? '').toUpperCase();

// Sorts a MusicKit error into one of the contract's kinds by its code.
function errorKind(error) {
  const code = errorCode(error);
  if (/TOKEN|UNAUTHORIZED|AUTHORIZATION|CONFIGURATION|ACCESS_DENIED/.test(code)) return 'token';
  if (/NOT_FOUND/.test(code)) return 'not-found';
  if (/CONTENT|RESTRICTED|UNSUPPORTED|SUBSCRIPTION|GEO|UPSELL/.test(code)) return 'not-playable';
  if (/MEDIA_LICENSE|MEDIA_KEY|MEDIA_CERTIFICATE|MEDIA_SESSION|WIDEVINE|LICENSE/.test(code)) {
    return 'license';
  }
  if (/NETWORK|SERVICE_UNAVAILABLE|SERVER|TIMEOUT/.test(code)) return 'network';
  return 'other';
}

// Whether Apple just said there were too many requests. MusicKit fails right after the answer.
const tooMany = () => performance.now() - tooManyAt < 5000;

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
async function songError(mine, error, kind = songErrorKind(error)) {
  if (mine !== loads || errorSent === mine) return;
  errorSent = mine;
  if ((kind === 'other' || kind === 'license') && !tooMany()) {
    const status = await askApple();
    // A failed request keeps its text when the connection is back before Apple is asked (#810).
    const text = `${error?.description} ${error?.message}`;
    const failed = /Failed to fetch|loadSegmentError/.test(text);
    if (status === 401) kind = 'token';
    else if (!tooMany() && (status === null || failed)) kind = 'network';
  } else if (kind === 'refused') {
    kind = await refusedKind();
  }
  // MusicKit's errors after a 429 are never about a token, so those two keep their kind.
  if (kind !== 'token' && kind !== 'sign-in' && tooMany()) kind = 'too-many-requests';
  if (mine !== loads) return;
  if (mine === stopLoad && wanted !== 'play') {
    stopLoadFailed = true;
    note(`the stopped song: ${kind} ${clean(error?.description || error?.message || error)}`);
    return;
  }
  sayError(songLoad, kind, error);
}

// What Apple says about the developer token: the answer's status, 401 when it refuses
// the token, or null without an answer. When it answers a load with 401,
// MusicKit's error doesn't say so: it's a TypeError, REQUEST_ERROR for an empty
// body, or MEDIA_LICENSE for a licence. So this asks the address that Apple's
// guide to developer tokens uses. Others, like /v1/storefronts/us, can be
// answered from a cache, with 200 for any token. Not through music.api, which
// keeps the token it had before a second amConfigure().
// Some of Apple's servers answer 401 for a good token, so a first 401 is asked again (#406). A new
// load or token can come during that second, so a caller checks `loads` afterwards.
async function askApple(again = true) {
  if (!music) return 0; // no token to ask with
  if (tokenRanOut()) return 401;
  try {
    const answer = await fetch('https://api.music.apple.com/v1/test', {
      headers: { Authorization: `Bearer ${music.developerToken}` },
      cache: 'no-store',
      signal: AbortSignal.timeout(5000),
    });
    if (answer.status !== 401 || !again) return answer.status;
  } catch {
    return null;
  }
  await new Promise((resolve) => { setTimeout(resolve, 1000); });
  return askApple(false);
}

const kNotStarted = { errorCode: 'NOT_STARTED', message: 'MusicKit did not start the song' };
const kStopped = { errorCode: 'STOPPED', message: 'MusicKit stopped the song' };
const kRanOut = { errorCode: 'TOKEN_EXPIRED', message: 'the developer token has run out' };

// Whether the developer token's own end time has passed.
function tokenRanOut() {
  try {
    const claims = music.developerToken.split('.')[1].replace(/-/g, '+').replace(/_/g, '/');
    return JSON.parse(atob(claims)).exp * 1000 <= Date.now();
  } catch {
    return false; // no MusicKit, or not a token it can read
  }
}

// The codes errorKind() calls token can be about the user's sign-in as well (#828).
function songErrorKind(error) {
  const kind = errorKind(error);
  return kind === 'token' && !/CONFIGURATION/.test(errorCode(error)) ? 'refused' : kind;
}

// Which one Apple refused. It's only called the sign-in if Apple takes the developer token, and
// the sign-in is still the one from when the song failed.
async function refusedKind() {
  const signIn = userToken;
  const status = await askApple();
  if (status === 401) return 'token';
  if (status === null) return 'network'; // Apple didn't answer
  return status === 200 && signIn && signIn === userToken ? 'sign-in' : 'other';
}

// When Apple refuses a song, MusicKit can also drop the sign-in it was given,
// whichever token it was about.
function signInDropped() {
  return userToken && appliedToken === userToken && !music?.musicUserToken;
}
)html"
                                                R"html(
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
  // Until this song is heard, MusicKit can still be on the one before (#791).
  const now = nowPlaying();
  const before = !underway && now && item.id && now.id !== item.id;
  const playing = before ? 0 : Math.round(playingSeconds() * 1000);
  // A preview's length has arrived once it's clearly shorter than the song.
  const known = !preview || (playing > 0 && (full <= 0 || playing < full - 1000));
  if (!known && !fallback) return;
  const art = a.artwork?.url ?? item.artwork?.url ?? item.artworkURL ?? '';
  const length = playing > 0 ? playing : full;
  trackDone = known;
  // The daemon counts at most 30 seconds of a preview (song_length()).
  songEnd = preview ? Math.min(length, 30000) : length;
  say(`track ${songLoad} ${JSON.stringify({
    id: songId,
    title: a.name ?? item.title ?? '',
    artist: a.artistName ?? item.artistName ?? '',
    album: a.albumName ?? item.albumName ?? '',
    artwork_url: art.replace('{w}', '600').replace('{h}', '600'),
    duration_ms: length,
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

// MusicKit goes on with the start of the song before when this one is loaded, and plays whichever is
// ready last (#813). So once this one has started, but hasn't been heard, and MusicKit is on another
// song, it's loaded again. Only once per amLoad, in case MusicKit names this one differently.
function correctSong() {
  const now = nowPlaying();
  if (!ready || !answered || underway || wanted !== 'play' || !item?.id || !now ||
      now.id === item.id || correctedLoad === songLoad) {
    return false;
  }
  correctedLoad = songLoad;
  seekTo = loadedAt;
  pauseNow();
  load();
  return true;
}

// MusicKit's song changed. Moving on to another item (the queued song) means
// this one is over, even without the ended state: a seamless transition has
// none. The queued song can be this one again, so its place in the queue counts too.
// Not before this one has been heard: until then nothing is queued to move on to,
// and MusicKit can still be finishing the start of the song before (#791).
function onItemChanged() {
  if (correctSong()) return;
  const now = nowPlaying();
  if (ready && underway && item && now &&
      (now.id !== item.id || (queued && music.nowPlayingItemIndex === queued.index))) {
    sayEnded();
  }
  sendTrack();
}

const millisLeft = () =>
  songEnd - (songElement() ? element.currentTime - songStart() : music.currentPlaybackTime) * 1000;

// Whether the next song's first part has loaded: the audio then goes on past this song's end.
function nextLoaded() {
  const loaded = songElement()?.buffered;
  return loaded?.length > 0 && loaded.end(loaded.length - 1) >= songStart() + songEnd / 1000 + 1;
}

// Whether the song is within 200 ms of its end with the next song already joined on.
const stuckAtEnd = () =>
  ready && wanted === 'play' && songEnd > 0 && millisLeft() < 200 && nextLoaded();

// Turns MusicKit's play state into the contract's am:state and am:ended.
function onPlaybackState(state) {
  const S = MusicKit.PlaybackStates;
  watchSilence();
  if (state === S.playing) {
    // MusicKit ignores a pause() while it's still starting the song, and plays on (#798).
    if (ready && wanted === 'pause') pause();
    sayState('playing');
  } else if (state === S.paused) {
    sayState('paused');
  } else if (state === S.stopped || state === S.none) {
    sayState('stopped');
    // Apple refusing the next song, which MusicKit fetches ahead, stops this one too (#767).
    if (ready && underway && !endSent) checkSilent(loads, kStopped);
  } else if (state === S.ended || state === S.completed) {
    sayEnded();
  } else if (state === S.loading || state === S.waiting || state === S.stalled ||
             state === S.seeking) {
    sayState('buffering');
    // MusicKit can miss the next song's licence, and would wait for it here for good (#815).
    // While the next song still loads, it goes on by itself, and an end would lose that part.
    if (state === S.waiting && stuckAtEnd()) sayEnded();
  }
}
)html"
                                                R"html(
// MusicKit's queue holds at most this many songs; at that, the page queues no
// more, and the next song loads with setQueue, which starts the queue over.
const kMostQueued = 100;

// Adds nextId to MusicKit's queue after the song that plays. A failure is only
// logged: the next song then loads with setQueue, which says why.
// Only once the song is under way: MusicKit gets the next song ready the moment
// it's queued, and only once. After that it can put the song's audio right behind
// this one's, with no silence between them, but before that it has nothing to
// put it behind (#652).
// Not once the token has run out: Apple refuses the song, and MusicKit then signs
// the user out and stops the song that plays.
function queueNext(mine) {
  const id = nextId;
  const instance = music;
  if (!id || cleared || lateStarts.has(id) || tokenRanOut() ||
      (instance.queue?.items?.length ?? kMostQueued) >= kMostQueued) {
    return;
  }
  queueing = true;
  instance.playLater({ song: id }).then(() => {
    if (mine !== loads || music !== instance) return; // the page has moved on
    queueing = false;
    const items = instance.queue?.items ?? [];
    queued = { id, index: items.length - 1, item: items.at(-1), at: performance.now() };
    if (id !== nextId) replaceNext(mine); // amNext() came meanwhile
    askForSimilar();
  }, (e) => {
    console.log(`next song ${id}: ${clean(e?.errorCode ?? '')} ${clean(e?.message ?? e)}`);
    if (mine !== loads || music !== instance) return;
    queueing = false;
    if (id !== nextId) queueNext(mine);
    askForSimilar();
  });
}

// MusicKit's clock moved: once it's past 0, the song is being heard.
function onTimeChanged() {
  // While stop() is under way, MusicKit can still say it plays.
  if (ready && wanted === 'play' && stops === 0 && nowPlaying()?.id === item?.id &&
      music.playbackState === MusicKit.PlaybackStates.playing) {
    startsOver = false;
  }
  if (!underway && ready && !endSent && music.currentPlaybackTime > 0 &&
      nowPlaying()?.id === item?.id) {
    underway = true;
    lateStarts.delete(songId);
    queueNext(loads);
    askForSimilar();
  }
  if (queued && nextId && !queueing && !endSent) replaceNext(loads); // it may have had to wait
  takeOutNext();
  onItemChanged();
  askForNextLicence();
}

// MusicKit asks for the next song's licence once, when its clock moves with less than 15 seconds
// left. Right after a change of the next song it can still know only the old one: it asks for that
// one's, and never for the new one's (#815): it stops listening to the audio element's timeupdate
// then, so its own later moves don't check again. The check called here does nothing but ask for
// that licence, and skips one it has asked for. It has no public name, so it may change or go.
const kLicenceMillis = 16000; // its 15 seconds, and one for its clock
let checking = false;         // in the check now, which may move the clock

function askForNextLicence() {
  if (checking || !queued || queued.id !== nextId || queued.unchecked || !ready || endSent ||
      wanted !== 'play' || stops > 0 || !(songEnd > 0) ||
      millisLeft() > kLicenceMillis) {
    return;
  }
  const next = queued;
  const player = songPlayer();
  if (typeof player?.onTimeUpdate !== 'function') return;
  const failed = (e) => {
    next.unchecked = true; // it would fail again at every move
    console.log(`licence of ${next.id}: ${clean(e?.message ?? e)}`);
  };
  checking = true;
  try {
    Promise.resolve(player.onTimeUpdate()).catch(failed);
  } catch (e) {
    failed(e);
  } finally {
    checking = false;
  }
}

// Takes the queued song out of MusicKit's queue, or MusicKit would move on to it
// when this one ends.
function dropNext() {
  const old = queued;
  queued = null;
  if (old && old.index !== music.nowPlayingItemIndex &&
      music.queue?.item?.(old.index) === old.item) {
    try {
      music.queue.remove(old.index);
    } catch (e) {
      console.log(`next song ${old.id}: ${clean(e?.message ?? e)}`);
    }
  }
}

// Whether MusicKit is still swapping the audio it had joined on for the queued song's. Changing the
// next song again meanwhile can leave it with the newest in its queue but never loaded, or loaded
// with a hole before it, and that song would start up to 3 seconds late (#815). Near the end there's
// no time to wait.
const kSwapMillis = 3000;

function swapping() {
  const loading = songBuffer()?.currentItem?.id;
  return Boolean(loading) && !(loading === queued.id && nextLoaded()) &&
    performance.now() - queued.at < kSwapMillis && millisLeft() > kTakeOutMillis;
}

// With no next song, the queued one stays until takeOutNext(): it may come back, as when the
// repeat button passes Repeat One, and then the change has no gap. A change that has to wait is
// made when the clock moves.
function replaceNext(mine) {
  if (queued?.id === nextId || (queued && !nextId && millisLeft() > kTakeOutMillis)) return;
  if (queued && nextId && swapping()) return;
  dropNext();
  queueNext(mine);
}

// The browser decodes up to 3.2 s ahead, and what it has decoded can't be taken out.
const kTakeOutMillis = 4000;

// Near the end, takes out a queued song that isn't next any more. Its audio is joined on by then,
// and queue.remove() leaves that: up to 0.7 s of it is heard, or this song's end is cut (#706).
// clearQueue() takes the audio out too. Not while its first part is still loading: MusicKit would
// add that afterwards. What has loaded can also be an older next song's, before MusicKit swaps it.
function takeOutNext() {
  if (!queued || nextId || !ready || endSent || millisLeft() > kTakeOutMillis) return;
  if (!nextLoaded() || songBuffer()?.currentItem?.id !== queued.id) {
    dropNext();
    return;
  }
  queued = null;
  cleared = true;
  music.clearQueue().catch((e) => console.log(`clear the queue: ${clean(e?.message ?? e)}`));
}

// Songs like this one (#469). Only MusicKit's autoplay knows them, and it adds
// them to the end of its own queue. The daemon keeps the queue, so the page
// turns autoplay on just to hear which songs, and off again, which takes them
// out before MusicKit can play or prepare past them. The ones the daemon wants
// come back as amNext(). A song still on its way into MusicKit's queue would
// look like one of them, so that has to be done first; queueNext() asks then.
function askForSimilar() {
  if (similarFor !== songLoad || asking || queueing || !ready || !underway || endSent || nextId) {
    return;
  }
  dropNext(); // the songs are chosen by what's in the queue
  hadQueued = music.queue?.items?.length ?? 0;
  asking = true;
  music.autoplayEnabled = true;
}

function autoplayOff() {
  asking = false;
  if (!music) return;
  clearing = true; // taking the songs out changes the queue again
  music.autoplayEnabled = false;
  clearing = false;
}

function onQueueChanged() {
  if (clearing) return;
  if (!asking) {
    // An answer that was still on its way when autoplay went off. MusicKit adds
    // its songs all the same, and would play them. Only a change of the setting
    // takes them out.
    if (music.queue?.unplayedAutoplayItems?.length > 0) {
      music.autoplayEnabled = true;
      autoplayOff();
    }
    return;
  }
  const added = (music.queue?.items ?? []).slice(hadQueued);
  if (added.length === 0) return;
  autoplayOff();
  similarFor = null;
  const ids = added.filter((i) => i.isPlayable !== false).map((i) => String(i.id))
    .filter((id) => /^[1-9][0-9]*$/.test(id));
  if (ids.length > 0) say(`similar ${songLoad} ${ids.slice(0, 50).join(' ')}`);
}

// MusicKit's own error, which doesn't say which song it's about. It fetches the
// queued song's licence about 14 seconds before this one ends, and stops this
// one if Apple refuses it, as it does while another device plays. So with a song
// queued, this one is loaded again from where it was, once: nothing is queued
// after it, so the next song loads with setQueue, which may take over from the
// other device, and an error after that is this song's own. Not after a 429: loading
// it again would only add requests.
function playbackError(error) {
  if (!underway || !queued || endSent || (tooMany() && wanted !== 'stop')) {
    if (endSent) stopped = true; // it may be about the song MusicKit went on to
    songError(loads, error);
    return;
  }
  console.log(`with ${queued.id} queued: ${clean(error?.errorCode ?? '')} ` +
              clean(error?.description || error?.message || error));
  dropNext();
  nextId = null;
  if (wanted === 'stop') return;
  seekTo = songElement() ? element.currentTime - songStart() : music.currentPlaybackTime;
  load();
}

// Plays the queued song from MusicKit's queue, if it's songId and still there.
// True once MusicKit plays it; false if it can't, to load it with setQueue.
// When the song before it ended, MusicKit has gone on to it by itself, and
// starting it again would be heard, unless it isn't playing after all. While it
// loads it's left alone: starting it then would bring back the gap.
async function changeToNext(mine, next, wentOn, playAfterStop) {
  if (!next || next.id !== songId || !next.item || next.item.isPlayable === false ||
      music.queue?.item?.(next.index) !== next.item) {
    return false;
  }
  const S = MusicKit.PlaybackStates;
  const idle = [S.none, S.paused, S.stopped, S.ended, S.completed];
  if (wentOn && music.nowPlayingItemIndex === next.index && !idle.includes(music.playbackState)) {
    item = next.item;
    joined = true;
    return true;
  }
  // Changing to it plays it. Skip it when the song isn't meant to play, or would be loaded
  // again for a pause or stop that has come already.
  // An amStop() from a switch comes before amLoad(), and its amPlay() after.
  if (held || (wanted !== 'play' && !(wanted === 'stop' && playAfterStop))) return false;
  try {
    await music.changeToMediaAtIndex(next.index);
  } catch (e) {
    if (tooMany()) throw e; // setQueue() would only ask again
    console.log(`next song ${next.id}: ${clean(e?.message ?? e)}`);
    return false;
  }
  // MusicKit moves past an item it can't play.
  if (mine !== loads) return false;
  if (music.nowPlayingItemIndex !== next.index) {
    if (tooMany()) throw kNotStarted; // as above
    return false;
  }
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
)html"
                                                R"html(
// A play() that MusicKit hasn't begun goes on past setQueue(), and would start the song from 0
// and not the seek's spot (#799). One it never answers is waited for once: every load that waits
// for it shares the time limit.
let playWait = null; // { play, over }, the wait for lastPlay
let waitingLoad = null; // the load that waits now, if it's the newest

function lastPlayAnswered() {
  const play = lastPlay;
  if (playWait?.play !== play) {
    let timer = 0;
    const limit = new Promise((done) => { timer = setTimeout(done, kSeekLimitMillis); });
    const answer = Promise.resolve(play).catch(() => {});
    const over = Promise.race([answer, limit]).then(() => {
      clearTimeout(timer);
      if (lastPlay === play) lastPlay = null;
    });
    playWait = { play, over };
  }
  return playWait.over;
}

// Loads songId and leaves it in the play state last asked for.
async function load() {
  const mine = ++loads;
  ready = false;
  stopLoadFailed = false;
  moving = null;
  starting = null;
  answered = false;
  element = null;
  item = null;
  trackDone = false;
  lastState = null;
  const wentOn = endSent && !stopped;
  const playAfterStop = wasPlaying;
  wasPlaying = false;
  held = false;
  stopped = false;
  endSent = false;
  const next = queued;
  queued = null;
  queueing = false;
  joined = false;
  underway = false;
  cleared = false;
  startsOver = false;
  if (asking) autoplayOff();
  // MusicKit drops the sign-in when Apple refuses a song. It gets it back here, or this one
  // would be a preview (#300).
  if (signInDropped()) queueUserToken();
  // A sign-out finishes first, so the song doesn't load still signed in.
  await tokenApplied;
  if (mine !== loads) return;
  if (stuck) {
    giveUp();
    return;
  }
  if (seekTo !== null && lastPlay) {
    waitingLoad = mine;
    await lastPlayAnswered();
    if (mine !== loads) return;
    waitingLoad = null;
  }
  // Changing to it plays it; the play state asked for comes after this amLoad
  // (amStop came before it), so it's applied once it has started.
  let startAt = null;
  let tooSoon = false; // an amSeek() came meanwhile, and has to wait for the last play()
  const change = turn.then(() => mine === loads && limited(async () => {
    if (await changeToNext(mine, next, wentOn, playAfterStop)) return true;
    if (mine !== loads) return false;
    // As in queueNext(). Here MusicKit goes silent without an error.
    if (tokenRanOut()) {
      await music.stop(); // the song before may still play
      throw kRanOut;
    }
    if (seekTo !== null && lastPlay) {
      tooSoon = true;
      return false;
    }
    // The start goes along: before a song first plays, seekToTime() only works
    // for a preview. MusicKit keeps it for the song until that has played, also
    // for a setQueue() without one and for playLater(), so it's always given.
    startAt = seekTo;
    if (startAt) lateStarts.add(songId); else lateStarts.delete(songId);
    const queue = await music.setQueue({ song: songId, startTime: startAt ?? 0 });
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
  if (tooSoon && mine === loads) {
    load();
    return;
  }
  // The daemon tries a lost connection with the page stopped, and am:track says it's back. But the
  // song's details can come from the browser's cache (#810).
  if (!started && wanted === 'stop' && mine !== stopLoad) {
    const status = await askApple();
    if (status === 401 || status === null) {
      const refused = status === 401;
      songError(mine, refused ? new Error('Apple refused the developer token')
                              : new Error('no answer from Apple Music'),
                refused ? 'token' : 'network');
      return;
    }
    if (tooMany()) {
      songError(mine, new Error('Apple Music said too many requests'), 'too-many-requests');
      return;
    }
  }
  if (mine !== loads) return; // a newer load took over
  if (!started && !atEnd && seekTo !== startAt) { // an amSeek() came meanwhile
    load();
    return;
  }
  if (started && (wanted !== 'play' || held || seekTo !== null)) {
    // MusicKit already plays it, and what it played while the daemon was paused is
    // lost (#711). seekToTime() can't fix that: before a song has been heard it may do
    // nothing, or leave MusicKit silent for good. So it's loaded again, from its start
    // or the seek's spot.
    pauseNow();
    load();
    if (wanted === 'stop') stopLoad = loads;
    return;
  }
  ready = true;
  loadedAt = startAt;
  setTimeout(() => { if (mine === loads) sendTrack(true); }, 2000);
  if (seekTo !== null) {
    const at = seekTo;
    seekTo = null;
    await seekMusicKit(at);
    if (mine !== loads) return;
  }
  if (wanted === 'play') {
    if (started) checkSilent(mine, kNotStarted);
    else if (!moving) play(); // a newer amSeek() plays it then
  } else {
    sayState(wanted === 'stop' ? 'stopped' : 'paused');
  }
  sendTrack();
}

// MusicKit drops a play() or pause() that comes within 250 ms of the last one, dropped or not, and
// answers it as if it had worked (#787, #788). So one that would be dropped waits, unless another
// play() or pause() comes first. A little over 250, as MusicKit counts in whole ms.
const kRepeatMillis = 260;
const calledAt = { play: -Infinity, pause: -Infinity };
let waitingCall = null;

function wouldDrop(name, again) {
  clearTimeout(waitingCall);
  const left = calledAt[name] + kRepeatMillis - performance.now();
  if (left <= 0) {
    calledAt[name] = performance.now();
    return false;
  }
  const mine = loads;
  waitingCall = setTimeout(() => { if (mine === loads && wanted === name) again(); }, left);
  return true;
}

async function pause() {
  if (wouldDrop('pause', pause)) return;
  const mine = loads;
  try {
    await music.pause();
  } catch (e) {
    console.log(`pause: ${clean(e?.message ?? e)}`);
    return;
  }
  // While a song starts, MusicKit keeps a pause() until its audio is there, and pauses then even if
  // a play() has come since (#814).
  if (mine === loads && wanted === 'play' && !moving) play();
}

// Without waiting, for a caller that stops the song some other way too, in case MusicKit drops it.
function pauseNow() {
  calledAt.pause = performance.now();
  music.pause();
}

async function play() {
  // Playing an element that is at its end starts it over from 0.
  if (atEnd || element?.ended) {
    sayEnded();
    return;
  }
  const mine = loads;
  // As in load(), for a song loaded before that and not started yet.
  if (!underway && !joined && tokenRanOut()) {
    songError(mine, kRanOut);
    return;
  }
  const again = () => {
    // pause() takes a few ms to show in playbackState.
    const paused = calledAt.pause > calledAt.play ||
      music.playbackState !== MusicKit.PlaybackStates.playing;
    if (!moving && paused) play();
  };
  if (wouldDrop('play', again)) return;
  watchSilence();
  const start = music.play();
  starting = start;
  lastPlay = start;
  answered = false;
  try {
    await start;
  } catch (e) {
    songError(mine, e);
    return;
  } finally {
    if (lastPlay === start) lastPlay = null;
  }
  // An answer to an older play() comes as soon as a newer one does.
  if (mine === loads && starting === start) answered = true;
  if (correctSong()) return;
  checkSilent(mine, kNotStarted);
}

// A cache can give a song's details whatever the token, and offline too. When
// Apple then refuses to play it or can't be reached, MusicKit gives no error:
// play() and changeToMediaAtIndex() succeed, and nothing plays (#767, #810).
// They also answer early when MusicKit is still busy with another call, and
// quick presses can stop a good song for a moment. So silence is only an error
// if Apple refuses the token, can't be reached, takes the token and MusicKit has
// dropped the sign-in, or has just answered 429 and the song is still silent a
// second later: the 429 can be about the next song, which MusicKit fetches ahead.
async function checkSilent(mine, error) {
  const S = MusicKit.PlaybackStates;
  const silent = () => mine === loads && wanted === 'play' &&
    (music.playbackState === S.none || music.playbackState === S.stopped);
  // MusicKit can drop the sign-in before it goes silent.
  if (mine !== loads || wanted !== 'play' || (!silent() && !signInDropped())) return;
  if (tooMany()) {
    await new Promise((resolve) => { setTimeout(resolve, 1000); });
    if (silent()) songError(mine, error, 'too-many-requests');
    return;
  }
  const kind = await refusedKind();
  if (!silent()) return;
  if (kind === 'token' || kind === 'network' || (kind === 'sign-in' && signInDropped())) {
    songError(mine, error, kind);
  }
}

// MusicKit says nothing when a request hangs, or while it's silent after a failed one (#810). So a
// song that should play but hasn't for this long counts as a lost connection.
let silence = null;

function watchSilence() {
  clearTimeout(silence);
  if (!music || wanted !== 'play' || endSent ||
      music.playbackState === MusicKit.PlaybackStates.playing) {
    return;
  }
  const mine = loads;
  silence = setTimeout(() => {
    if (mine === loads && wanted === 'play' && !endSent &&
        music?.playbackState !== MusicKit.PlaybackStates.playing) {
      songError(mine, new Error(`no sound for ${kCallLimitSeconds} seconds`), 'network');
    }
  }, kCallLimitSeconds * 1000);
}
)html"
                                                R"html(
// --- Stations (#484) ------------------------------------------------------

// Only MusicKit can say which songs a station plays, by making the station its
// queue, and that would throw out the song that plays. So a second MusicKit is
// asked, in a hidden frame of its own that goes away after. It never plays
// anything. One setQueue() gives two songs or so, and the next one others.
const kStationRounds = 3;
const kStationLimitSeconds = 15;
const kStationSongs = 50; // in one am:station; the daemon reads no more

function dropStation() {
  clearTimeout(station.timer);
  station.frame?.remove();
  station = null;
}

// Takes the place of one that hasn't been answered.
function waitForStation(id, number) {
  if (station) dropStation();
  station = { id, number, frame: null, timer: null };
}

function answerStation(mine, ids = []) {
  if (station !== mine) return;
  dropStation();
  say(`station ${[mine.number, ...ids.slice(0, kStationSongs)].join(' ')}`);
}

// A MusicKit in the station's frame, signed in like the page's. Null once it's
// not wanted any more, and then Apple isn't asked.
async function musicKitFor(mine) {
  const inside = mine.frame.contentWindow;
  keepStorageInMemory(inside);
  await new Promise((resolve, reject) => {
    const script = inside.document.createElement('script');
    script.src = document.querySelector('script[src]').src; // the page's own
    script.onload = resolve;
    script.onerror = () => reject({ errorCode: 'NETWORK', message: 'MusicKit JS did not load' });
    inside.document.head.append(script);
  });
  await tokenApplied;
  if (station !== mine) return null;
  const instance = await inside.MusicKit.configure({
    developerToken: developer,
    app: { name: kAppName, build: '1' },
  });
  if (station !== mine) return null;
  if (userToken) instance.musicUserToken = userToken;
  return instance;
}

async function askStation(mine) {
  if (tokenRanOut()) {
    sayError('-', 'token', kRanOut);
    answerStation(mine);
    return;
  }
  const ids = new Set();
  mine.timer = setTimeout(() => {
    note(`station: no answer in ${kStationLimitSeconds} seconds`);
    answerStation(mine, [...ids]);
  }, kStationLimitSeconds * 1000);
  mine.frame = document.createElement('iframe');
  mine.frame.style.display = 'none';
  document.documentElement.append(mine.frame);
  try {
    const instance = await musicKitFor(mine);
    for (let round = 0; round < kStationRounds && station === mine; ++round) {
      const before = ids.size;
      await instance.setQueue({ station: mine.id, startPlaying: false });
      for (const song of instance.queue?.items ?? []) {
        // A live station's one item isn't a song.
        if (song.isPlayable !== false && /^[1-9][0-9]*$/.test(song.id)) ids.add(String(song.id));
      }
      if (ids.size === before || ids.size >= kStationSongs) break;
    }
  } catch (e) {
    note(`station: ${clean(e?.errorCode ?? '')} ${clean(e?.message ?? e)}`);
    // As for a song: MusicKit's error doesn't say that Apple refused the developer token.
    const token = developer;
    if (station === mine && !ids.size && /^(token|license|other)$/.test(errorKind(e)) && !tooMany() &&
        await askApple() === 401 && token === developer) {
      sayError('-', 'token', e);
    }
  }
  answerStation(mine, [...ids]);
}
)html"
                                                R"html(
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
    } else if (instance.isAuthorized || appliedToken) {
      // MusicKit forgets the token when Apple refuses a song, and unauthorize() without one doesn't
      // tell Apple. The user's own sign-out has to get there (#767).
      if (!instance.isAuthorized) instance.musicUserToken = appliedToken;
      appliedToken = '';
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
      if (instance.isAuthorized || instance.musicUserToken) instance.musicUserToken = '';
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

// --- What the daemon calls (docs/PLAYER.md) ------------------------------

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
  if (station && !station.frame) answerStation(station);
  if (waiting) {
    waiting = false;
    songError(loads, error, kind);
  } else {
    sayError('-', kind, error);
  }
}

window.amConfigure = async (developerToken) => {
  const mine = ++configures;
  developer = developerToken;
  if (station?.frame) waitForStation(station.id, station.number); // asked again, with this token
  music = null;
  asking = false;
  queued = null;
  appliedToken = '';
  unconfigured = null;
  starting = null;
  lastPlay = null;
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
      if (music !== configured) return;
      checkRenewedToken();
      if (ready && wanted === 'play' && signInDropped()) checkSilent(loads, kNotStarted);
    });
    const itemChanged = () => { if (music === configured) sendTrack(); };
    configured.addEventListener('nowPlayingItemDidChange', () => {
      if (music === configured) onItemChanged();
    });
    configured.addEventListener('mediaItemDidChange', () => {
      if (music === configured) onItemChanged();
    });
    configured.addEventListener('playbackDurationDidChange', itemChanged);
    configured.addEventListener('queueItemsDidChange', () => {
      if (music === configured) onQueueChanged();
    });
    configured.addEventListener('playbackTimeDidChange', () => {
      if (music === configured) onTimeChanged();
    });
    configured.addEventListener('mediaPlaybackError', (e) => {
      // Until the current load's setQueue() has finished, MusicKit is still on
      // the previous song, and an error now is about that one. A failure of the
      // load itself comes from setQueue().
      if (music === configured && ready) playbackError(e?.error ?? e);
    });
  }
  music = configured;
  await queueUserToken();
  if (mine !== configures) return;
  waiting = false;
  say('ready');
  if (songId !== null) load(); // an amLoad that came before amConfigure
  if (station && !station.frame) askStation(station);
};
)html"
                                                R"html(
// catalogId, number and next are strings: they can be bigger than a JavaScript
// number holds. number is the daemon's for this amLoad, never reused. next is
// the song after this one in the daemon's queue, or missing. (Not called load:
// that name is the function below, which this calls.)
window.amLoad = (catalogId, number, next) => {
  songId = String(catalogId);
  songLoad = String(number);
  nextId = next ? String(next) : null;
  similarFor = null;
  seekTo = null;
  songEnd = 0;
  atEnd = false;
  waiting = false;
  if (music) {
    load();
  } else if (unconfigured) {
    songError(++loads, unconfigured.error, unconfigured.kind);
  } else {
    waiting = true; // amConfigure is still running, and loads the song when it's done
  }
};

// The song after this one in the daemon's queue changed: `next` now, or none if
// it's missing. While the song loads it's only noted, and queued after it.
window.amNext = (next) => {
  const id = next ? String(next) : null;
  if (id === nextId) return;
  nextId = id;
  if (id && asking) autoplayOff(); // its songs would go in between
  if (music && ready && underway && !queueing) replaceNext(loads);
};

// The daemon's queue ends with the song of amLoad `number`, and autoplay is on:
// am:similar says which songs are like it, once the song is heard. Nothing comes
// if MusicKit has none.
window.amSimilar = (number) => {
  if (String(number) !== songLoad) return;
  similarFor = songLoad;
  askForSimilar();
};

// Some songs of Apple Music station `id`, for the daemon's queue (#484): am:station
// `number`, with none if there are none to be had. Each time gives different ones.
// It leaves what plays alone. A newer amStation() takes the place of one that
// hasn't been answered, which then never is.
window.amStation = (id, number) => {
  waitForStation(String(id), String(number));
  if (music) {
    askStation(station);
  } else if (unconfigured) {
    answerStation(station);
  } // else amConfigure is still running, and asks when it's done
};

// Nobody wants the songs of amStation `number` any more, so it's never answered.
window.amDropStation = (number) => {
  if (station?.number === String(number)) dropStation();
};
)html"
                                                R"html(
window.amPlay = () => {
  wanted = 'play';
  // With an empty queue MusicKit has nothing to play after a stop.
  if (music && (stopLoadFailed || (cleared && stopped))) {
    load();
    return;
  }
  // It plays again, so MusicKit goes on to the next song by itself as before. After the end
  // it's that next song that was stopped.
  if (!endSent) stopped = false;
  if (music && ready && !moving) play();
};

window.amPause = () => {
  wanted = 'pause';
  held = true;
  if (music && ready) pause();
};

window.amStop = () => {
  wasPlaying = wanted === 'play';
  wanted = 'stop';
  held = true;
  seekTo = null;
  atEnd = false;
  stopped = true;
  // A load that waits for the last play() hasn't stopped it yet, so it's stopped here (#799). The
  // load goes on after that play(), and leaves the song at its start.
  const waits = waitingLoad === loads;
  if (!music || !(ready || waits)) return;
  if (ready) startsOver = true;
  clearTimeout(waitingCall);
  const instance = music;
  const late = ready && lateStarts.has(songId);
  const start = late ? starting : null;
  const stopping = limited(async () => {
    ++stops;
    try {
      await instance.stop();
    } catch (e) {
      console.log(`stop: ${clean(e?.message ?? e)}`);
    }
    --stops;
    await start?.catch(() => {}); // play() says why
  });
  turn = Promise.all([turn, stopping]); // neither rejects
  // Stopped before it was heard from a seek's spot: MusicKit keeps that spot, and
  // forgets a play() while it stops. So the song is loaded again from its start,
  // after the play() under way, which goes on past an early stop() and would start
  // it at that spot after all.
  if (late) {
    load();
    stopLoad = loads;
  } else if (waits) {
    stopLoad = loads;
  }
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
  if (userToken && !given && station) answerStation(station); // signed out
  userToken = given;
  queued = null; // queued under the sign-in before
  if (music) queueUserToken();
};

// MusicKit's player and its audio buffer, which have no public names. The buffer's currentItem is
// the song it loads last.
const songPlayer = () => music._playbackController?._mediaItemPlayback?._currentPlayer;
const songBuffer = () => songPlayer()?._buffer;

// Where the song starts on the audio element's clock. A song MusicKit joined on
// to the one before starts where that one ended (#652). Without this, a joined
// song's element isn't found below.
const songStart = () => Number(songBuffer()?.currentTimestampOffset) || 0;

// The audio element MusicKit plays the song through, or null if none is seen to
// keep the song's time. Their clocks agree within 1.5 seconds: MusicKit's is in
// whole seconds and a little late. Once found it's kept for the load, as
// MusicKit's clock is further behind right after a seek.
function songElement() {
  element ??= [...document.querySelectorAll('audio, video')].find((e) =>
    e.readyState > 0 &&
    Math.abs(e.currentTime - songStart() - music.currentPlaybackTime) < 1.5) ?? null;
  return element;
}

// Whether element `e` can play from `at` seconds without MusicKit's help.
function hasLoaded(e, at) {
  // Its end. But a joined song can go on past the end of the element, which may only
  // be as long as what has loaded.
  if (!joined && at >= e.duration) return true;
  const ranges = e.buffered;
  for (let i = 0; i < ranges.length; ++i) {
    if (ranges.start(i) <= at && at < ranges.end(i)) return true;
  }
  return false;
}

// amSeek(83.5) jumps to 1:23.5 from the start of the song (#534). It moves the
// audio element, which is at once: seekToTime() waits about 250 ms first.
// MusicKit loads a long song in parts, and only seekToTime() has it load the
// part at the new spot: an element moved there would wait for good (#627).
// But with the next song joined on, or this one joined to the last, that throws
// away everything loaded and can fail with a playback error (#652), and before
// the song has played it does nothing. And a stopped song starts from 0 wherever
// it was moved to (#799). Then the song is loaded again from the new spot. Nor is the
// element moved before then: MusicKit is still starting the song, and moves it to the
// startTime itself afterwards.
// Otherwise, where the song hasn't loaded, or without the element, it's seekToTime(),
// which plays on from the old spot if it's told to play before it has moved, so
// amPlay() waits for it. For 5 seconds at most: a seek that's never answered
// mustn't leave the player silent. A seek after one MusicKit hasn't answered is
// MusicKit's too, or the older one could land last.
// A seek to the song's end moves nothing, and the next amPlay() ends the song:
// with another song queued the element's duration is Infinity, so it would wait
// at the end without ever having ended (#626).
const kSeekLimitMillis = 5000;

// Resolves once play may go on: true, or false if a newer seek or load took over.
function seekMusicKit(seconds) {
  const mine = loads;
  const seek = {};
  moving = seek;
  return new Promise((resolve) => {
    const moved = () => {
      const latest = moving === seek;
      if (latest) moving = null;
      resolve(latest);
    };
    const timer = setTimeout(moved, kSeekLimitMillis);
    ++seeking;
    music.seekToTime(seconds).catch((e) => songError(mine, e)).then(() => {
      --seeking;
      clearTimeout(timer);
      moved();
    });
  });
}

window.amSeek = (seconds) => {
  atEnd = songEnd > 0 && Math.round(seconds * 1000) >= songEnd;
  if (atEnd) {
    moving = null;
    seekTo = null;
  } else if (music && ready && !seeking && !startsOver && (underway || joined) && songElement() &&
             hasLoaded(element, songStart() + seconds)) {
    moving = null;
    element.currentTime = songStart() + seconds;
    // In the last half second the element also needs the next song's sound to finish
    // moving. MusicKit only asks for that song's licence when the clock moves, which it
    // doesn't until then, so both would wait for good (#821).
    element.dispatchEvent(new Event('timeupdate'));
  } else if (music && ready && (!underway || startsOver || queued || queueing || joined || cleared)) {
    queued = null;
    seekTo = seconds;
    load();
  } else if (music && ready) {
    seekMusicKit(seconds).then((moved) => { if (moved && wanted === 'play') play(); });
  } else {
    seekTo = seconds;
  }
};
</script>
)html";

} // namespace am::daemon
