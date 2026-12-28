#pragma once

// What the Linux web view (qt_web_view.cpp) runs in our own page before the
// page's scripts: the page's way of talking to us, and its audio (#426).
//
// QtWebEngine has no shared memory with a page and no postMessage() to the
// program, so everything comes as a POST to a scheme of ours that never leaves
// the process:
//
//   am-view:start/<load>/0           the page has replaced the one before it
//   am-view:line/<load>/<bytes>      a line it posted, in the body
//   am-view:end/<load>/0             it has finished loading
//   am-view:audio/<load>/<bytes>     a block: all of the left channel's floats,
//                                    then all of the right's
//
// The body's size is in the address because Qt hands the body over in pieces
// and doesn't say which is the last. <load> is the page's own number, which
// qt_web_view.cpp puts in when it opens the page, so nothing from a page that
// has gone can pass for the next one's. It only answers our own origin.
//
// The audio goes from the worklet's thread to a worker's, and from there to
// us. It never passes through the page's main thread, where MusicKit's work
// would hold it up: with that thread blocked for 400 ms every 2 s, the longest
// gap was 32 ms through the worker and 416 ms without it.
//
// It only ever goes to our own output: nothing here keeps, saves or sends it
// anywhere else.

#include "common/web_audio_tap.hpp"

#include <string_view>

namespace am::pal::qt_web_view {

inline constexpr std::string_view kScheme = "am-view";

// What Qt is given as the page. It writes the real one (qt_web_view.cpp), which
// is then parsed as if it had been here all along.
inline constexpr std::string_view kShellPage =
    "<!doctype html><script>window.amWritePage()</script>";

// Followed by "(<load>, <rate>);" (qt_web_view.cpp). The shared tap comes in
// the middle, in the same function.
inline constexpr std::string_view kScriptStart = R"js(((kLoad, kRate) => {
'use strict';
if (window.top !== window || window.amAudioBridge) return;
)js";

inline constexpr std::string_view kScriptEnd = R"js(
// One POST at a time, so they arrive in order. The page can't replace this
// fetch() later.
const post = window.fetch.bind(window);
let posting = Promise.resolve();
const tell = (what, body) => {
  const address = `am-view:${what}/${kLoad}/${body ? body.byteLength : 0}`;
  posting = posting.then(() => post(address, { method: 'POST', body })).catch(() => {});
};
tell('start');
window.addEventListener('load', () => tell('end'));

// The page posts its lines as it does in WebView2 (player_page.hpp).
const encoder = new TextEncoder();
const host = Object.freeze({
  postMessage: (line) => tell('line', encoder.encode(String(line))),
});
window.chrome = window.chrome || {};
Object.defineProperty(window.chrome, 'webview', { value: host });

