// Runs the player page's script with a fake MusicKit. Nothing answers or times out until a test
// says so, so every ordering is the test's choice.

'use strict';

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const test = require('node:test');
const vm = require('node:vm');

const html = execFileSync(process.argv[2], { encoding: 'utf8' });
const inline = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
assert.equal(inline.length, 2, 'the page has two inline scripts');
assert.ok(inline[0].index < html.indexOf('musickit.js'), 'the stand-in comes before MusicKit JS');
const storageScript = new vm.Script(inline[0][1], { filename: 'player_page.hpp (storage)' });
const script = new vm.Script(inline[1][1], { filename: 'player_page.hpp (kPlayerPage)' });
const appNameMatch = html.match(/const kAppName = '([^']*)';/);
assert.ok(appNameMatch, 'the page names the app in kAppName');
const appName = appNameMatch[1];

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

async function settle() {
    for (let i = 0; i < 5; ++i) await new Promise((done) => setImmediate(done));
}

class FakeMusic {
    constructor() {
        this.listeners = {};
        this.calls = [];
        this.queues = [];
        this.laters = [];
        this.changes = [];
        this.items = [];
        this.position = -1;
        this.unauthorizes = [];
        this.played = 0;
        this.paused = 0;
        this.stopped = 0;
        this.stopping = null;
        this.currentPlaybackTime = 0;
        this.seeks = [];
        this.seeking = null;
        this.isAuthorized = false;
        this.token = '';
        this.currentPlaybackDuration = 0;
        this.autoplays = false;
    }
    get musicUserToken() { return this.token; }
    set musicUserToken(token) {
        this.token = token;
        if (!token) this.isAuthorized = false;
    }
    addEventListener(name, listener) { (this.listeners[name] ??= []).push(listener); }
    fire(name, event) { for (const listener of this.listeners[name] ?? []) listener(event); }
    state(state) {
        this.playbackState = state;
        this.fire('playbackStateDidChange', { state });
    }
    get queue() {
        return {
            items: this.items,
            item: (index) => this.items[index],
            unplayedAutoplayItems: this.items.filter((item, i) => i > this.position && item.autoplay),
            remove: (index) => {
                this.calls.push(`remove ${index}`);
                assert.notEqual(index, this.position); // MusicKit refuses that
                this.items.splice(index, 1);
            },
        };
    }
    // Turning it off only takes out the songs it had added. An answer still on its way adds its songs
    // all the same.
    get autoplayEnabled() { return this.autoplays; }
    set autoplayEnabled(on) {
        this.autoplays = on;
        this.calls.push(`autoplay ${on ? 'on' : 'off'}`);
        const kept = this.items.filter((item, i) => i <= this.position || !item.autoplay);
        if (!on && kept.length !== this.items.length) this.changeItems(kept);
    }
    addSimilar(...songs) {
        this.changeItems([...this.items, ...songs.map((song) => ({
            ...(typeof song === 'object' ? song : itemOf(song)), autoplay: true,
        }))]);
    }
    changeItems(items) {
        this.items = items;
        this.fire('queueItemsDidChange', items);
    }
    get nowPlayingItem() { return this.items[this.position] ?? this.lastOfCleared; }
    get nowPlayingItemIndex() { return this.position; }
    setQueue({ song, startTime }) {
        this.calls.push('setQueue');
        const answer = deferred();
        this.queues.push({
            song, startTime, token: this.musicUserToken, resolve: answer.resolve, reject: answer.reject,
        });
        return answer.promise.then((queue) => {
            this.items = [...(queue?.items ?? [])];
            this.position = 0;
            return queue;
        });
    }
    playLater({ song }) {
        this.calls.push('playLater');
        const answer = deferred();
        this.laters.push({ song, resolve: answer.resolve, reject: answer.reject });
        return answer.promise.then(() => { this.changeItems([...this.items, itemOf(song)]); });
    }
    // The song that plays goes on, and stays the current one.
    clearQueue() {
        this.calls.push('clearQueue');
        this.lastOfCleared = this.nowPlayingItem;
        this.changeItems([]);
        this.position = -1;
        return Promise.resolve();
    }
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

const itemOf = (id) => ({
    id: String(id),
    isPlayable: true,
    attributes: { name: `Song ${id}`, artistName: 'Artist', albumName: 'Album', durationInMillis: 300000 },
});

const queueOf = () => ({
    items: [{
        attributes: {
            name: 'Song', artistName: 'Artist', albumName: 'Album', durationInMillis: 200000,
            artwork: { url: 'https://is1-ssl.mzstatic.com/image/{w}x{h}bb.jpg' },
        },
    }],
});

function openPage({ musicKitLoads = true, webView = false, eme = null } = {}) {
    const warmUp = [];
    const isWarmUp = (line) => String(line).startsWith('widevine warm-up');
    const lines = [];
    const messages = [];
    const timers = [];
    const elements = [];
    const loadedListeners = [];
    const configures = [];
    const asks = [];
    // The frames amStation() makes. Each has a MusicKit of its own once its script has loaded.
    const frames = [];
    const frame = () => {
        const made = { style: {}, configures: [], scripts: [], inPage: false };
        made.remove = () => { made.inPage = false; };
        made.contentWindow = {
            document: {
                createElement: () => ({}),
                head: { append: (added) => made.scripts.push(added) },
            },
        };
        made.loadMusicKit = () => {
            made.contentWindow.MusicKit = {
                configure: (options) => {
                    const answer = deferred();
                    made.configures.push({ options, resolve: answer.resolve, reject: answer.reject });
                    return answer.promise;
                },
            };
            made.scripts[0].onload();
        };
        return made;
    };
    let now = 0;
    let held = false;
    const context = {
        // Enough time passes between calls that MusicKit drops none, unless holdTime() stops it.
        performance: { now: () => (held ? now : now += 1000) },
        fetch: (url, options) => {
            const answer = deferred();
            asks.push({ url, options, resolve: answer.resolve, reject: answer.reject });
            return answer.promise;
        },
        atob,
        Event,
        AbortSignal: { timeout: (ms) => `aborts after ${ms} ms` },
        console: { log: (line) => (isWarmUp(line) ? warmUp : lines).push(String(line)) },
        document: {
            addEventListener: (name, listener) => {
                if (name === 'musickitloaded') loadedListeners.push(listener);
            },
            querySelectorAll: () => elements,
            querySelector: () => ({ src: 'https://js-cdn.music.apple.com/musickit.js' }),
            createElement: () => frame(),
            documentElement: { append: (added) => { added.inPage = true; frames.push(added); } },
        },
        setTimeout: (run, ms) => { timers.push({ run, ms, due: now + ms }); return timers.length; },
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
            configures.push({
                options,
                resolve: (music) => {
                    if (music) music.developerToken = options.developerToken;
                    answer.resolve(music);
                },
                reject: answer.reject,
            });
            return answer.promise;
        },
    };
    if (musicKitLoads) context.MusicKit = musicKit;
    vm.createContext(context);
    storageScript.runInContext(context);
    script.runInContext(context);
    return {
        page: context,
        asks,
        configures,
        elements,
        frames,
        messages,
        warmUp,
        holdTime() { held = true; },
        passTime(ms) { now += ms; },
        evaluate: (code) => vm.runInContext(code, context),
        loadMusicKit() {
            context.MusicKit = musicKit;
            for (const listener of loadedListeners.splice(0)) listener();
        },
        am: () => lines.filter((line) => line.startsWith('am:')),
        logs: () => lines.filter((line) => !line.startsWith('am:')),
        events: () => lines.filter((line) => line.startsWith('am:') &&
                                               !line.startsWith('am:track ')),
        tracks: () => lines.filter((line) => line.startsWith('am:track ')).map((line) => {
            const [, load, json] = line.match(/^am:track ([1-9][0-9]*) (\{.*\})$/) ?? [];
            assert.ok(load, `an am:track without its amLoad's number: ${line}`);
            return { load, ...JSON.parse(json) };
        }),
        pending: (ms) => timers.filter((t) => t.ms === ms && !t.done).length,
        runTimers(ms) {
            for (const timer of timers.filter((t) => t.ms === ms && !t.done)) {
                timer.done = true;
                timer.run();
            }
        },
        runDueTimers() {
            let ran = 0;
            for (const timer of timers.filter((t) => !t.done && t.due <= now)) {
                timer.done = true;
                timer.run();
                ++ran;
            }
            return ran;
        },
    };
}

// The browser's EME, for the Widevine warm-up (#390). Without `access` or `keys` it refuses that
// step.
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

async function configure(p, music = new FakeMusic()) {
    p.page.amConfigure('developer-token');
    await settle();
    p.configures.at(-1).resolve(music);
    await settle();
    return music;
}

async function load(music, queue = queueOf()) {
    await settle();
    music.queues.at(-1).resolve(queue);
    await settle();
    heard(music);
}

// Apple takes the developer token the page asks about.
async function takeToken(p) {
    await settle();
    p.asks.at(-1).resolve({ status: 200 });
    await settle();
}

// MusicKit's clock moves once the song is heard.
function heard(music) {
    music.currentPlaybackTime ||= 1;
    music.fire('playbackTimeDidChange', {});
}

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
    page.sessionStorage.setItem('s', 'x');
    assert.equal(page.localStorage.getItem('s'), null);
});

test('the stand-ins can\'t be swapped back for the browser\'s storage', () => {
    const { page } = storageWindow();
    const memory = page.localStorage;
    assert.throws(() => Object.defineProperty(page, 'localStorage', { value: {} }));
    assert.throws(() => { page.localStorage = {}; });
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
    music.state(S.completed);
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
    music.state(S.ended);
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
    music.queues[0].resolve(queueOf());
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
    music.fire('mediaPlaybackError', licence);
    await takeToken(p);
    p.page.amLoad('6', '4');
    await settle();
    music.fire('mediaPlaybackError', licence);
    assert.equal(p.events().length, 2);
    await load(music);
    music.fire('mediaPlaybackError', licence);
    await takeToken(p);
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
    // With a new token the next song waits for MusicKit, without the old error.
    p.page.amConfigure('new-developer-token');
    await settle();
    p.page.amLoad('9', '6');
    const music = new FakeMusic();
    p.configures[1].resolve(music);
    await settle();
    assert.equal(music.queues.length, 1);
    assert.deepEqual(p.am().slice(3), ['am:ready']);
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

test('a new token while MusicKit still signs out: only the new setup loads the song', async () => {
    const p = openPage();
    p.page.amConfigure('first');
    await settle();
    const old = new FakeMusic();
    old.isAuthorized = true; // no token from the daemon, so it's signed out first
    p.configures[0].resolve(old);
    await settle();
    p.page.amConfigure('second');
    p.page.amLoad('1', '1');
    await settle();
    old.unauthorizes[0].resolve();
    await settle();
    assert.deepEqual(p.am(), []);
    const music = new FakeMusic();
    p.configures[1].resolve(music);
    await settle();
    assert.deepEqual(p.am(), ['am:ready']);
    assert.equal(music.queues.length, 1);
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
    music.currentPlaybackDuration = 200; // until the preview's length arrives, the whole song's
    await load(music);
    assert.deepEqual(p.tracks(), []);
    p.runTimers(2000);
    assert.deepEqual(p.tracks().map((t) => [t.duration_ms, t.preview]), [[200000, true]]);
    music.currentPlaybackDuration = 30.5;
    music.fire('playbackDurationDidChange', {});
    music.fire('playbackDurationDidChange', {});
    assert.deepEqual(p.tracks().map((t) => [t.duration_ms, t.preview]),
                     [[200000, true], [30500, true]]);
});

test('a preview\'s second am:track names its own load, and a superseded one says no more', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.runTimers(2000);
    p.page.amLoad('1', '2');
    await settle();
    music.currentPlaybackDuration = 30.5;
    music.fire('playbackDurationDidChange', {});
    assert.deepEqual(p.tracks().map((t) => [t.load, t.duration_ms]), [['1', 200000]]);
    await load(music);
    assert.deepEqual(p.tracks().map((t) => [t.load, t.id, t.duration_ms]),
                     [['1', '1', 200000], ['2', '1', 30500]]);
});

test('the daemon hears that the song is buffering while MusicKit waits for more of it', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    for (const state of [S.loading, S.waiting, S.stalled, S.seeking]) {
        music.state(S.playing);
        music.state(state);
        assert.equal(p.events().at(-1), 'am:state buffering', `state ${state}`);
    }
});

test('a song MusicKit refuses to play is am:error with the reason', async () => {
    const p = openPage();
    const music = await configure(p);
    music.play = () => Promise.reject({ errorCode: 'CONTENT_UNAVAILABLE', description: 'Not here.' });
    p.page.amLoad('1', '1');
    await load(music);
    assert.deepEqual(p.events(),
                     ['am:ready', 'am:error 1 not-playable CONTENT_UNAVAILABLE: Not here.']);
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

// The daemon seeks by pausing, moving and playing (#534).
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

const elementAt = (currentTime, from, to) => ({
    readyState: 4, currentTime, duration: Infinity, buffered: loadedRanges([from, to]),
    dispatchEvent() {},
});

// All of the song has loaded, unless `elements` say otherwise.
async function playingThrough(...elements) {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.currentPlaybackTime = 40;
    music.played = 0;
    for (const element of elements) {
        element.buffered ??= loadedRanges([0, 200]);
        element.dispatchEvent ??= () => {};
    }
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
    element.currentTime = 200;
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
        p.page.amPlay();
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
    await settle();
    assert.equal(music.played, 1);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 1);
});

test('a song loaded during a seek doesn\'t wait for it (#534)', async () => {
    const { p, music } = await seekWhilePlaying(83.5);
    p.page.amLoad('2', '2');
    await load(music);
    assert.equal(music.played, 1);
    music.seeking.resolve();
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
    await refuseToken(p.asks[0], p);
    await settle();
    assert.deepEqual(p.events(), ['am:ready', 'am:error 1 token UNAUTHORIZED: Bad [token] token']);
});

test('in WebView2 the am: lines go out as messages, not console lines (#200)', async () => {
    const p = openPage({ webView: true });
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amLoad('1', '1');
    await load(music);
    music.state(S.playing);
    assert.deepEqual(p.am(), []);
    assert.equal(p.messages.length, 3);
    assert.deepEqual([p.messages[0], p.messages[2]], ['am:ready', 'am:state playing']);
    assert.ok(p.messages[1].startsWith('am:track '));
});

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

// Answers as Apple does when the developer token is refused: 401 from the address in Apple's
// guide to these tokens, and 200 from its cache for others, whoever asks (/v1/storefronts/us, say).
function answerRefused(ask) {
    ask.resolve({ status: ask.url === 'https://api.music.apple.com/v1/test' ? 401 : 200 });
}

// Apple refuses the token both times: the page only believes a second 401 (#406).
async function refuseToken(ask, p) {
    answerRefused(ask);
    await settle();
    p.runTimers(1000);
    await settle();
    answerRefused(p.asks.at(-1));
}

// What MusicKit's setQueue() fails with when Apple answers 401, with a JSON body and with an empty
// one. Neither says that it was a 401.
const refusedLoads = () => [
    new TypeError("Cannot read properties of undefined (reading 'id')"),
    { errorCode: 'REQUEST_ERROR', description: 'Unable to read body as JSON' },
];

async function failLoad(p, error) {
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    music.queues[0].reject(error);
    await settle();
    return music;
}

test('a load Apple refuses the developer token for is am:error token', async () => {
    for (const error of refusedLoads()) {
        const p = openPage();
        await failLoad(p, error);
        assert.deepEqual(p.events(), ['am:ready']); // until Apple has answered
        assert.equal(p.asks.length, 1);
        assert.equal(p.asks[0].options.headers.Authorization, 'Bearer developer-token');
        await refuseToken(p.asks[0], p);
        await settle();
        assert.equal(p.asks[0].options.cache, 'no-store');
        assert.equal(p.events().length, 2);
        assert.match(p.events()[1], /^am:error 1 token (REQUEST_ERROR|Cannot read)/);
    }
});

