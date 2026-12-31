// Runs both web views' audio bridge scripts (src/pal/win32/web_audio_bridge.hpp
// and src/pal/linux/qt_web_view_script.hpp) under Node with fakes, and checks
// what Windows' script writes into the ring against the ring's layout in
// web_audio_ring.hpp (which the dump tool prints with --layout). The real
// things run in tests/test_webview2_view.cpp and tests/test_qt_web_view.cpp.
// No sound anywhere.
//
//   node web_audio_bridge.test.js <dump_web_audio_bridge>

'use strict';

const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const test = require('node:test');
const vm = require('node:vm');

const dump = process.argv[2];
const script = new vm.Script(execFileSync(dump, { encoding: 'utf8' }),
                             { filename: 'web_audio_bridge.hpp (kBridgeScript)' });
const qtSource = execFileSync(dump, ['--qt'], { encoding: 'utf8' });
const L = JSON.parse(execFileSync(dump, ['--layout'], { encoding: 'utf8' }));

async function settle() {
    for (let i = 0; i < 5; ++i) await new Promise((done) => setImmediate(done));
}

// The views a test reads a ring's buffer through.
function views(buffer, capacity) {
    return {
        words: new Int32Array(buffer, 0, L.headerBytes / 4),
        left: new Float32Array(buffer, L.headerBytes, capacity),
        right: new Float32Array(buffer, L.headerBytes + capacity * 4, capacity),
    };
}

// A ring as web_audio_ring.hpp's RingReader::create() lays it out, made in
// the realm `context` (a page's or a worklet's). `change` can spoil the header.
function ringIn(context, { generation = 1, rate = 48000, capacity = L.capacityFrames, bytes = null,
                           change = () => {} } = {}) {
    const buffer = vm.runInContext(`new ArrayBuffer(${bytes ?? L.headerBytes + 2 * capacity * 4})`,
                                   context);
    const ring = { buffer, generation, capacity, ...views(buffer, capacity) };
    const words = ring.words;
    words[0] = L.magic | 0;
    words[L.generation] = generation;
    words[L.channels] = 2;
    words[L.capacity] = capacity;
    words[L.rate] = rate;
    words[L.data] = L.headerBytes;
    change(words);
    return ring;
}

// The fake DOM and Web Audio environment shared by both web views' scripts.
function makeEnvironment({ top = true, contextRate = null, contextState = 'running',
                           transferMode = 'throw' } = {}) {
    const logs = [];
    const contexts = [];
    const nodes = [];
    const blobs = [];
    const plays = [];    // the original play() calls
    const captureListeners = [];
    const timers = new Map(); // setTimeout()s not run yet, run by runTimers()
    let lastTimer = 0;

    class HTMLMediaElement {
        constructor() {
            this.paused = true;
            this.ended = false;
            this.readyState = 0;
            this.listeners = {};
            this.crossOrigin = null;
            this.loads = [];
        }
        get src() { return this.loads.at(-1)?.src ?? ''; }
        // A load goes by what crossOrigin is when it begins.
        set src(address) { this.loads.push({ src: String(address), crossOrigin: this.crossOrigin }); }
        addEventListener(name, listener) { (this.listeners[name] ??= []).push(listener); }
        fire(name) { for (const listener of this.listeners[name] ?? []) listener({ target: this }); }
        play() { plays.push(this); return Promise.resolve(); }
    }
    class AudioContext {
        constructor(options) {
            this.options = options;
            this.sampleRate = contextRate ?? options.sampleRate;
            this.state = contextState;
            this.resumes = 0;
            this.suspends = 0;
            this.sources = [];
            this.modules = [];
            this.audioWorklet = { addModule: (url) => { this.modules.push(url); return Promise.resolve(); } };
            this.destination = { name: 'destination' };
            this.constants = [];
            this.listeners = { statechange: [], error: [] };
            contexts.push(this);
        }
        addEventListener(name, listener) { this.listeners[name].push(listener); }
        fire(name) { for (const listener of this.listeners[name]) listener(); }
        // The browser changing the state by itself.
        become(state) {
            this.state = state;
            this.fire('statechange');
        }
        createConstantSource() {
            const source = {
                offset: { value: 1 }, to: [], started: false,
                connect(node) { this.to.push(node); },
                start() { this.started = true; },
            };
            this.constants.push(source);
            return source;
        }
        resume() { ++this.resumes; this.state = 'running'; return Promise.resolve(); }
        // Like the real one, it still says 'running' until it has suspended.
        suspend() {
            ++this.suspends;
            const resumes = this.resumes;
            return Promise.resolve().then(() => { if (this.resumes === resumes) this.state = 'suspended'; });
        }
        close() { this.state = 'closed'; return Promise.resolve(); }
        createMediaElementSource(element) {
            if (this.sources.some((s) => s.element === element)) {
                throw new Error('InvalidStateError: already has a source');
            }
            const source = { element, to: [], connect(node) { this.to.push(node); } };
            this.sources.push(source);
            return source;
        }
    }
    class AudioWorkletNode {
        constructor(context, name, options) {
            this.context = context;
            this.name = name;
            this.options = options;
            this.said = []; // what the page told the worklet
            this.port = {
                postMessage: (value, transfer) => {
                    if (transfer && transfer.length > 0) {
                        if (transferMode === 'throw') throw new Error('DataCloneError: not transferable');
                        if (transferMode === 'clone') value = structuredClone(value, { transfer });
                    }
                    this.said.push(value);
                },
                onmessage: null,
            };
            nodes.push(this);
        }
    }
    class Blob {
        constructor(parts, options) { this.text = parts.join(''); this.type = options?.type; blobs.push(this); }
    }

    const page = {
        console: { log: (line) => logs.push(String(line)) },
        document: {
            addEventListener: (name, listener, capture) => {
                if (name === 'play' && capture) captureListeners.push(listener);
            },
        },
        HTMLMediaElement,
        AudioContext,
        AudioWorkletNode,
        Blob,
        setTimeout: (run, ms) => { timers.set(++lastTimer, { run, ms }); return lastTimer; },
        clearTimeout: (id) => { timers.delete(id); },
        URL: { createObjectURL: () => 'blob:https://player.invalid/1', revokeObjectURL: () => {} },
    };
    page.window = page;
    page.top = top ? page : {};
    return {
        page, logs, contexts, nodes, blobs, plays, captureListeners, timers,
        // The time every timer set so far waits for passing.
        runTimers() {
            const due = [...timers.values()];
            timers.clear();
            for (const { run } of due) run();
        },
        element: () => new HTMLMediaElement(),
    };
}

