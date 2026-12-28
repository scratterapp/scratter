// Measures the silence after a seek. The page's script runs here with a fake MusicKit, and the
// daemon's playback code in seek_driver.cpp; both follow one made-up clock, so a slow machine
// changes nothing. Each spot of each song has a level of its own, so what is heard says where it's
// from.

'use strict';

const assert = require('node:assert/strict');
const { execFileSync, spawn } = require('node:child_process');
const readline = require('node:readline');
const test = require('node:test');
const vm = require('node:vm');

const [, , dumpPlayerPage, seekDriver] = process.argv;
const html = execFileSync(dumpPlayerPage, { encoding: 'utf8' });
const scripts = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)]
    .map((match) => new vm.Script(match[1], { filename: 'player_page.hpp' }));
assert.equal(scripts.length, 2, 'the page has two inline scripts');

// The longest silence a seek may leave, in ms. Where the song has loaded, only the fade-out and
// filling the ring buffer take time. Elsewhere, and for the next song, MusicKit has to load first,
// maybe after a load already under way. The daemon's own fallback at a song's end takes 3 s (#626).
const kLoadedLimit = 250;
const kLoadLimit = 1500;

const kStep = 10; // seek_driver.cpp's too
const kSongSeconds = 200;
const kAheadSeconds = 60; // how far ahead MusicKit loads
const kMusicKitSeek = 250;
const kRepeat = 250; // MusicKit drops a play() or pause() this soon after the last one (#787)
const kFetch = 400;
const kLoad = 400;
const kLeftoverSeconds = 0.5;

const S = {
    none: 0, loading: 1, playing: 2, paused: 3, stopped: 4, ended: 5,
    seeking: 6, waiting: 8, stalled: 9, completed: 10,
};

// Song 1 is above zero and song 2 below, louder the further in.
const levelOf = (song, at) => (song === 1 ? 1 : -1) * (0.2 + 0.6 * at / kSongSeconds);
function spotOf(level) {
    if (Math.abs(level) < 0.19) return null;
    return { song: level > 0 ? 1 : 2, at: (Math.abs(level) - 0.2) / 0.6 * kSongSeconds };
}

class Clock {
    constructor() {
        this.now = 0;
        this.timers = [];
        this.lastId = 0;
    }
    after(ms, run) {
        this.timers.push({ id: ++this.lastId, at: this.now + ms, run });
        return this.lastId;
    }
    cancel(id) { this.timers = this.timers.filter((timer) => timer.id !== id); }
    wait(ms) { return new Promise((done) => this.after(ms, done)); }
    advance(ms) {
        this.now += ms;
        const due = this.timers.filter((timer) => timer.at <= this.now).sort((a, b) => a.at - b.at);
        this.timers = this.timers.filter((timer) => timer.at > this.now);
        for (const { run } of due) run();
    }
}

// The audio element, as MusicKit's behaves in Chromium: it waits for good where nothing has loaded
// (#627) or when it's moved to its end with another song queued (#626), and playing it at its end
// starts it over (#619).
class FakeElement {
    constructor() {
        this.readyState = 4;
        this.time = 0;
        this.loaded = [0, 0];
        this.playing = false;
        this.endless = false;
        this.leftover = null;
    }
    get paused() { return !this.playing; }
    pause() { this.playing = false; }
    get currentTime() { return this.time; }
    set currentTime(seconds) { this.time = Math.min(seconds, kSongSeconds); }
    get duration() { return this.endless || this.leftover ? Infinity : kSongSeconds; }
    get ended() { return this.time >= this.duration; }
    get buffered() { return { length: 1, start: () => this.loaded[0], end: () => this.loaded[1] }; }
    get sounding() {
        return this.playing && this.loaded[0] <= this.time && this.time < this.loaded[1];
    }
    load(from) { this.loaded = [from, Math.min(from + kAheadSeconds, kSongSeconds)]; }
    play() {
        if (this.ended) {
            this.time = 0;
            this.load(0);
        }
        this.playing = true;
    }
    // True once it has played to the end (past any leftover joined audio).
    advance(ms) {
        if (!this.sounding) return false;
        const limit = this.leftover ? kSongSeconds + kLeftoverSeconds : kSongSeconds;
        this.time += ms / 1000;
        this.loaded[1] = Math.min(Math.max(this.loaded[1], this.time + kAheadSeconds), limit);
        return this.time >= limit;
    }
}

const itemOf = (id) => ({
    id: String(id),
    isPlayable: true,
    attributes: { name: `Song ${id}`, durationInMillis: kSongSeconds * 1000 },
});