test('two errors for one load are one am:error and one question', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.fire('mediaPlaybackError', { errorCode: 'MEDIA_LICENSE', description: 'No' });
    music.fire('mediaPlaybackError', { errorCode: 'MEDIA_LICENSE', description: 'No' });
    await settle();
    assert.equal(p.asks.length, 1);
    await refuseToken(p.asks[0], p);
    await settle();
    assert.deepEqual(p.events(), ['am:ready', 'am:error 1 token MEDIA_LICENSE: No']);
});

test('after a refused developer token, a new one plays and is the one asked about', async () => {
    const p = openPage();
    const music = await failLoad(p, refusedLoads()[0]);
    await refuseToken(p.asks[0], p);
    await settle();
    p.page.amConfigure('new-developer-token');
    p.page.amLoad('1', '2');
    await settle();
    p.configures[1].resolve(music);
    await load(music);
    assert.equal(music.played, 1);
    music.fire('mediaPlaybackError', new Error('Something broke'));
    await settle();
    assert.equal(p.asks[2].options.headers.Authorization, 'Bearer new-developer-token');
    p.asks[2].resolve({ status: 200 });
    await settle();
    assert.equal(p.events().at(-1), 'am:error 2 other Something broke');
});

// What MusicKit reports when the licence's request gets no answer.
const kNoLicenceAnswer = { errorCode: 'MEDIA_SESSION',
                           message: 'MEDIA_KEY: TypeError: Failed to fetch' };

test('a licence or a part of the song that didn\'t arrive is a network error (#810)', async () => {
    const noPart = { errorCode: 'MEDIA_SESSION', message: 'loadSegmentError' };
    const answers = [
        [(ask) => ask.reject(new TypeError('Failed to fetch')), 'network'],
        [(ask) => ask.resolve({ status: 200 }), 'network'], // back by the time the page asks
        [refuseToken, 'token'], // a 401 without CORS headers fails to fetch too
    ];
    for (const error of [kNoLicenceAnswer, noPart]) {
        for (const [answer, kind] of answers) {
            const p = openPage();
            const music = await configure(p);
            p.page.amLoad('1', '1');
            await load(music);
            music.fire('mediaPlaybackError', error);
            await settle();
            await answer(p.asks[0], p);
            await settle();
            assert.equal(p.events().at(-1), `am:error 1 ${kind} MEDIA_SESSION: ${error.message}`);
        }
    }
});

test('any other failure is a network error only if Apple can\'t be reached (#810)', async () => {
    const refused = { errorCode: 'MEDIA_LICENSE', description: 'refused' };
    const errors = [[refused, 'license MEDIA_LICENSE: refused', 'network MEDIA_LICENSE: refused'],
                    [new Error('Something broke'), 'other Something broke',
                     'network Something broke']];
    for (const [error, reached, unreached] of errors) {
        for (const online of [true, false]) {
            const p = openPage();
            await failLoad(p, error);
            if (online) p.asks[0].resolve({ status: 200 }); else p.asks[0].reject(new Error('no'));
            await settle();
            assert.equal(p.events().at(-1), `am:error 1 ${online ? reached : unreached}`);
        }
    }
});

test('a load that fails with a good developer token keeps its own error', async () => {
    const answers = [
        (ask) => ask.resolve({ status: 200 }),
        (ask) => ask.resolve({ status: 403 }),
        (ask) => ask.resolve({ status: 404 }), // the address is gone
        (ask) => ask.resolve({ status: 500 }),
    ];
    for (const answer of answers) {
        const p = openPage();
        await failLoad(p, new Error('Something broke'));
        assert.equal(p.asks[0].options.signal, 'aborts after 5000 ms');
        answer(p.asks[0]);
        await settle();
        assert.deepEqual(p.events(), ['am:ready', 'am:error 1 other Something broke']);
    }
});

// MusicKit's codes that can be about either token.
const kRefusals = ['AUTHORIZATION_ERROR', 'TOKEN_EXPIRED', 'UNAUTHORIZED_ERROR', 'ACCESS_DENIED'];
const lastKind = (p) => p.events().at(-1).split(' ')[2];

test('a refused song is blamed on the sign-in only if Apple takes the developer token (#300, #828)',
     async () => {
    const cases = [
        ['user-token', (ask) => ask.resolve({ status: 200 }), 'sign-in'],
        ['user-token', refuseToken, 'token'],
        ['user-token', (ask) => ask.reject(new Error('The operation timed out.')), 'network'],
        ['user-token', (ask) => ask.resolve({ status: 429 }), 'too-many-requests'],
        ['user-token', (ask) => ask.resolve({ status: 500 }), 'other'],
        ['', (ask) => ask.resolve({ status: 200 }), 'other'],
        ['', refuseToken, 'token'],
    ];
    for (const errorCode of kRefusals) {
        for (const [signIn, answer, kind] of cases) {
            const p = openPage();
            p.page.amSetUserToken(signIn);
            const music = await failLoad(p, { errorCode, description: 'No' });
            assert.deepEqual(p.events(), ['am:ready']); // until Apple has answered
            await answer(p.asks[0], p);
            await settle();
            assert.deepEqual(p.events(), ['am:ready', `am:error 1 ${kind} ${errorCode}: No`]);
            assert.equal(p.asks.length, answer === refuseToken ? 2 : 1);
            assert.equal(music.musicUserToken, signIn);
            assert.ok(!music.calls.includes('unauthorize'));
        }
    }
});

test('a MusicKit configuration error isn\'t blamed on the sign-in', async () => {
    for (const error of [{ errorCode: 'CONFIGURATION_ERROR' }, { code: 'CONFIGURATION_ERROR' }]) {
        const p = openPage();
        p.page.amSetUserToken('user-token');
        await failLoad(p, { ...error, description: 'No' });
        assert.equal(lastKind(p), 'token');
        assert.deepEqual(p.asks, []);
    }
});

test('a sign-in that changed while Apple was asked isn\'t blamed for the one before (#300)',
     async () => {
    const changes = [
        (p) => p.page.amSetUserToken('token-2'),
        (p) => p.page.amSetUserToken(''),
        (p, music) => { // MusicKit renews it
            music.isAuthorized = true;
            music.musicUserToken = 'token-2';
            music.fire('userTokenDidChange');
        },
    ];
    for (const change of changes) {
        const p = openPage();
        p.page.amSetUserToken('token-1');
        const music = await failLoad(p, { errorCode: 'TOKEN_EXPIRED', description: 'No' });
        change(p, music);
        await takeToken(p);
        assert.equal(lastKind(p), 'other');
    }
});

test('after MusicKit drops the sign-in the next load has it again, not a preview (#300)', async () => {
    const cases = [
        ['AUTHORIZATION_ERROR', 200, 'sign-in'],
        ['AUTHORIZATION_ERROR', 401, 'token'],
        ['AUTHORIZATION_ERROR', 429, 'too-many-requests'],
        ['AUTHORIZATION_ERROR', 500, 'other'],
        ['NOT_FOUND', null, 'not-found'],
    ];
    for (const [errorCode, status, kind] of cases) {
        const p = openPage();
        p.page.amSetUserToken('user-token');
        const music = await configure(p);
        p.page.amLoad('1', '1');
        await settle();
        music.musicUserToken = ''; // as MusicKit does when Apple refuses a song
        music.queues[0].reject({ errorCode, description: 'No' });
        await settle();
        if (status === 401) await refuseToken(p.asks[0], p);
        else if (status) p.asks[0].resolve({ status });
        await settle();
        assert.equal(lastKind(p), kind);
        p.page.amLoad('1', '2');
        await settle();
        assert.equal(music.queues[1].token, 'user-token');
    }
});

test('a load that starts while Apple is still asked has the sign-in again too (#300)', async () => {
    const drops = [
        async (p, music) => { // the load fails
            p.page.amLoad('1', '1');
            await settle();
            music.musicUserToken = '';
            music.queues[0].reject({ errorCode: 'AUTHORIZATION_ERROR', description: 'No' });
        },
        async (p, music) => { // it goes silent
            p.page.amLoad('1', '1');
            await settle();
            music.musicUserToken = '';
            music.playbackState = S.stopped;
            music.queues[0].resolve(queueOf());
        },
    ];
    for (const drop of drops) {
        const p = openPage();
        p.page.amSetUserToken('user-token');
        const music = await configure(p);
        await drop(p, music);
        await settle();
        assert.equal(p.asks.length, 1); // and not answered
        p.page.amLoad('1', '2');
        await settle();
        assert.equal(music.queues[1].token, 'user-token');
        p.asks[0].resolve({ status: 200 });
        await settle();
        assert.deepEqual(p.events(), ['am:ready']);
    }
});

test('a paused song that MusicKit drops the sign-in for doesn\'t ask Apple anything (#300)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.page.amPause();
    music.musicUserToken = '';
    music.fire('userTokenDidChange');
    music.state(S.stopped);
    await settle();
    assert.deepEqual(p.asks, []);
});

test('a song that goes silent as MusicKit drops the sign-in is am:error sign-in (#767)', async () => {
    const drops = [
        async (p) => { // before play() has answered
            p.page.amLoad('1', '1');
            await settle();
        },
        async (p, music) => { // while it plays, as Apple refuses the next song
            music.playbackState = S.playing;
            p.page.amLoad('1', '1');
            await load(music);
        },
    ];
    for (const [i, start] of drops.entries()) {
        for (const [answer, kind] of [
            [(ask) => ask.resolve({ status: 200 }), 'sign-in'],
            [(ask) => ask.reject(new Error('The operation timed out.')), 'network'],
            [(ask) => ask.resolve({ status: 500 }), null],
        ]) {
            const p = openPage();
            p.page.amSetUserToken('user-token');
            const music = await configure(p);
            await start(p, music);
            music.musicUserToken = '';
            music.playbackState = S.stopped;
            if (i === 0) {
                music.queues[0].resolve(queueOf());
            } else {
                music.fire('userTokenDidChange');
            }
            await settle();
            for (const ask of p.asks) answer(ask);
            await settle();
            const errors = p.events().filter((line) => line.startsWith('am:error'));
            assert.deepEqual(errors, kind ?
                [`am:error 1 ${kind} NOT_STARTED: MusicKit did not start the song`] : []);
        }
    }
});

test('MusicKit dropping the sign-in is no error while the song plays, or after a sign-out', async () => {
    for (const signOut of [false, true]) {
        const p = openPage();
        p.page.amSetUserToken('user-token');
        const music = await configure(p);
        music.playbackState = S.playing;
        p.page.amLoad('1', '1');
        await load(music);
        if (signOut) {
            p.page.amSetUserToken('');
            await settle();
            music.playbackState = S.stopped;
        }
        music.musicUserToken = '';
        music.fire('userTokenDidChange');
        await settle();
        assert.equal(p.asks.length, signOut ? 0 : 1);
        for (const ask of p.asks) ask.resolve({ status: 200 });
        await settle();
        assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
    }
});

// A song whose details came from Apple's cache, which MusicKit then doesn't start: no error.
async function loadSilently(p) {
    const music = await configure(p);
    music.playbackState = S.none;
    p.page.amLoad('1', '1');
    await settle();
    music.queues[0].resolve(queueOf());
    await settle();
    assert.equal(music.played, 1);
    assert.equal(p.asks.length, 1);
    return music;
}

test('a song that silently doesn\'t start with a refused developer token is am:error token (#767)',
     async () => {
    for (const state of [S.none, S.stopped]) {
        const p = openPage();
        const music = await loadSilently(p);
        music.playbackState = state;
        await refuseToken(p.asks[0], p);
        await settle();
        assert.equal(p.events().at(-1),
                     'am:error 1 token NOT_STARTED: MusicKit did not start the song');
    }
});

test('a MusicKit that can\'t be set up keeps its own error', async () => {
    const p = openPage();
    p.page.amConfigure('developer-token');
    p.page.amLoad('1', '1');
    await settle();
    p.configures[0].reject(new Error('Something broke'));
    await settle();
    assert.deepEqual(p.asks, []);
    assert.deepEqual(p.events(), ['am:error 1 other Something broke']);
});

test('a song that silently doesn\'t start while Apple can\'t be reached is am:error network (#810)',
     async () => {
    const p = openPage();
    await loadSilently(p);
    p.asks[0].reject(new TypeError('Failed to fetch'));
    await settle();
    assert.equal(p.events().at(-1),
                 'am:error 1 network NOT_STARTED: MusicKit did not start the song');
});

test('a song that\'s silent for 15 seconds is am:error network (#810)', async () => {
    const silences = [
        [S.paused, async () => {}], // play() never gets anywhere
        [S.playing, async (music, p) => { // the connection goes later on
            music.state(S.playing);
            p.runTimers(15000);
            music.state(S.waiting);
        }],
    ];
    for (const [state, quiet] of silences) {
        const p = openPage();
        const music = await configure(p);
        music.playbackState = state;
        music.starting = deferred();
        p.page.amLoad('1', '1');
        await load(music);
        await quiet(music, p);
        p.runTimers(15000);
        await settle();
        assert.equal(p.events().at(-1), 'am:error 1 network no sound for 15 seconds');
    }
});

test('silence that\'s meant or over by then is no error (#810)', async () => {
    const changes = [
        (p, music) => music.state(S.playing),
        (p, music) => { p.page.amPause(); music.state(S.paused); },
        (p, music) => { p.page.amStop(); music.state(S.stopped); },
        (p, music) => music.state(S.ended),
        (p) => p.page.amLoad('2', '2'),
        (p) => p.page.amConfigure('new-developer-token'),
    ];
    for (const change of changes) {
        const p = openPage();
        const music = await configure(p);
        p.page.amLoad('1', '1');
        await load(music);
        music.state(S.waiting);
        change(p, music);
        p.runTimers(15000);
        await settle();
        assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
    }
});

test('a song loaded while stopped needs Apple\'s answer, not only the cache\'s (#810)', async () => {
    const cases = [
        [takeToken, 1, 'am:state stopped'],
        [(p) => p.asks[0].reject(new TypeError('Failed to fetch')), 0,
         'am:error 1 network no answer from Apple Music'],
        [(p) => refuseToken(p.asks[0], p), 0,
         'am:error 1 token Apple refused the developer token'],
        [(p) => p.asks[0].resolve({ status: 429 }), 0,
         'am:error 1 too-many-requests Apple Music said too many requests'],
    ];
    for (const [answer, tracks, last] of cases) {
        const p = openPage();
        const music = await configure(p);
        p.page.amLoad('1', '1');
        p.page.amStop();
        await load(music);
        assert.equal(p.tracks().length, 0);
        await answer(p);
        await settle();
        p.runTimers(2000);
        assert.equal(p.tracks().length, tracks);
        assert.equal(p.events().at(-1), last);
    }
});

test('a song that hasn\'t started yet is no error with a good developer token', async () => {
    const p = openPage();
    await loadSilently(p);
    await takeToken(p);
    assert.deepEqual(p.events(), ['am:ready']);
});

test('a song that starts, or is paused or replaced, while Apple is asked is no error', async () => {
    const changes = [
        (p, music) => music.state(S.playing),
        (p) => p.page.amPause(),
        (p) => p.page.amStop(),
        (p) => p.page.amLoad('2', '2'),
    ];
    for (const change of changes) {
        const p = openPage();
        change(p, await loadSilently(p));
        await refuseToken(p.asks[0], p);
        await settle();
        assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
    }
});

// Apple answers one of MusicKit's requests, which go through the page's fetch, with this status.
async function answerMusicKit(p, status) {
    const answer = p.page.fetch('https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/webPlayback');
    p.asks.pop().resolve({ status });
    assert.equal((await answer).status, status);
}

// What MusicKit fails with after a 429: for a song's details, with a JSON body and without, for
// webPlayback, for a licence, with a JSON body and without, and for the list of a song's parts.
const kLimitedErrors = [
    new TypeError("Cannot read properties of undefined (reading 'id')"),
    { errorCode: 'REQUEST_ERROR', description: 'Unable to read body as JSON' },
    { errorCode: 'UNSUPPORTED_ERROR', description: 'UNSUPPORTED_ERROR' },
    { errorCode: 'UNKNOWN_ERROR', description: 'MEDIA_LICENSE' },
    { errorCode: 'MEDIA_LICENSE', description: 'Error acquiring license' },
    { errorCode: 'NETWORK_ERROR', description: 'Could not fetch manifest' },
];

