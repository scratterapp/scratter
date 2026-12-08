#pragma once

// The page's half of the Windows web view's audio bridge (#200 step 4, spec
// 3.1.2, "route 2"). webview2_view.cpp adds it to every page of the web view's
// window (AddScriptToExecuteOnDocumentCreated, so it runs before the page's
// own scripts), and never to the sign-in popup. CEF never sees it: CEF has its
// own audio handler, and the player page itself is the same on both.
//
// What it does, in the window's top frame only:
//
//   1. Waits for the ring: once a page has loaded, the web view posts it a
//      shared buffer (PostSharedBufferToScript) laid out as
//      web_audio_ring.hpp says, with {"amAudioRing": <generation>}. Its
//      header carries the sink's rate.
//   2. Makes `new AudioContext({ sampleRate: <that rate> })`, so the browser
//      resamples, as CEF does, and an AudioWorkletNode with no outputs:
//      nothing it gets plays out loud (and the web view is muted besides).
//   3. Taps every media element the page plays (HTMLMediaElement's play(),
//      and the play event for one that starts by itself): its audio goes
//      through createMediaElementSource into the worklet, and only there. An
//      element that played before the ring came is tapped once it has.
//      window.amAudioBridge.tap(node) taps any other AudioNode of
//      amAudioBridge.context(), for pages that make their own sound (the
//      tests' tone).
//   4. The worklet sends each 128-frame block, two channels, planar, to this
//      thread through its MessagePort, while something tapped is playing;
//      this thread copies it into the ring and pokes the web view with
//      postMessage(<generation>), a number, so it's never taken for a page's
//      am: line. The web view's thread drains the ring into on_audio().
//
// A block that doesn't fit is dropped and counted in the ring; one for a ring
// whose header no longer has this page's generation isn't written at all.
// The audio only ever goes to our own output: nothing here keeps, saves or
// sends it anywhere else.
//
// The worklet's code is a string here, loaded from a blob: address, since the
// page has nowhere else to load it from. tests/web_audio_bridge.test.js runs
// all of it under Node with fakes. Kept under MSVC's 16 KB per literal.

#include <string_view>