class FakeMusic {
    constructor(clock) {
        this.clock = clock;
        this.element = new FakeElement();
        this.listeners = {};
        this.items = [];
        this.nowPlayingItemIndex = -1;
        this.isAuthorized = false;
        this.token = '';
        this.currentPlaybackDuration = kSongSeconds;
        this.calledAt = {};
    }
    drops(name) {
        const last = this.calledAt[name] ?? -Infinity;
        this.calledAt[name] = this.clock.now;
        return this.clock.now < last + kRepeat;
    }
    get musicUserToken() { return this.token; }
    set musicUserToken(token) {
        this.token = token;
        this.isAuthorized = token !== '';
    }
    get nowPlayingItem() { return this.items[this.nowPlayingItemIndex]; }
    get currentPlaybackTime() { return Math.floor(this.element.time); }
    get isPlaying() { return this.element.playing; }
    get queue() {
        return {
            items: this.items,
            item: (index) => this.items[index],
            remove: (index) => {
                const [removed] = this.items.splice(index, 1);
                // MusicKit keeps the already-joined next song's audio in the buffer (#706).
                if (removed && !this.element.leftover) {
                    this.element.leftover = Number(removed.id);
                    this.element.loaded[1] = Math.max(this.element.loaded[1],
                                                      kSongSeconds + kLeftoverSeconds);
                }
                this.updateEnd();
            },
        };
    }
    addEventListener(name, listener) { (this.listeners[name] ??= []).push(listener); }
    fire(name, event = {}) { for (const listener of this.listeners[name] ?? []) listener(event); }
    state(state) {
        this.playbackState = state;
        this.fire('playbackStateDidChange', { state });
    }
    updateEnd() { this.element.endless = this.nowPlayingItemIndex + 1 < this.items.length; }
    goTo(index, at = 0) {
        this.nowPlayingItemIndex = index;
        this.element.leftover = null;
        this.element.time = at;
        this.element.load(at);
        this.updateEnd();
        this.fire('nowPlayingItemDidChange');
    }
    async setQueue({ song, startTime = 0 }) {
        this.element.playing = false;
        await this.clock.wait(kLoad);
        this.items = [itemOf(song)];
        this.goTo(0, startTime);
        return { items: this.items };
    }
    async playLater({ song }) {
        this.items.push(itemOf(song));
        this.updateEnd();
    }
    async changeToMediaAtIndex(index) {
        this.element.playing = false;
        await this.clock.wait(kLoad);
        this.goTo(index);
        this.start();
    }
    async play() {
        if (!this.drops('play')) this.start();
    }
    start() {
        this.element.play();
        this.state(S.playing);
    }
    pause() {
        if (this.drops('pause')) return;
        this.element.playing = false;
        this.state(S.paused);
    }
    async stop() {
        this.element.playing = false;
        this.state(S.stopped);
    }
    // It plays on from the old spot until it has moved (#534).
    async seekToTime(seconds) {
        await this.clock.wait(kMusicKitSeek);
        const { element } = this;
        element.currentTime = seconds;
        if (seconds < element.loaded[0] || seconds >= element.loaded[1]) {
            element.loaded = [seconds, seconds];
            this.clock.after(kFetch, () => {
                if (element.loaded[0] === seconds) element.load(seconds);
            });
        }
    }
    advance(ms) {
        const before = this.currentPlaybackTime;
        const over = this.element.advance(ms);
        if (this.currentPlaybackTime !== before) this.fire('playbackTimeDidChange');
        if (!over) return;
        if (this.element.endless) {
            this.goTo(this.nowPlayingItemIndex + 1);
        } else {
            this.element.playing = false;
            this.state(S.completed);
        }
    }
}

class Player {
    constructor() {
        this.clock = new Clock();
        this.music = new FakeMusic(this.clock);
        this.lines = [];
        this.level = 0;
        this.driver = spawn(seekDriver, { stdio: ['pipe', 'pipe', 'pipe'] });
        this.driverLog = '';
        this.driver.stderr.on('data', (text) => { this.driverLog += text; });
        this.driverExit = new Promise((done) => this.driver.on('close', done));
        this.answers = readline.createInterface({ input: this.driver.stdout })[Symbol.asyncIterator]();
        this.page = {
            console: { log: (line) => this.lines.push(String(line)) },
            document: { addEventListener() {}, querySelectorAll: () => [this.music.element] },
            performance: { now: () => this.clock.now },
            setTimeout: (run, ms) => this.clock.after(ms, run),
            clearTimeout: (id) => this.clock.cancel(id),
            MusicKit: { PlaybackStates: S, configure: async () => this.music },
        };
        this.page.window = this.page;
        vm.createContext(this.page);
        for (const script of scripts) script.runInContext(this.page);
    }

