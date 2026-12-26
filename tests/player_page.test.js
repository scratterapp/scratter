// Runs the Apple Music player page's script (src/daemon/cef_host/player_page.hpp)
// under Node with a fake MusicKit, and checks the am: lines it prints against
// its contract with the daemon in docs/CEF.md. test_player_page.cpp checks the
// page's text; this checks what it does, in the orders the daemon's calls and
// MusicKit's answers can come in. Nothing here reaches Apple.
//
//   node player_page.test.js <dump_player_page>
//
// The fake MusicKit answers nothing by itself: each configure(), setQueue(),
// playLater(), changeToMediaAtIndex() and unauthorize() waits until a test
// resolves or rejects it, and timers run only when a test runs them, so every
// ordering is the test's choice and nothing waits on a clock.

'use strict';

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const test = require('node:test');
const vm = require('node:vm');

const html = execFileSync(process.argv[2], { encoding: 'utf8' });
const inline = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
// The storage stand-in (#266), before MusicKit JS, then the page's own script.
assert.equal(inline.length, 2, 'the page has two inline scripts');
assert.ok(inline[0].index < html.indexOf('musickit.js'), 'the stand-in comes before MusicKit JS');
const storageScript = new vm.Script(inline[0][1], { filename: 'player_page.hpp (storage)' });
const script = new vm.Script(inline[1][1], { filename: 'player_page.hpp (kPlayerPage)' });
const appNameMatch = html.match(/const kAppName = '([^']*)';/);
assert.ok(appNameMatch, 'the page names the app in kAppName');
const appName = appNameMatch[1]; // AM_APP_NAME

// MusicKit v3's play states.
const S = {
    none: 0, loading: 1, playing: 2, paused: 3, stopped: 4, ended: 5,
    seeking: 6, waiting: 8, stalled: 9, completed: 10,
};

function deferred() {
    let resolve = null;
    let reject = null;
    const promise = new Promise((yes, no) => { resolve = yes; reject = no; });
    return { promise, resolve, reject };
}

// Lets every promise the page is waiting on run as far as it can.
async function settle() {
    for (let i = 0; i < 5; ++i) await new Promise((done) => setImmediate(done));
}

// A MusicKit instance. Signed out unless a test sets isAuthorized.
class FakeMusic {
    constructor() {
        this.listeners = {};
        this.calls = [];        // setQueue, playLater, change and unauthorize, in order
        this.queues = [];       // each setQueue(): { song, token, resolve, reject }
        this.laters = [];       // each playLater(): { song, resolve, reject }
        this.changes = [];      // each changeToMediaAtIndex(): { index, resolve, reject }
        this.items = [];        // MusicKit's queue: setQueue()'s songs, then each playLater()'s
        this.position = -1;     // the queue's item that plays
        this.unauthorizes = []; // each unauthorize(): { resolve, reject }
        this.played = 0;
        this.paused = 0;
        this.stopped = 0;
        this.stopping = null;   // a deferred() stop() waits for; none: it's done at once
        this.currentPlaybackTime = 0;
        this.seeks = [];
        this.seeking = null;    // a deferred() seekToTime() waits for; none: it's done at once
        this.isAuthorized = false;
        this.token = '';
        this.currentPlaybackDuration = 0;
    }
    // Like MusicKit's, dropping the token drops the sign-in with it.
    get musicUserToken() { return this.token; }
    set musicUserToken(token) {
        this.token = token;
        if (!token) this.isAuthorized = false;
    }
    addEventListener(name, listener) { (this.listeners[name] ??= []).push(listener); }
    fire(name, event) { for (const listener of this.listeners[name] ?? []) listener(event); }
    state(state) { this.fire('playbackStateDidChange', { state }); }
    get queue() {
        return {
            items: this.items,
            item: (index) => this.items[index],
            remove: (index) => {
                this.calls.push(`remove ${index}`);
                assert.notEqual(index, this.position); // MusicKit refuses that
                this.items.splice(index, 1);
            },
        };
    }
    get nowPlayingItem() { return this.items[this.position]; }
    get nowPlayingItemIndex() { return this.position; }
    // `token` is the Music-User-Token the song loads with. The queue becomes
    // the songs it answers with.
    setQueue({ song }) {
        this.calls.push('setQueue');
        const answer = deferred();
        this.queues.push({
            song, token: this.musicUserToken, resolve: answer.resolve, reject: answer.reject,
        });
        return answer.promise.then((queue) => {
            this.items = [...(queue?.items ?? [])];
            this.position = 0;
            return queue;
        });
    }
    // Adds the song at the end of the queue once the test resolves it.
    playLater({ song }) {
        this.calls.push('playLater');
        const answer = deferred();
        this.laters.push({ song, resolve: answer.resolve, reject: answer.reject });
        return answer.promise.then(() => { this.items.push(itemOf(song)); });
    }
    // Plays the queue's item `index` once the test resolves it, or the one the
    // test resolves with: MusicKit moves on past an item it can't play.
    changeToMediaAtIndex(index) {
        this.calls.push(`change ${index}`);
        const answer = deferred();
        this.changes.push({ index, resolve: answer.resolve, reject: answer.reject });
        return answer.promise.then((at = index) => { this.position = at; });
    }
    play() { ++this.played; return Promise.resolve(); }
    pause() { ++this.paused; }
    stop() {
        ++this.stopped;
        return this.stopping?.promise ?? Promise.resolve();
    }
    seekToTime(seconds) {
        this.seeks.push(seconds);
        return this.seeking?.promise ?? Promise.resolve();
    }
    // Signs out once the test resolves it, and like MusicKit drops the token
    // then, including one given while it ran.
    unauthorize() {
        this.calls.push('unauthorize');
        const answer = deferred();
        this.unauthorizes.push(answer);
        return answer.promise.then(() => {
            this.isAuthorized = false;
            this.musicUserToken = '';
        });
    }
}

// MusicKit's item for song `id`, as playLater() puts it in the queue.
const itemOf = (id) => ({
    id: String(id),
    isPlayable: true,
    attributes: { name: `Song ${id}`, artistName: 'Artist', albumName: 'Album', durationInMillis: 300000 },
});

// What setQueue() hands back for a song.
const queueOf = () => ({
    items: [{
        attributes: {
            name: 'Song', artistName: 'Artist', albumName: 'Album', durationInMillis: 200000,
            artwork: { url: 'https://is1-ssl.mzstatic.com/image/{w}x{h}bb.jpg' },
        },
    }],
});

