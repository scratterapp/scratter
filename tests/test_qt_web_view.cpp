// Tests for the Linux web view on QtWebEngine (src/pal/linux/qt_web_view.cpp,
// #426), through the PAL interface (src/pal/interfaces/web_view.hpp). Only
// built with -DAM_WITH_QTWEBENGINE=ON.
//
// The cases drive the system's real QtWebEngine, offline: every page comes
// from memory through page(), and allows() refuses every address outside our
// own but one server the redirect case runs on 127.0.0.1. The audio cases make
// their tone in the page and check what on_audio() hands over, in memory:
// nothing is heard, and nothing is saved.
// A case skips (AM_TEST_SKIPPED) where Chromium's sandbox can't start.

#include "connection_counter.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/browser_host/web_view_page.hpp"
#include "media_players.hpp"
#include "private_bus.hpp"
#include "web_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <malloc.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using am::pal::UrlRequest;
using am::pal::UrlUse;
using am::pal::WebView;
using am::pal::WebViewGone;
using am::pal::WebViewLoad;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kOrigin = "https://player.invalid/";

// How long a case waits for the browser to do something. On a good run every
// wait ends in well under a second.
constexpr auto kWait = 30s;

// What the web view told us, from its thread.
struct Seen {
    struct Line {
        WebViewLoad load{};
        std::string text;
    };
    struct Load {
        WebViewLoad load{};
        std::string url;
        int status = -1; // on_load_end's; -1 for on_load_start
    };

    std::mutex lock;
    std::condition_variable changed;
    std::vector<Line> lines;
    std::vector<Load> starts;
    std::vector<Load> ends;
    std::vector<std::string> fetches; // what allows() was asked to fetch
    std::vector<WebViewGone> gone;

    // Calls `what` under the lock, then wakes anyone waiting.
    template <typename F> void note(F&& what) {
        {
            const std::lock_guard guard(lock);
            std::forward<F>(what)();
        }
        changed.notify_all();
    }

    // Waits until `done` holds (checked under the lock), or kWait.
    template <typename F> bool wait(F&& done) {
        std::unique_lock guard(lock);
        return changed.wait_for(guard, kWait, std::forward<F>(done));
    }

    bool wait_line(std::string_view text) {
        return wait([&] { return std::ranges::contains(lines, text, &Line::text); });
    }

    std::optional<Line> line(std::string_view text) {
        const std::lock_guard guard(lock);
        const auto found = std::ranges::find(lines, text, &Line::text);
        return found == lines.end() ? std::nullopt : std::optional(*found);
    }

    std::size_t count_events() {
        const std::lock_guard guard(lock);
        return lines.size() + starts.size() + ends.size() + gone.size();
    }
};

// A page that runs `script`, which can say() a line.
std::string page_with(std::string_view script) {
    return "<!doctype html><title>t</title><script>"
           "const say = (line) => window.chrome.webview.postMessage(line);" +
           std::string(script) + "</script>";
}

using Pages = std::map<std::string, std::string, std::less<>>;

Pages test_pages() {
    Pages pages;
    const std::string origin(kOrigin);
    pages[origin + "a.html"] = page_with("say('am:a');");
    pages[origin + "b.html"] = page_with("say('am:b');");
    // Asks for another of our pages and for another site.
    pages[origin + "fetch.html"] =
        page_with("const ask = (what) => fetch(what, { mode: 'no-cors' }).then(() => 'got it', () "
                  "=> 'failed');"
                  "ask('b.html').then((r) => say(`am:ours ${r}`))"
                  "  .then(() => ask('https://example.com/')).then((r) => say(`am:other ${r}`));");
    // A frame of another origin (sandboxed, so it has none) posts to our
    // scheme by hand, then tells the page what came of it.
    pages[origin + "frame.html"] =
        page_with("window.addEventListener('message', (e) => say(`am:frame ${e.data}`));"
                  "const frame = document.createElement('iframe');"
                  "frame.sandbox = 'allow-scripts';"
                  "frame.srcdoc = `<script>"
                  "  const has = !!(window.chrome && window.chrome.webview);"
                  "  fetch('am-view:line/1/9', { method: 'POST', body: 'am:forged' })"
                  "    .then((r) => r.ok ? 'got through' : 'refused', () => 'refused')"
                  "    .then((r) => parent.postMessage(r + (has ? ', has a bridge' : ''), '*'));"
                  "<\\/script>`;"
                  "document.documentElement.append(frame);");
    // Posts by hand as other loads, with sizes that aren't its body's or are
    // over the limit, and with no number at all. Then its own line.
    pages[origin + "forge.html"] =
        page_with("const post = (to, body) => fetch(to, { method: 'POST', body }).catch(() => {});"
                  "post('am-view:line/999/8', 'am:stale')"
                  "  .then(() => post('am-view:line/0/7', 'am:zero'))"
                  "  .then(() => post('am-view:line/x/7', 'am:nope'))"
                  "  .then(() => post('am-view:line/1/65537', 'x'.repeat(65537)))"
                  "  .then(() => post('am-view:line', 'am:bare'))"
                  "  .then(() => post('am-view:other/1/8', 'am:other'))"
                  "  .then(() => say('am:done'));");
    // A 1 kHz sine at half scale, from an OscillatorNode, through the bridge.
    pages[origin + "tone.html"] = "<!doctype html><title>t</title><script>"
                                  "const say = (line) => window.chrome.webview.postMessage(line);"
                                  "window.amAudioBridge.context().then((context) => {"
                                  "  const tone = new OscillatorNode(context, { frequency: 1000 });"
                                  "  const half = new GainNode(context, { gain: 0.5 });"
                                  "  tone.connect(half);"
                                  "  window.amAudioBridge.tap(half);"
                                  "  tone.start();"
                                  "  say(`am:tone ${context.sampleRate}`);"
                                  "}, (e) => say(`am:no tone ${e}`));"
                                  "</script>";
    // Lines of several sizes, each its own length and then letters in a
    // pattern that doesn't repeat every 16 KB.
    pages[origin + "long.html"] =
        page_with("for (const size of [16384, 16392, 20000, 32768, 40000, 65536]) {"
                  "  let line = `${size} `;"
                  "  for (let i = line.length; i < size; ++i) {"
                  "    line += String.fromCharCode(97 + (i + Math.floor(i / 1000)) % 26);"
                  "  }"
                  "  say(line);"
                  "}"
                  "say('am:done');");
    // The tone for about a second, only on the right, then silence, from the
    // 3424th frame of one of the context's 4096.
    pages[origin + "stops.html"] =
        page_with("window.amAudioBridge.context().then((context) => {"
                  "  const tone = new OscillatorNode(context, { frequency: 1000 });"
                  "  const half = new GainNode(context, { gain: 0.5 });"
                  "  const awake = new ConstantSourceNode(context, { offset: 0 });"
                  "  const sides = new ChannelMergerNode(context, { numberOfInputs: 2 });"
                  "  tone.connect(half);"
                  "  awake.connect(half);"
                  "  half.connect(sides, 0, 1);"
                  "  window.amAudioBridge.tap(sides);"
                  "  awake.start();"
                  "  tone.start();"
                  "  const blocks = Math.ceil(context.currentTime * 48000 / 4096) + 11;"
                  "  tone.stop((blocks * 4096 + 3424) / 48000);"
                  "});");
    // Very quiet noise, nine in ten of its samples 0.
    pages[origin + "faint.html"] =
        page_with("window.amAudioBridge.context().then((context) => {"
                  "  const buffer = context.createBuffer(2, 48000, context.sampleRate);"
                  "  for (const side of [0, 1]) {"
                  "    const samples = buffer.getChannelData(side);"
                  "    for (let i = 0; i < samples.length; ++i) {"
                  "      samples[i] = Math.random() < 0.1 ? 1 / 32768 : 0;"
                  "    }"
                  "  }"
                  "  const source = new AudioBufferSourceNode(context, { buffer, loop: true });"
                  "  window.amAudioBridge.tap(source);"
                  "  source.start();"
                  "});");
    // Over the 2 MB Chromium takes in an address.
    pages[origin + "big.html"] =
        page_with("say(`am:big ${document.doctype.name} ${document.compatMode}`);") + "<!--" +
        std::string(3'000'000, 'x') + "-->";
    // The tone again, in a page whose main thread is busy for 250 ms once a
    // second, five times, as MusicKit's is now and then (#316). It says
    // each time it's done.
    pages[origin + "busy.html"] = "<!doctype html><title>t</title><script>"
                                  "const say = (line) => window.chrome.webview.postMessage(line);"
                                  "const busy = (ms) => { const end = performance.now() + ms;"
                                  "  while (performance.now() < end) {} };"
                                  "window.amAudioBridge.context().then((context) => {"
                                  "  const tone = new OscillatorNode(context, { frequency: 1000 });"
                                  "  const half = new GainNode(context, { gain: 0.5 });"
                                  "  tone.connect(half);"
                                  "  window.amAudioBridge.tap(half);"
                                  "  tone.start();"
                                  "  say('am:tone');"
                                  "  let times = 0;"
                                  "  const timer = setInterval(() => {"
                                  "    busy(250);"
                                  "    say(`am:busy ${++times}`);"
                                  "    if (times === 5) clearInterval(timer);"
                                  "  }, 1000);"
                                  "}, (e) => say(`am:no tone ${e}`));"
                                  "</script>";
    // A 750 Hz sine at half scale, 22050 Hz, made into a WAV in the page and
    // played by an <audio> element, the way MusicKit plays: the bridge taps
    // it when it plays. Looped, so it goes on until paused; 12 s long, since
    // the browser skips a little where a loop starts again, and the second
    // check_tone() measures mustn't have that in it.
    pages[origin + "element.html"] =
        "<!doctype html><title>t</title><script>"
        "const say = (line) => window.chrome.webview.postMessage(line);"
        // Chromium gives sounds of 5 seconds or less no media controls.
        "const rate = 22050, frames = rate * 12;"
        "const wav = new DataView(new ArrayBuffer(44 + frames * 2));"
        "const text = (at, s) => { for (let i = 0; i < 4; ++i) wav.setUint8(at + i, "
        "  s.charCodeAt(i)); };"
        "text(0, 'RIFF'); wav.setUint32(4, 36 + frames * 2, true); text(8, 'WAVE');"
        "text(12, 'fmt '); wav.setUint32(16, 16, true); wav.setUint16(20, 1, true);"
        "wav.setUint16(22, 1, true); wav.setUint32(24, rate, true);"
        "wav.setUint32(28, rate * 2, true); wav.setUint16(32, 2, true);"
        "wav.setUint16(34, 16, true); text(36, 'data'); wav.setUint32(40, frames * 2, true);"
        "for (let i = 0; i < frames; ++i) {"
        "  wav.setInt16(44 + i * 2, Math.round(16383 * Math.sin(2 * Math.PI * 750 * i / rate)),"
        "               true);"
        "}"
        "const url = URL.createObjectURL(new Blob([wav.buffer], { type: 'audio/wav' }));"
        "window.player = new Audio(url);"
        "window.player.loop = true;"
        // Only once the bridge is ready, so not a sample goes anywhere else
        // (and nothing reaches the page's own output).
        "window.amAudioBridge.context().then(() => window.player.play())"
        "  .then(() => say('am:playing'), (e) => say(`am:not playing ${e}`));"
        "</script>";
    // Samples no sound card should get: over full scale, and not numbers.
    pages[origin + "bad.html"] =
        page_with("window.amAudioBridge.context().then((context) => {"
                  "  const buffer = context.createBuffer(2, 4800, context.sampleRate);"
                  "  buffer.getChannelData(0).fill(7);"
                  "  buffer.getChannelData(1).fill(NaN);"
                  "  const source = new AudioBufferSourceNode(context, { buffer, loop: true });"
                  "  window.amAudioBridge.tap(source);"
                  "  source.start();"
                  "});");
    return pages;
}