test('a load that fails after a 429 says so, whatever MusicKit says, and asks nothing (#825)',
     async () => {
    for (const error of kLimitedErrors) {
        const p = openPage();
        await configure(p);
        await answerMusicKit(p, 429);
        await failLoad(p, error);
        assert.equal(p.events().length, 3);
        assert.match(p.events()[2], /^am:error 1 too-many-requests /);
        assert.deepEqual(p.asks, []);
    }
});

test('an error long after a 429, or after another answer, keeps its own kind (#825)', async () => {
    for (const [status, wait] of [[429, 5000], [200, 0], [403, 0]]) {
        const p = openPage();
        const music = await configure(p);
        p.page.amLoad('1', '1');
        await settle();
        p.holdTime();
        await answerMusicKit(p, status);
        p.passTime(wait);
        music.queues[0].reject(kLimitedErrors[2]);
        await settle();
        assert.equal(p.events().at(-1),
                     'am:error 1 not-playable UNSUPPORTED_ERROR: UNSUPPORTED_ERROR');
    }
});

test('a 429 when the page asks about the developer token counts too (#825)', async () => {
    const p = openPage();
    await failLoad(p, new Error('Something broke'));
    p.asks[0].resolve({ status: 429 });
    await settle();
    assert.equal(p.events().at(-1), 'am:error 1 too-many-requests Something broke');
});

test('a 429 error emits too-many-requests, not network (#810, #825)', async () => {
    const noPart = { errorCode: 'MEDIA_SESSION', message: 'loadSegmentError' };
    for (const error of [kNoLicenceAnswer, noPart]) {
        const p = openPage();
        const music = await configure(p);
        p.page.amLoad('1', '1');
        await load(music);
        await answerMusicKit(p, 429);
        music.fire('mediaPlaybackError', error);
        await settle();
        assert.deepEqual(p.asks, []);
        assert.equal(p.events().at(-1),
                     `am:error 1 too-many-requests MEDIA_SESSION: ${error.message}`);
    }
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.fire('mediaPlaybackError', kNoLicenceAnswer);
    await settle();
    p.asks[0].resolve({ status: 429 });
    await settle();
    assert.equal(p.events().at(-1),
                 `am:error 1 too-many-requests MEDIA_SESSION: ${kNoLicenceAnswer.message}`);
});

test('a song that silently doesn\'t start after a 429 says so (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    music.playbackState = S.none;
    p.page.amLoad('1', '1');
    await settle();
    await answerMusicKit(p, 429);
    music.queues[0].resolve(queueOf());
    await settle();
    assert.deepEqual(p.events(), ['am:ready']); // it may still start
    p.runTimers(1000);
    await settle();
    assert.equal(p.events().at(-1),
                 'am:error 1 too-many-requests NOT_STARTED: MusicKit did not start the song');
    assert.deepEqual(p.asks, []);
});

test('a song that plays doesn\'t ask about the developer token', async () => {
    const p = openPage();
    const music = await configure(p);
    music.playbackState = S.playing;
    p.page.amLoad('1', '1');
    await load(music);
    assert.deepEqual(p.asks, []);
});

test('an answer about the developer token after the next amLoad is ignored', async () => {
    const p = openPage();
    await failLoad(p, refusedLoads()[0]);
    p.page.amLoad('2', '2');
    await settle();
    await refuseToken(p.asks[0], p);
    await settle();
    assert.deepEqual(p.events(), ['am:ready']);
});

// A developer token that runs out `seconds` from now. The claims' text makes base64url use - and _.
function tokenEnding(seconds) {
    const claims = { iss: '???>>>', exp: Math.floor(Date.now() / 1000) + seconds };
    return `e30.${Buffer.from(JSON.stringify(claims)).toString('base64url')}.c2ln`;
}

test('a 401 is asked about again after a second, and only a second one is believed (#406)',
     async () => {
    const seconds = [
        [(ask) => ask.resolve({ status: 200 }), 'sign-in'],
        [answerRefused, 'token'],
        [(ask) => ask.reject(new TypeError('Failed to fetch')), 'network'],
    ];
    for (const [second, kind] of seconds) {
        const p = openPage();
        p.page.amSetUserToken('user-token');
        await failLoad(p, { errorCode: 'UNAUTHORIZED_ERROR', description: 'No' });
        answerRefused(p.asks[0]);
        await settle();
        assert.equal(p.asks.length, 1); // not at once
        assert.deepEqual(p.events(), ['am:ready']);
        p.runTimers(1000);
        await settle();
        assert.equal(p.asks.length, 2);
        assert.equal(p.asks[1].url, p.asks[0].url);
        second(p.asks[1]);
        await settle();
        assert.equal(p.pending(1000), 0);
        assert.equal(p.asks.length, 2);
        assert.deepEqual(p.events(), ['am:ready', `am:error 1 ${kind} UNAUTHORIZED_ERROR: No`]);
    }
});

test('a developer token that has run out meanwhile isn\'t asked about again (#406)', async () => {
    const p = openPage();
    const music = await failLoad(p, new Error('Something broke'));
    answerRefused(p.asks[0]);
    await settle();
    music.developerToken = tokenEnding(-1);
    p.runTimers(1000);
    await settle();
    assert.equal(p.asks.length, 1);
    assert.equal(p.events().at(-1), 'am:error 1 token Something broke');
});

test('a new load, a stop or a new token during the wait to ask again wins (#406)', async () => {
    const changes = [
        (p) => p.page.amLoad('2', '2'),
        (p) => p.page.amStop(),
        (p) => p.page.amConfigure('new-developer-token'),
    ];
    for (const change of changes) {
        const p = openPage();
        await loadSilently(p);
        answerRefused(p.asks[0]);
        await settle();
        change(p);
        await settle();
        p.runTimers(1000);
        await settle();
        for (const ask of p.asks.slice(1)) answerRefused(ask);
        await settle();
        assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
    }
    // A new sign-in isn't blamed for what was refused with the one before.
    const p = openPage();
    p.page.amSetUserToken('token-1');
    await failLoad(p, { errorCode: 'UNAUTHORIZED_ERROR', description: 'No' });
    answerRefused(p.asks[0]);
    await settle();
    p.page.amSetUserToken('token-2');
    p.runTimers(1000);
    await takeToken(p);
    assert.equal(lastKind(p), 'other');
});

test('a song isn\'t loaded with a developer token that has run out', async () => {
    const p = openPage();
    const music = await configure(p);
    music.developerToken = tokenEnding(60);
    p.page.amLoad('1', '1', '2');
    await load(music);
    music.developerToken = tokenEnding(-1);
    p.page.amLoad('3', '2');
    await settle();
    assert.equal(music.queues.length, 1);
    assert.equal(music.stopped, 1); // the song before it
    assert.deepEqual(p.asks, []);
    assert.equal(p.events().at(-1),
                 'am:error 2 token TOKEN_EXPIRED: the developer token has run out');
});

test('a song MusicKit went on to by itself plays on after the developer token ran out', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    music.laters[0].resolve();
    await settle();
    music.developerToken = tokenEnding(-1);
    music.position = 1;
    music.playbackState = S.playing;
    music.fire('nowPlayingItemDidChange', {});
    p.page.amLoad('2', '2');
    await settle();
    assert.equal(music.stopped, 0);
    assert.deepEqual(p.events(), ['am:ready', 'am:ended 1']);
});

test('a song loaded before the developer token ran out doesn\'t start after it', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPause();
    p.page.amLoad('1', '1');
    await settle();
    music.queues[0].resolve(queueOf());
    await settle();
    music.developerToken = tokenEnding(-1);
    p.page.amPlay();
    await settle();
    assert.equal(music.played, 0);
    assert.equal(p.events().at(-1),
                 'am:error 1 token TOKEN_EXPIRED: the developer token has run out');
});

test('a song that has been heard plays on after the developer token ran out', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    const played = music.played;
    music.developerToken = tokenEnding(-1);
    p.page.amPause();
    await settle();
    p.page.amPlay();
    await settle();
    assert.equal(music.played, played + 1);
});

test('the next song isn\'t queued with a developer token that has run out', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await settle();
    music.queues[0].resolve(queueOf());
    await settle();
    music.developerToken = tokenEnding(-1);
    heard(music);
    await settle();
    assert.equal(music.laters.length, 0);
    assert.deepEqual(p.events(), ['am:ready']);
});

test('a queued song refused after the developer token ran out is am:error token', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    music.laters[0].resolve();
    await settle();
    music.developerToken = tokenEnding(-1);
    music.fire('mediaPlaybackError', { errorCode: 'MEDIA_LICENSE' });
    await settle();
    assert.equal(music.queues.length, 1);
    assert.equal(p.events().at(-1), 
                 'am:error 1 token TOKEN_EXPIRED: the developer token has run out');
});

test('a load that fails as the developer token runs out is am:error token', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await settle();
    music.developerToken = tokenEnding(-1);
    music.queues[0].reject(refusedLoads()[1]);
    await settle();
    assert.deepEqual(p.asks, []);
    assert.match(p.events()[1], /^am:error 1 token REQUEST_ERROR/);
});

test('only an error of no known kind asks about the developer token', async () => {
    const p = openPage();
    await failLoad(p, { errorCode: 'NOT_FOUND', description: 'No such song' });
    assert.deepEqual(p.asks, []);
    assert.deepEqual(p.events(), ['am:ready', 'am:error 1 not-found NOT_FOUND: No such song']);
});

test('the page starts Widevine as it loads, before any song or token', async () => {
    const eme = fakeEme();
    const p = openPage({ webView: true, eme, musicKitLoads: false });
    await settle();
    assert.deepEqual(eme.requests, [kMusicKitWidevine]);
    assert.equal(eme.created, 1);
    assert.equal(p.evaluate('warmKeys'), eme.keys);
    assert.deepEqual(p.warmUp, ['widevine warm-up: ready']);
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
    p.runTimers(15000);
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
    assert.equal(music.paused, 0);
    assert.equal(music.stopped, 0);
    await load(music);
    await takeToken(p);
    assert.equal(music.played, 0);
    assert.deepEqual(p.events(), ['am:ready', 'am:state stopped']);
    p.page.amPause();
    p.page.amStop();
    assert.equal(music.paused, 1);
    assert.equal(music.stopped, 1);
});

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

test('each token MusicKit renews is told once', async () => {
    const { p, music } = await signedIn();
    assert.deepEqual(tokenLines(p.am()), []);
    music.musicUserToken = 'token-2';
    music.fire('userTokenDidChange');
    music.fire('userTokenDidChange');
    music.state(S.playing);
    assert.deepEqual(tokenLines(p.am()), ['am:token token-2']);
    p.page.amSetUserToken('token-2');
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    assert.deepEqual(tokenLines(p.am()), ['am:token token-2']);
    music.musicUserToken = 'token-3';
    music.fire('userTokenDidChange');
    assert.deepEqual(tokenLines(p.am()), ['am:token token-2', 'am:token token-3']);
});

// The daemon keeps the renewed token and hands it straight back.
test('the renewed token coming back from the daemon keeps the next song ready', async () => {
    const { p, music } = await signedIn();
    await loadWithNext(p, music, '1', '1', '2');
    music.musicUserToken = 'token-2';
    music.fire('userTokenDidChange');
    p.page.amSetUserToken('token-2');
    next(p, '2', '2');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'change 1']);
});

test('a token the daemon gives again after MusicKit dropped it reaches MusicKit again', async () => {
    const { p, music } = await signedIn();
    music.musicUserToken = ''; // as MusicKit does when Apple refuses a song
    p.page.amSetUserToken('token-1');
    await settle();
    assert.equal(music.musicUserToken, 'token-1');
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
    music.isAuthorized = true;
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

test('a sign-out after a refused song made MusicKit forget the token still tells Apple (#767)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.musicUserToken = ''; // as MusicKit does when Apple refuses a song
    p.page.amSetUserToken('');
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    assert.equal(music.musicUserToken, 'user-token'); // without it, Apple isn't asked
    music.unauthorizes[0].resolve();
    await settle();
    assert.equal(music.musicUserToken, '');

    p.page.amSetUserToken('');
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']); // once is enough
});

test('a sign-out that fails doesn\'t leave the token it gave back in MusicKit (#767)', async () => {
    for (const fail of [
        (p, music) => music.unauthorizes[0].reject(new Error('Sign-out failed.')),
        (p) => p.runTimers(5000), // it never finishes
    ]) {
        const p = openPage();
        p.page.amSetUserToken('user-token');
        const music = await configure(p);
        music.musicUserToken = ''; // as MusicKit does when Apple refuses a song
        p.page.amSetUserToken('');
        await settle();
        assert.equal(music.musicUserToken, 'user-token');
        fail(p, music);
        await settle();
        assert.equal(music.musicUserToken, '');
    }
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
    assert.deepEqual(music.calls, []);
    assert.equal(music.musicUserToken, 'token-2');
});

test('a token change queued during a load: the load after it loads with that token', async () => {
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
    assert.equal(music.queues.length, 1);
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
    music.isAuthorized = true;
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
    Object.defineProperty(music, 'musicUserToken', { get: () => 'user-token', set: () => {} });
    p.page.amSetUserToken('');
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.deepEqual(p.logs(),
                     ['user token: Sign-out failed.', 'user token: MusicKit is still signed in']);
});

test('a sign-in after a failed sign-out still applies its token (#242)', async () => {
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
    music.isAuthorized = true;
    music.musicUserToken = 'kept-token';
    p.configures[0].resolve(music);
    await settle();
    assert.deepEqual(p.am(), []);
    p.runTimers(5000);
    await settle();
    assert.deepEqual(p.am(), ['am:ready']);
    assert.deepEqual(p.logs(), ['user token: unauthorize() did not finish in 5 seconds']);
    assert.equal(music.isAuthorized, false);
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
    music.unauthorizes[0].resolve();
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
    assert.equal(p.pending(5000), 0);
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
    music.unauthorizes[0].resolve();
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
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.equal(music.musicUserToken, 'token-2');
    assert.deepEqual(music.calls, ['unauthorize']);
});

test('a sign-out that keeps failing after 5 s isn\'t tried again and again (#243)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    music.isAuthorized = true;
    Object.defineProperty(music, 'musicUserToken', { get: () => 'user-token', set: () => {} });
    p.page.amSetUserToken('');
    await settle();
    p.runTimers(5000);
    await settle();
    music.unauthorizes[0].reject(new Error('Sign-out failed.'));
    await settle();
    assert.deepEqual(music.calls, ['unauthorize']);
    assert.equal(p.pending(5000), 0);
});

// Loads song `id` with `next` after it, the way the daemon does, answering setQueue() and then
// playLater().
async function loadWithNext(p, music, id, number, next) {
    p.page.amLoad(id, number, next);
    await load(music);
    assert.equal(music.laters.at(-1)?.song, next);
    music.laters.at(-1).resolve();
    await settle();
}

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
    assert.deepEqual(music.calls, ['setQueue']);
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

// A 200-second song with song 2 queued and its first part joined on, `left` seconds before its end.
// `start` is where the song begins on the element.
async function nearEnd(left, start = 0) {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    await loadWithNext(p, music, '1', '1', '2');
    const buffer = { currentTimestampOffset: start, currentItem: { id: '2' } };
    music._playbackController = { _mediaItemPlayback: { _currentPlayer: { _buffer: buffer } } };
    const element = {
        readyState: 4, duration: Infinity, buffered: loadedRanges([0, start + 210]),
        dispatchEvent() {},
    };
    p.elements.push(element);
    const at = (seconds) => {
        element.currentTime = start + 200 - seconds;
        music.currentPlaybackTime = Math.floor(200 - seconds);
        music.fire('playbackTimeDidChange', {});
    };
    music.state(S.playing);
    at(left);
    music.calls.length = 0;
    return { p, music, at };
}

test('MusicKit waiting at the end of a song ends it (#815)', async () => {
    for (const start of [0, 300]) {
        const { p, music, at } = await nearEnd(1, start);
        music.state(S.waiting); // a slow connection
        assert.deepEqual(endings(p), []);
        music.state(S.playing);
        at(-0.05);
        music.state(S.waiting);
        assert.deepEqual(endings(p), ['am:ended 1']);
    }
});

