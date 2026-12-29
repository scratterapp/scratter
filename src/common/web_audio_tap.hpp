#pragma once

// The part of a web view's audio bridge that doesn't depend on how the
// samples get to us (#200, #426): a script that taps every media element the
// page plays into an AudioWorklet of the platform's own. Windows' bridge
// (pal/win32/web_audio_bridge.hpp) puts it in front of its shared-memory ring,
// and Linux's (pal/linux/qt_web_view_script.hpp) in front of its worker POSTs.
//
// It isn't a script by itself but the middle of one: a platform joins its own
// parts around it with join_web_audio_tap(), all inside one function. The part
// before it opens that function and returns early where the bridge shouldn't
// run (a frame, another browser). The part after it calls
//
//   startTap(rate, worklet, ready)
//
// once, with the sink's rate, the code of an AudioWorklet that registers a
// processor called 'am-tap', and a function that gets its AudioWorkletNode.
// The node has one stereo input and no outputs, so nothing it gets plays out
// loud, and its port is sent true while something tapped is playing and false
// while nothing is. The context is suspended while nothing has played for a
// couple of seconds, and resumed if the browser suspends it while something
// plays (#613, #648). What the worklet does with its blocks is the platform's
// business, but they only ever go to our own output: never kept, saved or
// sent anywhere else.
//
// tests/web_audio_bridge.test.js runs it under Node as part of both bridges'
// scripts. Each literal stays under MSVC's 16 KB.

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

// `before`, the tap and `after` as one script, joined when compiling. The
// template arguments are the two parts' sizes.
template <std::size_t BeforeSize, std::size_t AfterSize>
[[nodiscard]] consteval auto join_web_audio_tap(std::string_view before, std::string_view after) {
    std::array<char, BeforeSize + kWebAudioTapScript.size() + AfterSize> text{};
    auto at = std::ranges::copy(before, text.begin()).out;
    at = std::ranges::copy(kWebAudioTapScript, at).out;
    std::ranges::copy(after, at);
    return text;
}

} // namespace am::common