// A fresh page in a context of its own, as CEF loads it, or as WebView2 does
// with `webView`: then the page's WebView2 messages are kept apart from its
// console lines. Without `musicKitLoads`, MusicKit JS arrives when the test
// calls loadMusicKit(). `eme` is a fakeEme() for the page's navigator; without
// one the page has no EME, as in Node. The Widevine warm-up's lines (#390),
// console or message, are kept apart in warmUp, so the other tests see only
// what they did before.
function openPage({ musicKitLoads = true, webView = false, eme = null } = {}) {
    const warmUp = [];
    const isWarmUp = (line) => String(line).startsWith('widevine warm-up');
    const lines = [];
    const messages = [];
    const timers = [];
    const elements = []; // the page's audio elements: { readyState, currentTime }
    const loadedListeners = []; // the page's musickitloaded listeners
    const configures = []; // each MusicKit.configure(): { options, resolve, reject }
    const context = {
        console: { log: (line) => (isWarmUp(line) ? warmUp : lines).push(String(line)) },
        document: {
            addEventListener: (name, listener) => {
                if (name === 'musickitloaded') loadedListeners.push(listener);
            },
            querySelectorAll: () => elements,
        },
        setTimeout: (run, ms) => { timers.push({ run, ms }); return timers.length; },
        clearTimeout: (id) => { if (timers[id - 1]) timers[id - 1].done = true; },
    };
    context.window = context;
    if (webView) {
        context.chrome = {
            webview: {
                postMessage: (message) => (isWarmUp(message) ? warmUp : messages).push(message),
            },
        };
    }
    if (eme) context.navigator = eme.navigator;
    const musicKit = {
        PlaybackStates: S,
        configure: (options) => {
            const answer = deferred();
            configures.push({ options, resolve: answer.resolve, reject: answer.reject });
            return answer.promise;
        },
    };
    if (musicKitLoads) context.MusicKit = musicKit;
    vm.createContext(context);
    storageScript.runInContext(context);
    script.runInContext(context);
    return {
        page: context,
        configures,
        elements,
        messages,
        warmUp,
        // A name in the page's own scope, such as a top-level let.
        evaluate: (code) => vm.runInContext(code, context),
        // MusicKit JS arriving: it defines MusicKit, then fires musickitloaded.
        loadMusicKit() {
            context.MusicKit = musicKit;
            for (const listener of loadedListeners.splice(0)) listener();
        },
        // Every am: line so far, and the same without am:track.
        am: () => lines.filter((line) => line.startsWith('am:')),
        // The lines that aren't am: lines, which the daemon only logs.
        logs: () => lines.filter((line) => !line.startsWith('am:')),
        events: () => lines.filter((line) => line.startsWith('am:') &&
                                               !line.startsWith('am:track ')),
        // Each am:track's JSON, with the amLoad number before it as `load`.
        tracks: () => lines.filter((line) => line.startsWith('am:track ')).map((line) => {
            const [, load, json] = line.match(/^am:track ([1-9][0-9]*) (\{.*\})$/) ?? [];
            assert.ok(load, `an am:track without its amLoad's number: ${line}`);
            return { load, ...JSON.parse(json) };
        }),
        // How many timers set for `ms` milliseconds haven't run or been cleared.
        pending: (ms) => timers.filter((t) => t.ms === ms && !t.done).length,
        // Runs (once) the timers set for `ms` milliseconds.
        runTimers(ms) {
            for (const timer of timers.filter((t) => t.ms === ms && !t.done)) {
                timer.done = true;
                timer.run();
            }
        },
    };
}

// The browser's EME, for the Widevine warm-up (#390): it records each
// requestMediaKeySystemAccess() and createMediaKeys(), and refuses the key
// system without `access`, or the keys without `keys`.
function fakeEme({ access = true, keys = true } = {}) {
    const eme = { requests: [], created: 0, keys: null };
    eme.navigator = {
        requestMediaKeySystemAccess: (keySystem, configs) => {
            // Through JSON: the page's objects come from another realm.
            eme.requests.push(JSON.parse(JSON.stringify({ keySystem, configs })));
            if (!access) {
                return Promise.reject(new Error('Unsupported keySystem or supportedConfigurations.'));
            }
            return Promise.resolve({
                keySystem,
                createMediaKeys: () => {
                    ++eme.created;
                    if (!keys) return Promise.reject(new Error('the CDM failed to start'));
                    eme.keys = { fake: 'MediaKeys' };
                    return Promise.resolve(eme.keys);
                },
            });
        },
    };
    return eme;
}

// amConfigure, answered with a new instance or the one given.
async function configure(p, music = new FakeMusic()) {
    p.page.amConfigure('developer-token');
    await settle();
    p.configures.at(-1).resolve(music);
    await settle();
    return music;
}

// Answers the newest setQueue() with the song.
async function load(music) {
    await settle(); // the page calls setQueue() once earlier sign-in changes are done
    music.queues.at(-1).resolve(queueOf());
    await settle();
}

// The storage stand-in on its own, in a window whose storage is the
// browser's: writes there would reach the profile on disk.
function storageWindow() {
    const written = [];
    const browserStorage = (name) => ({
        setItem: (key, value) => written.push(`${name} ${key}=${value}`),
        getItem: () => null,
    });
    const context = {};
    context.window = context;
    Object.defineProperty(context, 'localStorage',
                          { value: browserStorage('local'), configurable: true });
    Object.defineProperty(context, 'sessionStorage',
                          { value: browserStorage('session'), configurable: true });
    vm.createContext(context);
    storageScript.runInContext(context);
    return { page: context, written };
}

test('what the page stores stays in memory, never in the browser\'s storage', () => {
    const { page, written } = storageWindow();
    for (const storage of [page.localStorage, page.sessionStorage]) {
        storage.setItem('music.abc.u', 'user-token');
        assert.equal(storage.getItem('music.abc.u'), 'user-token');
    }
    assert.equal(page.window.localStorage, page.localStorage);
    assert.deepEqual(written, []);
});

test('the stand-ins do what Storage does', () => {
    const { page } = storageWindow();
    const storage = page.localStorage;
    assert.equal(storage.length, 0);
    assert.equal(storage.getItem('missing'), null);
    assert.equal(storage.key(0), null);
    storage.setItem('a', 1);
    storage.setItem('b', 'two');
    assert.equal(storage.getItem('a'), '1'); // values become strings, as in Storage
    assert.equal(storage.length, 2);
    assert.deepEqual([storage.key(0), storage.key(1), storage.key(2)], ['a', 'b', null]);
    storage.setItem('a', 'one');
    assert.equal(storage.length, 2);
    storage.removeItem('a');
    assert.equal(storage.getItem('a'), null);
    assert.equal(storage.length, 1);
    storage.clear();
    assert.equal(storage.length, 0);
    // Separate stores, like the real two.
    page.sessionStorage.setItem('s', 'x');
    assert.equal(page.localStorage.getItem('s'), null);
});

test('the stand-ins can\'t be swapped back for the browser\'s storage', () => {
    const { page } = storageWindow();
    const memory = page.localStorage;
    assert.throws(() => Object.defineProperty(page, 'localStorage', { value: {} }));
    assert.throws(() => { page.localStorage = {}; }); // read-only (this file is strict)
    assert.equal(page.localStorage, memory);
});

test('amLoad on a configured page loads the song, and its am:error names its number', async () => {
    const p = openPage();
    const music = await configure(p);
    assert.deepEqual(p.am(), ['am:ready']);
    p.page.amLoad('1440833098', '7');
    await settle();
    assert.equal(music.queues.length, 1);
    assert.equal(music.queues[0].song, '1440833098');
    music.queues[0].reject({ errorCode: 'CONTENT_UNAVAILABLE', description: 'Not here.' });
    await settle();
    assert.deepEqual(p.am(),
                     ['am:ready', 'am:error 7 not-playable CONTENT_UNAVAILABLE: Not here.']);
});

test('an amLoad before amConfigure waits for it, then plays and ends with its number', async () => {
    const p = openPage();
    p.page.amLoad('1', '1');
    await settle();
    assert.deepEqual(p.am(), []);
    const music = await configure(p);
    assert.equal(music.queues.length, 1);
    await load(music);
    assert.equal(music.played, 1);
    music.state(S.playing);
    music.state(S.ended);
    music.state(S.completed); // MusicKit can report one end twice
    assert.deepEqual(p.events(), ['am:ready', 'am:state playing', 'am:ended 1']);
});