namespace am::pal::web_audio {

inline constexpr std::string_view kBridgeScript = R"js((() => {
'use strict';
const webview = window.chrome && window.chrome.webview;
if (window.top !== window || !webview || window.amAudioBridge) return;

// The ring's header words (web_audio_ring.hpp).
const kMagic = 0x47524d41;
const W = {
  magic: 0, generation: 1, channels: 2, capacity: 3, rate: 4, data: 5,
  write: 16, dropped: 17, read: 32, poke: 48,
};
const kHeaderBytes = 256;

const kWorklet = `
class AmTap extends AudioWorkletProcessor {
  constructor() {
    super();
    this.on = false;
    this.port.onmessage = (e) => { this.on = e.data === true; };
  }
  process(inputs) {
    const input = inputs[0];
    if (this.on && input && input.length > 0) {
      const frames = input[0].length;
      const block = new Float32Array(frames * 2);
      block.set(input[0], 0);
      block.set(input[input.length > 1 ? 1 : 0], frames);
      this.port.postMessage(block, [block.buffer]);
    }
    return true;
  }
}
registerProcessor('am-tap', AmTap);
`;

let ring = null;     // the ring the web view gave this page
let starting = null; // the graph on its way: a promise
let graph = null;    // { context, node }, once it's ready
const waiting = [];  // taps from before the graph was ready
const tapped = new WeakSet();
const playing = new Set(); // tapped elements playing now
let nodes = 0;       // tapped AudioNodes, which are on while tapped
let contextReady = null;
let contextFailed = null;
const contextPromise = new Promise((resolve, reject) => {
  contextReady = resolve;
  contextFailed = reject;
});
contextPromise.catch(() => {});

const log = (text) => console.log(`audio bridge: ${text}`);

function poke(r, anyway) {
  if (Atomics.load(r.words, W.poke) === 0 || anyway) {
    Atomics.store(r.words, W.poke, 1);
    webview.postMessage(r.generation);
  }
}

// Copies one planar block (left then right) into the ring.
function write(block) {
  const r = ring;
  if (!r || !(block instanceof Float32Array) || block.length < 2) return;
  if ((Atomics.load(r.words, W.generation) >>> 0) !== r.generation) {
    ring = null; // not ours any more
    return;
  }
  const frames = block.length >> 1;
  const head = Atomics.load(r.words, W.write) >>> 0;
  const tail = Atomics.load(r.words, W.read) >>> 0;
  const used = (head - tail) >>> 0;
  if (used > r.capacity || frames > r.capacity - used) {
    Atomics.add(r.words, W.dropped, frames);
    poke(r, true);
    return;
  }
  const at = head & (r.capacity - 1);
  const first = Math.min(frames, r.capacity - at);
  for (let c = 0; c < 2; ++c) {
    const from = c * frames;
    r.channels[c].set(block.subarray(from, from + first), at);
    if (first < frames) r.channels[c].set(block.subarray(from + first, from + frames), 0);
  }
  Atomics.store(r.words, W.write, (head + frames) | 0);
  poke(r, used + frames > r.capacity / 2);
}

// Tells the worklet whether anything tapped is playing.
function update() {
  if (graph) graph.node.port.postMessage(playing.size > 0 || nodes > 0);
}

function connect(what) {
  const { context, node } = graph;
  try {
    if (what instanceof HTMLMediaElement) {
      context.createMediaElementSource(what).connect(node);
      if (!what.paused) playing.add(what);
    } else {
      what.connect(node);
      ++nodes;
    }
  } catch (e) {
    log(`can't tap it: ${e && e.message}`);
    return;
  }
  update();
  if (context.state !== 'running') context.resume().catch(() => {});
}

function tap(what) {
  if (tapped.has(what)) return;
  tapped.add(what);
  if (what instanceof HTMLMediaElement) {
    what.addEventListener('playing', () => {
      playing.add(what);
      update();
      if (graph && graph.context.state !== 'running') graph.context.resume().catch(() => {});
    });
    const stopped = () => { playing.delete(what); update(); };
    what.addEventListener('pause', stopped);
    what.addEventListener('ended', stopped);
    what.addEventListener('emptied', stopped);
  }
  if (graph) {
    connect(what);
  } else {
    waiting.push(what);
  }
}

async function start(rate) {
  const context = new AudioContext({ sampleRate: rate, latencyHint: 'playback' });
  if (context.sampleRate !== rate) {
    context.close().catch(() => {});
    throw new Error(`the context runs at ${context.sampleRate} Hz`);
  }
  const url = URL.createObjectURL(new Blob([kWorklet], { type: 'text/javascript' }));
  try {
    await context.audioWorklet.addModule(url);
  } finally {
    URL.revokeObjectURL(url);
  }
  const node = new AudioWorkletNode(context, 'am-tap', {
    numberOfInputs: 1,
    numberOfOutputs: 0,
    channelCount: 2,
    channelCountMode: 'explicit',
    channelInterpretation: 'speakers',
  });
  node.port.onmessage = (e) => write(e.data);
  return { context, node };
}

webview.addEventListener('sharedbufferreceived', (e) => {
  const info = e.additionalData;
  if (!info || typeof info.amAudioRing !== 'number') return;
  const buffer = e.getBuffer();
  const bad = (why) => {
    log(`the ring won't do: ${why}`);
    webview.releaseBuffer(buffer);
  };
  if (!(buffer instanceof ArrayBuffer) || buffer.byteLength < kHeaderBytes) {
    return bad('too small');
  }
  const words = new Int32Array(buffer, 0, kHeaderBytes / 4);
  const generation = Atomics.load(words, W.generation) >>> 0;
  const channels = Atomics.load(words, W.channels);
  const capacity = Atomics.load(words, W.capacity);
  const rate = Atomics.load(words, W.rate);
  const data = Atomics.load(words, W.data);
  if ((Atomics.load(words, W.magic) >>> 0) !== kMagic) return bad('no magic');
  if (generation !== info.amAudioRing || generation === 0) return bad('wrong generation');
  if (channels !== 2) return bad('not two channels');
  if (capacity <= 0 || (capacity & (capacity - 1)) !== 0) return bad('odd capacity');
  if (rate <= 0) return bad('no rate');
  if (data < kHeaderBytes || data % 4 !== 0 || data + channels * capacity * 4 > buffer.byteLength) {
    return bad('samples out of bounds');
  }
  if (ring) webview.releaseBuffer(ring.buffer);
  ring = {
    buffer, words, generation, capacity,
    channels: [new Float32Array(buffer, data, capacity),
               new Float32Array(buffer, data + capacity * 4, capacity)],
  };
  if (starting) return; // the context keeps the rate it started with
  starting = start(rate).then((made) => {
    graph = made;
    for (const what of waiting.splice(0)) connect(what);
    update();
    contextReady(made.context);
  }, (e) => {
    log(`no audio: ${e && e.message}`);
    contextFailed(e);
  });
});

const play = HTMLMediaElement.prototype.play;
HTMLMediaElement.prototype.play = function (...args) {
  tap(this);
  return play.apply(this, args);
};
document.addEventListener('play', (e) => {
  if (e.target instanceof HTMLMediaElement) tap(e.target);
}, true);

Object.defineProperty(window, 'amAudioBridge', {
  value: Object.freeze({
    // The AudioContext the bridge taps into, once the ring has come.
    context: () => contextPromise,
    // Sends an AudioNode of that context to the ring too.
    tap: (node) => tap(node),
  }),
});
})();
)js";

} // namespace am::pal::web_audio