// Options that serve `pages`, allow only our own origin and what a page makes
// itself, and tell `seen` everything.
WebView::Options options_for(Seen& seen, const Pages& pages) {
    WebView::Options options;
    options.page_origin = std::string(kOrigin);
    // Without a GPU, as in the daemon: Chromium would load the graphics driver, and
    // NVIDIA's can crash if a process starts while it's being unloaded.
    options.browser_arguments = {"--disable-background-timer-throttling",
                                 "--disable-renderer-backgrounding", "--disable-gpu"};
    options.page = [&pages](std::string_view url) -> std::optional<std::string> {
        const auto page = pages.find(url);
        return page == pages.end() ? std::nullopt : std::optional(page->second);
    };
    options.allows = [&seen](const UrlRequest& request) {
        if (request.use == UrlUse::Fetch) {
            seen.note([&] { seen.fetches.emplace_back(request.url); });
        }
        return request.url.starts_with(kOrigin) || request.url.starts_with("blob:") ||
               request.url.starts_with("about:");
    };
    options.on_page_line = [&seen](WebViewLoad load, std::string_view line) {
        seen.note([&] { seen.lines.push_back({load, std::string(line)}); });
    };
    options.on_audio = [](std::span<const float* const>, std::size_t) noexcept {};
    options.on_load_start = [&seen](WebViewLoad load, std::string_view url) {
        seen.note([&] { seen.starts.push_back({load, std::string(url)}); });
    };
    options.on_load_end = [&seen](WebViewLoad load, std::string_view url, int status) {
        seen.note([&] { seen.ends.push_back({load, std::string(url), status}); });
    };
    options.on_process_gone = [&seen](WebViewGone gone, std::string_view) {
        seen.note([&] { seen.gone.push_back(gone); });
    };
    return options;
}

// Starts a web view, or says why the case is skipped and returns nothing.
std::optional<WebView> start(WebView::Options options) {
    auto view = WebView::create(std::move(options));
    if (view) {
        return std::move(*view);
    }
    if (view.error() == std::errc::operation_not_permitted) {
        std::printf("AM_TEST_SKIPPED: the browser's sandbox can't start here\n");
    } else {
        FAIL_CHECK("create() failed: " << view.error().message());
    }
    return std::nullopt;
}

std::string url(std::string_view page) { return std::string(kOrigin) + std::string(page); }