// A page in a context of its own. `webView` false is a page without WebView2 (no
// chrome.webview), `top` false a frame in the page. `canTransfer` says
// whether the fake WebView2 lets the ring's buffer go to the worklet; when
// it doesn't, the transfer throws and the page writes the ring itself, as
// most of these tests have it.
function openPage({ webView = true, top = true, contextRate = null, contextState = 'running',
                    canTransfer = false } = {}) {
    const posted = [];   // chrome.webview.postMessage()
    const released = []; // chrome.webview.releaseBuffer()
    let ringListener = null;
    const env = makeEnvironment({
        top, contextRate, contextState,
        transferMode: canTransfer ? 'clone' : 'throw',
    });
    const { page, nodes } = env;
    if (webView) {
        page.chrome = {
            webview: {
                postMessage: (message) => posted.push(message),
                releaseBuffer: (buffer) => released.push(buffer),
                addEventListener: (name, listener) => {
                    if (name === 'sharedbufferreceived') ringListener = listener;
                },
            },
        };
    }
    vm.createContext(page);
    script.runInContext(page);

    const inPage = (code) => vm.runInContext(code, page);
    return {
        ...env, posted, released,
        hasRingListener: () => ringListener !== null,
        // A ring as web_audio_ring.hpp's RingReader::create() lays it out,
        // in the page's own realm. `change` can spoil the header.
        ring: (options) => ringIn(page, options),
        // The web view posting the ring, as PostSharedBufferToScript does.
        give(ring, additional = { amAudioRing: ring.generation }) {
            ringListener({ additionalData: additional, getBuffer: () => ring.buffer });
        },
        // A planar block from the worklet: left = start + i, right = -(start + i).
        block(frames, start) {
            const block = inPage(`new Float32Array(${frames * 2})`);
            for (let i = 0; i < frames; ++i) {
                block[i] = start + i;
                block[frames + i] = -(start + i);
            }
            return block;
        },
        // The worklet sending a block to the page's thread.
        send(block) { nodes[0].port.onmessage({ data: block }); },
    };
}

// The Linux QtWebEngine page script (src/pal/linux/qt_web_view_script.hpp) in
// a context of its own, invoked as qt_web_view.cpp does.
function openQtPage({ load = 1, rate = 48000, top = true, contextRate = null,
                      contextState = 'running' } = {}) {
    const fetches = [];
    const workers = [];
    const windowListeners = {};
    const env = makeEnvironment({ top, contextRate, contextState, transferMode: 'accept' });
    const { page } = env;
    page.fetch = (address, options) => {
        fetches.push({ address, options });
        return Promise.resolve();
    };
    page.addEventListener = (name, listener) => { (windowListeners[name] ??= []).push(listener); };
    page.TextEncoder = TextEncoder;
    page.Worker = class Worker {
        constructor(url) { this.url = url; this.posted = []; this.onerror = null; workers.push(this); }
        postMessage(message, transfer) { this.posted.push({ message, transfer }); }
    };
    page.MessageChannel = class MessageChannel {
        constructor() { this.port1 = { name: 'port1' }; this.port2 = { name: 'port2' }; }
    };
    vm.createContext(page);
    new vm.Script(`${qtSource}(${load}, ${rate});`,
                  { filename: 'qt_web_view_script.hpp (kScript)' }).runInContext(page);
    return { ...env, fetches, workers, windowListeners };
}

// What a RingReader (web_audio_ring.hpp) would read now: [left, right]
// arrays, and it marks them read, as drain() does.
function drain(ring) {
    const write = ring.words[L.write] >>> 0;
    let read = ring.words[L.read] >>> 0;
    const left = [];
    const right = [];
    while (read !== write) {
        const slot = read & (ring.capacity - 1);
        left.push(ring.left[slot]);
        right.push(ring.right[slot]);
        read = (read + 1) >>> 0;
    }
    ring.words[L.read] = read | 0;
    return [left, right];
}