// Collects 4096 frames (85 ms at 48 kHz) at a time, as each POST costs over a
// millisecond of CPU. That's half of what the daemon keeps ready
// (web_view_host.cpp); blocks as big as that would run it dry.
// Where the sound stops, as in a seek, what's held goes at once, or it would
// be heard after the jump.
// Blocks end at every 4096th frame of the context, also after one that went
// early. Chromium runs the worklet for 4096 frames in one go (qt_web_view.cpp),
// so what's left over at the end of a go waits up to 85 ms for the next, while
// the daemon's ring runs low.
// After a switch the daemon takes sound for the old song's until some silence
// comes (AudioPath::let_page_write_after_silence()), so a bit of the silence
// before a sound always goes ahead of it, in a block of its own.
// Once the page says a song stopped, Chromium still has up to 512 frames of it
// (what it was resampling), and gives them out the next time it runs. Those
// are left out. They can come after a run of nothing but zeros, as Chromium
// also gives those while the page is changing the element.
const kWorklet = `
const kFrames = 4096;
const kLeftOver = 512;
class AmTap extends AudioWorkletProcessor {
  constructor() {
    super();
    this.on = false; // whether silence goes too; sound can come before the page says it plays
    this.out = null; // to the worker
    this.block = new Float32Array(kFrames * 2);
    this.sent = 0; // the block holds the frames from here
    this.held = 0; // to here
    this.quiet = true;
    this.told = false; // the silence before the next sound has gone
    this.over = false; // the page says it stopped, but what's left hasn't come yet
    this.dropped = 0; // frames of that
    this.gone = 0; // from this frame on, silence means nothing was left
    this.port.onmessage = (e) => {
      if (typeof e.data === 'boolean') {
        this.on = e.data;
        if (!this.on) { // the end of a song, or up to the pause; can come more than once
          this.send();
          this.told = false;
          if (!this.quiet && !this.over) {
            this.over = true;
            this.dropped = 0;
            this.gone = Infinity;
          }
        }
      } else {
        this.out = e.data.out;
      }
    };
  }
  send() {
    const frames = this.held - this.sent;
    if (frames === 0 || !this.out) return;
    let block = this.block;
    if (frames < kFrames) {
      block = new Float32Array(frames * 2);
      block.set(this.block.subarray(this.sent, this.held), 0);
      block.set(this.block.subarray(kFrames + this.sent, kFrames + this.held), frames);
    }
    this.sent = this.held;
    this.out.postMessage(block, [block.buffer]);
    if (block === this.block) this.block = new Float32Array(kFrames * 2);
  }
  // Whether these frames are still from before the page said it stopped.
  leftOver(quiet, frames) {
    if (quiet) {
      this.gone = Math.min(this.gone, currentFrame + kFrames);
      this.over = this.dropped === 0 && currentFrame < this.gone;
    } else if (this.on && this.dropped >= kLeftOver) {
      this.over = false;
      this.quiet = true;
    } else {
      this.dropped += frames;
    }
    return this.over;
  }
  process(inputs) {
    const input = inputs[0];
    if (!this.out || !input || input.length === 0) return true;
    // Every sample, as very quiet music has zeros here and there.
    const quiet = input.every((side) => side.every((sample) => sample === 0));
    if (this.over && this.leftOver(quiet, input[0].length)) return true;
    if (quiet !== this.quiet) this.send();
    if (!quiet && this.quiet && !this.told) {
      const silence = new Float32Array(input[0].length * 2);
      this.out.postMessage(silence, [silence.buffer]);
    }
    this.quiet = quiet;
    this.told = quiet && this.on;
    if (quiet && !this.on) return true;
    const at = currentFrame % kFrames;
    if (this.held !== at) {
      this.send();
      this.sent = at;
    }
    this.block.set(input[0], at);
    this.block.set(input[input.length > 1 ? 1 : 0], kFrames + at);
    this.held = at + input[0].length;
    if (this.held === kFrames) {
      this.send();
      this.sent = this.held = 0;
    }
    return true;
  }
}
registerProcessor('am-tap', AmTap);
`;

const kWorker = `
let posting = Promise.resolve();
onmessage = (first) => {
  first.data.onmessage = (e) => {
    const body = e.data;
    posting = posting
      .then(() => fetch('am-view:audio/${kLoad}/' + body.byteLength, { method: 'POST', body }))
      .catch(() => {});
  };
};
`;

startTap(kRate, kWorklet, (node) => {
  const url = URL.createObjectURL(new Blob([kWorker], { type: 'text/javascript' }));
  const worker = new Worker(url);
  worker.onerror = (e) => log(`the worker failed: ${e.message}`);
  // A channel of its own: the node's port stays here, for the tap's update().
  const { port1, port2 } = new MessageChannel();
  worker.postMessage(port2, [port2]);
  node.port.postMessage({ out: port1 }, [port1]);
});
}))js";

inline constexpr auto kScriptText =
    common::join_web_audio_tap<kScriptStart.size(), kScriptEnd.size()>(kScriptStart, kScriptEnd);
inline constexpr std::string_view kScript{kScriptText.data(), kScriptText.size()};

} // namespace am::pal::qt_web_view