// Navigates to `page` and waits for its load to end; returns that load.
std::optional<Seen::Load> load_page(WebView& view, Seen& seen, std::string_view page) {
    std::size_t before = 0;
    {
        const std::lock_guard guard(seen.lock);
        before = seen.ends.size();
    }
    view.navigate(url(page));
    if (!seen.wait([&] { return seen.ends.size() > before; })) {
        return std::nullopt;
    }
    const std::lock_guard guard(seen.lock);
    return seen.ends.back();
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// The parent of `pid`, or 0.
int parent_of(int pid) {
    const std::string stat = read_file("/proc/" + std::to_string(pid) + "/stat");
    const auto after_name = stat.rfind(") "); // then the state, then the parent
    if (after_name == std::string::npos || stat.size() < after_name + 5) {
        return 0;
    }
    int parent = 0;
    std::from_chars(stat.data() + after_name + 4, stat.data() + stat.size(), parent);
    return parent;
}

// The memory this program asked for itself, in MB.
int own_megabytes() {
    const std::string status = read_file("/proc/self/status");
    const auto digits = status.find_first_of("0123456789", status.find("RssAnon:"));
    int kilobytes = 0;
    if (digits != std::string::npos) {
        std::from_chars(status.data() + digits, status.data() + status.size(), kilobytes);
    }
    return kilobytes / 1024;
}

// Kills this program's renderers, as a crash would. Returns how many.
int kill_renderers() {
    int killed = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator("/proc", error)) {
        const std::string name = entry.path().filename().string();
        int pid = 0;
        if (std::from_chars(name.data(), name.data() + name.size(), pid).ec != std::errc{} ||
            !read_file(entry.path() / "cmdline").contains("--type=renderer")) {
            continue;
        }
        int above = pid;
        while (above > 1 && above != ::getpid()) {
            above = parent_of(above);
        }
        if (above == ::getpid() && ::kill(pid, SIGKILL) == 0) {
            ++killed;
        }
    }
    return killed;
}

// A web server on 127.0.0.1 that sends /start on to /end and notes what it was
// asked for. Any /piece... is a download of kPieceBytes, and /file is one to
// keep as am-download-file.txt.
class RedirectServer {
  public:
    static constexpr std::size_t kPieceBytes = 1'000'000;

    // `to`: the host its redirect names, this machine either way.
    explicit RedirectServer(const std::string& to = "127.0.0.1")
        : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        auto* any = reinterpret_cast<sockaddr*>(&address);
        ready_ = ::bind(socket_, any, size) == 0 && ::listen(socket_, 8) == 0 &&
                 ::getsockname(socket_, any, &size) == 0;
        const std::string port = std::to_string(ntohs(address.sin_port));
        origin_ = "http://127.0.0.1:" + port;
        end_ = "http://" + to + ":" + port + "/end";
        thread_ = std::thread([this] { serve(); });
    }
    ~RedirectServer() {
        ::shutdown(socket_, SHUT_RDWR); // ends accept()
        thread_.join();
        ::close(socket_);
    }
    RedirectServer(const RedirectServer&) = delete;
    RedirectServer& operator=(const RedirectServer&) = delete;
    RedirectServer(RedirectServer&&) = delete;
    RedirectServer& operator=(RedirectServer&&) = delete;

    [[nodiscard]] bool ready() const { return ready_; }
    [[nodiscard]] const std::string& origin() const { return origin_; }
    [[nodiscard]] int starts() const { return starts_; }
    [[nodiscard]] int ends() const { return ends_; }
    [[nodiscard]] int pieces() const { return pieces_; }
    [[nodiscard]] int files() const { return files_; }

  private:
    void serve() {
        for (;;) {
            const int client = ::accept4(socket_, nullptr, nullptr, SOCK_CLOEXEC);
            if (client < 0) {
                return;
            }
            std::array<char, 4096> buffer{};
            const ssize_t got = ::recv(client, buffer.data(), buffer.size(), 0);
            const std::string_view request(buffer.data(),
                                           got > 0 ? static_cast<std::size_t>(got) : 0);
            const bool start = request.starts_with("GET /start");
            starts_ += start ? 1 : 0;
            ends_ += request.starts_with("GET /end") ? 1 : 0;
            // A download a browser may keep for a day.
            const bool piece = request.starts_with("GET /piece");
            pieces_ += piece ? 1 : 0;
            const bool file = request.starts_with("GET /file");
            files_ += file ? 1 : 0;
            const std::string answer =
                (piece   ? "HTTP/1.1 200 OK\r\nCache-Control: max-age=86400\r\n"
                 : start ? "HTTP/1.1 302 Found\r\nLocation: " + end_ + "\r\n"
                 : file  ? std::string("HTTP/1.1 200 OK\r\n"
                                       "Content-Disposition: attachment; "
                                       "filename=am-download-file.txt\r\n")
                         : std::string("HTTP/1.1 200 OK\r\n")) +
                "Access-Control-Allow-Origin: *\r\nContent-Length: " +
                std::to_string(piece ? kPieceBytes : 0) + "\r\nConnection: close\r\n\r\n" +
                std::string(piece ? kPieceBytes : 0, 'x');
            for (std::size_t sent = 0; sent < answer.size();) {
                const ssize_t more =
                    ::send(client, answer.data() + sent, answer.size() - sent, MSG_NOSIGNAL);
                if (more <= 0) {
                    break;
                }
                sent += static_cast<std::size_t>(more);
            }
            ::close(client);
        }
    }

    int socket_;
    bool ready_ = false;
    std::string origin_;
    std::string end_;
    std::atomic<int> starts_ = 0;
    std::atomic<int> ends_ = 0;
    std::atomic<int> pieces_ = 0;
    std::atomic<int> files_ = 0;
    std::thread thread_;
};

// The audio on_audio() hands over, kept in memory only, never on disk. The
// first kMax frames are kept; every frame is counted.
struct Heard {
    static constexpr std::size_t kMax = 48000 * 6;
    std::vector<float> left = std::vector<float>(kMax);
    std::vector<float> right = std::vector<float>(kMax);
    std::atomic<std::size_t> frames = 0;
    std::atomic<int> not_two_channels = 0;
    std::atomic<std::size_t> biggest_block = 0;

    // on_audio(): no lock, no allocation, as the contract asks.
    void take(std::span<const float* const> channels, std::size_t count) noexcept {
        if (channels.size() != 2) {
            ++not_two_channels;
            return;
        }
        const std::size_t at = frames.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < count && at + i < kMax; ++i) {
            left[at + i] = channels[0][i];
            right[at + i] = channels[1][i];
        }
        if (count > biggest_block.load(std::memory_order_relaxed)) {
            biggest_block.store(count, std::memory_order_relaxed);
        }
        frames.store(at + count, std::memory_order_release);
    }

    // Waits until at least `count` frames have come, or kWait.
    [[nodiscard]] bool wait_for(std::size_t count) const {
        const auto until = std::chrono::steady_clock::now() + kWait;
        while (frames.load(std::memory_order_acquire) < count) {
            if (std::chrono::steady_clock::now() > until) {
                return false;
            }
            std::this_thread::sleep_for(20ms);
        }
        return true;
    }

    // Whether no frame comes for a while, `settle` after the audio should
    // have stopped.
    [[nodiscard]] bool stays_quiet(std::chrono::milliseconds settle = 500ms) const {
        std::this_thread::sleep_for(settle);
        const std::size_t before = frames.load(std::memory_order_acquire);
        std::this_thread::sleep_for(700ms);
        return frames.load(std::memory_order_acquire) == before;
    }
};

// What a stretch of a channel sounds like: its pitch by upward zero
// crossings, and its level (RMS).
struct Tone {
    double hz = 0;
    double rms = 0;
};

Tone measure(const std::vector<float>& samples, std::size_t from, std::size_t count,
             std::uint32_t rate) {
    Tone tone;
    std::size_t crossings = 0;
    std::size_t first = 0;
    std::size_t last = 0;
    double sum = 0;
    for (std::size_t i = from; i < from + count; ++i) {
        sum += static_cast<double>(samples[i]) * samples[i];
        if (i > from && samples[i - 1] < 0.0F && samples[i] >= 0.0F) {
            if (crossings == 0) {
                first = i;
            }
            last = i;
            ++crossings;
        }
    }
    if (crossings > 1) {
        tone.hz = static_cast<double>(crossings - 1) * rate / static_cast<double>(last - first);
    }
    tone.rms = std::sqrt(sum / static_cast<double>(count));
    return tone;
}