// As ask_for_poke(), when the drains stop.
function askForPoke(ring) { ring.words[L.poke] = 0; }

const range = (start, count) => Array.from({ length: count }, (_, i) => start + i);

// A page with the ring given and the graph ready.
async function ready(options) {
    const p = openPage(options);
    const ring = p.ring();
    p.give(ring);
    await settle();
    return { p, ring };
}

test('the ring layout is web_audio_ring.hpp\'s', () => {
    // The script's own numbers, read back through what it does in the tests
    // below; these pin the ones it can't show.
    assert.equal(L.headerBytes, 256);
    assert.equal(L.channelCount, 2);
    assert.equal(L.magic, 0x47524d41);
    assert.deepEqual([L.generation, L.channels, L.capacity, L.rate, L.data], [1, 2, 3, 4, 5]);
    assert.deepEqual([L.write, L.dropped, L.read, L.poke], [16, 17, 32, 48]);
    assert.equal(L.ringBytes, L.headerBytes + 2 * L.capacityFrames * 4);
});

test('without WebView2 the script does nothing', () => {
    const p = openPage({ webView: false });
    assert.equal(p.page.amAudioBridge, undefined);
    assert.equal(p.page.HTMLMediaElement.prototype.play.name, 'play');
    const element = p.element();
    element.play();
    assert.deepEqual(p.plays, [element]);
    assert.equal(p.captureListeners.length, 0);
    assert.equal(p.contexts.length, 0);
});

test('in a frame the script does nothing', () => {
    const p = openPage({ top: false });
    assert.equal(p.page.amAudioBridge, undefined);
    assert.ok(!p.hasRingListener());
    assert.equal(p.captureListeners.length, 0);
});