test('the queued song\'s amLoad starts it while MusicKit still waits at the end (#815)', async () => {
    for (const start of [0, 300]) {
        const { p, music, at } = await nearEnd(1, start);
        const played = music.played;
        at(-0.05);
        music.state(S.waiting);
        p.page.amLoad('2', '2'); // all the daemon sends after am:ended: it stays at Playing
        await settle();
        assert.deepEqual([music.position, music.playbackState], [0, S.waiting]); // still stuck
        assert.deepEqual(music.calls, ['change 1']);

        music.position = 1;
        music.fire('nowPlayingItemDidChange', {});
        music.changes[0].resolve();
        await settle();
        music.currentPlaybackTime = 0;
        music.state(S.playing);
        heard(music);
        await settle();
        assert.deepEqual(music.calls, ['change 1']);
        assert.equal(music.played, played); // changing to it plays it
        assert.equal(music.paused + music.stopped, 0);
        assert.deepEqual(p.tracks().map((t) => [t.load, t.id]), [['1', '1'], ['2', '2']]);
        assert.deepEqual(p.events().slice(-3), ['am:state buffering', 'am:ended 1', 'am:state playing']);
        assert.equal(endings(p).length, 1);
    }
});

test('MusicKit waiting at the end for the next song to load does not end it (#815)', async () => {
    for (const start of [0, 300]) {
        const { p, music, at } = await nearEnd(1, start);
        p.elements[0].buffered = loadedRanges([0, start + 200.05]);
        at(-0.05);
        music.state(S.waiting);
        assert.deepEqual(endings(p), []);
    }
});

test('MusicKit waiting at the end while paused or stopped does not end it (#815)', async () => {
    for (const cmd of ['amPause', 'amStop']) {
        const { p, music, at } = await nearEnd(1);
        at(-0.05);
        p.page[cmd]();
        music.state(S.waiting);
        assert.deepEqual(endings(p), []);
    }
});

// MusicKit's own check: it asks for the licence of the next song it knows, at the first move of its
// clock with less than 15 seconds left, and then never again.
function licences(music) {
    const player = music._playbackController._mediaItemPlayback._currentPlayer;
    const asked = [];
    player.next = '2';
    player.onTimeUpdate = function () {
        if (!this.next || 200 - music.currentPlaybackTime >= 15) return;
        if (!asked.includes(this.next)) asked.push(this.next); // it skips one it has asked for
    };
    return { player, asked };
}

test('a next song changed near the end gets its licence, whenever MusicKit knows it (#815)', async () => {
    const { p, music, at } = await nearEnd(12);
    const { player, asked } = licences(music);
    p.page.amNext('3');
    music.laters.at(-1).resolve();
    await settle();
    at(11); // MusicKit still knows only the old one
    assert.deepEqual(asked, ['2']);
    player.next = '3';
    at(10);
    at(9);
    assert.deepEqual(asked, ['2', '3']);
});

test('MusicKit is not asked about a licence without a next song in its queue (#815)', async () => {
    const { p, music, at } = await nearEnd(3.5);
    const { asked } = licences(music);
    p.page.amNext();
    at(3);
    assert.deepEqual(asked, []);
    p.page.amNext('3'); // on its way into the queue
    at(2);
    assert.deepEqual(asked, []);
});

test('MusicKit\'s licence check is only used near the end of a song that plays (#815)', async () => {
    const { p, music, at } = await nearEnd(30);
    let checks = 0;
    music._playbackController._mediaItemPlayback._currentPlayer.onTimeUpdate = () => { ++checks; };
    at(17);
    assert.equal(checks, 0);
    at(15);
    assert.equal(checks, 1);
    p.page.amPause();
    at(14);
    assert.equal(checks, 1);
    p.page.amPlay();
    p.page.amNext(); // the queued song stays for now, but isn't next
    at(13);
    assert.equal(checks, 1);
    p.page.amNext('2');
    at(12);
    assert.equal(checks, 2);
    p.page.amStop();
    at(11);
    assert.equal(checks, 2);
    await settle();
    p.page.amPlay(); // which doesn't load it again
    at(10);
    assert.equal(checks, 3);
});

test('a MusicKit whose licence check is gone or fails ends the song as before (#815)', async () => {
    let checks = 0;
    const broken = [
        [undefined, 0],
        [true, 0],
        [() => { ++checks; throw new TypeError('no event'); }, 1],
        [() => { ++checks; return Promise.reject(new Error('later')); }, 1],
    ];
    for (const [check, expected] of broken) {
        checks = 0;
        const { p, music, at } = await nearEnd(12);
        music._playbackController._mediaItemPlayback._currentPlayer.onTimeUpdate = check;
        for (const left of [11, 10, 1, -0.05]) {
            at(left);
            await settle();
        }
        music.state(S.waiting);
        assert.deepEqual(endings(p), ['am:ended 1']);
        assert.equal(checks, expected); // not again after it failed
    }
});

// `left` seconds before the end, song 3 takes the place of the queued song 2, and right after song 4
// that of song 3. MusicKit still has song 2 joined on.
async function changedTwice(left) {
    const near = await nearEnd(left);
    const { p, music } = near;
    p.page.amNext('3');
    music.laters.at(-1).resolve();
    await settle();
    assert.deepEqual(music.calls, ['remove 1', 'playLater']);
    music.calls.length = 0;
    p.page.amNext('4');
    const buffer = music._playbackController._mediaItemPlayback._currentPlayer._buffer;
    return { ...near, buffer };
}

test('a second change of the next song waits until MusicKit has loaded the first (#815)', async () => {
    const { p, music, at, buffer } = await changedTwice(12);
    assert.deepEqual(music.calls, []);
    buffer.currentItem.id = '3';
    p.elements[0].buffered = loadedRanges([0, 200]); // it has begun, and nothing has come yet
    at(11);
    assert.deepEqual(music.calls, []);
    p.elements[0].buffered = loadedRanges([0, 210]);
    at(10.9);
    assert.deepEqual(music.calls, ['remove 1', 'playLater']);
    assert.equal(music.laters.at(-1).song, '4');
    music.laters.at(-1).resolve();
    await settle();
    at(10);
    assert.deepEqual(music.items.map((i) => i.id).slice(1), ['4']);
    assert.equal(music.calls.length, 2);
});

test('a second change does not wait for a song that never loads, or near the end (#815)', async () => {
    const stuck = await changedTwice(12);
    for (const left of [11, 10, 9, 8]) stuck.at(left);
    assert.deepEqual(stuck.music.calls, ['remove 1', 'playLater']);

    const late = await changedTwice(3.9);
    assert.deepEqual(late.music.calls, ['remove 1', 'playLater']);
});

test('a second change back to the song MusicKit is loading changes nothing (#815)', async () => {
    const { p, music, at, buffer } = await changedTwice(12);
    p.page.amNext('3');
    buffer.currentItem.id = '3';
    for (const left of [11, 10, 9]) at(left);
    assert.deepEqual(music.calls, []);
});

test('a licence check that moves the clock is not started again inside itself (#815)', async () => {
    const { music, at } = await nearEnd(12);
    let checks = 0;
    music._playbackController._mediaItemPlayback._currentPlayer.onTimeUpdate = () => {
        ++checks;
        music.fire('playbackTimeDidChange', {});
    };
    at(11);
    at(10);
    assert.equal(checks, 2);
});

test('a removed next song is taken out with its audio 4 seconds before the end (#706)', async () => {
    for (const start of [0, 300]) {
        const { p, music, at } = await nearEnd(8, start);
        p.page.amNext();
        at(4.1);
        assert.deepEqual(music.calls, []);
        at(4);
        at(3.8);
        assert.deepEqual(music.calls, ['clearQueue']);
        assert.deepEqual(p.events().filter((line) => line.startsWith('am:ended')), []);
        music.state(S.ended);
        assert.equal(p.events().at(-1), 'am:ended 1');
    }
});

test('a next song that comes back before that was never taken out (#706)', async () => {
    const { p, music, at } = await nearEnd(8);
    p.page.amNext();
    p.page.amNext('2');
    at(3);
    assert.deepEqual(music.calls, []);
    p.page.amNext('3'); // another song: MusicKit takes the audio out itself
    assert.deepEqual(music.calls, ['remove 1', 'playLater']);
});

test('a next song removed in the last 4 seconds only leaves the queue (#706)', async () => {
    const { p, music, at } = await nearEnd(3.9);
    p.page.amNext();
    at(3.6);
    assert.deepEqual(music.calls, ['remove 1']);
});

test('a removed next song whose first part is still loading only leaves the queue (#706)', async () => {
    for (const start of [0, 300]) {
        const { p, music, at } = await nearEnd(8, start);
        p.elements[0].buffered = loadedRanges([0, start + 200.05]);
        p.page.amNext();
        at(3.9);
        assert.deepEqual(music.calls, ['remove 1']);
    }
});

test('a removed next song only leaves the queue while an older one is still joined on (#706)', async () => {
    const { p, music, at } = await nearEnd(8);
    p.page.amNext('3');
    music.laters.at(-1).resolve();
    await settle();
    p.page.amNext();
    at(3.9);
    assert.deepEqual(music.calls, ['remove 1', 'playLater', 'remove 1']);
});

test('nothing is queued behind a song once the queue was cleared, and the next one loads (#706)', async () => {
    const { p, music, at } = await nearEnd(8);
    p.page.amNext();
    at(3.9);
    p.page.amNext('2');
    at(3);
    assert.deepEqual(music.calls, ['clearQueue']);
    music.state(S.ended);
    p.page.amLoad('2', '2', '3');
    p.page.amPlay();
    await load(music);
    assert.deepEqual(music.calls, ['clearQueue', 'setQueue', 'playLater']);
});

test('Play after Stop, and a seek, load a song again whose queue was cleared (#706)', async () => {
    for (const press of [
        (page) => { page.amStop(); page.amPlay(); },
        (page) => page.amSeek(20),
    ]) {
        const { p, music, at } = await nearEnd(8);
        p.elements[0].buffered = loadedRanges([150, 210]);
        p.page.amNext();
        at(3.9);
        press(p.page);
        await settle();
        assert.deepEqual(music.calls, ['clearQueue', 'setQueue']);
    }
});

test('a seek to a loaded spot near the end still moves the element after clearQueue (#706)', async () => {
    const { p, music, at } = await nearEnd(8);
    const events = [];
    p.elements[0].dispatchEvent = (e) => events.push(e.type);
    p.page.amNext();
    at(3.9);
    p.page.amSeek(199.6);
    await settle();
    assert.deepEqual(music.calls, ['clearQueue']);
    assert.deepEqual(music.seeks, []);
    assert.equal(p.elements[0].currentTime, 199.6);
    assert.deepEqual(events, ['timeupdate']);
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
    assert.equal(music.played, 1);
    assert.deepEqual(p.tracks().map((t) => [t.load, t.id, t.title, t.duration_ms]),
                     [['1', '1', 'Song', 200000], ['2', '2', 'Song 2', 300000]]);
    heard(music);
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
    assert.equal(music.changes.length, 0);
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 0]);
    music.queues[1].resolve(queueOf());
    await settle();
    assert.deepEqual(music.seeks, []);
    assert.equal(music.played, 1);
    assert.equal(p.events().at(-1), 'am:state paused');
});

test('Pause right before a song change loads the next one paused at 0 without playing it (#711)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    p.page.amPause();
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    p.page.amStop();
    p.page.amLoad('2', '2', '3');
    // The daemon sends amPause() in the next task, so amLoad() runs while wanted is still 'stop'.
    await settle();
    assert.equal(music.changes.length, 0);
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 0]);
    p.page.amPause();
    music.queues[1].resolve(queueOf());
    await settle();
    assert.deepEqual(music.seeks, []);
    assert.equal(music.played, 1);
    assert.equal(p.events().at(-1), 'am:state paused');
    p.page.amPlay();
    assert.equal(music.played, 2);
});

test('Pause while changeToMediaAtIndex is running reloads from 0 instead of seeking (#711)', async () => {
    for (const resume of [false, true]) {
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', '2');
        p.page.amStop();
        p.page.amLoad('2', '2');
        await settle();
        assert.equal(music.changes.length, 1);
        p.page.amPause();
        if (resume) p.page.amPlay();
        music.changes[0].resolve();
        await settle();
        assert.equal(music.paused, 1);
        assert.deepEqual(music.seeks, []);
        assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                         [2, '2', 0]);
        music.queues[1].resolve(queueOf());
        await settle();
        assert.equal(music.played, resume ? 2 : 1);
        if (!resume) assert.equal(p.events().at(-1), 'am:state paused');
    }
});

test('Pause while a joined song\'s amLoad settles reloads from 0 instead of seeking (#711)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    p.page.amLoad('2', '2', '3');
    p.page.amPause();
    await settle();
    assert.equal(music.paused, 1);
    assert.deepEqual(music.seeks, []);
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 0]);
    music.queues[1].resolve(queueOf());
    await settle();
    assert.equal(music.played, 1);
    assert.equal(p.events().at(-1), 'am:state paused');
});

// Song 1 loaded from 0:40, while seekToTime() hasn't answered.
async function loadMidSeek() {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amSeek(40);
    p.page.amPause();
    await settle();
    music.seeking = deferred();
    music.queues[0].resolve(queueOf());
    await settle();
    assert.deepEqual(music.seeks, [40]);
    return { p, music };
}

test('Play while a load\'s seekToTime is still running waits for it, 5 seconds at most', async () => {
    for (const answers of [true, false]) {
        const { p, music } = await loadMidSeek();
        p.page.amPlay();
        assert.equal(music.played, 0);
        if (answers) music.seeking.resolve(); else p.runTimers(5000);
        await settle();
        assert.equal(music.played, 1);
    }
});

test('Pause while a load\'s seekToTime is still running leaves the song paused', async () => {
    const { p, music } = await loadMidSeek();
    p.page.amPlay();
    p.page.amPause();
    assert.equal(music.paused, 1);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 0);
    assert.equal(p.events().at(-1), 'am:state paused');
    p.page.amPlay();
    assert.equal(music.played, 1);
});

test('Stop while a load\'s seekToTime is still running loads the song from 0', async () => {
    const { p, music } = await loadMidSeek();
    p.page.amStop();
    assert.equal(music.stopped, 1);
    await settle();
    assert.deepEqual([music.queues.length, music.queues[1].startTime], [2, 0]);
    music.seeking.resolve();
    music.queues[1].resolve(queueOf());
    await settle();
    assert.deepEqual(music.seeks, [40]);
    assert.equal(music.played, 0);
    p.page.amPlay();
    assert.equal(music.played, 1);
});

test('a seek to the end while a load\'s seekToTime is still running ends the song', async () => {
    const { p, music } = await loadMidSeek();
    music.fire('playbackDurationDidChange', {});
    p.runTimers(2000); // am:track, with the length
    p.page.amSeek(200);
    p.page.amPlay();
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 0);
    assert.deepEqual(endings(p), ['am:ended 1']);
});

test('a seek while a load\'s seekToTime is still running loads the song from there', async () => {
    const { p, music } = await loadMidSeek();
    p.page.amSeek(90);
    p.page.amPlay();
    await settle();
    assert.equal(music.queues[1].startTime, 90);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 0);
    music.queues[1].resolve(queueOf());
    await settle();
    assert.deepEqual(music.seeks, [40, 90]);
    assert.equal(music.played, 1);
});

test('of a load\'s seek and a newer one, play waits for the newer', async () => {
    const { p, music } = await loadMidSeek();
    heard(music); // MusicKit's clock can move before seekToTime() answers
    const first = music.seeking;
    music.seeking = deferred();
    p.page.amSeek(90);
    p.page.amPlay();
    assert.deepEqual(music.seeks, [40, 90]);
    first.resolve();
    await settle();
    assert.equal(music.played, 0);
    music.seeking.resolve();
    await settle();
    assert.equal(music.played, 1);
});

