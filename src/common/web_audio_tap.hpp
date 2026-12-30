#pragma once

// Shared AudioWorklet tap script (#200, #426), wrapped by platform bridges via
// join_web_audio_tap(). The wrapper calls startTap(rate, worklet, ready) once,
// where `worklet` registers 'am-tap' (1 stereo input, 0 outputs; port receives
// playback-active booleans). Suspends when idle and resumes if Chromium suspends
// during playback (#613, #648). Samples only go to our output, never recorded.
// Tested by tests/web_audio_bridge.test.js; literals stay under MSVC's 16 KB.

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace am::common {

inline constexpr std::string_view kWebAudioTapScript = R"js(
let graph = null;          // { context, node }, once it's ready
const waiting = [];        // taps from before the graph was ready
const tapped = new WeakSet();
const playing = new Set(); // tapped elements playing now
const asked = new Set();   // elements play() was called on, until they're paused
let nodes = 0;             // tapped AudioNodes, which are on while tapped
let resting = null;        // the timer that suspends the context
let suspended = false;     // whether rest() suspended it
let contextReady = null;
let contextFailed = null;
const contextPromise = new Promise((resolve, reject) => {
  contextReady = resolve;
  contextFailed = reject;
});
contextPromise.catch(() => {});

const log = (text) => console.log(`audio bridge: ${text}`);

// How long nothing has to play before the context is suspended: longer than
// a seek or the gap between two songs takes.
const kRestMillis = 2000;

// Whether anything plays, or is about to: an element still loading isn't
// paused, but hasn't said 'playing' yet.
function busy() {
  for (const element of asked) if (element.paused) asked.delete(element);
  return playing.size > 0 || nodes > 0 || asked.size > 0;
}

// Suspends the context once nothing has played for a while. A running one
// costs about 270 wake-ups a second and 1% of a core even in silence, since
// the constant in makeGraph() keeps the sound card asking for more.
function rest() {
  if (!graph || resting !== null) return;
  resting = setTimeout(() => {
    resting = null;
    if (busy()) {
      rest();
      return;
    }
    suspended = true;
    graph.context.suspend().catch(() => {});
  }, kRestMillis);
}

// Gets the context running for something that plays or is about to. The
// state alone doesn't say whether it has to: it still reads 'running' while
// a suspend() is on its way.
function wake() {
  if (!graph) return;
  if (resting !== null) {
    clearTimeout(resting);
    resting = null;
  }
  if (suspended || graph.context.state !== 'running') {
    suspended = false;
    graph.context.resume().catch(() => {});
  }
  if (playing.size === 0 && nodes === 0) rest(); // in case it never plays
}

// Keeps the context going when Chromium suspends it by itself. It does when it
// loses the sound card (as when another program takes it exclusively, or an
// output call fails), and never resumes it: the song would stay silent (#613,
// #648). A resume while the card is still gone fails, so this tries until one
// holds. After a failed one the next does nothing, unless the context is
// suspended again first.
const kReviveMillis = 1000;
function keepAlive(context) {
  let again = null;
  const revive = () => {
    again = null;
    if (context.state !== 'suspended' || suspended || !busy()) return;
    again = setTimeout(revive, kReviveMillis);
    context.suspend().then(() => {
      if (!suspended && busy()) return context.resume();
    }).catch(() => {});
  };
  const lost = () => {
    if (again === null) revive();
  };
  context.addEventListener('statechange', lost);
  // Play pressed while the card is gone: wake()'s resume fails with only this.
  context.addEventListener('error', lost);
}

// Tells the worklet whether anything tapped is playing.
function update() {
  if (!graph) return;
  const on = playing.size > 0 || nodes > 0;
  graph.node.port.postMessage(on);
  if (on) wake(); else rest();
}

function connect(what) {
  const { context, node } = graph;
  try {
    if (what instanceof HTMLMediaElement) {
      context.createMediaElementSource(what).connect(node);
      if (!what.paused && !what.ended && what.readyState >= 3) playing.add(what);
    } else {
      what.connect(node);
      ++nodes;
    }
  } catch (e) {
    log(`can't tap it: ${e && e.message}`);
    return;
  }
  update();
  wake();
}

function tap(what) {
  if (tapped.has(what)) return;
  tapped.add(what);
  if (what instanceof HTMLMediaElement) {
    what.addEventListener('playing', () => {
      playing.add(what);
      update();
    });
    const stopped = () => { playing.delete(what); update(); };
    what.addEventListener('pause', stopped);
    what.addEventListener('ended', stopped);
    // A song that waits for its next part gives only silence, and its position mustn't go on (#810).
    what.addEventListener('waiting', stopped);
    what.addEventListener('emptied', stopped);
  }
  if (graph) {
    connect(what);
  } else {
    waiting.push(what);
  }
}

async function makeGraph(rate, worklet) {
  const context = new AudioContext({ sampleRate: rate, latencyHint: 'playback' });
  if (context.sampleRate !== rate) {
    context.close().catch(() => {});
    throw new Error(`the context runs at ${context.sampleRate} Hz`);
  }
  const url = URL.createObjectURL(new Blob([worklet], { type: 'text/javascript' }));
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
  // Chromium stops letting the sound card drive a context whose output has
  // been all zeros for a while, and drives it from a plain timer instead,
  // which runs late by up to half a second now and then: the worklet's blocks
  // come in bursts and our buffer runs dry (#316). A constant far below
  // anything audible keeps the output from being all zeros. (So a web
  // view mustn't mute the page either: Chromium does the same to a muted one.)
  if (typeof context.createConstantSource === 'function') {
    const awake = context.createConstantSource();
    awake.offset.value = 1e-20;
    awake.connect(context.destination);
    awake.start();
  }
  return { context, node };
}

// Makes the graph at `rate`, with `worklet` (the code of an AudioWorklet that
// registers 'am-tap') as where the audio goes. Once the worklet's node is
// there it calls ready(node), and then connects what was tapped before.
function startTap(rate, worklet, ready) {
  return makeGraph(rate, worklet).then((made) => {
    graph = made;
    keepAlive(made.context);
    ready(made.node);
    for (const what of waiting.splice(0)) connect(what);
    update();
    contextReady(made.context);
  }, (e) => {
    log(`no audio: ${e && e.message}`);
    contextFailed(e);
  });
}

// Web Audio gets only zeros from another site's media unless the element asked
// for it with CORS before its load began. Apple's previews come from such a
// site, which lets any page have them; songs are blob: addresses, the page's own.
const source = Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'src');
Object.defineProperty(HTMLMediaElement.prototype, 'src', {
  ...source,
  set(address) {
    if (this.crossOrigin === null && /^https:/i.test(address)) this.crossOrigin = 'anonymous';
    source.set.call(this, address);
  },
});

const play = HTMLMediaElement.prototype.play;
HTMLMediaElement.prototype.play = function (...args) {
  tap(this);
  const result = play.apply(this, args);
  asked.add(this);
  wake();
  return result;
};
document.addEventListener('play', (e) => {
  if (e.target instanceof HTMLMediaElement) tap(e.target);
}, true);

Object.defineProperty(window, 'amAudioBridge', {
  value: Object.freeze({
    // The AudioContext the bridge taps into, once there is one.
    context: () => contextPromise,
    // Taps an AudioNode of that context too.
    tap: (node) => tap(node),
  }),
});
)js";

template <std::size_t BeforeSize, std::size_t AfterSize>
[[nodiscard]] consteval auto join_web_audio_tap(std::string_view before, std::string_view after) {
    std::array<char, BeforeSize + kWebAudioTapScript.size() + AfterSize> text{};
    auto at = std::ranges::copy(before, text.begin()).out;
    at = std::ranges::copy(kWebAudioTapScript, at).out;
    std::ranges::copy(after, at);
    return text;
}

} // namespace am::common
