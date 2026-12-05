// Runs the Apple Music player page's script (src/daemon/cef_host/player_page.hpp)
// under Node with a fake MusicKit, and checks the am: lines it prints against
// its contract with the daemon in docs/CEF.md. test_player_page.cpp checks the
// page's text; this checks what it does, in the orders the daemon's calls and
// MusicKit's answers can come in. Nothing here reaches Apple.
//
//   node player_page.test.js <dump_player_page>
//
// The fake MusicKit answers nothing by itself: each configure() and setQueue()
// waits until a test resolves or rejects it, and timers run only when a test
// runs them, so every ordering is the test's choice and nothing waits on a clock.

'use strict';

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const test = require('node:test');
const vm = require('node:vm');

const html = execFileSync(process.argv[2], { encoding: 'utf8' });
const inline = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
assert.equal(inline.length, 1, 'the page has one inline script');
const script = new vm.Script(inline[0][1], { filename: 'player_page.hpp (kPlayerPage)' });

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
        this.queues = []; // each setQueue(): { song, resolve, reject }
        this.played = 0;
        this.seeks = [];
        this.isAuthorized = false;
        this.currentPlaybackDuration = 0;
    }
    addEventListener(name, listener) { (this.listeners[name] ??= []).push(listener); }
    fire(name, event) { for (const listener of this.listeners[name] ?? []) listener(event); }
    state(state) { this.fire('playbackStateDidChange', { state }); }
    setQueue({ song }) {
        const answer = deferred();
        this.queues.push({ song, resolve: answer.resolve, reject: answer.reject });
        return answer.promise;
    }
    play() { ++this.played; return Promise.resolve(); }
    pause() {}
    stop() {}
    seekToTime(seconds) { this.seeks.push(seconds); return Promise.resolve(); }
    unauthorize() { this.isAuthorized = false; return Promise.resolve(); }
}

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
// console lines.
function openPage({ musicKitLoads = true, webView = false } = {}) {
    const lines = [];
    const messages = [];
    const timers = [];
    const configures = []; // each MusicKit.configure(): { options, resolve, reject }
    const context = {
        console: { log: (line) => lines.push(String(line)) },
        document: { addEventListener() {} },
        setTimeout: (run, ms) => { timers.push({ run, ms }); return timers.length; },
    };
    context.window = context;
    if (webView) {
        context.chrome = { webview: { postMessage: (message) => messages.push(message) } };
    }
    if (musicKitLoads) {
        context.MusicKit = {
            PlaybackStates: S,
            configure: (options) => {
                const answer = deferred();
                configures.push({ options, resolve: answer.resolve, reject: answer.reject });
                return answer.promise;
            },
        };
    }
    vm.createContext(context);
    script.runInContext(context);
    return {
        page: context,
        configures,
        messages,
        // Every am: line so far, and the same without am:track.
        am: () => lines.filter((line) => line.startsWith('am:')),
        events: () => lines.filter((line) => line.startsWith('am:') &&
                                               !line.startsWith('am:track ')),
        // Each am:track's JSON, with the amLoad number before it as `load`.
        tracks: () => lines.filter((line) => line.startsWith('am:track ')).map((line) => {
            const [, load, json] = line.match(/^am:track ([1-9][0-9]*) (\{.*\})$/) ?? [];
            assert.ok(load, `an am:track without its amLoad's number: ${line}`);
            return { load, ...JSON.parse(json) };
        }),
        // Runs (once) the timers set for `ms` milliseconds.
        runTimers(ms) {
            for (const timer of timers.filter((t) => t.ms === ms && !t.done)) {
                timer.done = true;
                timer.run();
            }
        },
    };
}

// amConfigure, answered with a new instance.
async function configure(p) {
    p.page.amConfigure('developer-token');
    await settle();
    const music = new FakeMusic();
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