// Checks the second it measures (after the first fifth of a second, which
// has the fade-in of the browser's own start) is a `hz` sine at `rms`, the
// same on both sides.
void check_tone(const Heard& heard, std::size_t start, std::uint32_t rate, double hz, double rms) {
    const std::size_t skip = start + rate / 5;
    REQUIRE(heard.frames.load() >= skip + rate);
    REQUIRE(skip + rate <= Heard::kMax);
    const Tone left = measure(heard.left, skip, rate, rate);
    const Tone right = measure(heard.right, skip, rate, rate);
    CHECK(left.hz > hz * 0.99);
    CHECK(left.hz < hz * 1.01);
    CHECK(left.rms > rms * 0.9);
    CHECK(left.rms < rms * 1.1);
    CHECK(right.hz == left.hz);
    CHECK(right.rms == left.rms);
    CHECK(heard.not_two_channels.load() == 0);
}

// A home folder of the test's own, so what the browser writes to disk is there.
struct TempHome {
    explicit TempHome(std::string_view test) : dir(test) {}
    am::test::TempDir dir;
    am::test::ScopedEnv home{"HOME", dir.path().string()};
    am::test::ScopedEnv config{"XDG_CONFIG_HOME", std::nullopt};
    am::test::ScopedEnv data{"XDG_DATA_HOME", std::nullopt};
};

} // namespace

TEST_CASE("WebView create() refuses options it can't work with") {
    Seen seen;
    const Pages pages = test_pages();
    const auto refused = [&](const auto& change) {
        WebView::Options options = options_for(seen, pages);
        change(options);
        const auto view = WebView::create(std::move(options));
        return !view && view.error() == std::errc::invalid_argument;
    };

    CHECK(refused([](WebView::Options& o) { o = {}; }));
    CHECK(refused([](WebView::Options& o) { o.page_origin.clear(); }));
    CHECK(refused([](WebView::Options& o) { o.page = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.allows = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.on_page_line = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.on_audio = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.sample_rate_hz = 0; }));
    CHECK(seen.count_events() == 0);
}

TEST_CASE("WebView numbers its loads and passes on the page's lines") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }

    const auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    CHECK(first->load == WebViewLoad{1});
    CHECK(first->url == url("a.html"));
    CHECK(first->status == 200);
    CHECK(seen.wait_line("am:a"));
    CHECK(seen.line("am:a")->load == WebViewLoad{1});
    {
        const std::lock_guard guard(seen.lock);
        REQUIRE(seen.starts.size() == 1);
        CHECK(seen.starts[0].load == WebViewLoad{1});
        CHECK(seen.starts[0].url == url("a.html"));
    }

    // Loading the same address again is a new load.
    const auto again = load_page(*view, seen, "a.html");
    REQUIRE(again);
    CHECK(again->load == WebViewLoad{2});
}

TEST_CASE("WebView runs a script only in the load on show") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }

    const auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    view->run_script(first->load, "say('am:one')");
    CHECK(seen.wait_line("am:one"));

    // Sent straight after navigate(), it would run in the next page if it ran
    // at all: it's dropped.
    view->navigate(url("b.html"));
    view->run_script(first->load, "say('am:late')");
    REQUIRE(seen.wait([&] { return seen.ends.size() == 2; }));
    // Scripts run in order, so once the last one's line is in, the others
    // have run or been dropped.
    view->run_script(first->load, "say('am:stale')");
    view->run_script(WebViewLoad{}, "say('am:none')");
    view->run_script(WebViewLoad{3}, "say('am:future')");
    view->run_script(WebViewLoad{2}, "say('am:two')");
    CHECK(seen.wait_line("am:two"));
    CHECK(seen.line("am:two")->load == WebViewLoad{2});
    CHECK(!seen.line("am:late"));
    CHECK(!seen.line("am:stale"));
    CHECK(!seen.line("am:none"));
    CHECK(!seen.line("am:future"));
}

TEST_CASE("WebView loads nothing allows() refuses") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }

    // A refused navigation never starts: it gets no number, and the page on
    // show stays, scripts and all.
    const auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    view->navigate("https://example.com/");
    view->run_script(first->load, "say('am:still')");
    CHECK(seen.wait_line("am:still"));

    // Nor does a page get another site, or another of our pages.
    const auto fetching = load_page(*view, seen, "fetch.html");
    REQUIRE(fetching);
    CHECK(fetching->load == WebViewLoad{2});
    CHECK(seen.wait_line("am:other failed"));
    CHECK(seen.line("am:ours failed"));
    const std::lock_guard guard(seen.lock);
    CHECK(std::ranges::contains(seen.fetches, "https://example.com/"));
}

TEST_CASE("WebView asks allows() about where a redirect goes too") {
    Seen seen;
    const RedirectServer server;
    REQUIRE(server.ready());
    Pages pages = test_pages();
    pages[url("redirect.html")] = page_with("const ask = (what) => fetch('" + server.origin() +
                                            "' + what).then(() => 'got it', () => 'failed');"
                                            "ask('/start').then((r) => say(`am:start ${r}`));");
    WebView::Options options = options_for(seen, pages);
    options.allows = [&](const UrlRequest& request) {
        return request.url.starts_with(kOrigin) || request.url == server.origin() + "/start";
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "redirect.html"));
    CHECK(seen.wait_line("am:start failed"));
    CHECK(server.starts() == 1);
    // Not that server.ends() is 0: Qt sends the redirect on before it asks, so
    // now and then it gets there, though the page never sees the answer. The
    // next case is what keeps it from being sent.
    const int refused = server.ends();
    CHECK(refused <= 1);

    // The same with both allowed gets there, so it was allows() that stopped it.
    options = options_for(seen, pages);
    options.allows = [&](const UrlRequest& request) {
        return request.url.starts_with(kOrigin) || request.url.starts_with(server.origin());
    };
    view = start(std::move(options));
    REQUIRE(view);
    REQUIRE(load_page(*view, seen, "redirect.html"));
    CHECK(seen.wait_line("am:start got it"));
    CHECK(server.ends() == refused + 1);
}

// People set these for every Qt browser they have, and Qt puts them before what
// we ask for. ctest runs this case and the next with all of them set
// (tests/CMakeLists.txt); the next needs our switches to have arrived.
TEST_CASE("the environment can't change the browser's switches") {
    for (const char* name : {"QTWEBENGINE_CHROMIUM_FLAGS", "QTWEBENGINE_DISABLE_SANDBOX",
                             "QTWEBENGINE_REMOTE_DEBUGGING", "QT_QPA_PLATFORMTHEME"}) {
        CAPTURE(name);
        CHECK(std::getenv(name) == nullptr);
    }
}

// Qt's offscreen plugin would otherwise use the desktop's X server for OpenGL, and
// Xlib ends the program when that server goes away at logout (#649).
TEST_CASE("WebView connects to no X server") {
    const am::test::XServerProbe server;
    REQUIRE(server.ready());
    const am::test::ScopedEnv display("DISPLAY", server.display());
    Seen seen;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    // The daemon's: without --disable-gpu, Chromium looks for a server too.
    options.browser_arguments.assign(am::daemon::kWebViewSwitches.begin(),
                                     am::daemon::kWebViewSwitches.end());
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "a.html"));
    CHECK(seen.wait_line("am:a"));
    CHECK(server.connections() == 0);
}