test('an end while the next load is on its way is the last one\'s, even of one song', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.state(S.playing);
    p.page.amLoad('1', '2');
    await settle();
    music.state(S.ended); // song 1's first load ending, before setQueue() is done
    assert.deepEqual(p.events(), ['am:ready', 'am:state playing']);
    await load(music);
    music.state(S.ended);
    assert.deepEqual(p.events(), ['am:ready', 'am:state playing', 'am:ended 2']);
});

test('a load that a newer amLoad took over gives up', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    p.page.amLoad('2', '2');
    await settle();
    music.queues[0].resolve(queueOf()); // the first answer, late
    await settle();
    assert.equal(music.played, 0);
    music.queues[1].reject({ errorCode: 'NOT_FOUND', description: 'No song.' });
    await settle();
    assert.deepEqual(p.events(), ['am:ready', 'am:error 2 not-found NOT_FOUND: No song.']);
});

test('MusicKit\'s playback errors give one am:error per load, for the current one', async () => {
    const p = openPage();
    const music = await configure(p);
    const licence = { error: { errorCode: 'MEDIA_LICENSE', description: 'No licence.' } };
    p.page.amLoad('5', '3');
    await load(music);
    music.fire('mediaPlaybackError', licence);
    music.fire('mediaPlaybackError', licence); // MusicKit reports one failure more than once
    p.page.amLoad('6', '4');
    await settle();
    music.fire('mediaPlaybackError', licence); // song 5's, while song 6 is on its way
    assert.equal(p.events().length, 2);
    await load(music);
    music.fire('mediaPlaybackError', licence);
    assert.deepEqual(p.events(), [
        'am:ready',
        'am:error 3 license MEDIA_LICENSE: No licence.',
        'am:error 4 license MEDIA_LICENSE: No licence.',
    ]);
});

test('a failed amConfigure is about no load; each amLoad after it gets an am:error', async () => {
    const p = openPage();
    p.page.amConfigure('developer-token');
    await settle();
    p.configures[0].reject(new Error('Invalid token.'));
    await settle();
    assert.deepEqual(p.am(), ['am:error - token Invalid token.']);
    p.page.amLoad('9', '4');
    p.page.amLoad('9', '5');
    await settle();
    assert.deepEqual(p.am(), [
        'am:error - token Invalid token.',
        'am:error 4 token Invalid token.',
        'am:error 5 token Invalid token.',
    ]);
});

test('a failed amConfigure with an amLoad waiting is that load\'s one am:error', async () => {
    const p = openPage();
    p.page.amLoad('1', '1');
    p.page.amConfigure('developer-token');
    await settle();
    p.configures[0].reject(new Error('Invalid token.'));
    await settle();
    assert.deepEqual(p.am(), ['am:error 1 token Invalid token.']);
});

test('a reconfigure that fails names the amLoad waiting on it, not "-"', async () => {
    // The daemon configures a live page again when a new developer token
    // arrives, and loads the song straight after (docs/CEF.md).
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.page.amConfigure('new-developer-token');
    await settle();
    p.page.amLoad('1', '2');
    await settle();
    p.configures[1].reject(new Error('Invalid token.'));
    await settle();
    assert.deepEqual(p.events(), ['am:ready', 'am:error 2 token Invalid token.']);
});

test('a reconfigure that works loads the waiting song; the old instance is ignored', async () => {
    const p = openPage();
    const old = await configure(p);
    p.page.amLoad('1', '1');
    await load(old);
    p.page.amConfigure('new-developer-token');
    await settle();
    p.page.amLoad('1', '2');
    await settle();
    const music = new FakeMusic();
    p.configures[1].resolve(music);
    await settle();
    assert.equal(music.queues.length, 1);
    await load(music);
    old.state(S.ended);
    old.fire('mediaPlaybackError', { error: { errorCode: 'NETWORK_ERROR' } });
    assert.deepEqual(p.events(), ['am:ready', 'am:ready']);
    music.state(S.ended);
    assert.deepEqual(p.events(), ['am:ready', 'am:ready', 'am:ended 2']);
});

test('an amConfigure that a newer one took over says nothing when it fails late', async () => {
    const p = openPage();
    p.page.amConfigure('first');
    p.page.amConfigure('second');
    await settle();
    assert.equal(p.configures.length, 2);
    p.configures[1].resolve(new FakeMusic());
    await settle();
    p.configures[0].reject(new Error('Invalid token.'));
    await settle();
    assert.deepEqual(p.am(), ['am:ready']);
});

test('MusicKit JS not loading is a network error about no load', async () => {
    const p = openPage({ musicKitLoads: false });
    p.page.amConfigure('developer-token');
    await settle();
    assert.deepEqual(p.am(), []);
    p.runTimers(15000);
    await settle();
    assert.deepEqual(p.am(),
                     ['am:error - network MusicKit JS did not load; is the internet reachable?']);
});

test('am:track names the song, signed in at its full length', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amLoad('1440833098', '1');
    await load(music);
    assert.deepEqual(p.tracks(), [{
        load: '1', id: '1440833098', title: 'Song', artist: 'Artist', album: 'Album',
        artwork_url: 'https://is1-ssl.mzstatic.com/image/600x600bb.jpg',
        duration_ms: 200000, preview: false,
    }]);
});

test('a preview\'s am:track waits 2 s for its length, then gives it again once known', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    assert.deepEqual(p.tracks(), []); // MusicKit still gives the whole song's length
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((t) => [t.duration_ms, t.preview]), [[200000, true]]);
    music.currentPlaybackDuration = 30.5;
    music.fire('playbackDurationDidChange', {});
    music.fire('playbackDurationDidChange', {}); // printed once it's known, not again
    assert.deepEqual(p.tracks().map((t) => [t.duration_ms, t.preview]),
                     [[200000, true], [30500, true]]);
});

test('a preview\'s second am:track names its own load, and a superseded one says no more', async () => {
    // The daemon drops an am:track for a load it has moved on from (#204).
    // The same song loaded again has the same id, so only the number tells
    // the first load's late length from the second's.
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.runTimers(2000);
    p.page.amLoad('1', '2');
    await settle();
    music.currentPlaybackDuration = 30.5;
    music.fire('playbackDurationDidChange', {}); // the first load's length, while the second loads
    assert.deepEqual(p.tracks().map((t) => [t.load, t.duration_ms]), [['1', 200000]]);
    await load(music);
    assert.deepEqual(p.tracks().map((t) => [t.load, t.id, t.duration_ms]),
                     [['1', '1', 200000], ['2', '1', 30500]]);
});

test('a seek or pause asked for while the song loads is done once it has', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amSeek(83.5);
    p.page.amPause();
    await load(music);
    assert.deepEqual(music.seeks, [83.5]);
    assert.equal(music.played, 0);
    assert.deepEqual(p.events(), ['am:ready', 'am:state paused']);
});

// A page playing song 1, with MusicKit's next seekToTime() left waiting. The
// daemon seeks in it as Playback does: pause, move, play (#534).
async function seekWhilePlaying(seconds) {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.state(S.playing);
    music.seeking = deferred();
    music.played = 0;
    p.page.amPause();
    p.page.amSeek(seconds);
    p.page.amPlay();
    await settle();
    return { p, music };
}

// An audio element's `buffered`, from [start, end] pairs in seconds.
const loadedRanges = (...ranges) => ({
    length: ranges.length,
    start: (i) => ranges[i][0],
    end: (i) => ranges[i][1],
});

