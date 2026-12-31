// Linux implementation of src/pal/interfaces/web_view.hpp on the system's
// QtWebEngine (#426), built with -DAM_WITH_QTWEBENGINE=ON. Chromium, its
// decoders and Widevine are all the system's: we ship none of them.
//
//   reactor thread               the Qt thread
//   --------------               -------------
//   create(), navigate(),   ->   Browser: the page, its requests, its lines
//   run_script()                 and its audio (qt_web_view_script.hpp),
//                                and every callback
//
// The Qt thread is made once and lives as long as the process: Chromium can't
// be started twice in one. So the browser's switches are the first create()'s.
//
// What's narrower here than the interface allows, since the player page needs
// no more:
//
//   - The window only shows our own pages. A page can't take it anywhere else,
//     and can't fetch or frame another of ours: only navigate() opens them.
//   - Every popup is refused, without asking allow_popup().
//   - Every permission the page asks for is refused. So is every download, which
//     Qt does by itself for as long as nothing accepts one.
//   - Nothing is kept on disk (user_data_dir isn't used), so the browser
//     forgets everything when the daemon stops.
//   - on_process_gone() never says Browser: the browser is this process.

#include "web_view.hpp"

#include "common/app_name.hpp"
#include "pal/linux/browser_files_internal.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"
#include "pal/linux/qt_web_view_proxy.hpp"
#include "pal/linux/qt_web_view_script.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QGuiApplication>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QString>
#include <QUrl>
#include <QWebEnginePage>
#include <QWebEnginePermission>
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineSettings>
#include <QWebEngineUrlRequestInfo>
#include <QWebEngineUrlRequestInterceptor>
#include <QWebEngineUrlRequestJob>
#include <QWebEngineUrlScheme>
#include <QWebEngineUrlSchemeHandler>

