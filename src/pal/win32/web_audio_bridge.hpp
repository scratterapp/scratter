#pragma once

// Page-side JS audio bridge for WebView2 (#200 step 4, spec 3.1.2).
// Injected via AddScriptToExecuteOnDocumentCreated on the page window only
// (never the sign-in popup or CEF). Composes common/web_audio_tap.hpp with the
// shared-buffer AudioWorklet ring writer in web_audio_ring.hpp; falls back to
// MessagePort forwarding if WebView2 rejects transferring the ArrayBuffer.
// Kept under MSVC's 16 KB per-literal limit. Tested by tests/web_audio_bridge.test.js.

#include "common/web_audio_tap.hpp"

#include <string_view>

namespace am::pal::web_audio {

inline constexpr std::string_view kBridgeStart = R"js((() => {
'use strict';
const webview = window.chrome && window.chrome.webview;
if (window.top !== window || !webview || window.amAudioBridge) return;
)js";

inline constexpr std::string_view kBridgeRing = R"js(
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
  starting = startTap(rate, kWorklet, (node) => {
    node.port.onmessage = (e) => fromWorklet(e.data);
    handOver();
  });
});

})();
)js";

inline constexpr auto kBridgeText =
    common::join_web_audio_tap<kBridgeStart.size(), kBridgeRing.size()>(kBridgeStart, kBridgeRing);
inline constexpr std::string_view kBridgeScript{kBridgeText.data(), kBridgeText.size()};

} // namespace am::pal::web_audio