test('the ring makes the context at its rate, and a worklet that plays nowhere', async () => {
    const p = openPage();
    assert.equal(p.contexts.length, 0); // nothing until the ring comes
    const ring = p.ring({ rate: 44100 });
    p.give(ring);
    await settle();
    assert.equal(p.contexts.length, 1);
    assert.equal(p.contexts[0].options.sampleRate, 44100);
    assert.equal(p.blobs.length, 1);
    assert.match(p.blobs[0].text, /registerProcessor\('am-tap'/);
    assert.equal(p.nodes.length, 1);
    assert.equal(p.nodes[0].name, 'am-tap');
    assert.deepEqual({ ...p.nodes[0].options }, {
        numberOfInputs: 1, numberOfOutputs: 0, channelCount: 2,
        channelCountMode: 'explicit', channelInterpretation: 'speakers',
    });
    assert.equal(await p.page.amAudioBridge.context(), p.contexts[0]);
    // Nothing tapped yet, so the worklet is off.
    assert.deepEqual(p.nodes[0].said, [false]);
});

// Chromium drives a context whose output is all zeros from a timer that runs
// slow and stalls, so the worklet's blocks come in bursts (#316). The bridge
// keeps a constant far below anything audible going to the destination.
test('the context plays an inaudible constant, so its output is never all zeros', async () => {
    const p = openPage();
    p.give(p.ring({ rate: 48000 }));
    await settle();
    const context = p.contexts[0];
    assert.equal(context.constants.length, 1);
    const awake = context.constants[0];
    assert.ok(awake.started);
    assert.deepEqual(awake.to, [context.destination]);
    assert.ok(awake.offset.value > 0);
    assert.ok(awake.offset.value < 1e-10); // 200 dB under full scale
});

test('a ring that isn\'t one is given back and never written', async () => {
    const spoilers = [
        ['no magic', { change: (w) => { w[0] = 0; } }],
        ['wrong generation', { change: (w) => { w[L.generation] = 9; } }],
        ['one channel', { change: (w) => { w[L.channels] = 1; } }],
        ['odd capacity', { change: (w) => { w[L.capacity] = 1000; } }],
        ['no rate', { rate: 0 }],
        ['samples past the end', { change: (w) => { w[L.data] = 1 << 20; } }],
        ['too small', { bytes: 64 }],
    ];
    for (const [why, options] of spoilers) {
        const p = openPage();
        let ring = null;
        if (options.bytes) {
            ring = { buffer: vm.runInContext('new ArrayBuffer(64)', p.page), generation: 1 };
        } else {
            ring = p.ring(options);
        }
        p.give(ring);
        await settle();
        assert.equal(p.released.length, 1, why);
        assert.equal(p.contexts.length, 0, why);
    }
    // A buffer posted for something else isn't the bridge's business.
    const p = openPage();
    p.give(p.ring(), { other: 1 });
    p.give(p.ring(), null);
    await settle();
    assert.equal(p.released.length, 0);
    assert.equal(p.contexts.length, 0);
});

// Web Audio reads another site's media as silence unless it's loaded with CORS,
// and Apple's previews are on another site (#426).
test('media from another site is asked for with CORS before it loads', () => {
    const p = openPage();
    const loaded = (address, crossOrigin = null) => {
        const element = p.element();
        element.crossOrigin = crossOrigin;
        element.src = address;
        assert.equal(element.src, String(address));
        assert.equal(element.loads.length, 1);
        return element.loads[0].crossOrigin;
    };
    assert.equal(loaded('https://audio-ssl.example/preview.m4a'), 'anonymous');
    assert.equal(loaded('HTTPS://audio-ssl.example/preview.m4a'), 'anonymous');
    assert.equal(loaded(new URL('https://audio-ssl.example/preview.m4a')), 'anonymous');
    // What the page asked for itself stays, and so do the page's own addresses.
    assert.equal(loaded('https://audio-ssl.example/preview.m4a', 'use-credentials'), 'use-credentials');
    assert.equal(loaded('blob:https://player.invalid/1'), null);
    assert.equal(loaded(''), null);
});

test('a media element is tapped once, when it plays, and only while it plays is it on', async () => {
    const { p } = await ready();
    const element = p.element();
    element.play();
    element.play();
    assert.deepEqual(p.plays, [element, element]); // play() still plays
    const context = p.contexts[0];
    assert.equal(context.sources.length, 1);
    assert.deepEqual(context.sources[0].to, [p.nodes[0]]);
    assert.deepEqual(p.nodes[0].said, [false, false]); // paused until it says playing

    element.paused = false;
    element.fire('playing');
    assert.equal(p.nodes[0].said.at(-1), true);
    element.paused = true;
    element.fire('pause');
    assert.equal(p.nodes[0].said.at(-1), false);
    element.fire('playing');
    element.fire('ended');
    assert.equal(p.nodes[0].said.at(-1), false);
    element.fire('playing');
    element.fire('emptied');
    assert.equal(p.nodes[0].said.at(-1), false);
    element.paused = false;
    element.fire('playing');
    element.fire('waiting'); // for a part of the song that hasn't arrived
    assert.equal(p.nodes[0].said.at(-1), false);
    element.fire('playing');
    assert.equal(p.nodes[0].said.at(-1), true);

    // One that starts by itself (autoplay) is tapped from the play event.
    const other = p.element();
    p.captureListeners[0]({ target: other });
    assert.equal(context.sources.length, 2);
    p.captureListeners[0]({ target: {} }); // not a media element
    assert.equal(context.sources.length, 2);
});

test('an element that played before the ring came is tapped once it has', async () => {
    const p = openPage();
    const element = p.element();
    element.play();
    element.paused = false;
    element.fire('playing');
    assert.equal(p.contexts.length, 0);
    p.give(p.ring());
    await settle();
    assert.equal(p.contexts[0].sources.length, 1);
    assert.equal(p.contexts[0].sources[0].element, element);
    assert.equal(p.nodes[0].said.at(-1), true);
});

test('an element still waiting or already ended when connected stays off', async () => {
    const p = openPage();
    const loading = p.element();
    loading.play();
    loading.paused = false;
    loading.readyState = 2; // HAVE_CURRENT_DATA: waiting for the next part
    const finished = p.element();
    finished.play();
    finished.paused = false;
    finished.ended = true;
    finished.readyState = 4;
    p.give(p.ring());
    await settle();
    assert.equal(p.nodes[0].said.at(-1), false);

    loading.readyState = 3;
    loading.fire('playing');
    assert.equal(p.nodes[0].said.at(-1), true);

    // An element already playing before tap() is on right away.
    const { p: q } = await ready();
    const already = q.element();
    already.paused = false;
    already.readyState = 3;
    q.captureListeners[0]({ target: already });
    assert.equal(q.nodes[0].said.at(-1), true);
});

test('a suspended context is resumed when something plays', async () => {
    const { p } = await ready({ contextState: 'suspended' });
    const element = p.element();
    element.play();
    assert.equal(p.contexts[0].resumes, 1);
    p.contexts[0].state = 'suspended';
    element.fire('playing');
    assert.equal(p.contexts[0].resumes, 2);
});

test('the context is suspended once nothing has played for a while, and resumed to play', async () => {
    const { p } = await ready();
    const context = p.contexts[0];
    assert.deepEqual([...p.timers.values()].map((t) => t.ms), [2000]);
    p.runTimers(); // nothing has ever played
    await settle();
    assert.equal(context.state, 'suspended');
    assert.equal(p.timers.size, 0); // and nothing is left ticking

    const element = p.element();
    element.play();
    element.paused = false;
    assert.equal(context.state, 'running'); // before it says playing
    element.fire('playing');
    assert.equal(p.timers.size, 0);

    // A short pause, as in a seek, doesn't suspend it.
    element.paused = true;
    element.fire('pause');
    assert.equal(p.timers.size, 1);
    element.paused = false;
    element.fire('playing');
    assert.equal(p.timers.size, 0);
    assert.equal(context.suspends, 1);
    assert.equal(context.resumes, 1);

    element.paused = true;
    element.fire('pause');
    p.runTimers();
    assert.equal(context.suspends, 2);
    // Played before the suspend is done: the state still says running.
    assert.equal(context.state, 'running');
    element.play();
    element.paused = false;
    assert.equal(context.resumes, 2);
    await settle();
    assert.equal(context.state, 'running');
});

test('a context that lost the sound card is resumed until it holds (#613)', async () => {
    const { p } = await ready();
    const context = p.contexts[0];
    p.page.amAudioBridge.tap({ connect() {} });
    const before = context.resumes;
    context.become('suspended');
    await settle();
    // A resume does nothing after one that failed, unless it's suspended first.
    assert.equal(context.suspends, 1);
    assert.equal(context.resumes, before + 1);
    // The card is still taken: once a second, not in a loop.
    context.become('suspended');
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, before + 1);
    assert.deepEqual([...p.timers.values()].map((t) => t.ms), [1000]);
    p.runTimers();
    await settle();
    assert.equal(context.resumes, before + 2);
    p.runTimers(); // it holds
    await settle();
    assert.equal(context.resumes, before + 2);
    assert.equal(p.timers.size, 0);
    // And the next time it's lost.
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, before + 3);
});