test('Pause and Play, or Stop, before MusicKit changes to the queued song load it only once', async () => {
    for (const [presses, played] of [[['amPause', 'amPlay'], 2], [['amStop'], 1]]) {
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', '2');
        music.stopping = deferred();
        next(p, '2', '2');
        for (const press of presses) p.page[press]();
        music.stopping.resolve(); // the change waits for it
        await settle();
        assert.equal(music.changes.length, 0);
        assert.deepEqual([music.queues.length, music.queues[1].startTime], [2, 0]);
        music.queues[1].resolve(queueOf());
        await settle();
        assert.equal(music.played, played);
    }
});

test('a seek asked for while the queued song starts loads it again from there', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    p.page.amSeek(42);
    await settle();
    music.changes[0].resolve();
    await settle();
    assert.deepEqual(music.seeks, []); // MusicKit can go silent for good
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 42]);
});

test('a song skipped while MusicKit changes to it isn\'t loaded after all', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    next(p, '3', '3');
    music.changes[0].resolve();
    await load(music);
    assert.deepEqual(music.queues.map((queue) => queue.song), ['1', '3']);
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

test('a queued song that silently doesn\'t start with a refused token is am:error token (#767)',
     async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    music.playbackState = S.stopped;
    music.changes[0].resolve();
    await settle();
    await refuseToken(p.asks[0], p);
    await settle();
    assert.equal(p.events().at(-1), 'am:error 2 token NOT_STARTED: MusicKit did not start the song');
});

// A song that has been heard, with '2' queued behind it.
async function playWithNext(p) {
    const music = await configure(p);
    music.playbackState = S.playing;
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    assert.deepEqual(p.asks, []);
    return music;
}

const errors = (p) => p.events().filter((line) => line.startsWith('am:error'));

test('a playing song that MusicKit stops as Apple refuses the next is am:error token (#767)',
     async () => {
    for (const state of [S.none, S.stopped]) {
        const p = openPage();
        const music = await playWithNext(p);
        music.state(state);
        await settle();
        assert.deepEqual(errors(p), []); // not before Apple has answered
        assert.equal(p.asks.length, 1);
        await refuseToken(p.asks[0], p);
        await settle();
        assert.deepEqual(errors(p), ['am:error 1 token STOPPED: MusicKit stopped the song']);
    }
});

test('the song Next went to is am:error token too, when the one after it is refused (#767)',
     async () => {
    const p = openPage();
    const music = await playWithNext(p);
    next(p, '2', '2', '3');
    await settle();
    music.changes[0].resolve();
    await settle();
    heard(music);
    assert.equal(music.laters.at(-1).song, '3');
    music.state(S.stopped);
    await settle();
    await refuseToken(p.asks[0], p);
    await settle();
    assert.deepEqual(errors(p), ['am:error 2 token STOPPED: MusicKit stopped the song']);
});

test('a song MusicKit stops with a good developer token is no error', async () => {
    const p = openPage();
    const music = await playWithNext(p);
    music.state(S.stopped);
    await settle();
    p.asks[0].resolve({ status: 200 });
    await settle();
    music.state(S.playing);
    assert.deepEqual(p.events().slice(-2), ['am:state stopped', 'am:state playing']);
    assert.deepEqual(errors(p), []);
});

test('a song MusicKit stops while Apple can\'t be reached is am:error network (#810)', async () => {
    const p = openPage();
    const music = await playWithNext(p);
    music.state(S.stopped);
    await settle();
    p.asks[0].reject(new Error('offline'));
    await settle();
    assert.deepEqual(errors(p), ['am:error 1 network STOPPED: MusicKit stopped the song']);
});

test('a stop that is over, or that was asked for, by Apple\'s answer is no error', async () => {
    const changes = [
        (p, music) => music.state(S.playing),
        (p) => p.page.amPause(),
        (p) => p.page.amStop(),
        (p) => p.page.amLoad('3', '2'),
    ];
    for (const change of changes) {
        const p = openPage();
        const music = await playWithNext(p);
        music.state(S.stopped);
        await settle();
        change(p, music);
        await refuseToken(p.asks[0], p);
        await settle();
        assert.deepEqual(errors(p), []);
    }
});

test('Stop, Pause, Next and a song\'s end don\'t ask about the developer token', async () => {
    const presses = [
        (p) => p.page.amStop(),
        (p) => p.page.amPause(),
        (p) => next(p, '2', '2'),
        (p, music) => music.state(S.ended),
    ];
    for (const press of presses) {
        const p = openPage();
        const music = await playWithNext(p);
        press(p, music);
        music.state(S.stopped);
        music.state(S.none);
        await settle();
        assert.deepEqual(p.asks, []);
    }
});

test('quick presses on good songs, with MusicKit stopping in between, are never an error',
     async () => {
    const presses = [
        (p) => { p.page.amStop(); p.page.amPlay(); },
        (p) => { p.page.amPause(); p.page.amPlay(); },
        (p) => p.page.amSeek(30),
        (p) => next(p, '2', '2', '3'),
    ];
    for (const first of presses) {
        for (const second of presses) {
            const p = openPage();
            const music = await playWithNext(p);
            for (const press of [first, second]) {
                press(p);
                music.state(S.stopped);
                await settle();
                music.state(S.none);
                await settle();
            }
            for (const ask of p.asks) ask.resolve({ status: 200 });
            await settle();
            assert.deepEqual(errors(p), []);
        }
    }
});

test('MusicKit moving past the queued song falls back to setQueue, which says why', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    music.changes[0].resolve(0);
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
    next(p, '7', '2');
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue']);
    assert.equal(music.queues[1].song, '7');
});

const refused = { error: { errorCode: 'STREAM_UPSELL', description: 'More than one device.' } };

test('a playback error with the next song queued loads this one again, once', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.currentPlaybackTime = 53;
    p.elements.push({ readyState: 4, currentTime: 52.4 });
    music.fire('mediaPlaybackError', refused);
    music.fire('mediaPlaybackError', refused); // the same failure
    await load(music);
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'remove 1', 'setQueue']);
    assert.equal(music.queues[1].song, '1');
    assert.equal(music.queues[1].startTime, 52.4);
    assert.equal(music.played, 2);
    assert.deepEqual(p.events(), ['am:ready']);
    assert.ok(p.logs().some((line) => line.includes('with 2 queued: STREAM_UPSELL')));
    music.fire('mediaPlaybackError', refused); // now it's this song's own
    assert.deepEqual(p.events(), [
        'am:ready', 'am:error 1 not-playable STREAM_UPSELL: More than one device.',
    ]);
});

test('after such an error the next song loads with setQueue', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.fire('mediaPlaybackError', refused);
    await load(music);
    music.state(S.completed);
    p.page.amLoad('2', '2', '3');
    p.page.amPlay();
    await load(music);
    assert.equal(music.queues[2].song, '2');
    assert.equal(music.queues[2].startTime, 0);
    assert.equal(music.laters.at(-1).song, '3');
    assert.deepEqual(p.events(), ['am:ready', 'am:ended 1']);
});

test('such an error leaves a paused song paused, and a stopped one alone', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    p.page.amPause();
    music.fire('mediaPlaybackError', refused);
    await load(music);
    assert.equal(music.queues.length, 2);
    assert.equal(music.played, 1);
    p.page.amLoad('5', '2', '6');
    await load(music);
    music.laters.at(-1).resolve();
    await settle();
    p.page.amStop();
    music.fire('mediaPlaybackError', refused);
    await settle();
    assert.equal(music.queues.length, 3);
    assert.ok(!p.events().some((line) => line.startsWith('am:error')));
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

test('a 429 for the next song leaves the one that plays alone (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    await answerMusicKit(p, 429);
    music.laters[0].reject(kLimitedErrors[0]);
    await settle();
    assert.deepEqual(p.events(), ['am:ready']);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.equal(music.stopped, 0);
});

test('quick presses after a 429 for the next song don\'t stop the one that plays (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    music.state(S.playing);
    await answerMusicKit(p, 429);
    music.laters[0].reject(kLimitedErrors[0]);
    await settle();
    p.page.amStop();
    p.page.amPlay();
    music.state(S.stopped); // for a moment
    await settle();
    music.state(S.playing);
    p.runTimers(1000);
    await settle();
    assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
});

test('a song MusicKit stops after a 429, and leaves stopped, says so (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.state(S.playing);
    await answerMusicKit(p, 429);
    music.state(S.stopped);
    await settle();
    p.runTimers(1000);
    await settle();
    assert.equal(p.events().at(-1),
                 'am:error 1 too-many-requests STOPPED: MusicKit stopped the song');
});

test('after Stop, a 429 for the queued song\'s licence is no error (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    p.page.amStop();
    await answerMusicKit(p, 429);
    music.fire('mediaPlaybackError', { error: kLimitedErrors[4] });
    await settle();
    assert.equal(music.queues.length, 1);
    assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
});

test('a queued song MusicKit moves past after a 429 isn\'t tried with setQueue (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    await answerMusicKit(p, 429);
    music.changes[0].resolve(2);
    await settle();
    assert.equal(music.queues.length, 1);
    assert.match(p.events().at(-1), /^am:error 2 too-many-requests /);
});

test('a 429 for the queued song\'s licence doesn\'t load this one again (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    await answerMusicKit(p, 429);
    music.fire('mediaPlaybackError', { error: kLimitedErrors[4] });
    await settle();
    assert.equal(music.queues.length, 1);
    assert.match(p.events().at(-1), /^am:error 1 too-many-requests /);
});

test('a queued song that fails to start after a 429 isn\'t tried with setQueue (#825)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    await answerMusicKit(p, 429);
    music.changes[0].reject(kLimitedErrors[2]);
    await settle();
    assert.equal(music.queues.length, 1);
    assert.match(p.events().at(-1), /^am:error 2 too-many-requests /);
});

test('a playLater() that answers after a newer amLoad isn\'t used', async () => {
    for (const answer of ['resolve', 'reject']) {
        const p = openPage();
        const music = await configure(p);
        p.page.amLoad('1', '1', '2');
        await load(music);
        p.page.amLoad('5', '2');
        await load(music);
        p.page.amNext('6'); // queued at once: the old playLater() doesn't hold it up
        music.laters[0][answer](new Error('late'));
        await settle();
        p.page.amNext('7'); // one at a time: 6 is still on its way
        assert.deepEqual(music.laters.map((later) => later.song), ['2', '6'], answer);
        next(p, '2', '3');
        await settle();
        assert.deepEqual(music.calls, ['setQueue', 'playLater', 'setQueue', 'playLater', 'setQueue']);
    }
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
    const fresh = await configure(p, new FakeMusic());
    next(p, '2', '2');
    await load(fresh);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.deepEqual(fresh.calls, ['setQueue', 'setQueue']);
});

test('a song that ends while the next is queued ends once, as MusicKit moves on to it', async () => {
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

test('the next song waits in the page until this one is heard (#652)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await settle();
    music.queues[0].resolve(queueOf());
    await settle();
    music.fire('playbackTimeDidChange', {}); // still at 0
    assert.deepEqual(music.calls, ['setQueue']);
    p.page.amNext('3');
    assert.deepEqual(music.calls, ['setQueue']);
    heard(music);
    heard(music);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.equal(music.laters[0].song, '3');
});

// MusicKit goes on to the queued song by itself, `at` seconds into the element's clock.
async function goOn(p, music, id, number, after, at = 0) {
    ++music.position;
    music.currentPlaybackTime = 0;
    if (at) {
        music._playbackController = {
            _mediaItemPlayback: { _currentPlayer: { _buffer: { currentTimestampOffset: at } } },
        };
    }
    music.fire('nowPlayingItemDidChange', {});
    p.page.amLoad(id, number, after); // the daemon's answer to am:ended, without an amStop
    p.page.amPlay();
    await settle();
}

test('the song MusicKit went on to by itself isn\'t started again (#652)', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    await loadWithNext(p, music, '1', '1', '2');
    await goOn(p, music, '2', '2', '3');
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.equal(music.played, 1);
    assert.equal(music.paused + music.stopped, 0);
    assert.deepEqual(p.tracks().map((t) => [t.load, t.id]), [['1', '1'], ['2', '2']]);
    assert.deepEqual(p.events().filter((line) => line.startsWith('am:ended')), ['am:ended 1']);
    heard(music);
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'playLater']);
    music.laters[1].resolve();
    await settle();
    await goOn(p, music, '3', '3');
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'playLater']);
    assert.deepEqual(p.tracks().map((t) => t.id), ['1', '2', '3']);
});

test('after a skip, a song MusicKit goes on to by itself still isn\'t started again (#652)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    next(p, '2', '2', '3');
    await load(music);
    music.laters[0].resolve();
    await settle();
    await goOn(p, music, '3', '3');
    assert.deepEqual(music.calls, ['setQueue', 'setQueue', 'playLater']);
});

test('the same song twice in a row ends the first time (#652)', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    await loadWithNext(p, music, '1', '1', '1');
    music.items[0].id = '1'; // as MusicKit has it
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(p.events(), ['am:ready']);
    await goOn(p, music, '1', '2');
    music.fire('nowPlayingItemDidChange', {});
    heard(music);
    assert.deepEqual(p.events(), ['am:ready', 'am:ended 1']);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    assert.deepEqual(p.tracks().map((t) => t.load), ['1', '2']);
});

test('a song MusicKit went on to but doesn\'t play is started again (#652)', async () => {
    for (const state of [S.none, S.paused, S.stopped, S.ended, S.completed]) {
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', '2');
        music.state(S.playing);
        music.position = 1;
        music.fire('nowPlayingItemDidChange', {});
        music.playbackState = state;
        p.page.amLoad('2', '2');
        p.page.amPlay();
        await settle();
        assert.equal(music.calls.at(-1), 'change 1', `state ${state}`);
    }
});

test('a song MusicKit went on to is left alone while it loads (#652)', async () => {
    for (const state of [S.playing, S.loading, S.waiting, S.stalled]) {
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', '2');
        music.state(state);
        await goOn(p, music, '2', '2');
        assert.deepEqual(music.calls, ['setQueue', 'playLater'], `state ${state}`);
        assert.equal(music.played, 1);
    }
});

test('a song that failed right after MusicKit went on to it is started again (#652)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    music.fire('mediaPlaybackError', refused);
    p.page.amLoad('2', '2');
    p.page.amPlay();
    await settle();
    assert.equal(music.calls.at(-1), 'change 1');
});

test('after Stop and Play, the song MusicKit goes on to by itself isn\'t started again (#904)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.state(S.playing);
    p.page.amStop();
    await settle();
    p.page.amPlay();
    await settle();
    music.state(S.playing);
    music.calls.length = 0;
    const played = music.played;
    await goOn(p, music, '2', '2');
    assert.deepEqual(music.calls, []);
    assert.equal(music.played, played);
});

test('after Stop and Play while the song loads, the next one isn\'t started again either (#904)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await settle();
    p.page.amStop();
    p.page.amPlay();
    await load(music);
    music.laters.at(-1).resolve();
    await settle();
    music.state(S.playing);
    music.calls.length = 0;
    await goOn(p, music, '2', '2');
    assert.deepEqual(music.calls, []);
});

test('a song stopped and played again after MusicKit went on to it is started again (#904)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    p.page.amStop();
    p.page.amPlay();
    p.page.amLoad('2', '2');
    p.page.amPlay();
    await settle();
    assert.equal(music.calls.at(-1), 'change 1');
});

test('a song stopped after MusicKit went on to it is started again (#652)', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.position = 1;
    music.fire('nowPlayingItemDidChange', {});
    next(p, '2', '2');
    await settle();
    assert.deepEqual(music.calls.at(-1), 'change 1');
});

// The element lasts as long as has loaded once MusicKit had a song's last part with nothing queued.
for (const duration of [Infinity, 139]) test(`a seek in a joined song counts from where it starts on the element, ${duration} s long (#652)`, async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    await loadWithNext(p, music, '1', '1', '2');
    p.elements.push({ ...elementAt(66.6, 0, 139), duration });
    await goOn(p, music, '2', '2', undefined, 66.6);
    p.page.amSeek(30);
    assert.equal(p.elements[0].currentTime, 96.6);
    p.page.amSeek(0);
    assert.equal(p.elements[0].currentTime, 66.6);
    assert.deepEqual(music.seeks, []);
    assert.equal(music.queues.length, 1);

    // Past what has loaded, MusicKit would throw it all away: load it again there.
    p.page.amSeek(100);
    await settle();
    assert.equal(p.elements[0].currentTime, 66.6);
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 100]);
});