TEST_CASE("the browser gets the switches it was asked for") {
    Seen seen;
    const RedirectServer server("localhost");
    REQUIRE(server.ready());
    Pages pages = test_pages();
    pages[url("fetch.html")] =
        page_with("fetch('" + server.origin() +
                  "/start').then(() => say('am:got it'), () => say('am:failed'));");
    WebView::Options options = options_for(seen, pages);
    options.allows = [](const UrlRequest&) { return true; };
    options.browser_arguments.emplace_back("--host-resolver-rules=MAP * ~NOTFOUND");
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "fetch.html"));
    CHECK(seen.wait_line("am:failed"));
    CHECK(server.starts() == 0);
}

// The daemon gives the player page such a policy (kPlayerSitesPolicy in
// page_policy.hpp).
TEST_CASE("a redirect the page's own policy leaves out is never sent") {
    Seen seen;
    const RedirectServer server("localhost"); // from 127.0.0.1 to localhost
    REQUIRE(server.ready());
    Pages pages = test_pages();
    pages[url("redirect.html")] =
        "<!doctype html><meta http-equiv=\"Content-Security-Policy\" content=\"default-src blob: "
        "data: 'unsafe-inline' 'unsafe-eval' " +
        server.origin() + "\">" +
        page_with("fetch('" + server.origin() +
                  "/start').then(() => say('am:got it'), () => say('am:failed'));");
    WebView::Options options = options_for(seen, pages);
    // allows() lets it through, so only the policy stands in the way.
    options.allows = [](const UrlRequest&) { return true; };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "redirect.html"));
    CHECK(seen.wait_line("am:failed"));
    CHECK(server.starts() == 1);
    CHECK(server.ends() == 0);
}

TEST_CASE("WebView takes lines only from the page on show") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }

    SECTION("not from a frame of another origin") {
        REQUIRE(load_page(*view, seen, "frame.html"));
        CHECK(seen.wait_line("am:frame refused"));
        CHECK(!seen.line("am:forged"));
    }
    SECTION("not under another load's number, or in a shape that isn't ours") {
        REQUIRE(load_page(*view, seen, "forge.html"));
        CHECK(seen.wait_line("am:done"));
        const std::lock_guard guard(seen.lock);
        CHECK(seen.lines.size() == 1);
    }
}

TEST_CASE("WebView gets a long line whole") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "long.html"));
    REQUIRE(seen.wait_line("am:done"));
    for (const std::size_t size : {16384U, 16392U, 20000U, 32768U, 40000U, 65536U}) {
        std::string line = std::to_string(size) + ' ';
        for (std::size_t i = line.size(); i < size; ++i) {
            line += static_cast<char>('a' + (i + i / 1000) % 26);
        }
        CAPTURE(size);
        CHECK(seen.line(line).has_value()); // not the line itself, which would be printed
    }
}

TEST_CASE("WebView stays on its page and opens no window") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }
    const auto shown = load_page(*view, seen, "a.html");
    REQUIRE(shown);
    view->run_script(shown->load, "say(`am:popup ${window.open('b.html')}`);"
                                  "location.href = 'b.html';"
                                  "setTimeout(() => {"
                                  "  location.href = 'https://example.com/';"
                                  "  setTimeout(() => say('am:stayed'), 300);"
                                  "}, 300);");
    CHECK(seen.wait_line("am:popup null"));
    CHECK(seen.wait_line("am:stayed"));
    const std::lock_guard guard(seen.lock);
    CHECK(seen.starts.size() == 1);
}

// Qt refuses screen capture and the clipboard by itself. Location isn't here:
// Chromium holds a hidden page's request for it without asking Qt, so the page
// gets no answer and no position.
TEST_CASE("WebView refuses the permissions a page asks for, and saves nothing") {
    const TempHome home("qt-permissions");
    Seen seen;
    Pages pages = test_pages();
    pages[url("asks.html")] = page_with(
        "const ask = (what, request) => request.then("
        "  (got) => say(`am:${what} ${got}`), (e) => say(`am:${what} ${e.name}`));"
        "ask('microphone', navigator.mediaDevices.getUserMedia({ audio: true }));"
        "ask('camera', navigator.mediaDevices.getUserMedia({ video: true }));"
        "ask('screen', navigator.mediaDevices.getDisplayMedia());"
        "ask('notifications', Notification.requestPermission());"
        "say(`am:clipboard ${document.execCommand('copy')} ${document.execCommand('paste')}`);");
    WebView::Options options = options_for(seen, pages);
    // No real microphone or camera opens if a request is let through.
    options.browser_arguments.emplace_back("--use-fake-device-for-media-stream");
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "asks.html"));
    // AbortError is Qt's refusal: a missing device would be NotFoundError.
    CHECK(seen.wait_line("am:microphone AbortError"));
    CHECK(seen.wait_line("am:camera AbortError"));
    CHECK(seen.wait_line("am:screen AbortError"));
    CHECK(seen.wait_line("am:notifications denied"));
    CHECK(seen.wait_line("am:clipboard false false"));

    view.reset(); // a profile on disk has saved its answers by now
    for (const auto& entry : std::filesystem::recursive_directory_iterator(home.dir.path())) {
        if (entry.is_regular_file()) {
            CAPTURE(entry.path());
            CHECK_FALSE(read_file(entry.path()).contains("player.invalid"));
        }
    }
}

TEST_CASE("WebView writes no file for a download") {
    const TempHome home("qt-downloads");
    const RedirectServer server;
    REQUIRE(server.ready());
    Seen seen;
    Pages pages = test_pages();
    pages[url("download.html")] = page_with("const link = document.createElement('a');"
                                            "link.href = URL.createObjectURL(new Blob(['x']));"
                                            "link.download = 'am-download-link.txt';"
                                            "link.click();"
                                            "const frame = document.createElement('iframe');"
                                            "frame.src = '" +
                                            server.origin() +
                                            "/file';"
                                            "document.documentElement.append(frame);");
    WebView::Options options = options_for(seen, pages);
    options.allows = [](const UrlRequest&) { return true; };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "download.html"));
    std::this_thread::sleep_for(1s); // nothing says when a download was refused
    CHECK(server.files() == 1);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(home.dir.path())) {
        CAPTURE(entry.path());
        CHECK_FALSE(entry.path().filename().string().starts_with("am-download"));
    }
}

// A page's size doesn't count in its address, which goes along with everything
// it asks for.
TEST_CASE("WebView shows a page of any size") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }
    const auto big = load_page(*view, seen, "big.html");
    REQUIRE(big);
    CHECK(big->status == 200);
    CHECK(seen.wait_line("am:big html CSS1Compat"));
}

TEST_CASE("WebView keeps a song's worth of what a page downloads, and no more") {
    // Freed pieces go back to the system at once. Otherwise glibc keeps some of them,
    // a different number each run, and the memory measured below moves by megabytes.
    ::mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    Seen seen;
    const RedirectServer server;
    REQUIRE(server.ready());
    Pages pages = test_pages();
    pages[url("downloads.html")] = page_with("(async () => {"
                                             "  let bytes = 0;"
                                             "  for (let i = 0; i < 60; ++i) {"
                                             "    const got = await fetch('" +
                                             server.origin() +
                                             "/piece' + i);"
                                             "    bytes += (await got.arrayBuffer()).byteLength;"
                                             "  }"
                                             "  say(`am:downloaded ${bytes}`);"
                                             "  for (let i = 52; i < 60; ++i) {"
                                             "    await (await fetch('" +
                                             server.origin() +
                                             "/piece' + i)).arrayBuffer();"
                                             "  }"
                                             "  say('am:again');"
                                             "})();");
    WebView::Options options = options_for(seen, pages);
    options.allows = [](const UrlRequest&) { return true; };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "a.html"));
    const int before = own_megabytes();
    REQUIRE(load_page(*view, seen, "downloads.html"));
    REQUIRE(seen.wait_line("am:downloaded 60000000"));
    CHECK(own_megabytes() - before < 30); // about 15, and 50 or more without a limit
    REQUIRE(seen.wait_line("am:again"));
    CHECK(server.pieces() == 60); // the last 8 MB came from memory
}