test('playing while the sound card is taken is tried again too (#613)', async () => {
    const { p } = await ready();
    const context = p.contexts[0];
    context.become('suspended'); // lost while nothing plays
    await settle();
    assert.equal(context.resumes, 0);
    const element = p.element();
    element.play();
    element.paused = false;
    assert.equal(context.resumes, 1);
    context.state = 'suspended'; // that one failed, which only an error says
    context.fire('error');
    await settle();
    assert.equal(context.resumes, 2);
    assert.equal(context.suspends, 1);
    assert.equal(context.state, 'running');
});

test('a context that\'s suspended with nothing playing stays so', async () => {
    const { p } = await ready();
    const context = p.contexts[0];
    const before = context.resumes;
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, before);
    // Playing resumes it, as ever, and our own suspend isn't undone.
    const element = p.element();
    element.play();
    element.paused = false;
    element.fire('playing');
    assert.equal(context.state, 'running');
    element.paused = true;
    element.fire('pause');
    p.runTimers();
    await settle();
    const resumes = context.resumes;
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, resumes);
});

test('the context isn\'t suspended while an element is still loading', async () => {
    const { p } = await ready();
    const element = p.element();
    element.play();
    element.paused = false; // asked to play, no 'playing' yet
    p.runTimers();
    p.runTimers();
    assert.equal(p.contexts[0].suspends, 0);
    element.paused = true; // given up
    p.runTimers();
    assert.equal(p.contexts[0].suspends, 1);
});

test('a tapped node keeps the context running', async () => {
    const { p } = await ready();
    p.page.amAudioBridge.tap({ connect() {} });
    assert.equal(p.timers.size, 0);
    assert.equal(p.contexts[0].suspends, 0);
});

test('a context that can\'t run at the ring\'s rate taps nothing', async () => {
    const p = openPage({ contextRate: 48000 });
    p.give(p.ring({ rate: 44100 }));
    await settle();
    assert.equal(p.nodes.length, 0);
    assert.equal(p.contexts[0].state, 'closed'); // not left running
    await assert.rejects(p.page.amAudioBridge.context());
    assert.ok(p.logs.some((line) => line.includes('no audio')));
});

test('amAudioBridge.tap() sends any node, and it\'s on while tapped', async () => {
    const { p, ring } = await ready();
    const node = { to: [], connect(to) { this.to.push(to); } };
    p.page.amAudioBridge.tap(node);
    assert.deepEqual(node.to, [p.nodes[0]]);
    assert.equal(p.nodes[0].said.at(-1), true);
    p.send(p.block(128, 0));
    assert.deepEqual(drain(ring), [range(0, 128), range(0, 128).map((x) => -x)]);
});

test('blocks go into the ring in order, and each poke names the ring', async () => {
    const { p, ring } = await ready();
    p.send(p.block(128, 0));
    assert.equal(ring.words[L.write], 128);
    assert.deepEqual(p.posted, [1]);
    assert.equal(ring.words[L.poke], 1);
    p.send(p.block(128, 128)); // a poke is on its way already
    assert.deepEqual(p.posted, [1]);
    assert.deepEqual(drain(ring), [range(0, 256), range(0, 256).map((x) => -x)]);
    p.send(p.block(128, 256)); // the drains go on by themselves
    assert.deepEqual(p.posted, [1]);
    askForPoke(ring);
    p.send(p.block(128, 384));
    assert.deepEqual(p.posted, [1, 1]);
    assert.deepEqual(drain(ring)[0], range(256, 256));
    // Nothing that isn't a block is written.
    p.send('hello');
    p.send(null);
    assert.deepEqual(drain(ring)[0], []);
});

test('blocks wrap around the end of the ring, and the indexes round 2^32', async () => {
    const p = openPage();
    const ring = p.ring({ capacity: 512 });
    p.give(ring);
    await settle();
    // Both indexes just short of the end of the ring and of 2^32.
    const start = 0xffffffff - 63;
    ring.words[L.write] = start | 0;
    ring.words[L.read] = start | 0;
    p.send(p.block(128, 1000)); // slots 448..511, then 0..63; the index wraps too
    assert.equal(ring.words[L.write] >>> 0, (start + 128) >>> 0);
    assert.equal(ring.left[511], 1063);
    assert.equal(ring.left[0], 1064);
    assert.equal(ring.right[0], -1064);
    assert.deepEqual(drain(ring), [range(1000, 128), range(1000, 128).map((x) => -x)]);
});