test('a seek to where the song hasn\'t loaded loads it again with the next one queued (#652)', async () => {
    for (const after of ['2', '1']) { // also the same song again, as on repeat
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', after);
        p.elements.push(elementAt(1, 0, 50));
        p.page.amSeek(20);
        assert.equal(p.elements[0].currentTime, 20);
        assert.equal(music.queues.length, 1);
        p.page.amSeek(120);
        await settle();
        assert.equal(music.queues[1].startTime, 120);
        assert.deepEqual(music.changes, []); // the queued copy would start at 0
        music.currentPlaybackTime = 0;
        await load(music);
        assert.equal(music.played, 2);
        assert.equal(music.laters.at(-1).song, after);
        assert.equal(music.laters.length, 2);
    }
});

test('a seek before the song has played goes along with its load', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPause();
    p.page.amLoad('1', '1');
    await settle();
    assert.equal(music.queues[0].startTime, 0);
    p.page.amSeek(83.5); // while it loads
    music.queues[0].resolve(queueOf());
    await settle();
    assert.equal(music.queues[1].startTime, 83.5);
    music.queues[1].resolve(queueOf());
    await settle();
    assert.equal(music.queues.length, 2);
    p.page.amSeek(20); // paused, still not played
    await settle();
    assert.equal(music.queues[2].startTime, 20);
    assert.equal(music.played, 0);
});

test('a seek while MusicKit still starts the song leaves the audio element to it', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    p.elements.push(elementAt(1, 0, 50));
    p.page.amSeek(120); // loads it again there
    await settle();
    music.currentPlaybackTime = 0;
    music.queues[1].resolve(queueOf());
    await settle();
    p.elements[0].currentTime = 0;
    p.elements[0].duration = 50; // as after a stop, so any later spot looks like its end
    for (const to of [20, 90]) {
        p.page.amSeek(to);
        await settle();
        assert.equal(p.elements[0].currentTime, 0);
        assert.equal(music.queues.at(-1).startTime, to);
        music.queues.at(-1).resolve(queueOf());
        await settle();
    }
    heard(music);
    p.page.amSeek(30);
    assert.equal(p.elements[0].currentTime, 30);
    assert.equal(music.queues.length, 4);
});

test('Stop before a seek\'s new load is heard, then Play, starts the song from 0', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPlay();
    await loadWithNext(p, music, '1', '1', '2');
    p.elements.push(elementAt(1, 0, 50));
    p.page.amSeek(120); // loads it again there
    await settle();
    music.queues[1].resolve(queueOf());
    await settle();
    const played = music.played;
    p.page.amStop();
    p.page.amPlay();
    await settle();
    assert.equal(music.played, played); // MusicKit would forget it
    assert.deepEqual([music.queues.length, music.queues[2].song, music.queues[2].startTime],
                     [3, '1', 0]);
    music.queues[2].resolve(queueOf());
    await settle();
    assert.equal(music.played, played + 1);
    heard(music);
    p.page.amStop(); // heard, so MusicKit has let go of the spot
    await settle();
    assert.equal(music.queues.length, 3);
});

test('that Stop\'s load waits for the start under way, which stop() doesn\'t end', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPlay();
    await loadWithNext(p, music, '1', '1', '2');
    p.elements.push(elementAt(1, 0, 50));
    const start = deferred();
    music.play = () => start.promise;
    p.page.amSeek(120);
    await settle();
    music.queues[1].resolve(queueOf());
    await settle();
    p.page.amStop();
    await settle();
    assert.equal(music.queues.length, 2);
    start.resolve();
    await settle();
    assert.equal(music.queues[2].startTime, 0);
});

test('a seek to the song\'s end while it loads again ends it once it has loaded', async () => {
    const p = openPage();
    const music = await configure(p);
    music.isAuthorized = true;
    p.page.amPlay();
    await loadWithNext(p, music, '1', '1', '2');
    assert.deepEqual(p.tracks().map((t) => t.duration_ms), [200000]);
    const played = music.played;
    p.elements.push(elementAt(1, 0, 50));
    p.page.amSeek(120); // loads it again there
    await settle();
    p.page.amSeek(130); // and there, once that has loaded
    p.page.amSeek(200);
    music.queues[1].resolve(queueOf());
    await settle();
    assert.deepEqual(endings(p), ['am:ended 1']);
    assert.equal(music.queues.length, 2); // no load for the 130 it left again
    assert.deepEqual(music.seeks, []);
    assert.equal(music.played, played);
});

// Plays song 1 and seeks where it has to load again, up to MusicKit's answer to that.
async function seekWithNewLoad(p, music) {
    p.page.amPlay();
    await loadWithNext(p, music, '1', '1', '2');
    p.elements.push(elementAt(1, 0, 50));
    p.page.amSeek(120);
    await settle();
    music.queues[1].resolve(queueOf());
    await settle();
}

test('a stop() that fails still leaves the start under way to finish before the load', async () => {
    const p = openPage();
    const music = await configure(p);
    const start = deferred();
    const play = music.play.bind(music);
    music.play = () => (music.queues.length > 1 ? start.promise : play());
    await seekWithNewLoad(p, music);
    music.stop = () => Promise.reject(new Error('no stop'));
    p.page.amStop();
    await settle();
    assert.ok(p.logs().includes('stop: no stop'));
    assert.equal(music.queues.length, 2);
    start.reject(new Error('interrupted'));
    await settle();
    assert.equal(music.queues.length, 3);
    assert.deepEqual(p.am().filter((line) => line.startsWith('am:error')), []);
});

test('Stop doesn\'t wait for the start of a song before it', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPlay();
    await loadWithNext(p, music, '1', '1', '2');
    const start = deferred(); // song 1's, which never comes
    music.play = () => start.promise;
    p.page.amPause();
    p.page.amPlay();
    p.page.amPause();
    p.page.amLoad('3', '2');
    p.page.amSeek(20);
    await settle();
    p.runTimers(5000); // the seek has waited for it long enough
    await settle();
    music.queues.at(-1).resolve(queueOf());
    await settle();
    const { length } = music.queues;
    p.page.amStop(); // song 3 hasn't been started
    await settle();
    assert.equal(music.queues.length, length + 1);
    assert.deepEqual([music.queues.at(-1).song, music.queues.at(-1).startTime], ['3', 0]);
});

test('a load that Stop began fails quietly, and Play tries again', async () => {
    const errors = (p) => p.am().filter((line) => line.startsWith('am:error'));
    const p = openPage();
    const music = await configure(p);
    await seekWithNewLoad(p, music);
    p.page.amStop();
    await settle();
    assert.equal(music.queues.length, 3);
    music.queues[2].reject({ errorCode: 'NETWORK_ERROR', message: 'offline' });
    await settle();
    assert.deepEqual(errors(p), []);
    p.page.amPlay();
    await settle();
    assert.equal(music.queues.length, 4);
    assert.equal(music.queues[3].startTime, 0);
    music.queues[3].reject({ errorCode: 'NETWORK_ERROR', message: 'offline' });
    await settle();
    assert.deepEqual(errors(p), ['am:error 1 network NETWORK_ERROR: offline']);
});

test('a load that Stop began says why it failed once Play came', async () => {
    const p = openPage();
    const music = await configure(p);
    await seekWithNewLoad(p, music);
    p.page.amStop();
    await settle();
    p.page.amPlay();
    music.queues[2].reject({ errorCode: 'NETWORK_ERROR', message: 'offline' });
    await settle();
    assert.equal(p.am().at(-1), 'am:error 1 network NETWORK_ERROR: offline');
    assert.equal(music.queues.length, 3);
});

test('a song left before it played from a seek\'s spot starts at its beginning later', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPause();
    p.page.amLoad('1', '1', '2');
    await settle();
    music.queues[0].resolve(queueOf());
    await settle();
    p.page.amSeek(100);
    await settle();
    music.queues[1].resolve(queueOf());
    await settle();
    assert.equal(music.queues[1].startTime, 100);

    // MusicKit would start it at 100 from its queue too, so it isn't put there.
    p.page.amLoad('2', '2', '1');
    p.page.amPlay();
    await load(music);
    await settle();
    assert.equal(music.laters.length, 0);

    p.page.amLoad('1', '3', '2');
    await load(music);
    assert.equal(music.queues[3].startTime, 0);
    // That took the old spot's place, so from now on it can be queued again.
    p.page.amLoad('2', '4', '1');
    await load(music);
    assert.equal(music.laters.at(-1).song, '1');
});

test('a seek in a stopped song loads it again from there (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    heard(music);
    p.page.amStop();
    music.state(S.stopped);
    p.page.amPause();
    p.page.amSeek(33);
    await settle();
    assert.equal(music.queues.length, 2);
    assert.equal(music.queues[1].startTime, 33);
    assert.deepEqual(music.seeks, []);
    p.page.amPlay();
    const played = music.played;
    await load(music);
    assert.equal(music.played, played + 1);

    const seeks = music.seeks.length;
    // Once it's heard again, a seek needs no new load.
    music.state(S.playing);
    heard(music);
    p.page.amSeek(40);
    await settle();
    assert.equal(music.queues.length, 2);
    assert.deepEqual(music.seeks.slice(seeks), [40]);
});

test('a seek right after Play in a stopped song loads it again too (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    heard(music);
    p.page.amStop();
    p.page.amPlay();
    p.page.amSeek(33);
    await settle();
    assert.equal(music.queues.at(-1).startTime, 33);

    // Without a seek, it plays on as it was once it's heard.
    await load(music);
    heard(music);
    p.page.amStop();
    p.page.amPlay();
    await settle(); // stop() answers
    music.state(S.playing);
    heard(music);
    const queues = music.queues.length;
    p.page.amSeek(40);
    await settle();
    assert.equal(music.queues.length, queues);
});

test('a stopped song\'s audio element isn\'t moved, though it has loaded that spot (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    heard(music);
    p.elements.push(elementAt(1, 0, 50));
    p.page.amSeek(20);
    assert.equal(p.elements[0].currentTime, 20);
    p.page.amStop();
    music.state(S.stopped);
    p.page.amSeek(33);
    await settle();
    assert.equal(p.elements[0].currentTime, 20);
    assert.deepEqual([music.queues.length, music.queues[1].startTime], [2, 33]);
});

test('a time change while stop() is under way doesn\'t count as the song playing again (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.state(S.playing);
    heard(music);
    music.stopping = deferred();
    p.page.amStop();
    p.page.amPlay();
    heard(music); // MusicKit still says it plays
    p.page.amSeek(33);
    music.stopping.resolve();
    await settle();
    assert.deepEqual([music.queues.length, music.queues.at(-1).startTime], [2, 33]);
});

// As load(), but MusicKit hasn't started it yet.
async function loadUnheard(music) {
    await settle();
    music.queues.at(-1).resolve(queueOf());
    await settle();
}

// MusicKit goes on with a play() it hadn't begun, and starts what setQueue() loads then from 0.
test('a seek while play() is under way loads the song again only after it (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    const playing = deferred();
    music.play = () => { ++music.played; return playing.promise; };
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    assert.equal(music.played, 1);
    p.page.amSeek(30);
    p.page.amPause();
    p.page.amPlay();
    await settle();
    assert.equal(music.queues.length, 1);
    p.page.amSeek(33);
    playing.resolve();
    await settle();
    assert.deepEqual([music.queues.length, music.queues[1].startTime], [2, 33]);
    await loadUnheard(music);
    assert.equal(music.queues.length, 2);
    assert.equal(music.played, 2);
});

test('a play() MusicKit never answers holds a seek back for 5 seconds at most (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    music.play = () => deferred().promise;
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    p.page.amSeek(30);
    await settle();
    assert.equal(music.queues.length, 1);
    p.runTimers(5000);
    await settle();
    assert.deepEqual([music.queues.length, music.queues[1].startTime], [2, 30]);

    p.page.amPause();
    await loadUnheard(music);
    p.page.amSeek(40); // waited for once
    await settle();
    assert.deepEqual([music.queues.length, music.queues[2].startTime], [3, 40]);
});

test('a seek that comes while the next song waits for its turn waits for play() too (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    const playing = deferred();
    music.play = () => playing.promise;
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    p.page.amLoad('2', '2');
    await settle();
    p.page.amLoad('3', '3'); // behind 2, which MusicKit still loads
    await settle();
    p.page.amSeek(30);
    await loadUnheard(music);
    const spots = () => music.queues.map((queue) => [queue.song, queue.startTime]);
    assert.deepEqual(spots(), [['1', 0], ['2', 0]]); // 3 isn't loaded from 0 first
    playing.resolve();
    await settle();
    assert.deepEqual(spots().at(-1), ['3', 30]);
});

test('a seek to 0 while play() is under way loads the song again once (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    const playing = deferred();
    music.play = () => playing.promise;
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    p.page.amLoad('2', '2');
    p.page.amSeek(0);
    for (let i = 0; i < 5; ++i) await settle();
    assert.equal(music.queues.length, 1);
    playing.resolve();
    await settle();
    await loadUnheard(music);
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 0]);
});

test('seeks in two loads share the 5 seconds that play() gets (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    music.play = () => deferred().promise;
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    const before = p.pending(5000);
    p.page.amSeek(30);
    await settle();
    p.page.amLoad('2', '2');
    p.page.amSeek(40);
    await settle();
    assert.equal(p.pending(5000), before + 1);
    p.runTimers(5000);
    await settle();
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 40]);
});

test('Stop while a seek waits for play() stops MusicKit at once (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    const playing = deferred();
    music.play = () => playing.promise;
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    p.page.amSeek(30);
    await settle();
    const { stopped } = music;
    p.page.amStop();
    await settle();
    assert.equal(music.stopped, stopped + 1);
    assert.equal(music.queues.length, 1); // that play() would go on past it
    playing.resolve();
    await settle();
    assert.deepEqual([music.queues.length, music.queues[1].startTime], [2, 0]);
    await loadUnheard(music);
    assert.equal(music.queues.length, 2);
    assert.equal(p.events().at(-1), 'am:state stopped');
});

test('Next after a seek while play() is under way starts the next song at 0 (#799)', async () => {
    const p = openPage();
    const music = await configure(p);
    const playing = deferred();
    music.play = () => playing.promise;
    p.page.amLoad('1', '1');
    await loadUnheard(music);
    p.page.amSeek(30);
    await settle();
    p.page.amStop();
    p.page.amLoad('2', '2');
    p.page.amPlay();
    await settle(); // it doesn't wait for that play()
    assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                     [2, '2', 0]);
    playing.resolve();
    await settle();
    assert.equal(music.queues.length, 2);
});

test('a pause MusicKit ignored while the song was starting comes again (#798)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.page.amPause();
    assert.equal(music.paused, 1);
    music.state(S.playing);
    assert.equal(music.paused, 2);
    music.state(S.paused);
    assert.equal(music.paused, 2);

    p.page.amPlay();
    music.state(S.playing);
    assert.equal(music.paused, 2);
});

test('a pause that comes again waits until MusicKit takes it (#798)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    p.holdTime();
    p.page.amPause();
    p.passTime(100);
    music.state(S.playing);
    assert.equal(music.paused, 1);
    p.passTime(160);
    p.runTimers(160);
    assert.equal(music.paused, 2);
});

// MusicKit answers a pause() from while the song starts once it plays, and pauses then.
async function pauseWhileStarting(p, music) {
    p.page.amLoad('1', '1');
    await settle();
    music.queues.at(-1).resolve(queueOf());
    await settle();
    const answer = deferred();
    music.pause = () => { ++music.paused; return answer.promise; };
    p.page.amPause();
    return async () => {
        music.state(S.playing);
        answer.resolve();
        await settle();
        music.state(S.paused);
    };
}

test('a pause MusicKit kept until the song\'s audio came doesn\'t undo a later play (#814)', async () => {
    const p = openPage();
    const music = await configure(p);
    const answerPause = await pauseWhileStarting(p, music);
    p.page.amPlay();
    assert.equal(music.played, 2);
    await answerPause();
    assert.equal(music.played, 3);
    assert.equal(music.paused, 1);
});

