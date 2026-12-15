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
//      nothing it gets plays out loud. The context's own output is a
//      constant far below anything audible, so Chromium keeps it on the sound
//      card's clock (#316).
//   3. Taps every media element the page plays (HTMLMediaElement's play(),
//      and the play event for one that starts by itself): its audio goes
//      through createMediaElementSource into the worklet, and only there. An
//      element that played before the ring came is tapped once it has.
//      window.amAudioBridge.tap(node) taps any other AudioNode of
//      amAudioBridge.context(), for pages that make their own sound (the
//      tests' tone).
//   4. Hands the ring over to the worklet (postMessage with the buffer in
//      its transfer list), so the worklet writes each 128-frame block, two
//      channels, straight into the ring from the audio thread, while
//      something tapped is playing. The blocks no longer go through the
//      page's own thread: MusicKit keeps it busy for 250 ms at a time now
//      and then, and blocks that went through it waited that long (#316).
//      The worklet can't reach the web view, so when it wants to poke it
//      asks this thread, which pokes with postMessage(<generation>), a
//      number, so it's never taken for a page's am: line. The web view's
//      thread drains the ring into on_audio(), on every poke and on a timer
//      while audio is coming, so a poke held up by a busy page doesn't hold
//      up the audio. The timer does stop after ~1.5 s with nothing in the
//      ring, and only a poke starts it again, so the first poke after a
//      pause still goes through this thread: a busy page can delay the
//      restart, and the blocks wait in the ring (~680 ms of room) until then.
//
//      If WebView2 won't hand the buffer over (the transfer throws), it
//      stays with this thread, and the worklet sends its blocks here through
//      its MessagePort for this thread to copy into the ring, as before.
//
// A block that doesn't fit is dropped and counted in the ring; one for a ring
// whose header no longer has this page's generation isn't written at all.
// The writer, whichever thread it is, runs the same writeRing() below: the
// worklet's code gets a copy of it.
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

// The views of a ring the checks below have passed.
function ringViews(buffer, generation, capacity, data) {
  return {
    buffer, generation, capacity, data,
    words: new Int32Array(buffer, 0, kHeaderBytes / 4),
    channels: [new Float32Array(buffer, data, capacity),
               new Float32Array(buffer, data + capacity * 4, capacity)],
  };
}

// Writes one block, `left` and `right` of the same length, into ring `r`.
// Returns how many frames the ring holds after it, -1 if the block didn't
// fit (dropped and counted), or -2 if the ring isn't this page's any more
// (nothing written).
function writeRing(r, left, right) {
  if ((Atomics.load(r.words, W.generation) >>> 0) !== r.generation) return -2;
  const frames = left.length;
  const head = Atomics.load(r.words, W.write) >>> 0;
  const tail = Atomics.load(r.words, W.read) >>> 0;
  const used = (head - tail) >>> 0;
  if (used > r.capacity || frames > r.capacity - used) {
    Atomics.add(r.words, W.dropped, frames);
    return -1;
  }
  const at = head & (r.capacity - 1);
  const first = Math.min(frames, r.capacity - at);
  const sides = [left, right];
  for (let c = 0; c < 2; ++c) {
    r.channels[c].set(sides[c].subarray(0, first), at);
    if (first < frames) r.channels[c].set(sides[c].subarray(first, frames), 0);
  }
  Atomics.store(r.words, W.write, (head + frames) | 0);
  return used + frames;
}

// Whether the writer pokes after writeRing() said `held`: when no poke is
// on its way, and always when the ring is over half full or dropped a
// block, in case one got lost (web_audio_ring.hpp). Marks the poke sent.
function shouldPoke(r, held) {
  if (Atomics.load(r.words, W.poke) === 0 || held < 0 || held > r.capacity / 2) {
    Atomics.store(r.words, W.poke, 1);
    return true;
  }
  return false;
}