// A page playing song 1 through `elements`, with MusicKit's clock at 40 seconds.
// All of the song has loaded, unless they say otherwise.
async function playingThrough(...elements) {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.currentPlaybackTime = 40;
    music.played = 0;
    for (const element of elements) element.buffered ??= loadedRanges([0, 200]);
    p.elements.push(...elements);
    return { p, music };
}

test('a seek moves the audio element itself, and play after it doesn\'t wait (#534)', async () => {
    const idle = { readyState: 0, currentTime: 40 };
    const element = { readyState: 4, currentTime: 40.9 };
    const { p, music } = await playingThrough(idle, element);
    p.page.amPause();
    p.page.amSeek(83.5);
    p.page.amPlay();
    assert.equal(element.currentTime, 83.5);
    assert.equal(idle.currentTime, 40);
    assert.deepEqual(music.seeks, []);
    assert.equal(music.played, 1);
    // MusicKit's clock hasn't caught up yet.
    p.page.amSeek(120);
    assert.equal(element.currentTime, 120);
    assert.deepEqual(music.seeks, []);
});

test('a seek to where the song hasn\'t loaded goes through MusicKit, which loads it (#627)', async () => {
    for (const to of [30, 160, 199]) {
        const element = {
            readyState: 4, currentTime: 40, duration: Infinity,
            buffered: loadedRanges([35, 100], [120, 160]),
        };
        const { p, music } = await playingThrough(element);
        music.seeking = deferred();
        p.page.amPause();
        p.page.amSeek(to);
        p.page.amPlay();
        assert.equal(element.currentTime, 40);
        assert.deepEqual(music.seeks, [to]);
        assert.equal(music.played, 0);
        music.seeking.resolve();
        await settle();
        assert.equal(music.played, 1);
        // Back where it has loaded, it's the element again.
        p.page.amSeek(150);
        assert.equal(element.currentTime, 150);
        assert.deepEqual(music.seeks, [to]);
    }
});

test('a seek during one MusicKit hasn\'t finished is MusicKit\'s too, so the last one wins (#627)', async () => {
    const element = {
        readyState: 4, currentTime: 40, duration: Infinity, buffered: loadedRanges([0, 100]),
    };
    const { p, music } = await playingThrough(element);
    music.seeking = deferred();
    p.page.amSeek(160);
    p.page.amSeek(50);
    assert.equal(element.currentTime, 40);
    assert.deepEqual(music.seeks, [160, 50]);
    music.seeking.resolve();
    await settle();
    p.page.amSeek(60);
    assert.equal(element.currentTime, 60);
    assert.deepEqual(music.seeks, [160, 50]);
});

// An audio element `seconds` long, which has ended once it's at its end.
const elementLasting = (seconds) => ({
    readyState: 4,
    currentTime: 40,
    duration: seconds,
    get ended() { return this.currentTime >= seconds; },
});

test('a seek to the end ends the song instead of playing it from the start', async () => {
    const { p, music } = await playingThrough(elementLasting(200));
    p.page.amPause();
    p.page.amSeek(200);
    p.page.amPlay();
    assert.equal(music.played, 0);
    assert.equal(p.am().filter((line) => line === 'am:ended 1').length, 1);
    p.page.amLoad('2', '2');
    await load(music);
    assert.equal(music.played, 1);
});

test('a paused song moved to its end ends once it\'s played, unless it\'s moved back', async () => {
    const { p, music } = await playingThrough(elementLasting(200));
    p.page.amPause();
    p.page.amSeek(200);
    assert.ok(!p.am().includes('am:ended 1'));
    p.page.amSeek(120);
    p.page.amPlay();
    assert.equal(music.played, 1);
    assert.ok(!p.am().includes('am:ended 1'));
});

// A page playing song 1, 200 seconds long, in full. Another song is queued, so
// its audio element has no end of its own (#626).
async function playingWithNext() {
    const element = { readyState: 4, currentTime: 40, duration: Infinity, ended: false };
    const { p, music } = await playingThrough(element);
    music.isAuthorized = true;
    music.fire('playbackDurationDidChange', {});
    assert.deepEqual(p.tracks().map((t) => t.duration_ms), [200000]);
    return { p, music, element };
}
const endings = (p) => p.am().filter((line) => line.startsWith('am:ended'));

test('a seek to the end ends the song at once with another one queued (#626)', async () => {
    const { p, music, element } = await playingWithNext();
    p.page.amPause();
    p.page.amSeek(200);
    assert.deepEqual(endings(p), []);
    p.page.amPlay();
    assert.deepEqual(endings(p), ['am:ended 1']);
    assert.equal(music.played, 0);
    assert.equal(element.currentTime, 40);
    assert.deepEqual(music.seeks, []);
    p.page.amLoad('2', '2');
    await load(music);
    assert.equal(music.played, 1);
    assert.deepEqual(endings(p), ['am:ended 1']);
});

test('a seek to just before the end plays the rest (#626)', async () => {
    const { p, music, element } = await playingWithNext();
    p.page.amPause();
    p.page.amSeek(199 + 999 / 1000);
    p.page.amPlay();
    assert.equal(element.currentTime, 199.999);
    assert.equal(music.played, 1);
    assert.deepEqual(endings(p), []);
});

test('a song moved to its end and then back, or stopped, plays (#626)', async () => {
    for (const leave of [(page) => page.amSeek(120), (page) => page.amStop()]) {
        const { p, music } = await playingWithNext();
        p.page.amPause();
        p.page.amSeek(200);
        leave(p.page);
        p.page.amPlay();
        assert.equal(music.played, 1);
        assert.deepEqual(endings(p), []);
    }
});

test('a song paused at its end still ends after the queue was edited (#626)', async () => {
    const { p, music } = await playingWithNext();
    p.page.amPause();
    p.page.amSeek(200);
    p.page.amNext('3');
    await settle();
    p.page.amPlay();
    assert.deepEqual(endings(p), ['am:ended 1']);
    assert.equal(music.played, 0);
});

test('a seek to the end replaces one MusicKit hasn\'t finished (#626)', async () => {
    const { p, music } = await seekWhilePlaying(83.5);
    music.isAuthorized = true;
    music.fire('playbackDurationDidChange', {});
    p.page.amPause();
    p.page.amSeek(200);
    p.page.amPlay();
    assert.deepEqual(endings(p), ['am:ended 1']);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 0);
});

test('a preview ends at the 30 seconds the daemon counts (#626)', async () => {
    const { p, music } = await playingThrough({ readyState: 4, currentTime: 40, ended: false });
    music.currentPlaybackDuration = 30.5;
    music.fire('playbackDurationDidChange', {});
    p.page.amPause();
    p.page.amSeek(30);
    p.page.amPlay();
    assert.deepEqual(endings(p), ['am:ended 1']);
    assert.equal(music.played, 0);
});

test('an element that doesn\'t keep the song\'s time is left alone (#534)', async () => {
    const element = { readyState: 4, currentTime: 240 };
    const { p, music } = await playingThrough(element);
    p.page.amSeek(83.5);
    assert.equal(element.currentTime, 240);
    assert.deepEqual(music.seeks, [83.5]);
});

test('each load finds its audio element again (#534)', async () => {
    const element = { readyState: 4, currentTime: 40 };
    const { p, music } = await playingThrough(element);
    p.page.amSeek(83.5);
    p.page.amLoad('2', '2');
    await load(music);
    element.currentTime = 200; // the element's clock runs on over both songs
    music.currentPlaybackTime = 3;
    p.page.amSeek(50);
    assert.equal(element.currentTime, 200);
    assert.deepEqual(music.seeks, [50]);
});