test('a block that doesn\'t fit is dropped and counted, and pokes', async () => {
    const p = openPage();
    const ring = p.ring({ capacity: 512 });
    p.give(ring);
    await settle();
    for (let i = 0; i < 4; ++i) p.send(p.block(128, i * 128));
    assert.equal(ring.words[L.write], 512);
    const pokes = p.posted.length;
    p.send(p.block(128, 512));
    assert.equal(ring.words[L.write], 512);
    assert.equal(ring.words[L.dropped], 128);
    assert.equal(p.posted.length, pokes + 1); // pokes even though one is on its way
    assert.deepEqual(drain(ring)[0], range(0, 512));
    // A read index that makes no sense counts as full too.
    ring.words[L.read] = 4000;
    p.send(p.block(128, 0));
    assert.equal(ring.words[L.dropped], 256);
});

test('over half full, every block pokes', async () => {
    const p = openPage();
    const ring = p.ring({ capacity: 1024 });
    p.give(ring);
    await settle();
    for (let i = 0; i < 4; ++i) p.send(p.block(128, 0)); // half: one poke
    assert.equal(p.posted.length, 1);
    p.send(p.block(128, 0));
    p.send(p.block(128, 0));
    assert.equal(p.posted.length, 3);
});

test('a ring whose generation changed is not written any more', async () => {
    const { p, ring } = await ready();
    p.send(p.block(128, 0));
    drain(ring);
    ring.words[L.generation] = 2; // the web view's next ring, on this memory
    p.send(p.block(128, 128));
    assert.equal(ring.words[L.write], 128);
    assert.deepEqual(drain(ring)[0], []);
    p.send(p.block(128, 256));
    assert.equal(ring.words[L.write], 128);
});

test('a retired ring (generation 0) is not written, and a generation past 2^31 is fine', async () => {
    const { p, ring } = await ready();
    ring.words[L.generation] = 0; // RingReader::retire()
    ring.words[L.magic] = 0;
    p.send(p.block(128, 0));
    assert.equal(ring.words[L.write], 0);
    assert.deepEqual(p.posted, []);

    const q = openPage();
    const big = q.ring({ generation: 0x80000001 | 0 });
    q.give(big, { amAudioRing: 0x80000001 });
    await settle();
    assert.equal(q.released.length, 0);
    q.send(q.block(128, 0));
    assert.equal(big.words[L.write], 128);
    assert.deepEqual(q.posted, [0x80000001]);
});

test('a second ring replaces the first, which is given back', async () => {
    const { p, ring } = await ready();
    const next = p.ring({ generation: 2 });
    p.give(next);
    await settle();
    assert.deepEqual(p.released, [ring.buffer]);
    assert.equal(p.contexts.length, 1); // the same context
    p.send(p.block(128, 0));
    assert.equal(ring.words[L.write], 0);
    assert.equal(next.words[L.write], 128);
    assert.deepEqual(p.posted, [2]);
});

test('the worklet sends 2-channel planar blocks while on, and keeps running', () => {
    const p = openPage();
    const sent = [];
    let processor = null;
    const worklet = {
        AudioWorkletProcessor: class { constructor() { this.port = { postMessage: (b, t) => sent.push({ b, t }) }; } },
        registerProcessor: (name, made) => { processor = { name, made }; },
    };
    vm.createContext(worklet);
    p.give(p.ring());
    return settle().then(() => {
        vm.runInContext(p.blobs[0].text, worklet);
        assert.equal(processor.name, 'am-tap');
        const tap = new processor.made();
        const left = new Float32Array(128).fill(0.25);
        const right = new Float32Array(128).fill(-0.5);
        assert.equal(tap.process([[left, right]]), true);
        assert.equal(sent.length, 0); // off until the page says
        tap.port.onmessage({ data: true });
        assert.equal(tap.process([[left, right]]), true);
        assert.equal(sent.length, 1);
        assert.equal(sent[0].b.length, 256);
        assert.equal(sent[0].b[0], 0.25);
        assert.equal(sent[0].b[128], -0.5);
        assert.equal(sent[0].t.length, 1);
        assert.equal(sent[0].t[0], sent[0].b.buffer); // handed over, not copied
        // Mono goes to both sides; no input at all sends nothing.
        tap.process([[left]]);
        assert.equal(sent[1].b[128], 0.25);
        assert.equal(tap.process([[]]), true);
        assert.equal(tap.process([]), true);
        assert.equal(sent.length, 2);
        tap.port.onmessage({ data: false });
        tap.process([[left, right]]);
        assert.equal(sent.length, 2);
    });
});

// The worklet's code from the page's blob, in a realm of its own, as the
// audio thread runs it. `sent` gets what it posts to the page.
function worklet(p) {
    const sent = [];
    let made = null;
    const scope = {
        AudioWorkletProcessor: class {
            constructor() { this.port = { postMessage: (m, t) => sent.push({ m, t }) }; }
        },
        registerProcessor: (name, processor) => { made = processor; },
    };
    vm.createContext(scope);
    vm.runInContext(p.blobs[0].text, scope);
    return { scope, sent, tap: () => new made() };
}