// The worklet gets its own copies of the three functions above.
const kWorklet = `
const W = ${JSON.stringify(W)};
const kHeaderBytes = ${kHeaderBytes};
${ringViews}
${writeRing}
${shouldPoke}
class AmTap extends AudioWorkletProcessor {
  constructor() {
    super();
    this.on = false;
    this.ring = null; // once the page has handed it over
    this.handedOver = false; // had a ring: blocks never go to the page again
    this.port.onmessage = (e) => {
      const m = e.data;
      if (typeof m === 'boolean') {
        this.on = m;
      } else if (m && m.ring instanceof ArrayBuffer) {
        this.ring = ringViews(m.ring, m.generation, m.capacity, m.data);
        this.handedOver = true;
      }
    };
  }
  process(inputs) {
    const input = inputs[0];
    if (!this.on || !input || input.length === 0) return true;
    const left = input[0];
    const right = input[input.length > 1 ? 1 : 0];
    const r = this.ring;
    if (r) {
      const held = writeRing(r, left, right);
      if (held === -2) {
        // The web view is done with it. Letting go of the views lets the
        // mapping go (the worklet can't call releaseBuffer()).
        this.ring = null;
      } else if (shouldPoke(r, held)) {
        this.port.postMessage(r.generation); // the page pokes for us
      }
      return true;
    }
    // A retired ring: the page has no ring to write either, so drop the
    // block here, with nothing made or posted, until the next ring comes.
    if (this.handedOver) return true;
    const frames = left.length;
    const block = new Float32Array(frames * 2);
    block.set(left, 0);
    block.set(right, frames);
    this.port.postMessage(block, [block.buffer]);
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

// What the worklet sends: a block to write, while it doesn't have the ring,
// or the ring's generation, when it wants a poke.
function fromWorklet(message) {
  const r = ring;
  if (typeof message === 'number') {
    if (r && r.inWorklet && message === r.generation) webview.postMessage(r.generation);
    return;
  }
  if (!r || r.inWorklet || !(message instanceof Float32Array) || message.length < 2) return;
  const frames = message.length >> 1;
  const held = writeRing(r, message.subarray(0, frames), message.subarray(frames, frames * 2));
  if (held === -2) {
    ring = null; // not ours any more
  } else if (shouldPoke(r, held)) {
    webview.postMessage(r.generation);
  }
}

// Hands the ring to the worklet, if WebView2 lets it go; if not, this thread
// keeps writing it.
function handOver() {
  const r = ring;
  if (!graph || !r || r.inWorklet) return;
  try {
    graph.node.port.postMessage(
        { ring: r.buffer, generation: r.generation, capacity: r.capacity, data: r.data },
        [r.buffer]);
  } catch (e) {
    log(`the worklet can't have the ring, so the page writes it: ${e && e.message}`);
    return;
  }
  r.inWorklet = true;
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
  node.port.onmessage = (e) => fromWorklet(e.data);
  // Chromium stops letting the sound card drive a context whose output has
  // been all zeros for a while, and drives it from a plain timer instead,
  // which runs late by up to half a second now and then: the worklet's blocks
  // come in bursts and the ring runs dry (#316). A constant far below
  // anything audible keeps the output from being all zeros. (The page window
  // isn't muted either, for the same reason: webview2_view.cpp.)
  if (typeof context.createConstantSource === 'function') {
    const awake = context.createConstantSource();
    awake.offset.value = 1e-20;
    awake.connect(context.destination);
    awake.start();
  }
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
  // One the worklet has is no longer this thread's to give back: the
  // worklet lets go of it when the web view retires it.
  if (ring && !ring.inWorklet) webview.releaseBuffer(ring.buffer);
  ring = ringViews(buffer, generation, capacity, data);
  if (starting) {
    handOver(); // the context keeps the rate it started with
    return;
  }
  starting = start(rate).then((made) => {
    graph = made;
    handOver();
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