    // Leaves song 1 playing at `at` seconds, with `queue` as the daemon's queue.
    async start({ at, queue = '1 2' }) {
        await this.command(`queue ${queue}`);
        await this.listen(2000); // MusicKit's clock, in whole seconds, has moved
        this.music.element.time = at;
        this.music.element.load(at);
        // The daemon's position follows with a seek of its own.
        const { sounds } = await this.seek(at, 500);
        assert.ok(sounds.at(-1).spot, 'the song plays before the test starts');
    }

    async send(line) {
        this.driver.stdin.write(`${line}\n`);
        for (;;) {
            const { value, done } = await this.answers.next();
            assert.ok(!done, `seek_driver quit at "${line}": ${this.driverLog}`);
            if (value.startsWith('js ')) {
                vm.runInContext(value.slice(3), this.page);
                await new Promise((next) => setImmediate(next));
                continue;
            }
            const [word, answer, state, level, position, song] = value.split(' ');
            assert.equal(word, 'done', `the daemon wants "${value}"`);
            assert.equal(answer, 'ok', `the daemon refused "${line}"`);
            return { state, level: Number(level), position: Number(position) / 1000, song: Number(song) };
        }
    }

    async command(line) {
        let status = await this.send(line);
        for (;;) {
            await new Promise((next) => setImmediate(next));
            const said = this.lines.shift();
            if (said === undefined) return status;
            if (said.startsWith('am:')) status = await this.send(said);
        }
    }

    // What is heard for `ms`: per step the spot, or null for silence and fades.
    async listen(ms) {
        const sounds = [];
        for (let passed = kStep; passed <= ms; passed += kStep) {
            this.clock.advance(kStep);
            await new Promise((next) => setImmediate(next));
            this.music.advance(kStep);
            const { element, nowPlayingItem } = this.music;
            const past = element.leftover && element.time >= kSongSeconds;
            const level = element.sounding
                ? levelOf(past ? element.leftover : Number(nowPlayingItem.id),
                          past ? element.time - kSongSeconds : element.time)
                : 0;
            const before = this.level;
            const status = await this.command(`step ${level.toFixed(6)}`);
            this.level = status.level;
            const steady = Math.abs(this.level - before) < 0.001;
            sounds.push({ ...status, passed, spot: steady ? spotOf(this.level) : null });
        }
        return sounds;
    }

    async seek(seconds, ms = 3000) {
        await this.command(`seek ${Math.round(seconds * 1000)}`);
        return { to: seconds, sounds: await this.listen(ms) };
    }

    async close() {
        this.driver.stdin.end();
        assert.equal(await this.driverExit, 0, this.driverLog);
    }
}

async function withPlayer(options, run) {
    const player = new Player();
    try {
        await player.start(options);
        await run(player);
    } finally {
        await player.close();
    }
}

const firstHeard = (sounds, after) => sounds.findIndex(({ spot }, i) => i > after && spot);

// From its first step on, `sounds` is `song` from `from` seconds without a gap, and the position
// moves with it.
function playsWithoutGap(sounds, { what, song, from }) {
    for (const { passed, spot, position, state } of sounds) {
        const expected = from + (passed - sounds[0].passed) / 1000;
        assert.ok(spot, `${what}: silent again after ${passed} ms`);
        assert.equal(spot.song, song, `${what}: which song is heard after ${passed} ms`);
        assert.ok(Math.abs(spot.at - expected) < 0.5,
                  `${what}: ${spot.at.toFixed(1)} s is heard after ${passed} ms, not ${expected.toFixed(1)}`);
        assert.ok(Math.abs(position - expected) < 0.5,
                  `${what}: the position is ${position} s after ${passed} ms, not ${expected.toFixed(1)}`);
        assert.equal(state, 'playing', what);
    }
}

// After a seek to `to` the sound comes back within `limit` ms, from `song` at `from` seconds and
// nowhere else, and plays on.
function playsOn({ to, sounds }, { limit, song = 1, from = to }) {
    const what = `seek to ${to} s`;
    const quiet = sounds.findIndex(({ spot }) => !spot);
    assert.notEqual(quiet, -1, `${what}: the old sound never stopped`);
    const back = firstHeard(sounds, quiet);
    assert.notEqual(back, -1, `${what}: silent for all of the ${sounds.at(-1).passed} ms after it`);
    assert.ok(sounds[back].passed <= limit,
              `${what}: ${sounds[back].passed} ms of silence, more than ${limit}`);
    playsWithoutGap(sounds.slice(back), { what, song, from });
}

