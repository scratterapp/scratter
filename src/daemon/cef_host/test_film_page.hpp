#pragma once

// Google's public Widevine test film and license server (#4), so protected audio can be tested
// without an Apple account. Never log keys or licenses. A new Shaka version needs a new integrity
// hash, taken from the npm tarball (checked against npm's dist.integrity), not from the CDN.

#include <chrono>
#include <string_view>

namespace am::daemon {

// Both manifests say "PT734S".
inline constexpr std::chrono::microseconds kTestFilmLength = std::chrono::seconds{734};

// .invalid is reserved, so it can never be a real site.
inline constexpr std::string_view kTestFilmOrigin = "https://player.invalid";
inline constexpr std::string_view kTestFilmUrl = "https://player.invalid/test-film.html";
inline constexpr std::string_view kClearFilmUrl = "https://player.invalid/test-film.html?clear";

// The only request that may wait while the daemon switches to the film page (cef_host.cpp).
inline constexpr std::string_view kShakaPlayerUrl =
    "https://cdn.jsdelivr.net/npm/shaka-player@4.11.2/dist/shaka-player.compiled.js";

inline constexpr std::string_view kTestFilmPage = R"html(<!doctype html>
<meta charset="utf-8">
<title>Widevine test film</title>
<video id="film" loop></video>
<script src="https://cdn.jsdelivr.net/npm/shaka-player@4.11.2/dist/shaka-player.compiled.js"
        integrity="sha384-9Ggzd10pFFpeKcDGCcHkCH+qpmRonKnNcMzC5lCtdQ9zJkocFw/o4Yv0Np8QcfdH"
        crossorigin="anonymous"></script>
<script>
// ?clear asks for Google's unencrypted copy of the same film. Once the
// daemon has switched films (amLoad below), sessionStorage says which one,
// so a reload after a renderer crash plays the film that was playing.
const switched = sessionStorage.getItem('film-clear');
let clear = switched !== null ? switched === '1' : location.search === '?clear';
const manifestFor = (clearFilm) => clearFilm
  ? 'https://storage.googleapis.com/wvmedia/clear/h264/tears/tears.mpd'
  : 'https://storage.googleapis.com/wvmedia/cenc/h264/tears/tears.mpd';
const license = 'https://proxy.uat.widevine.com/proxy?provider=widevine_test';
const drmFor = (clearFilm) => ({ servers: clearFilm ? {} : { 'com.widevine.alpha': license } });
const film = document.getElementById('film');
let ready = false;
let wanted = 'play';
let switchFilm = null; // main() sets it once the player exists
let seekTo = null;     // an amSeek() from before the film had loaded

// The daemon calls these. Before the film has loaded they only remember what
// was asked for.
window.amPlay = () => { wanted = 'play'; if (ready) film.play(); };
window.amPause = () => { wanted = 'pause'; if (ready) film.pause(); };
window.amStop = () => {
  wanted = 'pause';
  seekTo = null;
  if (ready) { film.pause(); film.currentTime = 0; }
};
// amSeek(83.5) jumps to 1:23.5 (BrowserHost::seek). The daemon pauses the page
// before and plays it again after, so the jump is never heard.
window.amSeek = (seconds) => {
  if (ready) { film.currentTime = seconds; } else { seekTo = seconds; }
};
// Once a film has loaded: the seek that arrived while it loaded, if any.
const applySeek = () => {
  if (seekTo !== null) { film.currentTime = seekTo; seekTo = null; }
};
// amLoad(true) switches to the unencrypted film, amLoad(false) to the
// Widevine one, from the start (BrowserHost::load_film). Same page, same player:
// no navigation.
window.amLoad = (clearFilm) => {
  clear = clearFilm;
  sessionStorage.setItem('film-clear', clear ? '1' : '0');
  sessionStorage.removeItem('film-position');
  seekTo = null;
  if (switchFilm) switchFilm();
};

// Widevine's messages are protobufs, Google's binary format: a list of
// fields, each a field number and a value. This splits one level of a message
// into its fields: numbers become { number, value }, nested messages and text
// become { number, bytes }.
function protobufFields(bytes) {
  const fields = [];
  let i = 0;
  const varint = () => { // a number written 7 bits per byte
    let value = 0;
    for (let shift = 0; i < bytes.length; shift += 7) {
      const b = bytes[i++];
      value += (b & 0x7f) * 2 ** shift;
      if (!(b & 0x80)) break;
    }
    return value;
  };
  while (i < bytes.length) {
    const key = varint();
    const number = Math.floor(key / 8);
    const wire = key % 8;
    if (wire === 0) {
      fields.push({ number, value: varint() });
    } else if (wire === 2) {
      const length = varint();
      fields.push({ number, bytes: bytes.subarray(i, i + length) });
      i += length;
    } else if (wire === 1 || wire === 5) {
      i += wire === 1 ? 8 : 4; // fixed-size numbers we don't need
    } else {
      break; // not a protobuf after all
    }
  }
  return fields;
}

// Says what kind of Widevine message the CDM asked the page to send. The field
// numbers are from Widevine's public license_protocol.proto: SignedMessage
// field 1 is its type and field 2 the message; in a LicenseRequest, field 1 is
// the device's identity in the clear and field 8 the same identity encrypted;
// in the identity, field 2 is the device certificate (a SignedDrmCertificate
// whose field 1 is the DrmCertificate: field 3 when it was made, field 5 the
// "system ID" Google gave this kind of device) and each field 3 is a
// name=value pair describing the device.
function describeWidevine(bytes) {
  const signed = protobufFields(bytes);
  const type = signed.find((f) => f.number === 1)?.value;
  if (type === 4) return 'a service certificate request';
  if (type !== 1) return `not a license request (message type ${type})`;
  const request = protobufFields(signed.find((f) => f.number === 2)?.bytes ?? new Uint8Array());
  if (request.some((f) => f.number === 8)) return 'identity encrypted (privacy mode)';
  const identity = request.find((f) => f.number === 1);
  if (!identity) return 'no identity in it';
  const text = (fields, n) => new TextDecoder().decode(fields.find((f) => f.number === n)?.bytes);
  const details = protobufFields(identity.bytes)
    .filter((f) => f.number === 3)
    .map((f) => protobufFields(f.bytes))
    .map((pair) => `${text(pair, 1)}=${text(pair, 2)}`);
  const signedCertificate = protobufFields(protobufFields(identity.bytes)
    .find((f) => f.number === 2)?.bytes ?? new Uint8Array());
  const certificate = protobufFields(signedCertificate.find((f) => f.number === 1)?.bytes ??
                                     new Uint8Array());
  const made = certificate.find((f) => f.number === 3)?.value;
  const systemId = certificate.find((f) => f.number === 5)?.value;
  const date = made ? new Date(made * 1000).toISOString().slice(0, 10) : 'unknown';
  return `identity NOT encrypted: ${details.join(', ')}; ` +
         `device certificate: system ID ${systemId}, made ${date}`;
}

// The words of an HTML page, without its tags and styles.
function pageText(html) {
  return html.replace(/<style[\s\S]*?<\/style>/g, ' ').replace(/<[^>]*>/g, ' ')
    .replace(/\s+/g, ' ').trim().slice(0, 300);
}

async function main() {
  const aac = 'audio/mp4; codecs="mp4a.40.2"';
  if (!MediaSource.isTypeSupported(aac)) {
    console.log('this CEF build cannot decode AAC; it needs proprietary_codecs=true');
    return;
  }
  if (typeof shaka === 'undefined') {
    console.log('Shaka Player did not load; is the internet reachable?');
    return;
  }
  shaka.polyfill.installAll();
  const player = new shaka.Player();
  await player.attach(film);
  player.configure({
    manifest: { disableVideo: true, disableText: true },
    preferredAudioCodecs: ['mp4a.40.2'],
    drm: drmFor(clear),
  });
  // Log every license request and what kind it is (the first license, a
  // renewal, ...), to see which one a server refuses, and the size of each
  // answer that came back.
  const LICENSE = shaka.net.NetworkingEngine.RequestType.LICENSE;
  player.getNetworkingEngine().registerRequestFilter((type, request) => {
    if (type !== LICENSE) return;
    const kind = request.licenseRequestType || 'unknown kind';
    const body = request.body ? shaka.util.BufferUtils.toUint8(request.body) : new Uint8Array();
    console.log(`license request: ${kind}, ${body.byteLength} bytes, ${describeWidevine(body)}`);
  });
  player.getNetworkingEngine().registerResponseFilter((type, response) => {
    if (type !== LICENSE) return;
    console.log(`license answer: ${response.data.byteLength} bytes`);
  });
  // Load the film again from the same place, which asks for a fresh license.
  let reloading = false;
  async function reload(code) {
    if (reloading) return; // errors during the reload itself land here too
    reloading = true;
    const at = film.currentTime;
    // tools/soak/soak.py looks for this text.
    console.log(`reloading the film at ${at.toFixed(1)} s after Shaka error ${code}`);
    // Not at once: a server that just said no shouldn't be asked again and again.
    await new Promise((resolve) => setTimeout(resolve, 5000));
    for (;;) {
      try {
        await player.load(manifestFor(clear), at);
        break;
      } catch (e) {
        console.log(`couldn't reload the film (Shaka error ${e.code}), trying again in 10 s`);
        await new Promise((resolve) => setTimeout(resolve, 10000));
      }
    }
    reloading = false;
    if (wanted === 'play') film.play();
  }
  player.addEventListener('error', (e) => {
    const error = e.detail;
    // error.data says more, such as the HTTP status the license server sent.
    let data = '';
    try { data = JSON.stringify(error.data).slice(0, 300); } catch { /* not plain data */ }
    console.log(`Shaka error ${error.code} (see shaka.util.Error in Shaka's docs): ${data}`);
    // A refused license (6007) carries the HTTP error (1001), whose third
    // item is what the server sent back. Google's servers send an HTML page,
    // so print just its words.
    const http = error.code === 6007 && error.data && error.data[0];
    if (http && http.code === 1001 && typeof http.data[2] === 'string') {
      console.log(`the license server answered HTTP ${http.data[1]}: ${pageText(http.data[2])}`);
    }
    if (error.severity !== shaka.util.Error.Severity.CRITICAL) return;
    // Not every critical error stops the film: a refused license renewal
    // doesn't, while the license from before is still good. So look again in
    // 3 seconds, and reload only if the film stopped moving.
    const before = film.currentTime;
    setTimeout(() => {
      if (wanted === 'play' && film.currentTime === before) {
        reload(error.code);
      } else {
        console.log(`the film plays on after Shaka error ${error.code}`);
      }
    }, 3000);
  });
  film.addEventListener('playing', () => {
    const track = player.getVariantTracks().find((t) => t.active);
    const kind = clear ? 'unencrypted' : 'Widevine';
    console.log(`playing the ${kind} test film, audio ${track ? track.audioCodec : 'unknown'}`);
  });
  film.addEventListener('pause', () => console.log('paused'));
  // Where the film is, once a second. sessionStorage lives in the browser
  // process, so it outlives a renderer that dies, and the daemon's reload
  // picks up from here (#60). A fresh daemon starts a fresh session.
  let saved = -1;
  film.addEventListener('timeupdate', () => {
    const second = Math.floor(film.currentTime);
    if (second !== saved) {
      saved = second;
      sessionStorage.setItem('film-position', String(film.currentTime));
    }
  });
  const resumeAt = Number(sessionStorage.getItem('film-position')) || 0;

  // amLoad() lands here once the player exists. A switch made while the
  // first film is still loading interrupts that load, which then gives up
  // quietly below and leaves the rest to this.
  switchFilm = async () => {
    ready = false;
    film.pause();
    player.configure({ drm: drmFor(clear) });
    try {
      await player.load(manifestFor(clear));
    } catch (e) {
      if (e.code !== shaka.util.Error.Code.LOAD_INTERRUPTED) {
        console.log(`couldn't load the film: Shaka error ${e.code}`);
      }
      return;
    }
    ready = true;
    applySeek();
    if (wanted === 'play') film.play();
  };

  try {
    await player.load(manifestFor(clear), resumeAt > 0 ? resumeAt : undefined);
  } catch (e) {
    if (e.code !== shaka.util.Error.Code.LOAD_INTERRUPTED) {
      console.log(`couldn't load the film: Shaka error ${e.code}`);
    }
    return;
  }
  if (resumeAt > 0) {
    console.log(`carrying on from ${resumeAt.toFixed(1)} s after the page was loaded again`);
  }
  ready = true;
  applySeek();
  if (wanted === 'play') film.play();
}

main();
</script>
)html";

static_assert(kTestFilmPage.find(kShakaPlayerUrl) != std::string_view::npos,
              "the film page must load Shaka Player from kShakaPlayerUrl");

} // namespace am::daemon