test('a play right after a kept pause waits until MusicKit takes it (#814)', async () => {
    const p = openPage();
    const music = await configure(p);
    const answerPause = await pauseWhileStarting(p, music);
    p.holdTime();
    p.passTime(1000);
    p.page.amPlay();
    p.passTime(100);
    await answerPause();
    assert.equal(music.played, 2); // MusicKit would drop it
    p.passTime(160);
    p.runDueTimers();
    assert.equal(music.played, 3);
});

test('a kept pause that still counts, or is about an earlier song, plays nothing (#814)', async () => {
    for (const press of [() => {}, (p) => p.page.amStop(), (p) => { p.page.amLoad('2', '2'); p.page.amPlay(); }]) {
        const p = openPage();
        const music = await configure(p);
        const answerPause = await pauseWhileStarting(p, music);
        press(p);
        await answerPause();
        assert.equal(music.played, 1);
    }
});

test('MusicKit moving on to the queued song without an end still ends the song', async () => {
    // With or without saying that the song changed: its clock is enough.
    for (const event of ['nowPlayingItemDidChange', 'playbackTimeDidChange']) {
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', '2');
        music.state(S.playing);
        music.position = 1;
        music.fire(event, {});
        assert.deepEqual(p.events(), ['am:ready', 'am:state playing', 'am:ended 1'], event);
        music.state(S.ended);
        assert.deepEqual(p.events(), ['am:ready', 'am:state playing', 'am:ended 1'], event);
    }
});

test('MusicKit finishing the start of the song before isn\'t an end (#791)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    const ends = () => p.events().filter((line) => line.startsWith('am:ended'));

    // Next, before that one is heard. MusicKit is still starting it, so it hasn't answered play().
    music.play = () => deferred().promise;
    next(p, '2', '2', '2');
    await settle();
    music.queues.at(-1).resolve({ items: [itemOf(2)] });
    await settle();
    const loaded = music.items;
    const laters = music.laters.length;
    music.items = [itemOf(1)];
    music.fire('nowPlayingItemDidChange', {});
    music.fire('mediaItemDidChange', {});
    music.currentPlaybackTime = 0.2;
    music.fire('playbackTimeDidChange', {});
    assert.deepEqual(ends(), []);
    assert.equal(music.laters.length, laters); // nor is this one heard yet

    // It plays, and then MusicKit goes on to the one after, the same song again.
    music.items = loaded;
    heard(music);
    music.laters.at(-1).resolve();
    await settle();
    assert.deepEqual(ends(), []);
    music.position = music.items.length - 1;
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(ends(), ['am:ended 2']);
});

// Song 2 is told to play from `at`, and `plays` is what MusicKit is on when it answers.
async function playSecondWhileFirstStarts(p, music, { plays, at = null }) {
    p.page.amPlay();
    p.page.amLoad('1', '1');
    await settle();
    music.queues.at(-1).resolve({ items: [itemOf(1)] });
    await settle();
    next(p, '2', '2', '');
    if (at !== null) p.page.amSeek(at);
    await settle();
    const answer = deferred();
    music.play = () => { ++music.played; return answer.promise; };
    music.queues.at(-1).resolve({ items: [itemOf(2)] });
    await settle();
    return async () => {
        music.items = [itemOf(plays)];
        answer.resolve();
        await settle();
    };
}

test('a song whose start ends after the next one\'s doesn\'t play in its place (#813)', async () => {
    for (const at of [null, 61]) {
        const p = openPage();
        const music = await configure(p);
        const answer = await playSecondWhileFirstStarts(p, music, { plays: 1, at });
        const { paused, played } = music;
        assert.equal(music.queues.length, 2);
        await answer();
        assert.equal(music.paused, paused + 1);
        assert.equal(music.queues.length, 3);
        assert.deepEqual([music.queues[2].song, music.queues[2].startTime], ['2', at ?? 0]);
        music.queues[2].resolve({ items: [itemOf(2)] });
        await settle();
        assert.equal(music.played, played + 1);
        assert.deepEqual(p.events().filter((line) => /ended|error/.test(line)), []);

        // Only once, or a song MusicKit names differently would load forever.
        music.items = [itemOf(1)];
        p.page.amPlay();
        await settle();
        assert.equal(music.queues.length, 3);
    }
});

test('a song whose start ends just after the next one has started doesn\'t replace it (#813)', async () => {
    const p = openPage();
    const music = await configure(p);
    const answer = await playSecondWhileFirstStarts(p, music, { plays: 2 });
    music.items = [itemOf(1)];
    music.fire('nowPlayingItemDidChange', {});
    assert.equal(music.queues.length, 2); // song 2 can still take over
    await answer();
    assert.equal(music.queues.length, 2);
    music.items = [itemOf(1)];
    music.fire('nowPlayingItemDidChange', {});
    await settle();
    assert.equal(music.queues.length, 3);
    assert.equal(music.queues[2].song, '2');
});

test('the right song, one asked to pause, or an early answer loads nothing again (#813)', async () => {
    const quiet = [
        { plays: 2, press: () => {} },
        { plays: 1, press: (p) => p.page.amPause() },
        { plays: 1, press: (p, music) => { // MusicKit answers the older play() when a newer one comes
            p.page.amPause();
            music.play = () => { ++music.played; return deferred().promise; };
            p.page.amPlay();
        } },
    ];
    for (const { plays, press } of quiet) {
        const p = openPage();
        const music = await configure(p);
        const answer = await playSecondWhileFirstStarts(p, music, { plays });
        press(p, music);
        await answer();
        assert.equal(music.queues.length, 2);
    }
});

test('a preview isn\'t given the length of the song before (#791)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    music.play = () => deferred().promise; // MusicKit is still starting it
    next(p, '2', '2', '');
    await settle();
    music.queues.at(-1).resolve({ items: [itemOf(2)] });
    await settle();
    const loaded = music.items;
    const lengths = () => p.tracks().filter((t) => t.id === '2').map((t) => t.duration_ms);

    music.items = [itemOf(1)];
    music.currentPlaybackDuration = 20;
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(lengths(), []);

    music.items = loaded;
    music.currentPlaybackDuration = 30.5;
    music.fire('nowPlayingItemDidChange', {});
    assert.deepEqual(lengths(), [30500]);
});

test('the same item changing again isn\'t an end', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    music.fire('nowPlayingItemDidChange', {});
    music.position = -1;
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
        heard(music);
    }
    assert.equal(music.calls.at(-1), `change 99`);
    next(p, '100', String(++number), '101');
    await settle();
    assert.equal(music.calls.at(-1), 'setQueue');
});

const kStuck = 15000;

test('a load waits for the stop before it to finish', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amPause();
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
    await takeToken(p);
    assert.equal(p.tracks().length, 0);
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
        assert.equal(p.pending(kStuck), 1);
    }
    p.runTimers(kStuck);
    assert.deepEqual(p.events(),
                     ['am:ready', 'am:error 4 network MusicKit did not answer in 15 seconds']);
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
    music.isAuthorized = true;
    p.page.amLoad('1', '1');
    await load(music);
    const played = music.played;
    let answered = music.queues.length;
    for (let id = 2; id <= 21; ++id) {
        next(p, String(id), String(id));
        await settle();
        assert.ok(music.queues.length - answered <= 1, 'one call at a time');
        if (id % 3 === 0) music.queues[answered++].resolve(queueOf());
    }
    await settle();
    while (answered < music.queues.length) {
        music.queues[answered++].resolve(queueOf());
        await settle();
    }
    assert.equal(music.queues.at(-1).song, '21');
    assert.deepEqual(p.tracks().map((track) => track.load), ['1', '21']);
    assert.equal(music.played, played + 1);
    assert.ok(!p.events().some((line) => line.startsWith('am:error')));
});

async function askForSimilar(p, music, number = '1') {
    p.page.amLoad('1', number);
    await load(music, { items: [itemOf(1)] }); // MusicKit's queue has the song that plays
    p.page.amSimilar(number);
}

const similar = (p) => p.events().filter((line) => line.startsWith('am:similar'));

// MusicKit in a station's frame: setQueue() gives the next of `rounds` each time.
class FakeStation {
    constructor(rounds) { this.rounds = rounds; this.asked = []; this.queue = { items: [] }; }
    setQueue(options) {
        this.asked.push(JSON.parse(JSON.stringify(options)));
        const round = this.rounds.shift();
        if (round instanceof Error) return Promise.reject(round);
        if (round === 'never') return new Promise(() => {});
        this.queue = { items: round };
        return Promise.resolve();
    }
}

async function tuneIn(p, rounds) {
    await settle();
    const frame = p.frames.at(-1);
    frame.loadMusicKit();
    await settle();
    const station = new FakeStation(rounds);
    frame.configures[0].resolve(station);
    await settle();
    return { frame, station };
}

const stations = (p) => p.events().filter((line) => line.startsWith('am:station'));

test('amStation asks a MusicKit of its own, in a hidden frame, and leaves the song alone (#484)', async () => {
    const p = openPage();
    p.page.amSetUserToken('user-token');
    const music = await configure(p);
    p.page.amLoad('1', '1');
    await load(music);
    const timers = p.pending(15000); // the song's own
    p.page.amStation('ra.5', '3');
    assert.equal(p.pending(15000), timers + 1);
    await settle();
    const frame = p.frames[0];
    assert.equal(frame.style.display, 'none');
    assert.equal(frame.inPage, true);
    frame.contentWindow.localStorage.setItem('music.u', 'x'); // in memory, and its own
    assert.equal(p.page.localStorage.getItem('music.u'), null);

    const { station } = await tuneIn(p, [[itemOf(21), itemOf(22)], [itemOf(22), itemOf(23)], [itemOf(24)]]);
    assert.equal(frame.configures[0].options.developerToken, 'developer-token');
    assert.equal(station.musicUserToken, 'user-token');
    assert.deepEqual(station.asked, Array(3).fill({ station: 'ra.5', startPlaying: false }));
    assert.deepEqual(stations(p), ['am:station 3 21 22 23 24']);
    assert.equal(frame.inPage, false);
    assert.equal(p.pending(15000), timers);
    assert.deepEqual(music.calls, ['setQueue']);
});

test('amStation says so when a station has no songs', async () => {
    const p = openPage();
    await configure(p);
    p.page.amStation('ra.live', '1');
    await tuneIn(p, [[itemOf('ra.live')]]); // a live station's item isn't a song
    p.page.amStation('ra.gone', '2');
    await tuneIn(p, [new Error('NOT_FOUND')]);
    p.asks[0].resolve({ status: 200 }); // it isn't the developer token
    await settle();
    p.page.amStation('ra.half', '3');
    await tuneIn(p, [[itemOf(21)], new Error('NETWORK_ERROR')]); // keeps what it got
    assert.deepEqual(stations(p), ['am:station 1', 'am:station 2', 'am:station 3 21']);
    assert.ok(p.frames.every((frame) => !frame.inPage));
});

test('a developer token Apple refuses for a station is reported, before the answer (#484)', async () => {
    for (const [code, status, reported] of [
        ['AUTHORIZATION_ERROR', 401, true], ['REQUEST_ERROR', 401, true],
        ['AUTHORIZATION_ERROR', 200, false], ['REQUEST_ERROR', 500, false],
    ]) {
        const p = openPage();
        await configure(p);
        p.page.amStation('ra.5', '1');
        await tuneIn(p, [Object.assign(new Error('No'), { errorCode: code })]);
        assert.equal(p.asks.length, 1);
        if (status === 401) await refuseToken(p.asks[0], p);
        else p.asks[0].resolve({ status });
        await settle();
        assert.deepEqual(p.events(), [
            'am:ready', ...(reported ? [`am:error - token ${code}: No`] : []), 'am:station 1',
        ]);
    }
});

test('a station isn\'t asked for with a developer token that has run out (#484)', async () => {
    const p = openPage();
    const music = await configure(p);
    music.developerToken = tokenEnding(-1);
    p.page.amStation('ra.5', '1');
    await settle();
    assert.equal(p.frames.length, 0);
    assert.deepEqual(p.asks, []);
    assert.deepEqual(p.events().slice(1), [
        'am:error - token TOKEN_EXPIRED: the developer token has run out', 'am:station 1',
    ]);
});

test('amDropStation ends the one it names, without an answer (#484)', async () => {
    const p = openPage();
    p.page.amDropStation('1'); // none yet
    await configure(p);
    p.page.amStation('ra.5', '2');
    await settle();
    p.page.amDropStation('1');
    assert.equal(p.frames[0].inPage, true);
    p.page.amDropStation('2');
    assert.equal(p.frames[0].inPage, false);
    assert.equal(p.pending(15000), 0);
    p.frames[0].loadMusicKit();
    await settle();
    assert.equal(p.frames[0].configures.length, 0);
    assert.deepEqual(stations(p), []);
});

test('a station that doesn\'t answer is given up after 15 seconds', async () => {
    const p = openPage();
    await configure(p);
    p.page.amStation('ra.5', '1');
    await settle();
    p.frames[0].scripts[0].onerror();
    await settle();
    assert.deepEqual(stations(p), ['am:station 1']);

    p.page.amStation('ra.5', '2');
    const { frame } = await tuneIn(p, ['never']);
    p.runTimers(15000);
    assert.deepEqual(stations(p), ['am:station 1', 'am:station 2']);
    assert.equal(frame.inPage, false);
});

test('a newer amStation takes the place of one not answered yet', async () => {
    const p = openPage();
    await configure(p);
    p.page.amStation('ra.5', '1');
    await settle();
    p.page.amStation('ra.6', '2');
    assert.equal(p.frames[0].inPage, false);
    await tuneIn(p, [[itemOf(21)], []]);
    p.frames[0].loadMusicKit();
    await settle();
    assert.deepEqual(stations(p), ['am:station 2 21']);
});

test('am:station has 50 songs at most, and no more are asked for then (#484)', async () => {
    const some = (count, from) => Array.from({ length: count }, (_, i) => itemOf(from + i));
    for (const [rounds, songs, asked] of [
        [[some(49, 100), some(1, 200), some(1, 300)], 50, 2],
        [[some(49, 100), some(2, 200), some(1, 300)], 50, 2],
        [[some(51, 100), some(1, 300)], 50, 1],
        [[some(49, 100), []], 49, 2],
    ]) {
        const p = openPage();
        await configure(p);
        p.page.amStation('ra.5', '1');
        const { station } = await tuneIn(p, rounds);
        assert.equal(stations(p).length, 1);
        assert.equal(stations(p)[0].split(' ').length - 2, songs);
        assert.equal(station.asked.length, asked);
    }
});

test('a station not wanted any more never gets to Apple (#484)', async () => {
    const p = openPage();
    await configure(p);
    p.page.amStation('ra.5', '1');
    await settle();
    p.page.amStation('ra.6', '2');
    p.frames[0].loadMusicKit(); // its script was already on its way
    await settle();
    assert.equal(p.frames[0].configures.length, 0);

    p.frames[1].loadMusicKit();
    await settle();
    assert.equal(p.frames[1].configures.length, 1);
    p.page.amStation('ra.7', '3');
    const late = new FakeStation([[itemOf(21)]]);
    p.frames[1].configures[0].resolve(late);
    await settle();
    assert.deepEqual(late.asked, []);
    assert.deepEqual(stations(p), []);
});

test('signing out ends a station, and signing in doesn\'t (#484)', async () => {
    const p = openPage();
    await configure(p);
    p.page.amStation('ra.5', '1');
    await settle();
    p.page.amSetUserToken('user-token');
    await settle();
    assert.equal(p.frames[0].inPage, true);
    p.page.amSetUserToken('');
    assert.deepEqual(stations(p), ['am:station 1']);
    assert.equal(p.frames[0].inPage, false);
    p.frames[0].loadMusicKit();
    await settle();
    assert.equal(p.frames[0].configures.length, 0);
});

test('a new developer token asks for the station again with that one (#484)', async () => {
    const p = openPage();
    await configure(p);
    p.page.amStation('ra.5', '1');
    await settle();
    p.page.amConfigure('newer-token');
    await settle();
    assert.equal(p.frames[0].inPage, false);
    assert.equal(p.frames.length, 1); // not before MusicKit has the token
    p.configures.at(-1).resolve(new FakeMusic());
    await settle();
    assert.equal(p.frames.length, 2);
    await tuneIn(p, [[itemOf(21)], []]);
    assert.equal(p.frames[1].configures[0].options.developerToken, 'newer-token');
    assert.deepEqual(stations(p), ['am:station 1 21']);
});