test('a seek within the loaded part plays on from there at once', async () => {
    await withPlayer({ at: 40 }, async (player) => {
        for (const to of [60, 41, 90, 75.5]) {
            playsOn(await player.seek(to), { limit: kLoadedLimit });
        }
    });
});

test('a seek past the loaded part, or to before it, plays on from there (#627)', async () => {
    // With a next song queued the page loads the song again; without, MusicKit seeks (#534).
    for (const queue of ['1 2', '1']) {
        await withPlayer({ at: 40, queue }, async (player) => {
            for (const to of [150, 20, 0, 189]) {
                playsOn(await player.seek(to), { limit: kLoadLimit });
            }
        });
    }
});

test('a seek to near the end plays the rest, then the next song (#627)', async () => {
    for (const at of [40, 190]) {
        await withPlayer({ at }, async (player) => {
            const { to, sounds } = await player.seek(195, 8000);
            const last = sounds.findLastIndex(({ spot }) => spot?.song === 1);
            assert.ok(sounds[last]?.spot.at > 199.5, 'song 1 plays to its end');
            // The position may go on to the next song a little before the sound does.
            playsOn({ to, sounds: sounds.slice(0, last - 20) }, { limit: kLoadLimit });
            const next = firstHeard(sounds, last);
            assert.notEqual(next, -1, 'song 2 follows');
            const gap = sounds[next].passed - sounds[last].passed;
            assert.ok(gap <= kLoadLimit, `${gap} ms of silence before song 2`);
            playsWithoutGap(sounds.slice(next), { what: 'after song 1', song: 2, from: 0 });
        });
    }
});

test('a seek to the end goes on to the next song at once (#626)', async () => {
    await withPlayer({ at: 40 }, async (player) => {
        playsOn(await player.seek(200), { limit: kLoadLimit, song: 2, from: 0 });
    });
    await withPlayer({ at: 40 }, async (player) => {
        await player.command('repeat-one');
        playsOn(await player.seek(200), { limit: kLoadLimit, from: 0 });
    });
});

test('a paused song moved to its end goes on to the next one once it plays (#626)', async () => {
    await withPlayer({ at: 40 }, async (player) => {
        await player.command('pause');
        const { sounds } = await player.seek(200);
        assert.ok(sounds.slice(10).every(({ spot }) => !spot), 'silent while paused');
        await player.command('play');
        playsOn({ to: 200, sounds: await player.listen(3000) },
                { limit: kLoadLimit, song: 2, from: 0 });
    });
});

test('a seek to the end of the last song stops, without playing its start again (#619)', async () => {
    await withPlayer({ at: 40, queue: '1' }, async (player) => {
        const { sounds } = await player.seek(200);
        assert.ok(sounds.slice(10).every(({ spot }) => !spot), 'nothing is heard after it');
        assert.equal(sounds.at(-1).state, 'stopped');
    });
});

test('of several quick seeks the last one plays on', async () => {
    const drags = [
        { seeks: [50, 60, 70, 80], limit: kLoadedLimit },
        { seeks: [80, 120, 160, 199, 150], limit: kLoadLimit },
        { seeks: [160, 120, 60], limit: kLoadLimit }, // MusicKit still works on the first
        { seeks: [150, 200, 70], limit: kLoadLimit, times: [0] }, // later, the song has ended
    ];
    for (const { seeks, limit, times = [0, 50, 300] } of drags) {
        for (const apart of times) {
            await withPlayer({ at: 40 }, async (player) => {
                for (const to of seeks.slice(0, -1)) await player.seek(to, apart);
                playsOn(await player.seek(seeks.at(-1)), { limit });
            });
        }
    }
});

test('a seek soon after Play from pause is heard (#787)', async () => {
    for (const wait of [20, 60, 120, 200, 300]) {
        await withPlayer({ at: 40 }, async (player) => {
            await player.command('pause');
            await player.listen(600);
            await player.command('play');
            await player.listen(wait);
            playsOn(await player.seek(60), { limit: kLoadedLimit + kRepeat });
        });
    }
});

