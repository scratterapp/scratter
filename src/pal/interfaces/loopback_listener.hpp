#pragma once

// A small TCP server on 127.0.0.1, for the Apple ID sign-in page (spec 3.3.3)
// in a daemon without CEF (#289). CEF's own server does this for the CEF
// daemon. It only moves bytes: sign_in_http.hpp reads the requests and
// sign_in_server.hpp answers them.
//
//   auto listener = LoopbackListener::open();
//   if (!listener) { no page: the sign-in ends SignInFailed }
//   <listener->port() goes into the page's address>
//
//   // On a thread of its own, until stop() or the sign-in's time is up:
//   while (auto client = listener->accept(give_up)) {
//       // Before reading a byte. False and an error both mean no.
//       const auto ours = loopback_peer_is_this_user(listener->port(), client->peer_port());
//       if (!ours || !*ours) { continue; }
//       const auto deadline = std::chrono::steady_clock::now() + 5s;
//       while (<the request isn't whole>) {
//           const auto got = client->read(buffer, deadline);
//           if (!got || *got == 0) { break; }
//           <hand buffer's first *got bytes to the reader>
//       }
//       <client->write(answer, deadline)>
//   }
//
//   // On any other thread, when the sign-in ends or the daemon quits:
//   listener->stop();
//
// Of a client it checks only that its address is 127.0.0.1, not who it is: any
// program on this machine can connect, whichever user runs it. That's what
// loopback_peer.hpp is for.
//
//   Linux:    not written yet; open() fails with function_not_supported
//             (src/pal/linux/loopback_listener_none.cpp).
//   Windows:  not written yet, the same
//             (src/pal/win32/loopback_listener_none.cpp).
//
// Every wait ends at once when stop() is called, before or during it, so the
// serving thread can be joined without waiting for a slow client. The
// deadline is a moment, not a length of time, so one deadline covers a whole
// request however many reads it takes: a client sending a byte every few
// seconds can't hold the connection. Once it has passed, a call fails at once,
// even with bytes or a client waiting.
//
// Errors are std::error_code, like the other interfaces:
//
//   std::errc::function_not_supported  this platform's version isn't written yet
//   std::errc::operation_canceled      stop() was called
//   std::errc::timed_out               the deadline passed first
//   anything else                      what the OS said
//
// Threading: stop() can be called from any thread, as often as you like, while
// another is in accept(), read() or write(). Everything else belongs to one
// thread at a time, and the listener must not be moved or destroyed while a
// thread is using it. The sockets aren't inherited by programs the daemon
// starts.
//
// Each platform defines this once; CMake compiles only one. Nothing here may
// include a platform header.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>

namespace am::pal {

// One client's connection. Destroying it closes it. What write() took still
// reaches the client, unless the client had sent bytes nobody read: the OS may
// then drop the connection with the answer in it.
class LoopbackConnection {
  public:
    ~LoopbackConnection();
    LoopbackConnection(LoopbackConnection&&) noexcept;
    LoopbackConnection& operator=(LoopbackConnection&&) noexcept;
    LoopbackConnection(const LoopbackConnection&) = delete;
    LoopbackConnection& operator=(const LoopbackConnection&) = delete;

    // The client's port, for loopback_peer_is_this_user(). Its address is
    // always 127.0.0.1: accept() lets in no other.
    [[nodiscard]] std::uint16_t peer_port() const noexcept;

    // Waits for bytes and puts as many as there are, up to all of `buffer`, at
    // its start. Returns how many; 0 means the client has closed its side.
    // `buffer` can't be empty (std::errc::invalid_argument).
    [[nodiscard]] std::expected<std::size_t, std::error_code>
    read(std::span<char> buffer, std::chrono::steady_clock::time_point deadline);

    // Sends all of `bytes`, waiting while the client is slow to take them.
    // After an error, some of them may have been sent.
    [[nodiscard]] std::expected<void, std::error_code>
    write(std::string_view bytes, std::chrono::steady_clock::time_point deadline);

  private:
    // Platform state (the socket, and what stop() wakes it with) lives in
    // Impl, defined in each platform's .cpp.
    struct Impl;
    explicit LoopbackConnection(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend class LoopbackListener;
};

class LoopbackListener {
  public:
    // Listens on 127.0.0.1 (IPv4 only), on a free port the OS picks. No other
    // program can listen on that port while this does.
    [[nodiscard]] static std::expected<LoopbackListener, std::error_code> open();

    ~LoopbackListener();
    LoopbackListener(LoopbackListener&&) noexcept;
    LoopbackListener& operator=(LoopbackListener&&) noexcept;
    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept;

    // Waits for the next client. One that has gone again before it's accepted
    // isn't an error: this waits for the next. Neither is one from any address
    // but 127.0.0.1, which is closed unread: a program can connect here from
    // 127.0.0.2 with the port a browser has on 127.0.0.1, and
    // loopback_peer_is_this_user(), which gets only the ports, would take it
    // for the browser. The connection may not outlive the listener.
    [[nodiscard]] std::expected<LoopbackConnection, std::error_code>
    accept(std::chrono::steady_clock::time_point deadline);

    // Ends the wait in accept(), and in the read() or write() of a connection
    // it returned, with std::errc::operation_canceled, now and from then on.
    // The port stays taken until the listener is destroyed.
    void stop() noexcept;

  private:
    struct Impl;
    explicit LoopbackListener(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