test('amStation waits for amConfigure, and fails with it', async () => {
    const p = openPage();
    p.page.amStation('ra.5', '1');
    await settle();
    assert.equal(p.frames.length, 0);
    await configure(p);
    await tuneIn(p, [[itemOf(21)], []]);
    assert.deepEqual(stations(p), ['am:station 1 21']);

    const q = openPage();
    q.page.amStation('ra.5', '1');
    q.page.amConfigure('developer-token');
    await settle();
    q.configures[0].reject(new Error('Invalid token.'));
    await settle();
    q.page.amStation('ra.5', '2');
    assert.deepEqual(stations(q), ['am:station 1', 'am:station 2']);
    assert.equal(q.frames.length, 0);
});

test('amSimilar says which songs MusicKit\'s autoplay adds, and takes them out again (#469)', async () => {
    const p = openPage();
    const music = await configure(p);
    await askForSimilar(p, music, '7');
    assert.deepEqual(music.calls, ['setQueue', 'autoplay on']);
    assert.deepEqual(similar(p), []);
    music.addSimilar(21, 22, 23);
    assert.deepEqual(similar(p), ['am:similar 7 21 22 23']); // not the song that plays
    assert.equal(music.items.length, 1);
    assert.equal(music.autoplayEnabled, false);

    heard(music); // asked for once
    assert.deepEqual(music.calls, ['setQueue', 'autoplay on', 'autoplay off']);

    p.page.amNext('21'); // what the daemon makes of it
    await settle();
    assert.equal(music.laters.at(-1).song, '21');
    // Taken out again before MusicKit has it: the page doesn't name songs a second time by itself,
    // which would put them back.
    p.page.amNext();
    music.laters.at(-1).resolve();
    await settle();
    assert.equal(music.autoplayEnabled, false);
});

test('a removed next song leaves the queue before similar songs are asked for (#706)', async () => {
    const { p, music } = await nearEnd(8);
    p.page.amNext();
    p.page.amSimilar('1');
    assert.deepEqual(music.calls, ['remove 1', 'autoplay on']);
});

test('amSimilar before the song is heard waits for it', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amSimilar('1');
    await settle();
    assert.deepEqual(music.calls, ['setQueue']);
    music.queues[0].resolve(queueOf());
    await settle();
    p.page.amSimilar('1'); // loaded, but not heard yet
    assert.deepEqual(music.calls, ['setQueue']);
    heard(music);
    assert.deepEqual(music.calls, ['setQueue', 'autoplay on']);
});

test('a song on its way into the queue isn\'t taken for a similar one', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    assert.deepEqual(music.calls, ['setQueue', 'playLater']);
    p.page.amNext(); // the user took song 2 out before MusicKit had it
    p.page.amSimilar('1');
    music.laters.at(-1).resolve();
    await settle();
    assert.deepEqual(similar(p), []);
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'remove 1', 'autoplay on']);
    music.addSimilar(21);
    assert.deepEqual(similar(p), ['am:similar 1 21']);
});

test('similar songs are still asked for when the song before them can\'t be queued', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1', '2');
    await load(music);
    p.page.amNext();
    p.page.amSimilar('1');
    music.laters.at(-1).reject(new Error('no'));
    await settle();
    assert.deepEqual(music.calls, ['setQueue', 'playLater', 'autoplay on']);
});

test('amSimilar for another load does nothing', async () => {
    const p = openPage();
    const music = await configure(p);
    await askForSimilar(p, music, '2');
    music.calls = [];
    p.page.amSimilar('1');
    p.page.amSimilar('3');
    heard(music);
    assert.deepEqual(music.calls, []);
});

test('songs MusicKit adds after autoplay went off are taken out unsaid', async () => {
    const p = openPage();
    const music = await configure(p);
    await askForSimilar(p, music);
    p.page.amNext('2'); // the user queued a song meanwhile
    await settle();
    assert.equal(music.autoplayEnabled, false);
    music.laters.at(-1).resolve();
    await settle();
    music.addSimilar(21, 22);
    assert.deepEqual(music.items.map((item) => item.id ?? '1'), ['1', '2']);
    assert.equal(music.autoplayEnabled, false);
    assert.deepEqual(similar(p), []);
});

test('a new song drops the one similar songs were asked for', async () => {
    const p = openPage();
    const music = await configure(p);
    await askForSimilar(p, music);
    p.page.amLoad('5', '2');
    await load(music);
    assert.equal(music.autoplayEnabled, false);
    music.addSimilar(21);
    assert.equal(music.items.length, 1);
    assert.deepEqual(similar(p), []);
});

test('am:similar leaves out what can\'t play, and says at most 50', async () => {
    const p = openPage();
    const music = await configure(p);
    await askForSimilar(p, music);
    music.addSimilar({ ...itemOf(20), isPlayable: false }, itemOf('i.library'), 21);
    assert.deepEqual(similar(p), ['am:similar 1 21']);

    const many = Array.from({ length: 60 }, (_, i) => 100 + i);
    await askForSimilar(p, music, '2');
    music.addSimilar(...many);
    assert.equal(similar(p).at(-1), `am:similar 2 ${many.slice(0, 50).join(' ')}`);

    await askForSimilar(p, music, '3');
    music.addSimilar(itemOf('i.library'));
    assert.equal(similar(p).length, 2);
    assert.equal(music.items.length, 1);
});

test('a play soon after the last one waits until MusicKit takes it (#788)', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amPlay();
    await load(music);
    p.holdTime();
    p.page.amLoad('2', '2');
    p.page.amPlay();
    await settle();
    p.passTime(500);
    await load(music);
    assert.equal(music.played, 2);
    p.passTime(200);
    p.page.amLoad('3', '3');
    p.page.amPlay();
    await load(music);
    assert.equal(music.played, 2); // MusicKit would drop it
    p.passTime(60);
    p.runTimers(60);
    assert.equal(music.played, 3);
});

test('Stop while MusicKit changes to the queued song leaves it quiet at its start', async () => {
    for (const [stop, fails] of [[true, false], [true, true], [false, false]]) {
        const p = openPage();
        const music = await configure(p);
        await loadWithNext(p, music, '1', '1', '2');
        p.page.amStop();
        p.page.amLoad('2', '2');
        await settle();
        if (stop) p.page.amStop(); // otherwise the daemon's own amPlay() just hasn't come
        music.changes[0].resolve(); // it plays now
        await settle();
        assert.deepEqual([music.queues.length, music.queues[1].song, music.queues[1].startTime],
                         [2, '2', 0]);
        if (fails) {
            music.queues[1].reject({ errorCode: 'NOT_FOUND', description: 'No song.' });
        } else {
            music.queues[1].resolve(queueOf());
        }
        await settle();
        assert.equal(music.played, 1);
        assert.deepEqual(p.events().filter((line) => line.startsWith('am:error')), []);
        p.page.amPlay();
        await settle();
        assert.deepEqual([music.queues.length, music.played], fails ? [3, 1] : [2, 2]);
    }
});

test('a pause soon after a song was loaded again for one waits until MusicKit takes it', async () => {
    const p = openPage();
    const music = await configure(p);
    await loadWithNext(p, music, '1', '1', '2');
    next(p, '2', '2');
    await settle();
    p.page.amPause();
    p.page.amPlay();
    p.passTime(1000);
    p.holdTime();
    music.changes[0].resolve();
    await settle();
    assert.equal(music.paused, 1);
    p.passTime(100);
    music.queues[1].resolve(queueOf());
    await settle();
    p.page.amPause();
    assert.equal(music.paused, 1); // MusicKit would drop it
    p.passTime(160);
    p.runTimers(160);
    assert.equal(music.paused, 2);
});

test('a play or pause that waits gives way to what comes after it', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amPlay();
    await load(music);
    p.passTime(1000);
    p.holdTime();
    p.page.amPause();
    p.page.amPlay();
    const { played, paused } = music;
    p.passTime(100);
    p.page.amPause(); // waits
    p.page.amPlay();  // waits instead
    p.passTime(160);
    music.playbackState = S.playing;
    p.runTimers(160);
    assert.deepEqual([music.played, music.paused], [played, paused]); // it plays already
    p.page.amPlay();
    p.passTime(10);
    p.page.amPlay(); // waits
    assert.equal(p.pending(250), 1);
    p.page.amLoad('2', '2');
    music.playbackState = S.paused;
    p.passTime(250);
    p.runTimers(250);
    assert.equal(music.played, played + 1); // it was for song 1
});

test('a pause or play that waits doesn\'t come after Stop', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amPlay();
    await load(music);
    for (const call of ['amPause', 'amPlay']) {
        p.passTime(1000);
        p.holdTime();
        p.page[call]();
        p.passTime(100);
        p.page[call](); // waits
        assert.equal(p.pending(160), 1);
        const { played, paused } = music;
        p.page.amStop();
        p.passTime(160);
        p.runTimers(160);
        assert.deepEqual([music.played, music.paused], [played, paused]);
    }
});

test('a play that waits isn\'t skipped when MusicKit hasn\'t shown the pause before it yet', async () => {
    const p = openPage();
    const music = await configure(p);
    p.page.amLoad('1', '1');
    p.page.amPlay();
    await load(music);
    p.passTime(1000);
    p.holdTime();
    p.page.amPlay();
    music.playbackState = S.playing;
    p.passTime(258);
    p.page.amPause();
    p.page.amPlay(); // waits
    assert.equal(p.pending(2), 1);
    const { played } = music;
    p.passTime(2);
    p.runTimers(2);
    assert.equal(music.played, played + 1);
});

test('randomized command interleavings uphold page invariants', async () => {
    const nextRand = (state) => {
        let x = state.s >>> 0;
        x ^= x << 13;
        x ^= x >>> 17;
        x ^= x << 5;
        state.s = x >>> 0;
        return state.s;
    };
    const pick = (state, items) => items[nextRand(state) % items.length];

    for (let seed = 1; seed <= 200; ++seed) {
        const rng = { s: seed * 2654435761 };
        const p = openPage();
        const music = await configure(p);
        p.holdTime();
        p.passTime(1000);
        const trace = [];
        let loadId = 1;
        let lastCmd = 'play';
        let stopPlayed = 0;
        let stopPaused = 0;
        let signedOut = false;

        // Start each seed with a song loaded so playback transitions hit immediately.
        p.page.amLoad('1', '1', '2');
        p.page.amPlay();
        await load(music);
        p.passTime(1000);

        const drainSettled = async () => {
            for (let pass = 0; pass < 8; ++pass) {
                while (music.queues.length) {
                    const q = music.queues.shift();
                    q.resolve(queueOf());
                }
                while (music.laters.length) {
                    const l = music.laters.shift();
                    l.resolve();
                }
                while (music.changes.length) {
                    const c = music.changes.shift();
                    c.resolve();
                }
                if (music.seeking) {
                    const s = music.seeking;
                    music.seeking = null;
                    s.resolve();
                }
                if (music.stopping) {
                    const s = music.stopping;
                    music.stopping = null;
                    s.resolve();
                }
                while (music.unauthorizes.length) {
                    const u = music.unauthorizes.shift();
                    u.resolve();
                }
                await settle();
                p.passTime(6000);
                p.runDueTimers();
                await settle();
            }
        };

        for (let step = 0; step < 35; ++step) {
            const action = nextRand(rng) % 16;
            if (action === 0) {
                const id = String(1 + (nextRand(rng) % 4));
                const nextId = (nextRand(rng) % 3 === 0) ? '' : String(1 + (nextRand(rng) % 4));
                ++loadId;
                lastCmd = 'load';
                trace.push(`amLoad(${id},${nextId || '-'})`);
                p.page.amLoad(id, String(loadId), nextId || undefined);
            } else if (action === 1 || action === 12) {
                lastCmd = 'play';
                trace.push('amPlay');
                p.page.amPlay();
            } else if (action === 2 || action === 13) {
                lastCmd = 'pause';
                trace.push('amPause');
                p.page.amPause();
            } else if (action === 3) {
                lastCmd = 'stop';
                trace.push('amStop');
                p.page.amStop();
                stopPlayed = music.played;
                stopPaused = music.paused;
            } else if (action === 4) {
                const sec = pick(rng, [0, 25, 120, 200]);
                if (!music.seeking && nextRand(rng) % 2 === 0) {
                    music.seeking = deferred();
                }
                trace.push(`amSeek(${sec})`);
                p.page.amSeek(sec);
            } else if (action === 5) {
                const nextId = (nextRand(rng) % 2 === 0) ? '' : String(1 + (nextRand(rng) % 4));
                trace.push(`amNext(${nextId || '-'})`);
                p.page.amNext(nextId || undefined);
            } else if (action === 6) {
                music.isAuthorized = true;
                music.token = 'tok-' + seed;
                signedOut = true;
                trace.push('amSetUserToken("")');
                p.page.amSetUserToken('');
            } else if (action === 7) {
                const q = music.queues.shift();
                if (q) {
                    if (nextRand(rng) % 5 === 0) {
                        trace.push('queue.reject');
                        q.reject(new Error('network'));
                    } else {
                        trace.push('queue.resolve');
                        q.resolve(queueOf());
                    }
                } else if (music.laters.length) {
                    const l = music.laters.shift();
                    if (nextRand(rng) % 4 === 0) {
                        trace.push('later.reject');
                        l.reject(new Error('later'));
                    } else {
                        trace.push('later.resolve');
                        l.resolve();
                    }
                } else if (music.changes.length) {
                    const c = music.changes.shift();
                    trace.push('change.resolve');
                    c.resolve();
                }
            } else if (action === 8) {
                if (music.seeking) {
                    const s = music.seeking;
                    music.seeking = null;
                    trace.push('seek.resolve');
                    s.resolve();
                } else if (music.unauthorizes.length) {
                    const u = music.unauthorizes.shift();
                    if (nextRand(rng) % 3 === 0) {
                        trace.push('unauth.reject');
                        u.reject(new Error('unauth'));
                    } else {
                        trace.push('unauth.resolve');
                        u.resolve();
                    }
                }
            } else if (action === 9) {
                music.currentPlaybackTime = pick(rng, [0, 1, 50, 199]);
                trace.push(`tick(${music.currentPlaybackTime})`);
                music.fire('playbackTimeDidChange', {});
            } else if (action === 10) {
                const st = pick(rng, [S.playing, S.paused, S.waiting, S.stopped]);
                trace.push(`state(${st})`);
                music.state(st);
            } else {
                const dt = pick(rng, [10, 50, 120, 260, 260]);
                trace.push(`+${dt}ms`);
                p.passTime(dt);
                p.runDueTimers();
            }

            await settle();

            // Invariant 1: no load ever emits am:ended twice.
            const ended = p.events().filter((e) => e.startsWith('am:ended '));
            assert.equal(new Set(ended).size, ended.length,
                         `seed ${seed} duplicate am:ended: ${ended.join(', ')}\n${trace.join(' -> ')}`);

            // Invariant 2: am:track lines always carry a valid load number and JSON.
            p.tracks();

            // Invariant 3: once amStop() is the active command and timers advance,
            // no deferred play() or pause() from before the stop fires.
            if (lastCmd === 'stop') {
                assert.equal(music.played, stopPlayed,
                             `seed ${seed} play() fired after amStop()\n${trace.join(' -> ')}`);
                assert.equal(music.paused, stopPaused,
                             `seed ${seed} pause() fired after amStop()\n${trace.join(' -> ')}`);
            }
        }

        await drainSettled();

        // Invariant 4: after sign-out settles (even on rejection), no user token stays set.
        if (signedOut) {
            assert.equal(music.musicUserToken, '',
                         `seed ${seed} musicUserToken leaked after amSetUserToken("")\n${trace.join(' -> ')}`);
            assert.equal(music.isAuthorized, false,
                         `seed ${seed} isAuthorized stayed true after amSetUserToken("")\n${trace.join(' -> ')}`);
        }
    }
});