TEST_CASE("WebView ends a load page() has nothing for with status 0") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }
    const auto missing = load_page(*view, seen, "missing.html");
    REQUIRE(missing);
    CHECK(missing->load == WebViewLoad{1});
    CHECK(missing->url == url("missing.html"));
    CHECK(missing->status == 0);

    // The next page loads as usual.
    const auto next = load_page(*view, seen, "a.html");
    REQUIRE(next);
    CHECK(next->load == WebViewLoad{2});
    CHECK(next->status == 200);
}

TEST_CASE("WebView says when the page's renderer goes, and navigate() brings it back") {
    Seen seen;
    const Pages pages = test_pages();
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }
    const auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    REQUIRE(kill_renderers() > 0);
    REQUIRE(seen.wait([&] { return !seen.gone.empty(); }));
    {
        const std::lock_guard guard(seen.lock);
        CHECK(seen.gone[0] == WebViewGone::Renderer);
    }
    view->run_script(first->load, "say('am:dead')");

    const auto back = load_page(*view, seen, "a.html");
    REQUIRE(back);
    CHECK(back->load == WebViewLoad{2});
    CHECK(back->status == 200);
    view->run_script(back->load, "say('am:back')");
    CHECK(seen.wait_line("am:back"));
    CHECK(!seen.line("am:dead"));
}

TEST_CASE("WebView can be destroyed and created again") {
    Seen seen;
    const Pages pages = test_pages();
    {
        // Destroyed straight after create(), with nothing loaded.
        const auto view = start(options_for(seen, pages));
        if (!view) {
            return;
        }
    }
    {
        // Destroyed while a navigation is on its way: nothing comes after.
        auto view = start(options_for(seen, pages));
        REQUIRE(view);
        view->navigate(url("a.html"));
        view->run_script(WebViewLoad{1}, "say('am:x')");
    }
    const std::size_t after_destroy = seen.count_events();
    std::this_thread::sleep_for(500ms);
    CHECK(seen.count_events() == after_destroy);

    // The count starts from 1 again.
    auto view = start(options_for(seen, pages));
    REQUIRE(view);
    const auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    CHECK(first->load == WebViewLoad{1});

    // Moving it hands over the same browser.
    WebView moved = std::move(*view);
    view.reset();
    const auto second = load_page(moved, seen, "b.html");
    REQUIRE(second);
    CHECK(second->load == WebViewLoad{2});
}

TEST_CASE("WebView hands a page's Web Audio to on_audio() at the rate asked for") {
    Seen seen;
    Heard heard;
    const Pages pages = test_pages();
    constexpr std::uint32_t kRate = 44100; // not the usual 48000, so it's the one asked for
    WebView::Options options = options_for(seen, pages);
    options.sample_rate_hz = kRate;
    options.on_audio = [&heard](std::span<const float* const> channels,
                                std::size_t frames) noexcept { heard.take(channels, frames); };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    REQUIRE(load_page(*view, seen, "tone.html"));
    CHECK(seen.wait_line("am:tone 44100"));
    REQUIRE(heard.wait_for(kRate * 3 / 2));
    check_tone(heard, 0, kRate, 1000.0, 0.5 / std::sqrt(2.0));
    CHECK(heard.biggest_block.load() <= 1024);

    // Another page: the tone's page has gone, and with it its audio.
    REQUIRE(load_page(*view, seen, "a.html"));
    CHECK(heard.stays_quiet());
}

namespace {

// Whether the browser's output has a PulseAudio server to play to. Without one
// Chromium uses a fake output, which keeps its own step. A socket file alone
// isn't enough: a server that crashed leaves it behind.
bool pulse_server_answers() {
    std::string path;
    if (const char* server = std::getenv("PULSE_SERVER")) {
        path = server;
        if (path.starts_with("unix:")) {
            path.erase(0, 5);
        }
    } else if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
        path = std::string(runtime) + "/pulse/native";
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(address.sun_path)) {
        return false;
    }
    std::ranges::copy(path, address.sun_path);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    const bool answers =
        connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    close(fd);
    return answers;
}

} // namespace

TEST_CASE("WebView has the browser ask a page for a whole block of audio at a time") {
    if (!pulse_server_answers()) {
        std::puts("AM_TEST_SKIPPED: no PulseAudio server for the browser's output");
        return;
    }
    Seen seen;
    Pages pages = test_pages();
    pages[url("step.html")] =
        page_with("window.amAudioBridge.context().then((context) =>"
                  "  say(`am:step ${Math.round(context.baseLatency * context.sampleRate)}`));");
    auto view = start(options_for(seen, pages));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "step.html"));
    CHECK(seen.wait_line("am:step 4096"));
}

// Held back until the block is full, the sound before a seek would be heard
// after it.
TEST_CASE("WebView hands over the last of a sound as soon as it stops") {
    Seen seen;
    Heard heard;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    std::array<std::size_t, 1024> cuts{}; // where a block ended before it was full
    std::atomic<std::size_t> cut_count = 0;
    options.on_audio = [&](std::span<const float* const> channels, std::size_t frames) noexcept {
        heard.take(channels, frames);
        const std::size_t cut = cut_count.load();
        if (frames < 1024 && cut < cuts.size()) {
            cuts[cut] = heard.frames.load();
            cut_count = cut + 1;
        }
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "stops.html"));
    REQUIRE(heard.wait_for(48000 * 3 / 2));

    const auto sound = std::span(heard.right).first(48000 * 3 / 2);
    const auto last = std::ranges::find_if(sound.rbegin(), sound.rend(),
                                           [](float sample) { return sample != 0.0F; });
    REQUIRE(last != sound.rend());
    const auto end = static_cast<std::size_t>(last.base() - sound.begin());
    REQUIRE(end < sound.size());
    // The worklet gets 128 frames at a time, so it notices at the 3456th.
    const auto ends = std::span(cuts).first(cut_count.load());
    const auto early =
        std::ranges::find_if(ends, [&](std::size_t cut) { return cut >= end && cut <= end + 128; });
    REQUIRE(early != ends.end());
    // The next block ends where it would have anyway. Otherwise what Chromium
    // renders in one go never fills a block again, and the rest waits.
    REQUIRE(std::next(early) != ends.end());
    CHECK(*std::next(early) - *early == 4096 - 3456);
}

TEST_CASE("WebView takes very quiet music for sound, not for its end") {
    Seen seen;
    Heard heard;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    constexpr std::size_t kNone = SIZE_MAX;
    std::atomic<std::size_t> sound_from = kNone;
    std::atomic<int> cut_short = 0;
    options.on_audio = [&](std::span<const float* const> channels, std::size_t frames) noexcept {
        // The first block of sound may be short, as it starts wherever the
        // sound does.
        const std::size_t at = heard.frames;
        if (sound_from == kNone &&
            std::ranges::any_of(std::span(channels[0], frames),
                                [](float sample) { return sample != 0.0F; })) {
            sound_from = at;
        }
        cut_short += frames < 1024 && sound_from != kNone && at >= sound_from + 4096 ? 1 : 0;
        heard.take(channels, frames);
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "faint.html"));
    REQUIRE(heard.wait_for(48000));
    CHECK(cut_short.load() == 0);
}