test('the page hands the ring to the worklet when WebView2 lets it go, and stops writing it', async () => {
    const { p, ring } = await ready({ canTransfer: true });
    const handed = p.nodes[0].said[0];
    assert.equal(handed.generation, 1);
    assert.equal(handed.capacity, L.capacityFrames);
    assert.equal(handed.data, L.headerBytes);
    assert.equal(handed.ring.byteLength, L.ringBytes);
    assert.equal(ring.buffer.byteLength, 0); // moved, not copied: the page's is gone
    assert.equal(p.nodes[0].said.at(-1), false); // and the worklet is still off
    assert.ok(!p.logs.some((line) => line.includes('can\'t have the ring')));

    // A block the worklet sent before it had the ring has nowhere to go.
    p.send(p.block(128, 0));
    assert.deepEqual(p.posted, []);
    // The worklet asks for each poke with the ring's generation.
    p.send(1);
    assert.deepEqual(p.posted, [1]);
    p.send(2); // not this ring's
    assert.deepEqual(p.posted, [1]);
});

test('if WebView2 won\'t let the ring go, the page writes it as before', async () => {
    const { p, ring } = await ready();
    assert.ok(p.logs.some((line) => line.includes('can\'t have the ring')));
    assert.ok(!p.nodes[0].said.some((m) => typeof m === 'object' && m !== null));
    p.send(p.block(128, 0));
    assert.equal(ring.words[L.write], 128);
    assert.deepEqual(p.posted, [1]);
    drain(ring);
    p.send(1); // only the worklet's ring is poked for on its say-so
    assert.deepEqual(p.posted, [1]);
});

test('a second ring goes to the worklet too, and the first isn\'t the page\'s to give back', async () => {
    const { p } = await ready({ canTransfer: true });
    p.give(p.ring({ generation: 2 }));
    await settle();
    assert.deepEqual(p.released, []);
    const rings = p.nodes[0].said.filter((m) => typeof m === 'object' && m !== null);
    assert.deepEqual(rings.map((m) => m.generation), [1, 2]);
    p.send(1); // the old one's
    p.send(2);
    assert.deepEqual(p.posted, [2]);
});

test('with the ring, the worklet writes into it itself and asks the page to poke', async () => {
    const p = openPage();
    p.give(p.ring());
    await settle();
    const w = worklet(p);
    const tap = w.tap();
    const ring = ringIn(w.scope, { capacity: 512 });
    tap.port.onmessage({ data: { ring: ring.buffer, generation: 1, capacity: 512, data: L.headerBytes } });
    const left = Float32Array.from(range(0, 128));
    const right = left.map((x) => -x);
    const pokes = () => w.sent.filter((s) => s.m === 1).length;

    tap.process([[left, right]]);
    assert.equal(ring.words[L.write], 0); // off until the page says
    tap.port.onmessage({ data: true });
    assert.equal(tap.process([[left, right]]), true);
    assert.equal(ring.words[L.write], 128);
    assert.equal(pokes(), 1);
    assert.equal(ring.words[L.poke], 1);
    tap.process([[left, right]]); // a poke is on its way already
    assert.equal(pokes(), 1);
    assert.deepEqual(drain(ring), [[...range(0, 128), ...range(0, 128)],
                                   [...range(0, 128), ...range(0, 128)].map((x) => -x)]);
    assert.equal(w.sent.length, 1); // no blocks to the page: only the poke

    askForPoke(ring);
    // The drains stopped, so it asks again; over half full, every block asks; a block
    // that doesn't fit is dropped, counted, and asks too. The ring wraps.
    for (let i = 0; i < 5; ++i) tap.process([[left, right]]);
    assert.equal(ring.words[L.write], 256 + 512);
    assert.equal(ring.words[L.dropped], 128);
    assert.equal(pokes(), 1 + 4);
    assert.deepEqual(drain(ring)[0], [...range(0, 128), ...range(0, 128), ...range(0, 128),
                                      ...range(0, 128)]);
    // Mono goes to both sides.
    tap.process([[left]]);
    assert.deepEqual(drain(ring), [range(0, 128), range(0, 128)]);
});

test('the worklet lets go of a retired ring, and anything that isn\'t a ring', async () => {
    const p = openPage();
    p.give(p.ring());
    await settle();
    const w = worklet(p);
    const tap = w.tap();
    tap.port.onmessage({ data: true });
    tap.port.onmessage({ data: { ring: 'nope' } });
    tap.port.onmessage({ data: null });
    const left = new Float32Array(128).fill(0.25);
    tap.process([[left, left]]);
    assert.equal(w.sent.length, 1);
    assert.equal(w.sent[0].m.length, 256); // a block for the page, so no ring

    const ring = ringIn(w.scope, { capacity: 512 });
    tap.port.onmessage({ data: { ring: ring.buffer, generation: 1, capacity: 512, data: L.headerBytes } });
    tap.process([[left, left]]);
    assert.equal(ring.words[L.write], 128);
    ring.words[L.generation] = 0; // RingReader::retire()
    ring.words[L.magic] = 0;
    const before = w.sent.length;
    tap.process([[left, left]]);
    assert.equal(ring.words[L.write], 128);
    assert.equal(w.sent.length, before); // no poke for a retired ring
    // From now on blocks are dropped in the worklet: the page has no ring to
    // write either, so nothing is made or posted for it.
    for (let i = 0; i < 10; ++i) tap.process([[left, left]]);
    assert.equal(ring.words[L.write], 128);
    assert.equal(w.sent.length, before);

    // The next ring is written again.
    const next = ringIn(w.scope, { generation: 2, capacity: 512 });
    tap.port.onmessage({ data: { ring: next.buffer, generation: 2, capacity: 512, data: L.headerBytes } });
    tap.process([[left, left]]);
    assert.equal(next.words[L.write], 128);
    assert.equal(w.sent.at(-1).m, 2); // and pokes for it
});