test('play after a seek waits until MusicKit has moved, so the old spot isn\'t heard (#534)', async () => {
    const { music } = await seekWhilePlaying(83.5);
    assert.deepEqual(music.seeks, [83.5]);
    assert.equal(music.played, 0);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 1);
});

test('with two seeks in a row, play waits for the second (#534)', async () => {
    const { p, music } = await seekWhilePlaying(83.5);
    const first = music.seeking;
    music.seeking = deferred();
    p.page.amPause();
    p.page.amSeek(90);
    p.page.amPlay();
    first.resolve();
    await settle();
    assert.equal(music.played, 0);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 1);
});

test('a pause or stop during a seek still holds once MusicKit has moved (#534)', async () => {
    for (const hold of ['amPause', 'amStop']) {
        const { p, music } = await seekWhilePlaying(83.5);
        p.page[hold]();
        music.seeking.resolve();
        await settle();
        assert.equal(music.played, 0, hold);
        p.page.amPlay(); // the seek is done with, so this one doesn't wait
        assert.equal(music.played, 1, hold);
    }
});

test('a seek that fails says so and lets play through (#534)', async () => {
    const { p, music } = await seekWhilePlaying(83.5);
    music.seeking.reject({ errorCode: 'NETWORK_ERROR', description: 'offline' });
    await settle();
    assert.equal(music.played, 1);
    assert.equal(p.am().filter((line) => line.startsWith('am:error 1 ')).length, 1);
});

test('a seek MusicKit never answers holds play for 5 seconds at most (#534)', async () => {
    const { p, music } = await seekWhilePlaying(83.5);
    p.runTimers(5000);
    assert.equal(music.played, 1);
    music.seeking.resolve(); // after all: play isn't asked for twice
    await settle();
    assert.equal(music.played, 1);
});

test('a song loaded during a seek doesn\'t wait for it (#534)', async () => {
    const { p, music } = await seekWhilePlaying(83.5);
    p.page.amLoad('2', '2');
    await load(music);
    assert.equal(music.played, 1);
    music.seeking.resolve(); // the old song's
    await settle();
    assert.equal(music.played, 1);
});

test('a token in MusicKit\'s message never reaches a line', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    const jwt = 'eyJhbGc.eyJzdWI.c2ln';
    music.queues[0].reject({ errorCode: 'UNAUTHORIZED', description: `Bad ${jwt} token` });
    await settle();
    assert.deepEqual(p.events(), ['am:ready', 'am:error 1 token UNAUTHORIZED: Bad [token] token']);
});

test('in WebView2 the am: lines go out as messages, not console lines (#200)', async () => {
    const p = openPage({ webView: true });
    const music = await configure(p);
    music.isAuthorized = true; // so am:track comes at once
    p.page.amLoad('1', '1');
    await load(music);
    music.state(S.playing);
    assert.deepEqual(p.am(), []);
    assert.equal(p.messages.length, 3);
    assert.deepEqual([p.messages[0], p.messages[2]], ['am:ready', 'am:state playing']);
    assert.ok(p.messages[1].startsWith('am:track '));
});

// --- The Widevine warm-up (#390) -----------------------------------------

// What MusicKit JS v3 asks requestMediaKeySystemAccess() for.
const kMusicKitWidevine = {
    keySystem: 'com.widevine.alpha',
    configs: [{
        initDataTypes: ['keyids', 'cenc'],
        distinctiveIdentifier: 'optional',
        persistentState: 'required',
        videoCapabilities: [{ contentType: 'video/mp4;codecs="avc1.42E01E"',
                              robustness: 'SW_SECURE_CRYPTO' }],
        audioCapabilities: [{ contentType: 'audio/mp4;codecs="mp4a.40.2"' }],
    }],
};

test('the page starts Widevine as it loads, before any song or token', async () => {
    const eme = fakeEme();
    const p = openPage({ webView: true, eme, musicKitLoads: false });
    await settle();
    assert.deepEqual(eme.requests, [kMusicKitWidevine]);
    assert.equal(eme.created, 1);
    // Kept for as long as the page is up, so the CDM stays up.
    assert.equal(p.evaluate('warmKeys'), eme.keys);
    assert.deepEqual(p.warmUp, ['widevine warm-up: ready']);
    // Nothing for the daemon, nothing from MusicKit, and only once.
    assert.deepEqual(p.messages, []);
    assert.deepEqual(p.logs(), []);
    p.loadMusicKit();
    await settle();
    assert.equal(p.configures.length, 0);
    assert.equal(eme.requests.length, 1);
});

test('the warm-up doesn\'t wait for MusicKit, and MusicKit doesn\'t wait for it', async () => {
    const eme = fakeEme();
    const p = openPage({ eme });
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    assert.equal(eme.created, 1);
    assert.equal(music.calls[0], 'setQueue');
    assert.equal(music.played, 1);
    assert.equal(p.configures[0].options.developerToken, 'developer-token');
});

for (const [what, options, line] of [
    ['the key system', { access: false },
     'widevine warm-up failed: Unsupported keySystem or supportedConfigurations.'],
    ['the keys', { keys: false }, 'widevine warm-up failed: the CDM failed to start'],
]) {
    test(`a warm-up refused ${what} is only logged, and songs play as before`, async () => {
        const eme = fakeEme(options);
        const p = openPage({ webView: true, eme });
        await settle();
        assert.deepEqual(p.warmUp, [line]);
        assert.equal(p.evaluate('warmKeys'), null);
        const music = await configure(p);
        music.isAuthorized = true;
        p.page.amLoad('1', '1');
        await load(music);
        music.state(S.playing);
        assert.equal(p.messages[0], 'am:ready');
        assert.equal(p.messages.at(-1), 'am:state playing');
    });
}

test('without EME the page only says so', async () => {
    const p = openPage();
    await settle();
    assert.deepEqual(p.warmUp, ['widevine warm-up: this browser has no EME']);
    assert.deepEqual(p.am(), []);
});

// --- Configuring --------------------------------------------------------

test('MusicKit.configure() gets the developer token and the app\'s name', async () => {
    const p = openPage();
    p.page.amConfigure('developer-token');
    await settle();
    assert.equal(p.configures.length, 1);
    // Through JSON: the options are the page context's objects, not this one's.
    assert.deepEqual(JSON.parse(JSON.stringify(p.configures[0].options)),
                     { developerToken: 'developer-token', app: { name: appName, build: '1' } });
});

test('MusicKit JS arriving after amConfigure (musickitloaded) is configured once', async () => {
    const p = openPage({ musicKitLoads: false });
    p.page.amConfigure('developer-token');
    await settle();
    assert.equal(p.configures.length, 0);
    p.loadMusicKit();
    await settle();
    assert.equal(p.configures.length, 1);
    p.configures[0].resolve(new FakeMusic());
    await settle();
    p.runTimers(15000); // the 15 s wait running out afterwards changes nothing
    await settle();
    assert.equal(p.configures.length, 1);
    assert.deepEqual(p.am(), ['am:ready']);
});

test('configure() handing back the same instance doesn\'t add its listeners twice', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.page.amConfigure('new-developer-token');
    await settle();
    p.page.amLoad('1', '2');
    await settle();
    p.configures[1].resolve(music);
    await settle();
    assert.ok(Object.keys(music.listeners).length > 0);
    for (const [name, listeners] of Object.entries(music.listeners)) {
        assert.equal(listeners.length, 1, name);
    }
    await load(music);
    music.state(S.playing);
    music.state(S.ended);
    assert.deepEqual(p.events(), ['am:ready', 'am:ready', 'am:state playing', 'am:ended 2']);
});