#include <algorithm>
#include <array>
#include <charconv>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace am::pal {
namespace {

// The most a page may send in one POST: a line is a few hundred bytes, a block
// of audio 32 KB.
constexpr std::size_t kMaxBody = 65536;
constexpr std::size_t kMaxFrames = kMaxBody / (2 * sizeof(float));
constexpr std::size_t kSliceFrames = 1024;

// What of the page's downloads Chromium keeps in the daemon's memory: enough for
// a song of about 8 minutes, so repeating it or seeking back doesn't download it
// again. Left to itself it's up to 50 MB.
constexpr int kHttpCacheBytes = 16'000'000;

// Each block of audio leaves garbage behind in the page's process. Without this
// about 100 MB of it piles up before JavaScript first cleans up; with it, 20.
constexpr std::string_view kScriptEngineSwitch = "--js-flags=--initial-old-space-size=4";

// How many frames Chromium's own, silent output asks the page for at a time:
// one of the worklet's blocks (qt_web_view_script.hpp). At its usual 1024 the
// page and Chromium's sound process wake four times as often for the same
// blocks. PipeWire itself stays at the smaller step pipewire_sink.cpp asks for.
constexpr std::string_view kSilentOutputSwitch = "--audio-buffer-size=4096";

QString to_qstring(std::string_view text) {
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QByteArray scheme_name() {
    return {qt_web_view::kScheme.data(), static_cast<qsizetype>(qt_web_view::kScheme.size())};
}

bool same_origin(const QUrl& a, const QUrl& b) {
    return a.scheme() == b.scheme() && a.host() == b.host() && a.port() == b.port();
}

// Settings people make for all their Qt browsers (the first three) or all their
// Qt apps (the fourth), which Qt puts before what we ask for: the first replaces
// our switches (Widevine's among them), the second turns the sandbox off, the
// third opens a port onto the page, which holds the tokens, and the fourth can
// load the GTK theme, which connects to the desktop and ends the program when
// that goes away at logout (#649). Forgotten before main(), as the environment
// can't be changed once other threads may be reading it.
[[maybe_unused]] const bool forgot_settings = [] {
    for (const char* name : {"QTWEBENGINE_CHROMIUM_FLAGS", "QTWEBENGINE_DISABLE_SANDBOX",
                             "QTWEBENGINE_REMOTE_DEBUGGING", "QT_QPA_PLATFORMTHEME"}) {
        ::unsetenv(name);
    }
    // Qt's offscreen plugin still opens an X11 GLX display if $DISPLAY is set;
    // if that X server goes away at logout, Xlib exits during teardown (#649).
    ::setenv("QT_QPA_OFFSCREEN_NO_GLX", "1", 1);
    return true;
}();

std::string_view environment(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string_view(value) : std::string_view{};
}

std::string kde_proxy_settings() {
    std::string settings;
    for (const std::string& path : qt_web_view::kioslaverc_paths(environment)) {
        std::ifstream file(path);
        settings.append(std::istreambuf_iterator<char>(file), {});
        settings += '\n';
    }
    return settings;
}

// The one thread Qt and Chromium's browser side run on.
class QtThread {
  public:
    // The first call starts it, with `arguments` as the browser's switches.
    static QtThread& get(const std::vector<std::string>& arguments) {
        static QtThread thread(arguments);
        return thread;
    }

    ~QtThread() { stop(); }
    QtThread(const QtThread&) = delete;
    QtThread& operator=(const QtThread&) = delete;
    QtThread(QtThread&&) = delete;
    QtThread& operator=(QtThread&&) = delete;

    // Has Qt stop when the program exits, before Qt's own globals go. They're
    // made as a page first needs them and exit handlers run newest first, so
    // it's called when a view has been and gone. Left to our destructor alone,
    // which is older than they are, Qt crashes on the way out.
    static void stop_at_exit() {
        (void)std::atexit([] { get({}).stop(); });
    }

    template <typename Work> void post(Work&& work) {
        QMetaObject::invokeMethod(app_, std::forward<Work>(work), Qt::QueuedConnection);
    }
    template <typename Work> void run(Work&& work) {
        QMetaObject::invokeMethod(app_, std::forward<Work>(work), Qt::BlockingQueuedConnection);
    }

  private:
    void stop() {
        if (thread_.joinable()) {
            post([] { QCoreApplication::quit(); });
            thread_.join();
        }
    }

    explicit QtThread(const std::vector<std::string>& arguments) {
        // On the command line rather than in the environment, which other
        // threads may be reading.
        words_ = {"am", "-platform", "offscreen", "--webEngineArgs"};
        words_.insert(words_.end(), arguments.begin(), arguments.end());
        qt_web_view::adapt_proxy_switches(words_, environment, kde_proxy_settings());
        words_.emplace_back(kScriptEngineSwitch);
        words_.emplace_back(kSilentOutputSwitch);
        if (const auto widevine = find_widevine_cdm()) {
            words_.push_back(
                "--widevine-path=" +
                (*widevine / "_platform_specific/linux_x64/libwidevinecdm.so").string());
        } else {
            std::fprintf(stderr, "browser: no Widevine found, so only previews can play; install "
                                 "Google Chrome, or your distribution's Widevine package\n");
        }
        for (std::string& word : words_) {
            argv_.push_back(word.data());
        }
        argc_ = static_cast<int>(argv_.size());
        argv_.push_back(nullptr);

        thread_ = std::thread([this] { main(); });
        std::unique_lock lock(mutex_);
        started_.wait(lock, [this] { return app_ != nullptr; });
    }

    void main() {
        QWebEngineUrlScheme scheme(scheme_name());
        scheme.setSyntax(QWebEngineUrlScheme::Syntax::Path);
        scheme.setFlags(QWebEngineUrlScheme::SecureScheme | QWebEngineUrlScheme::CorsEnabled |
                        QWebEngineUrlScheme::FetchApiAllowed |
                        // A page's own policy needn't name it.
                        QWebEngineUrlScheme::ContentSecurityPolicyIgnored);
        QWebEngineUrlScheme::registerScheme(scheme);
        QGuiApplication app(argc_, argv_.data());
        // Qt sets the user's locale for the whole process; the daemon's own
        // numbers keep their decimal point.
        std::setlocale(LC_NUMERIC, "C");
        {
            const std::lock_guard lock(mutex_);
            app_ = &app;
        }
        started_.notify_one();
        QCoreApplication::exec();
    }

    std::vector<std::string> words_; // Qt keeps pointers to them
    std::vector<char*> argv_;
    int argc_ = 0;
    std::mutex mutex_;
    std::condition_variable started_;
    QGuiApplication* app_ = nullptr;
    std::thread thread_;
};

// The page, on the Qt thread: made, used and destroyed there.
class Browser {
  public:
    explicit Browser(WebView::Options options)
        : options_(std::move(options)), origin_(to_qstring(options_.page_origin)), requests_(*this),
          posts_(*this), page_(*this, &profile_) {
        profile_.setHttpCacheMaximumSize(kHttpCacheBytes);
        profile_.setUrlRequestInterceptor(&requests_);
        profile_.installUrlSchemeHandler(scheme_name(), &posts_);
        page_.settings()->setAttribute(QWebEngineSettings::PlaybackRequiresUserGesture, false);
        // createWindow() refuses them too, but only this has window.open() say so.
        page_.settings()->setAttribute(QWebEngineSettings::JavascriptCanOpenWindows, false);
        page_.settings()->setAttribute(QWebEngineSettings::DnsPrefetchEnabled, false);
        // Nobody can see the page to answer it, so each permission it asks for is
        // refused. Left unanswered, the request waits for ever.
        QObject::connect(&page_, &QWebEnginePage::permissionRequested, &page_,
                         [](const QWebEnginePermission& permission) { permission.deny(); });
        QObject::connect(&page_, &QWebEnginePage::renderProcessTerminated, &page_,
                         [this](QWebEnginePage::RenderProcessTerminationStatus status, int code) {
                             renderer_gone(status, code);
                         });
    }

    void navigate(const std::string& url) {
        if (!options_.allows({.url = url})) {
            return;
        }
        shown_ = 0; // its scripts were for the page that goes now
        opening_ = ++last_load_;
        const auto html = url.starts_with(options_.page_origin) ? options_.page(url) : std::nullopt;
        if (!html) {
            loaded(opening_, url, 0);
            return;
        }
        url_ = url;
        const QByteArray quoted =
            QJsonDocument(QJsonArray{to_qstring(*html)}).toJson(QJsonDocument::Compact);
        std::string source(qt_web_view::kScript);
        source +=
            '(' + std::to_string(opening_) + ", " + std::to_string(options_.sample_rate_hz) + ");";
        source += "window.amWritePage = () => { delete window.amWritePage; document.write(" +
                  quoted.toStdString() + "[0]); };";
        QWebEngineScript script;
        script.setSourceCode(to_qstring(source));
        script.setInjectionPoint(QWebEngineScript::DocumentCreation);
        script.setWorldId(QWebEngineScript::MainWorld);
        page_.scripts().clear();
        page_.scripts().insert(script);
        serving_ = true;
        // Not the page itself: setHtml() turns it into a data: address, and
        // Chromium copies that for every request the page makes.
        page_.setHtml(to_qstring(qt_web_view::kShellPage), QUrl(to_qstring(url)));
    }

    void run_script(std::uint64_t load, std::string& script) {
        if (load != 0 && load == shown_) {
            QString text = to_qstring(script);
            page_.runJavaScript(text);
            text.fill(QChar(0));
        }
        std::ranges::fill(script, '\0'); // it can hold a token
    }

  private:
    // Every request but our own pages goes through allows().
    class Requests final : public QWebEngineUrlRequestInterceptor {
      public:
        explicit Requests(Browser& browser) : browser_(browser) {}
        void interceptRequest(QWebEngineUrlRequestInfo& info) override {
            const QUrl url = info.requestUrl();
            if (url.scheme().toLatin1() == scheme_name()) {
                return; // Posts checks who sent it
            }
            if (info.resourceType() == QWebEngineUrlRequestInfo::ResourceTypeMainFrame) {
                // navigate() has asked allows(), and setHtml() makes it a data:
                // address. Page refuses the rest; this is only to be sure.
                info.block(url.scheme() != u"data");
                return;
            }
            const std::string text = url.toEncoded().toStdString();
            // Our own pages are only ever opened by navigate().
            if (same_origin(url, browser_.origin_) || !browser_.options_.allows({
                                                          .use = UrlUse::Fetch,
                                                          .url = text,
                                                      })) {
                info.block(true);
            }
        }

      private:
        Browser& browser_;
    };

    // What the page posts (qt_web_view_script.hpp).
    class Posts final : public QWebEngineUrlSchemeHandler {
      public:
        explicit Posts(Browser& browser) : browser_(browser) {}
        void requestStarted(QWebEngineUrlRequestJob* job) override {
            const QByteArray path = job->requestUrl().path().toLatin1();
            const QList<QByteArray> parts = path.split('/');
            bool load_ok = false;
            bool size_ok = false;
            const quint64 load = parts.size() == 3 ? parts[1].toULongLong(&load_ok) : 0;
            const quint64 size = parts.size() == 3 ? parts[2].toULongLong(&size_ok) : 0;
            if (!same_origin(job->initiator(), browser_.origin_) || !load_ok || !size_ok ||
                size > kMaxBody) {
                job->fail(QWebEngineUrlRequestJob::RequestDenied);
                return;
            }
            const QByteArray& what = parts[0];
            if (size == 0) {
                finish(job, what, load, {});
                return;
            }
            // The body comes later, in pieces, and is only there to read once
            // it's opened.
            QIODevice* body = job->requestBody();
            if (body == nullptr || !(body->isOpen() || body->open(QIODevice::ReadOnly))) {
                job->fail(QWebEngineUrlRequestJob::RequestFailed);
                return;
            }
            const auto got = std::make_shared<QByteArray>();
            const auto read = [this, job, body, what, load, got,
                               wanted = static_cast<qsizetype>(size)] {
                if (got->size() >= wanted) {
                    return; // already handed over
                }
                // All that's left in one read. Of a body over 16 KB, readAll()
                // gets the same part again and again, up to no end at all.
                *got += body->read(wanted - got->size());
                if (got->size() >= wanted) {
                    finish(job, what, load, *got);
                    got->fill('\0'); // a line can hold a token
                }
            };
            QObject::connect(body, &QIODevice::readyRead, job, read);
            read();
        }

      private:
        void finish(QWebEngineUrlRequestJob* job, const QByteArray& what, quint64 load,
                    const QByteArray& body) {
            browser_.posted(what, load, body);
            auto* empty = new QBuffer(job); // the job's child, deleted with it
            empty->open(QIODevice::ReadOnly);
            job->reply("text/plain", empty);
        }
        Browser& browser_;
    };

    class Page final : public QWebEnginePage {
      public:
        Page(Browser& browser, QWebEngineProfile* profile)
            : QWebEnginePage(profile), browser_(browser) {}

      protected:
        bool acceptNavigationRequest(const QUrl& url, NavigationType, bool main_frame) override {
            if (main_frame) {
                // setHtml() comes through here as a data: address.
                return std::exchange(browser_.serving_, false);
            }
            const std::string text = url.toEncoded().toStdString();
            return browser_.options_.allows({.url = text});
        }
        QWebEnginePage* createWindow(WebWindowType) override { return nullptr; }
        // The page's console can hold anything, so it isn't logged.
        void javaScriptConsoleMessage(JavaScriptConsoleMessageLevel, const QString&, int,
                                      const QString&) override {}

      private:
        Browser& browser_;
    };

    void posted(const QByteArray& what, std::uint64_t load, const QByteArray& body) {
        if (load != opening_) {
            return; // from a page that has gone
        }
        if (what == "start" && shown_ == 0) {
            shown_ = load;
            if (options_.on_load_start) {
                options_.on_load_start(WebViewLoad{load}, url_);
            }
        } else if (load != shown_) {
            return;
        } else if (what == "audio") {
            audio(body);
        } else if (what == "line") {
            options_.on_page_line(
                WebViewLoad{load},
                std::string_view(body.data(), static_cast<std::size_t>(body.size())));
        } else if (what == "end" && options_.on_load_end) {
            options_.on_load_end(WebViewLoad{load}, url_, 200);
        }
    }

    void loaded(std::uint64_t load, const std::string& url, int status) {
        if (options_.on_load_start) {
            options_.on_load_start(WebViewLoad{load}, url);
        }
        if (options_.on_load_end) {
            options_.on_load_end(WebViewLoad{load}, url, status);
        }
    }

    // The samples are a web page's, so they're checked before they go to the
    // sound card: a number from -1 to 1, or silence.
    void audio(const QByteArray& body) {
        const std::size_t frames = static_cast<std::size_t>(body.size()) / (2 * sizeof(float));
        if (frames == 0 || frames > kMaxFrames) {
            return;
        }
        std::memcpy(samples_.data(), body.data(), frames * 2 * sizeof(float));
        for (float& sample : std::span(samples_).first(frames * 2)) {
            sample = std::isnan(sample) ? 0.0F : std::clamp(sample, -1.0F, 1.0F);
        }
        // A little at a time, so whoever looks for the silence between two
        // songs (AudioPath) can find a short one.
        for (std::size_t at = 0; at < frames; at += kSliceFrames) {
            const std::array<const float*, 2> channels{samples_.data() + at,
                                                       samples_.data() + frames + at};
            options_.on_audio(channels, std::min(kSliceFrames, frames - at));
        }
    }

    void renderer_gone(QWebEnginePage::RenderProcessTerminationStatus status, int code) {
        shown_ = 0;
        opening_ = 0;
        if (options_.on_process_gone) {
            options_.on_process_gone(WebViewGone::Renderer,
                                     "renderer ended (status " + std::to_string(int{status}) +
                                         ", code " + std::to_string(code) + ")");
        }
    }

    WebView::Options options_;
    const QUrl origin_;
    std::uint64_t last_load_ = 0; // the last number given out
    std::uint64_t opening_ = 0;   // the page navigate() opened last
    std::uint64_t shown_ = 0;     // the same, once it has started
    std::string url_;             // its address
    bool serving_ = false;        // setHtml()'s navigation is on its way
    std::array<float, kMaxFrames * 2> samples_{};
    Requests requests_;
    Posts posts_;
    QWebEngineProfile profile_; // off the record: nothing on disk
    Page page_;                 // goes before its profile
};

} // namespace

struct WebView::Impl {
    QtThread& qt;
    std::unique_ptr<Browser> browser;
};

std::expected<WebView, std::error_code> WebView::create(Options options) {
    if (options.page_origin.empty() || !options.page || !options.allows || !options.on_page_line ||
        !options.on_audio || options.sample_rate_hz == 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    // Chromium aborts the process when its sandbox can't start (#144). Its
    // setuid helper doesn't count: Qt 6.9 to 6.11 turn it off, and we haven't
    // seen it work with a later Qt.
    if (!linux_sandbox::user_namespaces_work()) {
        std::fprintf(stderr,
                     "browser: Chromium's sandbox can't start here: this system doesn't let %.*s "
                     "make user namespaces. To fix it, allow unprivileged user namespaces\n",
                     static_cast<int>(common::kDaemonName.size()), common::kDaemonName.data());
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    QtThread& qt = QtThread::get(options.browser_arguments);
    auto impl = std::make_unique<Impl>(qt, nullptr);
    qt.run([&] { impl->browser = std::make_unique<Browser>(std::move(options)); });
    return WebView(std::move(impl));
}

WebView::WebView(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WebView::WebView(WebView&&) noexcept = default;
WebView& WebView::operator=(WebView&& other) noexcept {
    std::swap(impl_, other.impl_);
    return *this;
}
WebView::~WebView() {
    if (impl_) {
        impl_->qt.run([this] { impl_->browser.reset(); });
        QtThread::stop_at_exit();
    }
}

// The browser is destroyed on the Qt thread too, after everything posted here.
void WebView::navigate(std::string_view url) {
    impl_->qt.post(
        [browser = impl_->browser.get(), to = std::string(url)] { browser->navigate(to); });
}

void WebView::run_script(WebViewLoad load, std::string_view script) {
    impl_->qt.post([browser = impl_->browser.get(), load, text = std::string(script)] mutable {
        browser->run_script(std::to_underlying(load), text);
    });
}

void WebView::close_popup() {} // none ever opens

} // namespace am::pal