test('Pause soon after a seek stops MusicKit too (#787)', async () => {
    await withPlayer({ at: 40 }, async (player) => {
        await player.listen(600);
        await player.seek(60, 100);
        await player.command('pause');
        await player.listen(3000);
        assert.ok(!player.music.isPlaying, 'MusicKit plays on behind the pause');
        await player.command('play');
        const sounds = await player.listen(1000);
        const back = firstHeard(sounds, -1);
        playsWithoutGap(sounds.slice(back),
                        { what: 'after the pause', song: 1, from: sounds[back].position });
    });
});

test('a seek while paused stays silent, and play goes on from there', async () => {
    for (const [to, limit] of [[70, kLoadedLimit], [150, kLoadLimit]]) {
        for (const wait of [0, 2000]) {
            await withPlayer({ at: 40 }, async (player) => {
                await player.command('pause');
                await player.listen(500);
                const { sounds } = await player.seek(to, wait);
                assert.ok(sounds.every(({ spot, state }) => !spot && state === 'paused'));
                await player.command('play');
                playsOn({ to, sounds: await player.listen(3000) }, { limit });
            });
        }
    }
});

test('Pause right before am:ended at a joined change, then Play, starts the next song at 0 (#711)', async () => {
    // With a Pause and Play just before it, MusicKit drops this Pause (#787).
    for (const [wait, first] of [[200, []], [750, []], [1200, []], [200, ['pause', 'play']]]) {
        await withPlayer({ at: 198 }, async (player) => {
            // Real MusicKit starts playing before changeToMediaAtIndex() resolves, and ignores
            // seekToTime() on a full song before it has been heard.
            const { music } = player;
            music.changeToMediaAtIndex = async (index) => {
                music.element.playing = false;
                await music.clock.wait(100);
                music.goTo(index);
                music.start();
                await music.clock.wait(600);
            };
            const seek = music.seekToTime.bind(music);
            music.seekToTime = async (seconds) => {
                if (music.currentPlaybackTime === 0) {
                    await music.clock.wait(kMusicKitSeek);
                    return;
                }
                await seek(seconds);
            };
            await player.listen(1000);
            for (const press of first) await player.command(press);
            await player.listen(50);
            // MusicKit crosses into song 2 and posts am:ended 1 while Pause arrives at the daemon.
            music.element.time = 199.99;
            player.clock.advance(kStep);
            music.advance(kStep);
            await player.send('pause');
            await player.command('step 0');
            const paused = await player.listen(wait);
            assert.ok(paused.slice(5).every(({ spot, state }) => !spot && state === 'paused'),
                      `sound leaked while paused (${wait} ms wait)`);
            await player.command('play');
            const sounds = await player.listen(2000);
            const back = sounds.findIndex(({ spot }) => spot);
            assert.notEqual(back, -1, `silent after Play (${wait} ms wait)`);
            assert.ok(sounds[back].passed <= kLoadLimit,
                      `${sounds[back].passed} ms of silence after Play (${wait} ms wait)`);
            playsWithoutGap(sounds.slice(back),
                            { what: `after Pause before am:ended (${wait} ms)`, song: 2, from: 0 });
        });
    }
});

test('removing the next song mid-song never plays its leftover audio (#706)', async () => {
    // Repeat One turned on: repeats song 1 without playing any of song 2.
    await withPlayer({ at: 199 }, async (player) => {
        await player.command('repeat-one');
        const sounds = await player.listen(3000);
        assert.ok(sounds.every(({ spot }) => spot?.song !== 2), 'song 2 is never heard');
        const restart = sounds.findIndex(({ spot }) => spot?.song === 1 && spot.at < 5);
        assert.notEqual(restart, -1, 'song 1 repeats from its start');
        playsWithoutGap(sounds.slice(restart), { what: 'repeat-one', song: 1, from: 0 });
    });

    // Last song removed: stops without playing any of song 2.
    await withPlayer({ at: 199 }, async (player) => {
        await player.command('remove 1');
        const sounds = await player.listen(2000);
        assert.ok(sounds.every(({ spot }) => spot?.song !== 2), 'song 2 is never heard');
        assert.equal(sounds.at(-1).state, 'stopped');
    });

    // Repeat One on then off again: song 2 starts once from 0, with no false start.
    await withPlayer({ at: 199 }, async (player) => {
        await player.command('repeat-one');
        await player.command('repeat-off');
        const sounds = await player.listen(3000);
        const first2 = sounds.findIndex(({ spot }) => spot?.song === 2);
        assert.notEqual(first2, -1, 'song 2 plays');
        playsWithoutGap(sounds.slice(first2), { what: 'repeat-one then off', song: 2, from: 0 });
    });
});