// The page only says so once its main thread gets to it, and the sound that came
// before would be missing from the start of the song.
TEST_CASE("WebView hands over a media element's audio before the page says it plays") {
    Seen seen;
    Heard heard;
    Pages pages = test_pages();
    pages[url("untold.html")] =
        "<!doctype html><script>const Real = Audio; window.Audio = function (address) {"
        "  const element = new Real(address);"
        "  element.addEventListener('playing', (e) => e.stopImmediatePropagation());"
        "  return element;"
        "};</script>" +
        pages[url("element.html")];
    WebView::Options options = options_for(seen, pages);
    options.on_audio = [&heard](std::span<const float* const> channels,
                                std::size_t frames) noexcept { heard.take(channels, frames); };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "untold.html"));
    REQUIRE(heard.wait_for(48000 * 3 / 2));
    check_tone(heard, 0, 48000, 750.0, 0.5 / std::sqrt(2.0));
}

// After a switch, AudioPath drops sound as the old song's until it gets a
// silent block. A song that is loud from its first sample has none of its own.
TEST_CASE("a song that starts loud is let in whole after a switch") {
    Seen seen;
    const auto audio = std::make_unique<am::audio::AudioPath>(48000);
    audio->let_page_write(false);
    audio->let_page_write_after_silence();
    std::atomic<bool> let_in = false;
    std::atomic<std::size_t> dropped = 0;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    options.on_audio = [&](std::span<const float* const> channels, std::size_t frames) noexcept {
        if (audio->write_planar(channels, frames) > 0) {
            let_in = true;
        } else if (!let_in) {
            dropped += frames;
        }
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "element.html"));
    const auto until = std::chrono::steady_clock::now() + kWait;
    while (!let_in && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(let_in);
    CHECK(dropped.load() == 0);
}

// Chromium still has a little of the old song when the page says it stopped,
// and as the next song goes in the page says so once more. A page that is slow to
// stop plays on until AudioPath's wait runs out, and what comes in then is let in
// on purpose, so it is not counted.
TEST_CASE("the last bit of a song isn't let in after a switch") {
    Seen seen;
    const auto audio = std::make_unique<am::audio::AudioPath>(48000);
    std::vector<float> out(2048);
    std::atomic<std::size_t> sound = 0; // slices with sound in them
    constexpr std::size_t kWaitFrames = 48000 * am::audio::AudioPath::kSilenceWaitMillis / 1000;
    std::atomic<std::size_t> offered = 0; // frames with sound since the switch
    std::atomic<std::size_t> leaked = 0;  // frames
    std::atomic<bool> switched = false;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    options.on_audio = [&](std::span<const float* const> channels, std::size_t frames) noexcept {
        const bool loud = std::ranges::any_of(std::span(channels[0], frames), [](float sample) {
            return std::abs(sample) >= am::audio::AudioPath::kSilentPeak;
        });
        sound += loud ? 1 : 0;
        offered += loud ? frames : 0;
        const std::size_t let_in = audio->write_planar(channels, frames);
        leaked += loud && switched && offered < kWaitFrames ? let_in : 0;
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    const auto page = load_page(*view, seen, "element.html");
    REQUIRE(page);
    REQUIRE(seen.wait_line("am:playing"));
    int judged = 0; // rounds where the page stopped before the wait ran out
    for (int i = 0; i < 20; ++i) {
        const std::size_t before = sound;
        const auto until = std::chrono::steady_clock::now() + kWait;
        while (sound < before + 8 && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(5ms);
        }
        REQUIRE(sound >= before + 8);
        // As Playback switches songs.
        audio->let_page_write(false);
        audio->set_state(am::common::PlaybackState::Stopped);
        audio->discard();
        while (!audio->quiet()) {
            audio->render(out);
        }
        offered = 0;
        audio->let_page_write_after_silence();
        audio->set_state(am::common::PlaybackState::Playing);
        switched = true;
        view->run_script(page->load,
                         "player.pause(); setTimeout(() => { player.src = url; }, 20);");
        std::this_thread::sleep_for(200ms);
        judged += offered < kWaitFrames ? 1 : 0;
        switched = false;
        view->run_script(page->load, "player.play();");
    }
    CHECK(leaked == 0);
    CHECK(judged > 10);
}

TEST_CASE("WebView hands over a media element's audio while it plays, and nothing once paused") {
    Seen seen;
    Heard heard;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    options.on_audio = [&heard](std::span<const float* const> channels,
                                std::size_t frames) noexcept { heard.take(channels, frames); };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    const auto playing = load_page(*view, seen, "element.html");
    REQUIRE(playing);
    REQUIRE(seen.wait_line("am:playing"));
    REQUIRE(heard.wait_for(48000 * 3 / 2));
    check_tone(heard, 0, 48000, 750.0, 0.5 / std::sqrt(2.0));
    view->run_script(playing->load, "window.player.pause()");
    CHECK(heard.stays_quiet());
}

// Chromium's own would have controls that go around the daemon (#396). It needs a
// process of its own, as under ctest: the first view's switches count for all of them.
TEST_CASE("a playing page adds no media player to the bus, with the daemon's switches") {
    const am::test::PrivateBus private_bus("qt-one-player");
    if (!private_bus.running()) {
        std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    Seen seen;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    options.browser_arguments.assign(am::daemon::kWebViewSwitches.begin(),
                                     am::daemon::kWebViewSwitches.end());
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "element.html"));
    REQUIRE(seen.wait_line("am:playing"));

    // Chromium's shows up within a moment of the sound.
    sd_bus* bus = nullptr;
    REQUIRE(sd_bus_open_user(&bus) >= 0);
    std::vector<std::string> players;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (players.empty() && std::chrono::steady_clock::now() < deadline) {
        players = am::test::media_players(bus);
        std::this_thread::sleep_for(50ms);
    }
    CHECK(players.empty());
    sd_bus_flush_close_unref(bus);
}

TEST_CASE("WebView's audio never goes past full scale or stops being a number") {
    Seen seen;
    Heard heard;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    options.on_audio = [&heard](std::span<const float* const> channels,
                                std::size_t frames) noexcept { heard.take(channels, frames); };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "bad.html"));
    REQUIRE(heard.wait_for(24000));
    const auto left = std::span(heard.left).first(24000);
    const auto right = std::span(heard.right).first(24000);
    CHECK(std::ranges::max(left) == 1.0F);
    CHECK(std::ranges::all_of(right, [](float sample) { return sample == 0.0F; }));
}

TEST_CASE("WebView resumes a playing page's audio after the context suspends (#648)") {
    Seen seen;
    Heard heard;
    const Pages pages = test_pages();
    WebView::Options options = options_for(seen, pages);
    options.on_audio = [&heard](std::span<const float* const> channels,
                                std::size_t frames) noexcept { heard.take(channels, frames); };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    const auto playing = load_page(*view, seen, "element.html");
    REQUIRE(playing);
    REQUIRE(seen.wait_line("am:playing"));
    REQUIRE(heard.wait_for(48000 / 2));

    // Simulate Chromium suspending the context mid-song when the sound card
    // fails: the element is still playing, so the bridge must resume it.
    view->run_script(playing->load,
                     "window.amAudioBridge.context().then((c) => c.suspend())"
                     "  .then(() => window.chrome.webview.postMessage('am:suspended'));");
    REQUIRE(seen.wait_line("am:suspended"));

    const std::size_t after_suspend = heard.frames.load(std::memory_order_acquire);
    REQUIRE(heard.wait_for(after_suspend + 48000 * 3 / 2));
    check_tone(heard, after_suspend, 48000, 750.0, 0.5 / std::sqrt(2.0));
}