test('QtWebEngine: a context that lost the sound card is resumed until it holds (#648)', async () => {
    const p = openQtPage();
    await settle();
    const context = p.contexts[0];
    const element = p.element();
    element.play();
    element.paused = false;
    element.fire('playing');
    const before = context.resumes;

    context.become('suspended');
    await settle();
    assert.equal(context.suspends, 1);
    assert.equal(context.resumes, before + 1);
    // Still gone: once a second, not in a tight loop.
    context.become('suspended');
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, before + 1);
    assert.deepEqual([...p.timers.values()].map((t) => t.ms), [1000]);
    p.runTimers();
    await settle();
    assert.equal(context.resumes, before + 2);
    p.runTimers(); // it holds
    await settle();
    assert.equal(context.resumes, before + 2);
    assert.equal(p.timers.size, 0);
    // And the next time it's lost.
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, before + 3);
});

test('QtWebEngine: playing while the sound card is gone is tried again too (#648)', async () => {
    const p = openQtPage();
    await settle();
    const context = p.contexts[0];
    context.become('suspended'); // lost while nothing plays
    await settle();
    assert.equal(context.resumes, 0);
    const element = p.element();
    element.play();
    element.paused = false;
    assert.equal(context.resumes, 1);
    context.state = 'suspended'; // that resume failed, which only an error says
    context.fire('error');
    await settle();
    assert.equal(context.resumes, 2);
    assert.equal(context.suspends, 1);
    assert.equal(context.state, 'running');
});

test('QtWebEngine: a context that\'s suspended with nothing playing stays so (#648)', async () => {
    const p = openQtPage();
    await settle();
    const context = p.contexts[0];
    const before = context.resumes;
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, before);
    // Playing resumes it, and our own rest() suspend isn't undone.
    const element = p.element();
    element.play();
    element.paused = false;
    element.fire('playing');
    assert.equal(context.state, 'running');
    element.paused = true;
    element.fire('pause');
    p.runTimers();
    await settle();
    const resumes = context.resumes;
    context.become('suspended');
    await settle();
    assert.equal(context.resumes, resumes);
});

// The QtWebEngine worklet, 128 frames at a time as Chromium runs it. `heard`
// is what it sent since the last look, as [level, frames] of the left side.
async function openQtTap() {
    const p = openQtPage();
    await settle();
    const { scope, sent, tap } = worklet(p);
    scope.currentFrame = 0;
    const made = tap();
    made.port.onmessage({ data: { out: { postMessage: (m) => sent.push({ m }) } } });
    return {
        say: (on) => made.port.onmessage({ data: on }),
        play(level, blocks = 1) {
            for (let i = 0; i < blocks; ++i) {
                const side = new Float32Array(128).fill(level);
                made.process([[side, side]]);
                scope.currentFrame += 128;
            }
        },
        heard() {
            const runs = [];
            for (const { m } of sent.splice(0)) {
                for (const level of m.subarray(0, m.length / 2)) {
                    if (runs.at(-1)?.[0] === level) ++runs.at(-1)[1]; else runs.push([level, 1]);
                }
            }
            return runs;
        },
    };
}

test('QtWebEngine: the old song\'s last bit stays out, however often the page says it stopped', async () => {
    const t = await openQtTap();
    t.say(true);
    t.play(0.5, 32);
    assert.deepEqual(t.heard(), [[0, 128], [0.5, 4096]]);
    // 'pause', then 'emptied' as the next song goes in, both before Chromium
    // runs the worklet again.
    t.say(false);
    t.say(false);
    t.play(0.5, 2);
    t.play(0, 30);
    assert.deepEqual(t.heard(), []);
    // The next song is loud before the page says it plays.
    t.play(0.25, 32);
    assert.deepEqual(t.heard(), [[0, 128], [0.25, 4096]]);
});

test('QtWebEngine: what\'s left of the old song can come after a run of zeros', async () => {
    const t = await openQtTap();
    t.say(true);
    t.play(0.5, 32);
    t.heard();
    t.say(false);
    t.play(0, 32);
    t.say(true);
    t.play(0.5, 2);
    t.play(0, 1);
    t.play(0.25, 29);
    t.say(false);
    assert.deepEqual(t.heard(), [[0, 128], [0.25, 29 * 128]]);
});

test('QtWebEngine: a song that starts right behind the last one loses next to nothing', async () => {
    const t = await openQtTap();
    t.say(true);
    t.play(0.5, 32);
    t.heard();
    t.say(false);
    t.say(true);
    t.play(0.25, 32);
    assert.deepEqual(t.heard(), [[0, 128], [0.25, 4096 - 512]]);
});

test('QtWebEngine: a song after a while of silence is whole', async () => {
    const t = await openQtTap();
    t.say(true);
    t.play(0.5, 32);
    t.heard();
    t.say(false);
    t.play(0, 64);
    t.play(0.25, 32);
    assert.deepEqual(t.heard(), [[0, 128], [0.25, 4096]]);
});