test('amPause and amStop on a loaded song pause and stop MusicKit, not before', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amPause();
    p.page.amStop();
    await settle();
    assert.equal(music.paused, 0); // only remembered, for when the song has loaded
    assert.equal(music.stopped, 0);
    await load(music);
    assert.equal(music.played, 0); // loaded while stopped: it stays silent
    assert.deepEqual(p.events(), ['am:ready', 'am:state stopped']);
    p.page.amPause();
    p.page.amStop();
    assert.equal(music.paused, 1);
    assert.equal(music.stopped, 1);
});

// --- am:token (#300) ------------------------------------------------------

// A page signed in with 'token-1', as MusicKit would leave it.
async function signedIn(options) {
    const p = openPage(options);
    p.page.amSetUserToken('token-1');
    p.page.amConfigure('developer-token');
    await settle();
    const music = new FakeMusic();
    music.isAuthorized = true;
    p.configures[0].resolve(music);
    await settle();
    return { p, music };
}

const tokenLines = (lines) => lines.filter((line) => line.startsWith('am:token'));

test('a token MusicKit renews is told once', async () => {
    const { p, music } = await signedIn();
    assert.deepEqual(tokenLines(p.am()), []);
    music.musicUserToken = 'token-2';
    music.fire('userTokenDidChange');
    music.fire('userTokenDidChange');
    music.state(S.playing);
    assert.deepEqual(tokenLines(p.am()), ['am:token token-2']);
    // The daemon hands it back, and nothing comes of that.
    p.page.amSetUserToken('token-2');
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    assert.deepEqual(tokenLines(p.am()), ['am:token token-2']);
});

test('a renewal with no event of its own is seen at the next play state', async () => {
    const { p, music } = await signedIn();
    music.musicUserToken = 'token-2';
    music.state(S.playing);
    assert.deepEqual(tokenLines(p.am()), ['am:token token-2']);
});

test('in WebView2 the renewed token is posted, never logged', async () => {
    const { p, music } = await signedIn({ webView: true });
    music.musicUserToken = 'token-2';
    music.fire('userTokenDidChange');
    assert.deepEqual(tokenLines(p.messages), ['am:token token-2']);
    assert.ok(p.logs().every((line) => !line.includes('token-2')));
});

test('no am:token while MusicKit has an earlier token, or none', async () => {
    const { p, music } = await signedIn();
    // Another account's token, not yet applied: what MusicKit holds is old.
    p.page.amSetUserToken('other-token');
    music.fire('userTokenDidChange');
    await settle();
    music.musicUserToken = '';
    music.fire('userTokenDidChange');
    p.page.amSetUserToken('');
    music.musicUserToken = 'kept-token';
    music.fire('userTokenDidChange');
    assert.deepEqual(tokenLines(p.am()), []);
});

// --- amSetUserToken ------------------------------------------------------

test('amSetUserToken before amConfigure signs the new instance in', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    assert.equal(music.musicUserToken, 'user-token');
    assert.deepEqual(music.calls, []);
    assert.deepEqual(p.am(), ['am:ready']);
});

test('without a token, a sign-in MusicKit kept is unauthorized before am:ready', async () => {
    const p = openPage();
    p.page.amConfigure('developer-token');
    await settle();
    const music = new FakeMusic();
    music.isAuthorized = true; // from the page's storage: the keyring decides, not this
    music.musicUserToken = 'kept-token';
    p.configures[0].resolve(music);
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    assert.deepEqual(p.am(), []);
    music.unauthorizes[0].resolve();
    await settle();
    assert.equal(music.isAuthorized, false);
    assert.deepEqual(p.am(), ['am:ready']);
});

test('an amLoad after a sign-out waits for unauthorize() before setQueue (#163, #195)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    p.page.amLoad('1', '1');
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    music.unauthorizes[0].resolve();
    await load(music);
    assert.deepEqual(music.calls, ['unauthorize', 'setQueue']);
    assert.equal(music.queues[0].token, '');
    assert.equal(music.played, 1);
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((t) => t.preview), [true]);
});

test('a sign-in after a sign-out still running waits for it, so isn\'t undone by it', async () => {
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    p.page.amSetUserToken('token-2');
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    assert.equal(music.musicUserToken, 'token-1');
    music.unauthorizes[0].resolve();
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    assert.deepEqual(music.calls, ['unauthorize']);
});

test('token changes in one go apply only the last one', async () => {
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    p.page.amSetUserToken('token-2');
    await settle();
    assert.deepEqual(music.calls, []); // no sign-out: the token by then is token-2
    assert.equal(music.musicUserToken, 'token-2');
});

test('a token change queued during a load: the load after it loads with that token', async () => {
    // The daemon loads the song again after each sign-in change (#163).
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    p.page.amLoad('1', '1');
    await settle();
    p.page.amSetUserToken('token-2');
    p.page.amLoad('1', '2');
    await settle();
    assert.equal(music.queues.length, 0);
    music.unauthorizes[0].resolve();
    await settle();
    assert.equal(music.queues.length, 1); // load 1 gave up for load 2
    assert.equal(music.queues[0].token, 'token-2');
    await load(music);
    music.state(S.ended);
    assert.deepEqual(p.events(), ['am:ready', 'am:ended 2']);
});

test('an unauthorize() that fails is logged, and the song loads signed out all the same (#242)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    p.page.amLoad('1', '1');
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await load(music);
    assert.deepEqual(p.logs(), ['user token: Sign-out failed.']);
    assert.deepEqual(music.calls, ['unauthorize', 'setQueue']);
    assert.equal(music.queues[0].token, '');
    assert.equal(music.isAuthorized, false);
    assert.deepEqual(p.events(), ['am:ready']);
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((t) => t.preview), [true]);
});

test('an unauthorize() that fails at amConfigure still signs out before am:ready (#242)', async () => {
    const p = openPage();
    const music = new FakeMusic();
    music.isAuthorized = true; // from the page's storage
    music.musicUserToken = 'kept-token';
    p.page.amConfigure('developer-token');
    await settle();
    p.configures[0].resolve(music);
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.equal(music.musicUserToken, '');
    assert.equal(music.isAuthorized, false);
    assert.deepEqual(p.am(), ['am:ready']);
});

test('a MusicKit still signed in after a failed sign-out is logged (#242)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    // A MusicKit that keeps its sign-in when its token is dropped.
    Object.defineProperty(music, 'musicUserToken', { get: () => 'user-token', set: () => {} });
    p.page.amSetUserToken('');
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.deepEqual(p.logs(),
                     ['user token: Sign-out failed.', 'user token: MusicKit is still signed in']);
});

test('a sign-in after a failed sign-out still applies its token (#242)', async () => {
    // The failed sign-out's fallback runs before the sign-in, so can't undo it.
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    p.page.amSetUserToken('token-2');
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
});

test('an unauthorize() that never settles gives up after 5 s, and am:ready comes (#243)', async () => {
    const p = openPage();
    p.page.amConfigure('developer-token');
    await settle();
    const music = new FakeMusic();
    music.isAuthorized = true; // from the page's storage
    music.musicUserToken = 'kept-token';
    p.configures[0].resolve(music);
    await settle();
    assert.deepEqual(p.am(), []);
    p.runTimers(5000);
    await settle();
    assert.deepEqual(p.am(), ['am:ready']);
    assert.deepEqual(p.logs(), ['user token: unauthorize() did not finish in 5 seconds']);
    assert.equal(music.isAuthorized, false); // signed out all the same (#242)
});