namespace {

// Counts the UDP packets it gets at `host`.
class PacketCounter {
  public:
    explicit PacketCounter(in_addr_t host)
        : socket_(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(host);
        socklen_t size = sizeof(address);
        auto* any = reinterpret_cast<sockaddr*>(&address);
        const timeval wait{.tv_sec = 0, .tv_usec = 50'000};
        ready_ = ::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) == 0 &&
                 ::bind(socket_, any, size) == 0 && ::getsockname(socket_, any, &size) == 0;
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] {
            std::array<char, 2048> buffer{};
            while (!stop_) {
                packets_ += ::recv(socket_, buffer.data(), buffer.size(), 0) > 0 ? 1 : 0;
            }
        });
    }
    ~PacketCounter() {
        stop_ = true;
        thread_.join();
        ::close(socket_);
    }
    PacketCounter(const PacketCounter&) = delete;
    PacketCounter& operator=(const PacketCounter&) = delete;
    PacketCounter(PacketCounter&&) = delete;
    PacketCounter& operator=(PacketCounter&&) = delete;

    [[nodiscard]] bool ready() const { return ready_; }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] int packets() const { return packets_; }

  private:
    int socket_;
    bool ready_ = false;
    std::uint16_t port_ = 0;
    std::atomic<int> packets_ = 0;
    std::atomic<bool> stop_ = false;
    std::thread thread_;
};

// Servers at `host` the player may not reach, and a page that tries to, with
// what never asks allows().
struct RefusedServers {
    explicit RefusedServers(in_addr_t host) : preconnect(host), stun(host), turn(host) {
        const in_addr address{.s_addr = htonl(host)};
        std::array<char, INET_ADDRSTRLEN> text{};
        ::inet_ntop(AF_INET, &address, text.data(), text.size());
        name = text.data();
    }

    [[nodiscard]] bool ready() const { return preconnect.ready() && stun.ready() && turn.ready(); }

    // Says am:done once everything had a second to get out.
    [[nodiscard]] std::string page() const {
        const auto at = [this](std::uint16_t port) { return name + ":" + std::to_string(port); };
        return "<!doctype html><link rel=\"preconnect\" href=\"http://" + at(preconnect.port()) +
               "\">" +
               page_with("const ask = async (server) => {"
                         "  const peer = new RTCPeerConnection({ iceServers: [server] });"
                         "  peer.createDataChannel('x');"
                         "  await peer.setLocalDescription(await peer.createOffer());"
                         "};"
                         "Promise.allSettled(["
                         "  ask({ urls: 'stun:" +
                         at(stun.port()) +
                         "' }),"
                         "  ask({ urls: 'turn:" +
                         at(turn.port()) +
                         "?transport=tcp', username: 'u', credential: 'p' }),"
                         "]).then(() => setTimeout(() => say('am:done'), 1000));");
    }

    void check_none_reached() const {
        CHECK(preconnect.connections() == 0);
        CHECK(stun.packets() == 0);
        CHECK(turn.connections() == 0);
    }

    am::test::ConnectionCounter preconnect;
    PacketCounter stun;
    am::test::ConnectionCounter turn;
    std::string name;
};

// This machine's IPv4 address on a network, if it's on one.
std::optional<in_addr_t> network_address() {
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) {
        return std::nullopt;
    }
    std::optional<in_addr_t> found;
    for (const ifaddrs* one = all; one != nullptr && !found; one = one->ifa_next) {
        if (one->ifa_addr != nullptr && one->ifa_addr->sa_family == AF_INET &&
            (one->ifa_flags & IFF_LOOPBACK) == 0 && (one->ifa_flags & IFF_UP) != 0) {
            found = ntohl(reinterpret_cast<const sockaddr_in*>(one->ifa_addr)->sin_addr.s_addr);
        }
    }
    ::freeifaddrs(all);
    return found;
}

// The player's switches against the sites it may not reach.
void add_site_rules(WebView::Options& options) {
    for (const std::string_view argument : am::daemon::kWebViewSwitches) {
        options.browser_arguments.emplace_back(argument);
    }
    options.browser_arguments.emplace_back(am::daemon::kOfflineSwitch);
    options.browser_arguments.push_back("--proxy-bypass-list=" +
                                        am::daemon::player_proxy_bypass_list());
}

// No proxy but the one a test sets, while it lives.
struct NoProxySettings {
    std::array<am::test::ScopedEnv, 11> unset{{
        {"auto_proxy", std::nullopt},
        {"AUTO_PROXY", std::nullopt},
        {"all_proxy", std::nullopt},
        {"ALL_PROXY", std::nullopt},
        {"https_proxy", std::nullopt},
        {"HTTPS_PROXY", std::nullopt},
        {"http_proxy", std::nullopt},
        {"HTTP_PROXY", std::nullopt},
        {"no_proxy", std::nullopt},
        {"NO_PROXY", std::nullopt},
        {"SOCKS_SERVER", std::nullopt},
    }};
    // Nor KDE's.
    am::test::ScopedEnv home{"HOME", "/nonexistent"};
    am::test::ScopedEnv config{"XDG_CONFIG_DIRS", "/nonexistent"};
};

} // namespace

TEST_CASE("preconnect and WebRTC don't reach refused sites (#531)") {
    const NoProxySettings none;
    const RefusedServers servers(INADDR_LOOPBACK);
    REQUIRE(servers.ready());
    Seen seen;
    Pages pages = test_pages();
    pages[url("leak.html")] = servers.page();
    WebView::Options options = options_for(seen, pages);
    add_site_rules(options);
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "leak.html"));
    CHECK(seen.wait_line("am:done"));
    servers.check_none_reached();
}

// Needs Chromium to read our script: with one it can't parse, it goes direct.
TEST_CASE("the player's sites go through the person's proxy, and refused ones nowhere (#531)") {
    const auto host = network_address(); // a script can't stop what goes to 127.0.0.1
    if (!host) {
        std::puts("AM_TEST_SKIPPED: this machine isn't on a network");
        return;
    }
    const NoProxySettings none;
    const am::test::ConnectionCounter proxy;
    const RefusedServers servers(*host);
    REQUIRE(proxy.ready());
    REQUIRE(servers.ready());
    const am::test::ScopedEnv setting("https_proxy",
                                      "http://127.0.0.1:" + std::to_string(proxy.port()));
    Seen seen;
    Pages pages = test_pages();
    pages[url("leak.html")] = servers.page();
    pages[url("song.html")] = page_with("fetch('https://music.apple.com/', { mode: 'no-cors' })"
                                        "  .then(() => say('am:got it'), () => say('am:failed'));");
    WebView::Options options = options_for(seen, pages);
    options.allows = [](const UrlRequest&) { return true; };
    add_site_rules(options);
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    REQUIRE(load_page(*view, seen, "leak.html"));
    CHECK(seen.wait_line("am:done"));
    servers.check_none_reached();
    CHECK(proxy.connections() == 0);

    REQUIRE(load_page(*view, seen, "song.html"));
    CHECK(seen.wait_line("am:failed")); // this proxy hangs up
    CHECK(proxy.connections() > 0);
}
