#pragma once

// The Apple Music player page (#4): MusicKit JS v3, playing one song at a
// time by catalog id. The daemon serves it from memory at kPlayerUrl, the
// same way as the test film (docs/CEF.md, "Serving the page without a web
// server"), and drives it through the functions and am: lines listed in
// docs/CEF.md, "The Apple Music player page".
//
// TODO(kero): this is a stand-in so the daemon side builds and can be tried;
// replace kPlayerPage with the real page. It offers every function in the
// contract and answers each with am:error, so a daemon with this page says
// plainly that songs can't play yet instead of sitting silent.

#include <string_view>

namespace am::daemon {

inline constexpr std::string_view kPlayerUrl = "https://player.invalid/player.html";

inline constexpr std::string_view kPlayerPage = R"html(<!doctype html>
<meta charset="utf-8">
<title>Apple Music player</title>
<script>
const notYet = () => console.log('am:error other the player page is a stand-in until #4 is done');
window.amConfigure = (developerToken) => { notYet(); };
window.amLoad = (catalogId) => { notYet(); };
window.amPlay = () => {};
window.amPause = () => {};
window.amStop = () => {};
window.amSeek = (seconds) => {};
</script>
)html";

} // namespace am::daemon