test('an amLoad behind a sign-out that never settles loads as a preview after 5 s (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    p.page.amLoad('1', '1');
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    p.runTimers(5000);
    await load(music);
    assert.deepEqual(music.calls, ['unauthorize', 'setQueue']);
    assert.equal(music.queues[0].token, '');
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((t) => t.preview), [true]);
});

test('an unauthorize() that settles after the 5 s doesn\'t undo a token given since (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    p.runTimers(5000);
    await settle();
    p.page.amSetUserToken('token-2');
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    music.unauthorizes[0].resolve(); // late: MusicKit drops token-2 with it
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    assert.deepEqual(music.calls, ['unauthorize']);
});

test('an unauthorize() that settles in time leaves nothing for the 5 s timer to do (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    music.unauthorizes[0].resolve();
    await settle();
    p.page.amSetUserToken('token-2');
    await settle();
    assert.equal(p.pending(5000), 0); // cleared with the sign-out
    p.runTimers(5000);
    await settle();
    assert.deepEqual(p.logs(), []);
    assert.deepEqual(music.calls, ['unauthorize']);
    assert.equal(music.musicUserToken, 'token-2');
});

test('an unauthorize() that fails in time clears its 5 s timer too (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.equal(p.pending(5000), 0);
    assert.deepEqual(p.logs(), ['user token: Sign-out failed.']);
});

test('a late unauthorize() after amConfigure again leaves the new instance signed in (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    p.runTimers(5000);
    await settle();
    const again = await configure(p);
    p.page.amSetUserToken('token-2');
    await settle();
    music.unauthorizes[0].resolve(); // the old instance's, late
    await settle();
    assert.equal(again.musicUserToken, 'token-2');
    assert.deepEqual(again.calls, []);
    assert.deepEqual(p.am(), ['am:ready', 'am:ready']);
});

test('an unauthorize() that fails after the 5 s doesn\'t undo a token given since (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('token-1');
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amSetUserToken('');
    await settle();
    p.runTimers(5000);
    await settle();
    p.page.amSetUserToken('token-2');
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.')); // late
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    assert.deepEqual(music.calls, ['unauthorize']);
});

test('a sign-out that keeps failing after 5 s isn\'t tried again and again (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    // A MusicKit that keeps its sign-in when its token is dropped.
    Object.defineProperty(music, 'musicUserToken', { get: () => 'user-token', set: () => {} });
    p.page.amSetUserToken('');
    await settle();
    p.runTimers(5000);
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.')); // late
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    assert.equal(p.pending(5000), 0);
});

// --- The next song queued in MusicKit (#329) --------------------------------

// Loads song `id` as amLoad number `number`, with `next` after it, the way the
// daemon does, and answers setQueue() and then the playLater() for `next`.
async function loadWithNext(p, music, id, number, next) {
    p.page.amLoad(id, number, next);
    await load(music);
    assert.equal(music.laters.at(-1)?.song, next);
    music.laters.at(-1).resolve();
    await settle();
}

// The daemon's Next: amStop, then amLoad, then the play state, without waiting.
function next(p, id, number, after, state = 'amPlay') {
    p.page.amStop();
    p.page.amLoad(id, number, after);
    p.page[state]();
}

test('amLoad with the next song queues it in MusicKit once the song has loaded', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await settle();
    assert.deepEqual(music.calls, ['setQueue']); // not before the song is loaded
    await load(music);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.equal(music.laters[0].song, '2');
    assert.equal(music.played, 1);
});

test('amNext takes the queued song out of MusicKit\'s queue and queues the new one', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    p.page.amNext('3');
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'remove 1', 'playLater']);
    music.laters.at(-1).resolve();
    await settle();
    assert.deepEqual(music.items.slice(1).map((i) => i.id), ['3']);
    p.page.amNext('3'); // the same: nothing to do
    next(p, '3', '2');
    await settle();
    assert.deepEqual(music.calls.slice(4), ['change 1']);
});

test('amNext without a song leaves nothing for MusicKit to move on to', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    p.page.amNext();
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'remove 1']);
    assert.equal(music.items.length, 1);
    p.page.amNext('2'); // and back
    assert.equal(music.calls.at(-1), 'playLater');
});

test('amNext while the song loads is queued after it', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await settle();
    p.page.amNext('3');
    await load(music);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.equal(music.laters[0].song, '3');
});

test('amNext while the song before it is being queued replaces it after', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    p.page.amNext('3');
    p.page.amNext('4');
    assert.deepEqual(music.calls, ['setQueue', 'playLater']); // one at a time
    music.laters[0].resolve();
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'remove 1', 'playLater']);
    assert.equal(music.laters[1].song, '4');

    // The same when that song can't be queued.
    p.page.amNext('5');
    music.laters[1].reject(new Error('no'));
    await settle();
    assert.equal(music.laters[2].song, '5');
});

test('amLoad without a next song queues nothing', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    assert.deepEqual(music.calls, ['setQueue']);
});

test('Next to the queued song plays it from MusicKit\'s queue, without setQueue', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2', '3');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'change 1']);
    music.changes[0].resolve();
    await settle();
    // changeToMediaAtIndex() plays it already; no play() on top.
    assert.equal(music.played, 1);
    assert.deepEqual(p.tracks().map((t) => [t.load, t.id, t.title, t.duration_ms]),
                     [['1', '1', 'Song', 200000], ['2', '2', 'Song 2', 300000]]);
    // And the song after it is queued in turn, and played the same way.
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'change 1', 'playLater']);
    assert.equal(music.laters[1].song, '3');
    music.laters[1].resolve();
    await settle();
    next(p, '3', '3');
    await settle();
    assert.deepEqual(music.calls.at(-1), 'change 2');
});

test('Next to the queued song while paused leaves it paused at its start', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2', undefined, 'amPause');
    await settle();
    music.changes[0].resolve();
    await settle();
    assert.equal(music.paused, 1);
    assert.deepEqual(music.seeks, [0]);
    assert.equal(music.played, 1); // the first song's
    assert.equal(p.events().at(-1), 'am:state paused');
});

test('a seek asked for while the queued song starts is done once it has', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    p.page.amSeek(42);
    await settle();
    music.changes[0].resolve();
    await settle();
    assert.deepEqual(music.seeks, [42]);
});

test('a changeToMediaAtIndex() that fails falls back to setQueue', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    music.changes[0].reject(new Error('no'));
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'change 1', 'setQueue']);
    assert.equal(music.queues[1].song, '2');
    await load(music);
    assert.equal(music.played, 2);
    assert.deepEqual(p.tracks().map((t) => [t.load, t.id]), [['1', '1'], ['2', '2']]);
    assert.ok(!p.am().some((line) => line.startsWith('am:error')));
});

test('MusicKit moving past the queued song falls back to setQueue, which says why', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    music.changes[0].resolve(0); // skipped it, and stopped at the end of the queue
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'change 1', 'setQueue']);
    music.queues[1].reject({ errorCode: 'CONTENT_UNAVAILABLE', description: 'Not here.' });
    await settle();
    assert.equal(p.am().at(-1), 'am:error 2 not-playable CONTENT_UNAVAILABLE: Not here.');
});

test('a queued song MusicKit says it can\'t play is loaded with setQueue', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.items[1].isPlayable = false;
    next(p, '2', '2');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue']);
});

test('an amLoad of another song than the queued one loads it with setQueue', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '7', '2'); // Previous, or a song picked from the library
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue']);
    assert.equal(music.queues[1].song, '7');
});

test('a playLater() that fails is only logged, and Next loads with setQueue', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    music.laters[0].reject({ errorCode: 'NOT_FOUND', description: 'No song.' });
    await settle();
    assert.deepEqual(p.events(), ['am:ready']);
    assert.ok(p.logs().some((line) => line.includes('NOT_FOUND')));
    next(p, '2', '2');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue']);
});

test('a playLater() that answers after a newer amLoad isn\'t used', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    p.page.amLoad('5', '2');
    await settle();
    music.laters[0].resolve(); // song 2 queued, but the page has moved on
    await load(music);
    next(p, '2', '3');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue', 'setQueue']);
});

test('a sign-in change forgets the queued song, so it loads with the new sign-in', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    p.page.amSetUserToken('user-token');
    await settle();
    next(p, '2', '2');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue']);
});

test('amConfigure again forgets the queued song', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    const fresh = await configure(p, new FakeMusic()); // loads song 1 again on the new instance
    next(p, '2', '2');
    await load(fresh); // song 1's, which song 2 waits for
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.deepEqual(fresh.calls, ['setQueue', 'setQueue']);
});

test('a song that ends while the next is queued ends once, as MusicKit moves on to it', async () => {
    // Signed in, MusicKit plays the queued song by itself when one ends. The
    // daemon moves its own queue on at am:ended, then asks for that song.
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    music.state(S.ended);
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    music.state(S.playing);
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(p.events().filter((line) => line.startsWith('am:ended')), ['am:ended 1']);
    next(p, '2', '2');
    await settle();
    assert.deepEqual(music.calls.at(-1), 'change 1');
});

test('MusicKit moving on to the queued song without an end still ends the song', async () => {
    // A seamless (gapless) transition moves on without the ended state.
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(p.events(), ['am:ready', 'am:state playing', 'am:ended 1']);
    music.state(S.ended); // the end, late
    assert.deepEqual(p.events(), ['am:ready', 'am:state playing', 'am:ended 1']);
});

test('the same item changing again isn\'t an end', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.fire('nowPlayingItemDidChange', {});
    music.position = -1; // stopped: no item
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(p.events(), ['am:ready']);
});

test('a long run of Nexts starts MusicKit\'s queue over now and then', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('0', '1', '1');
    await load(music);
    let number = 1;
    while (music.items.length < 100) {
        music.laters.at(-1).resolve();
        await settle();
        const id = String(music.items.length - 1);
        next(p, id, String(++number), String(music.items.length));
        await settle();
        assert.equal(music.calls.at(-1), `change ${id}`);
        music.changes.at(-1).resolve();
        await settle();
    }
    // A queue of 100 songs gets no more; the next amLoad starts it over.
    assert.equal(music.calls.at(-1), `change 99`);
    next(p, '100', String(++number), '101');
    await settle();
    assert.equal(music.calls.at(-1), 'setQueue');
});

// MusicKit's stop() waits for the last song's start, so one start that never
// finishes hangs every later call too (#425). The page runs one of them at a
// time, and says so when one takes too long.

const kStuck = 15000; // kCallLimitSeconds

test('a load waits for the stop before it to finish', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.stopping = deferred();
    p.page.amStop();
    assert.equal(music.stopped, 1);
    p.page.amLoad('2', '2');
    await settle();
    assert.equal(music.queues.length, 1);
    music.stopping.resolve();
    await settle();
    assert.equal(music.queues.length, 2);
    await load(music);
    assert.equal(p.tracks().length, 0); // signed out: its length isn't known yet
    p.runTimers(2000);
    assert.equal(p.tracks().at(-1).load, '2');
    assert.equal(p.pending(kStuck), 0);
});

test('a stop that fails doesn\'t hold up the next load', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.stopping = deferred();
    p.page.amStop();
    p.page.amLoad('2', '2');
    music.stopping.reject(new Error('no'));
    await settle();
    assert.equal(music.queues.length, 2);
    assert.deepEqual(p.logs(), ['stop: no']);
});

test('loads take turns, and only the newest of those waiting runs', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    p.page.amLoad('2', '2');
    p.page.amLoad('3', '3');
    await settle();
    assert.deepEqual(music.queues.map((q) => q.song), ['1']);
    music.queues[0].resolve(queueOf());
    await settle();
    assert.deepEqual(music.queues.map((q) => q.song), ['1', '3']);
    await load(music);
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((track) => track.load), ['3']);
});

test('a setQueue() that never answers is a network error, once', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    p.runTimers(kStuck);
    const error = 'am:error 1 network MusicKit did not answer in 15 seconds';
    assert.deepEqual(p.events(), ['am:ready', error]);
    // Its answer after all is too late.
    await load(music);
    p.runTimers(2000);
    assert.deepEqual(p.tracks(), []);
    assert.equal(music.played, 0);
    assert.deepEqual(p.events(), ['am:ready', error]);
});

test('a changeToMediaAtIndex() that never answers is a network error', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2', '3');
    await settle();
    assert.equal(music.changes.length, 1);
    p.runTimers(kStuck);
    assert.equal(p.events().at(-1),
                 'am:error 2 network MusicKit did not answer in 15 seconds');
});

test('skipping on doesn\'t start the wait for a stuck call over', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    for (const id of ['2', '3', '4']) {
        next(p, id, id);
        await settle();
        assert.equal(p.pending(kStuck), 1); // still the first call's
    }
    p.runTimers(kStuck);
    assert.deepEqual(p.events(),
                     ['am:ready', 'am:error 4 network MusicKit did not answer in 15 seconds']);
    // Until the page is loaded again, another load is told at once.
    p.page.amLoad('5', '5');
    await settle();
    assert.equal(p.events().at(-1),
                 'am:error 5 network MusicKit did not answer in 15 seconds');
    assert.equal(music.queues.length, 1);
});

test('a stop that never finishes fails the next load, not the stopped song', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.stopping = deferred();
    p.page.amStop();
    await settle();
    p.runTimers(kStuck);
    assert.deepEqual(p.events(), ['am:ready']);
    p.page.amLoad('2', '2');
    await settle();
    assert.equal(p.events().at(-1),
                 'am:error 2 network MusicKit did not answer in 15 seconds');
});

test('a stuck call that finishes after all lets later loads through', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    p.runTimers(kStuck);
    music.queues[0].reject(new Error('gave up'));
    await settle();
    p.page.amLoad('2', '2');
    await load(music);
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((track) => track.load), ['2']);
    assert.equal(p.events().filter((line) => line.startsWith('am:error')).length, 1);
});

test('20 fast Nexts end on the last song, with one MusicKit call at a time', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true; // so am:track comes with the load
    p.page.amLoad('1', '1');
    await load(music);
    const played = music.played;
    let answered = music.queues.length;
    for (let id = 2; id <= 21; ++id) {
        next(p, String(id), String(id));
        await settle();
        assert.ok(music.queues.length - answered <= 1, 'one call at a time');
        // MusicKit answers slower than the presses come.
        if (id % 3 === 0) music.queues[answered++].resolve(queueOf());
    }
    await settle();
    while (answered < music.queues.length) {
        music.queues[answered++].resolve(queueOf());
        await settle();
    }
    assert.equal(music.queues.at(-1).song, '21');
    assert.deepEqual(p.tracks().map((track) => track.load), ['1', '21']);
    assert.equal(music.played, played + 1); // only the last song was played
    assert.ok(!p.events().some((line) => line.startsWith('am:error')));
});
