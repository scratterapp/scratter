#pragma once

// The daemon's audio path, from the producer to the sound card:
//
//   producer             ring buffer        render()  (audio thread)
//   (the sine, or CEF) -> 16384 frames  ->   drift controller picks a ratio
//                                            resampler plays at that ratio
//                                            equalizer, if it's on
//                                            volume, then into the sink's buffer
//
// Three kinds of thread touch an AudioPath, and each member function says which:
//
//   - the producer writes into the ring buffer. That's the reactor thread
//     with top_up() and write_tone() when the daemon plays the test tone, or CEF's audio
//     thread with write_planar() when it plays a page. Never both: the ring
//     buffer has room for one producer only.
//   - the reactor thread (the daemon's main thread) changes the play state
//     and volume, and reads the status for telemetry.
//   - the audio thread (PipeWire's or WASAPI's) calls render() for every
//     buffer the sound card wants.
//
// They share only the ring buffer, which is built for exactly this, and a
// handful of atomics, each written by one thread only. render() and
// write_planar() never allocate, lock or make a syscall (spec section 6,
// phase 2 gate).
//
// render() waits until the ring buffer holds the target (kTargetFrames, or
// what the constructor was given) before it starts playing, and again after
// it runs dry. That gives the drift controller its cushion from the start,
// and the drift controller keeps the ring at the target. The tone fills the
// ring before playback starts so it never waits; CEF's audio arrives in real
// time, so a page's first ~85 ms are spent filling up.
//
// The WebView2 host asks for twice that, 8192 frames (~170 ms at 48 kHz;
// BrowserHost::audio_target_frames(), #316). Its page's audio comes through
// on_audio() with holes of 90 to 135 ms, the backlog arriving all at once
// after each, and 85 ms runs dry in every one. The cost is that start, seek
// and resume wait ~170 ms instead of ~85 ms there. A target is at most half
// the ring (kMaxTargetFrames), so a hole's backlog landing on top of a full
// target, as it can while filling up, still fits: 8192 + 135 ms is about
// 14700 frames at 48 kHz.
//
// That wait doesn't add a gap between songs. render() has no idea of tracks:
// while the page keeps sending, one song runs into the next untouched, and a
// break shorter than the cushion is never heard. A longer break empties the
// ring, and the time spent refilling is the time the cushion covered at the
// start of the break, so the silence lasts as long as the break did.
//
// While paused or stopped, the page's audio is thrown away: write_planar()
// drops it, and render() empties the ring buffer once it has faded out, then
// starts filling up again on play. A page doesn't stop the moment it's told
// to pause, and Chromium keeps its audio stream running for a while after, so
// keeping that audio for later would replay stale sound on resume, run dry
// and stutter. Resuming skips about the last 0.1 s before the pause.
//
// Starting and stopping the sound fades it over 10 ms instead of jumping
// between silence and full volume in one sample, which you'd hear as a click.
// Play fades in once the ring buffer has filled up (after a run-dry too), and
// Pause or Stop keeps playing for those 10 ms while it fades out, then goes
// silent. Pressing play again during a fade-out just fades back in.
//
// When the ring runs dry there's no sound left to fade out. render() then lets
// the last sample it played sink to 0 over the same 10 ms, instead of dropping
// from it to silence at once (#333). That needs no audio kept in hand, so it
// costs no latency.
//
// Once the fade-out is over, quiet() says so, and the daemon stops the sink
// so the sound system can sleep too. Play starts it again. While the sink is
// stopped nothing calls render(), which is why write_planar() has to drop the
// page's audio itself.
//
// Switching sources (LoadTrackReq) hands the producer's side of the ring
// buffer from CEF to the reactor thread or back. let_page_write(false) shuts
// write_planar() out and waits for one that's halfway through a packet, so
// once it returns the reactor thread can top_up(). let_page_write(true) lets
// the page back in. In between, the daemon stops the audio path and waits for
// quiet(), so render() has faded out and thrown away the old source's audio.
//
// Chromium doesn't stop a song the moment it's told to: its audio stream
// still delivers about 80 ms of the old song after a switch is done, then
// exact zeros while the next one loads (#329). Let into the ring, that tail
// fades in and is then cut off mid-sound, a pop before every new song. So a
// switch from a song that was playing lets the page back in with
// let_page_write_after_silence(): write_planar() drops what the page sends
// until a packet is silent, or until kSilenceWaitMillis of sound has gone by,
// or a new stream starts (page_stream_started()). A seek on CEF does the same
// (#534). The other web views stop sending when the page pauses.
//
// Seeking (SeekReq) works like a short switch: the daemon pauses the audio
// path, waits for quiet() so the old audio has faded out and been thrown
// away, then moves the position with set_position_frames() and plays on.
// A source with a length (set_length_frames()) loops, like the test films
// do, so the position counts from 0 again each time round. A song doesn't:
// with AtTheEnd::Hold its position stops at the length, and the page says
// when it's over (am:ended).
//
// The equalizer (equalizer.hpp, #422) is off until set_equalizer(). The reactor
// thread works the filters out and leaves them in a LatestValue
// (latest_value.hpp), where render() finds them with its next buffer.
//
// render() also copies what it plays, mixed to mono, into a second small
// ring, the tap, for the spectrum (spectrum.hpp, #40). The reactor thread
// empties it with take_played(). The copy comes after the
// equalizer and the fade and before the volume, so the bars show what the
// equalizer does and fall away on pause, but don't shrink when the volume
// goes down. If nobody empties it, it fills up and render() skips it.
//
// Construct it on the heap (std::make_unique): the ring buffer alone is 128 KiB.

#include "common/nonblocking.hpp"
#include "common/spsc_ring_buffer.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/drift_controller.hpp"
#include "daemon/audio_engine/equalizer.hpp"
#include "daemon/audio_engine/latest_value.hpp"
#include "daemon/audio_engine/polyphase_resampler.hpp"
#include "daemon/audio_engine/sine_generator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <thread>

namespace am::audio {

using common::PlaybackState;

// What a source's position does at its end (AudioPath::set_length_frames()).
enum class AtTheEnd : std::uint8_t {
    Loop, // back to 0, like the test films
    Hold, // stays at the end, like a song
};

class AudioPath {
  public:
    static constexpr std::size_t kChannels = 2;
    static constexpr std::size_t kCapacityFrames = 16384; // spec 3.1.4: ~341 ms at 48 kHz
    static constexpr std::size_t kTargetFrames = 4096;    // ~85 ms, the default target
    static constexpr std::size_t kPacketFrames = 512;     // what CEF delivers per packet
    static constexpr std::uint32_t kFadeMillis = 10;      // fade in on play, out on pause
    static constexpr std::size_t kTapFrames = 4096;       // ~85 ms of mono for the spectrum
    // The deepest target: half the ring, so a burst on top of it still fits.
    static constexpr std::size_t kMaxTargetFrames = kCapacityFrames / 2;
    // How quickly the gain follows a volume change: it closes about 63% of
    // the gap in this time, whatever the size of the change.
    static constexpr std::uint32_t kVolumeMillis = 15;
    // How much sound let_page_write_after_silence() drops at most, waiting
    // for a silent packet: about three times the old tail measured in #329.
    static constexpr std::uint32_t kSilenceWaitMillis = 250;
    // A packet whose samples all stay below this (-60 dBFS) is silent: a cut
    // from there to nothing can't be heard.
    static constexpr float kSilentPeak = 1e-3f;

    using RingBuffer = common::LockFreeSpscAudioBuffer<float, kCapacityFrames, kChannels>;
    using TapBuffer = common::LockFreeSpscAudioBuffer<float, kTapFrames, 1>;

    static_assert(kChannels == PolyphaseResampler::kChannels);

    // Allocates the resampler's table, so do it at setup, not on the audio thread.
    // `target_frames` is how full render() keeps the ring buffer (see the
    // top), at most kMaxTargetFrames.
    explicit AudioPath(std::uint32_t sample_rate_hz, std::size_t target_frames = kTargetFrames)
        : sample_rate_hz_(sample_rate_hz),
          fade_frames_(std::max<std::size_t>(1, sample_rate_hz * kFadeMillis / 1000)),
          silence_wait_frames_(std::size_t{sample_rate_hz} * kSilenceWaitMillis / 1000),
          fade_step_(1.0f / static_cast<float>(fade_frames_)),
          gain_coeff_(static_cast<float>(
              1.0 - std::exp(-1000.0 / (static_cast<double>(kVolumeMillis) * sample_rate_hz)))),
          target_frames_(std::min(target_frames, kMaxTargetFrames)),
          drift_(drift_config(target_frames_)), equalizer_(sample_rate_hz) {}

    // --- Producer: the reactor thread (tone) --------------------------------

    // Writes the tone until the ring buffer holds the target, kPacketFrames
    // at a time like CEF would. Returns how many frames it wrote. For filling
    // up before playback starts; while it plays, use write_tone() (below).
    std::size_t top_up(SineGenerator& sine) noexcept {
        std::size_t written = 0;
        for (;;) {
            // Reserving the whole capacity reports all the free space; only
            // what's needed to reach the target gets committed.
            auto space = ring_.reserve_write(kCapacityFrames);
            const std::size_t filled = kCapacityFrames - space.frames_reserved;
            if (filled >= target_frames_) {
                return written;
            }
            written += write_sine(sine, space, std::min(target_frames_ - filled, kPacketFrames));
        }
    }

    // Writes `frames` frames of the tone, or as many as fit, kPacketFrames at
    // a time. Returns how many it wrote. While the tone plays, the daemon
    // writes it at the sample rate by the clock (tone_pacer.hpp), the way CEF
    // delivers a page's audio. Topping up to the target instead would make
    // the fill follow what render() takes, whatever ratio the drift controller
    // picks, so the controller could never settle, and its integral would run
    // to the clamp (issue #85). Frames that don't fit are dropped and counted
    // in dropped_frames(), like write_planar()'s, so a stalled sound card
    // shows up in the daemon's glitch report with the tone too.
    std::size_t write_tone(SineGenerator& sine, std::size_t frames) noexcept {
        std::size_t written = 0;
        while (written < frames) {
            auto space = ring_.reserve_write(std::min(frames - written, kPacketFrames));
            if (space.frames_reserved == 0) {
                break; // full
            }
            written += write_sine(sine, space, space.frames_reserved);
        }
        if (written < frames) {
            dropped_frames_.fetch_add(frames - written, std::memory_order_relaxed);
        }
        return written;
    }

    // --- Producer: CEF's audio thread (a page) ------------------------------

    // Copies `frames` frames of planar audio into the ring buffer, interleaving
    // them as it goes. `channels` holds one array per channel, the way
    // CefAudioHandler delivers them; the first two are used, and a single
    // channel goes to both sides. Frames that don't fit are dropped and
    // counted. While paused or stopped, or shut out by let_page_write(false),
    // everything is dropped and not counted (see the top). Returns how many
    // frames were written.
    std::size_t write_planar(std::span<const float* const> channels, std::size_t frames) noexcept {
        // Counted in before looking at the gate, counted out after the last
        // touch of the ring buffer; see let_page_write().
        page_writers_.fetch_add(1, std::memory_order_seq_cst);
        const std::size_t written = write_planar_inside(channels, frames);
        page_writers_.fetch_sub(1, std::memory_order_release);
        return written;
    }

    // Says a new audio stream has started (CefAudioHandler's
    // OnAudioStreamStarted()), on the same thread as write_planar(). A new
    // stream holds nothing of an old song, so let_page_write_after_silence()
    // stops waiting.
    void page_stream_started() noexcept {
        page_writers_.fetch_add(1, std::memory_order_seq_cst);
        if (page_may_write_.load(std::memory_order_seq_cst)) {
            silence_wait_left_.store(0, std::memory_order_relaxed);
        }
        page_writers_.fetch_sub(1, std::memory_order_release);
    }

  private:
    // True if every sample of the first `frames` of each channel is silent
    // (kSilentPeak).
    [[nodiscard]] static bool silent(const float* left, const float* right,
                                     std::size_t frames) noexcept {
        for (std::size_t i = 0; i < frames; ++i) {
            if (std::abs(left[i]) >= kSilentPeak || std::abs(right[i]) >= kSilentPeak) {
                return false;
            }
        }
        return true;
    }

    std::size_t write_planar_inside(std::span<const float* const> channels,
                                    std::size_t frames) noexcept {
        if (!page_may_write_.load(std::memory_order_seq_cst) || channels.empty() ||
            state_.load(std::memory_order_acquire) != PlaybackState::Playing) {
            return 0;
        }
        const float* left = channels[0];
        const float* right = channels.size() > 1 ? channels[1] : channels[0];

        // After let_page_write_after_silence(): the old song's tail is
        // dropped, not counted, until a silent packet. This thread is the only
        // one that writes the count while the gate is open.
        if (const std::size_t wait = silence_wait_left_.load(std::memory_order_relaxed); wait > 0) {
            if (!silent(left, right, frames) && wait > frames) {
                silence_wait_left_.store(wait - frames, std::memory_order_relaxed);
                return 0;
            }
            silence_wait_left_.store(0, std::memory_order_relaxed);
        }

        auto space = ring_.reserve_write(frames);
        std::size_t frame = 0;
        for (std::span<float> part : {space.first, space.second}) {
            for (std::size_t i = 0; i + 1 < part.size(); i += 2) {
                part[i] = left[frame];
                part[i + 1] = right[frame];
                ++frame;
            }
        }
        ring_.commit_write(space.frames_reserved);

        if (space.frames_reserved < frames) {
            dropped_frames_.fetch_add(frames - space.frames_reserved, std::memory_order_relaxed);
        }
        return space.frames_reserved;
    }

  public:
    // --- Reactor thread --------------------------------------------------

    // Lets write_planar() into the ring buffer (true, the default), or shuts
    // it out (false). Shutting it out waits for a write_planar() that's
    // already inside, copying one packet: a few microseconds. Once it
    // returns, the reactor thread is the ring buffer's only producer.
    //
    // Why that's safe: write_planar() counts itself in, then reads the gate.
    // This stores the gate, then reads the count. Both are seq_cst, so at
    // least one side sees the other. Either the count read here includes that
    // write_planar(), and this waits for it, or that write_planar() reads the
    // closed gate and goes without touching the ring. The count's release
    // decrement and the acquire read below also make the page's last write
    // visible to the reactor thread.
    //
    // Only the reactor thread writes the silence wait while the gate is shut
    // (let_page_write_after_silence() below), and only write_planar() while
    // it's open: the gate's seq_cst store and load hand it over.
    void let_page_write(bool allowed) noexcept {
        if (allowed) {
            silence_wait_left_.store(0, std::memory_order_relaxed);
        }
        page_may_write_.store(allowed, std::memory_order_seq_cst);
        if (allowed) {
            return;
        }
        while (page_writers_.load(std::memory_order_seq_cst) != 0) {
            std::this_thread::yield();
        }
    }

    // Like let_page_write(true), after a switch from a song that was playing
    // or for a seek: write_planar() drops the old sound's last packets first
    // (see the top).
    // Call it only while the page is shut out.
    void let_page_write_after_silence() noexcept {
        silence_wait_left_.store(silence_wait_frames_, std::memory_order_relaxed);
        page_may_write_.store(true, std::memory_order_seq_cst);
    }

    void set_state(PlaybackState state) noexcept {
        if (state == state_.load(std::memory_order_relaxed)) {
            return;
        }
        state_.store(state, std::memory_order_release);
        // After the state, so a render() that reads the new count also reads
        // the new state (see quiet()).
        state_changes_.fetch_add(1, std::memory_order_release);
    }
    // While stopped or paused: makes render() throw away what's in the ring
    // buffer once more, and quiet() false until it has. The daemon uses it
    // when switching sources, because the tone keeps the ring full while
    // stopped, and a switch made while already stopped changes no state.
    void discard() noexcept { state_changes_.fetch_add(1, std::memory_order_release); }

    void set_volume(std::uint8_t percent) noexcept {
        volume_percent_.store(percent, std::memory_order_relaxed);
    }

    // Turns the equalizer on with these gains in dB, one per band
    // (kEqualizerHz), or off with nullopt. It's heard from render()'s next
    // buffer, fading over (see equalizer.hpp).
    void
    set_equalizer(const std::optional<std::array<double, kEqualizerBands>>& gains_db) noexcept {
        std::optional<EqualizerCurve> curve;
        if (gains_db) {
            curve = equalizer_curve(*gains_db, sample_rate_hz_);
        }
        new_curve_.put(curve);
    }

    // How long the source is, so position_frames() goes round to 0 at the
    // end, the way the looping test films do, or with AtTheEnd::Hold stays
    // at the end, the way a song does. 0 (the default) means it has no end:
    // the tone.
    void set_length_frames(std::uint64_t frames, AtTheEnd at_the_end = AtTheEnd::Loop) noexcept {
        holds_at_end_.store(at_the_end == AtTheEnd::Hold, std::memory_order_relaxed);
        length_frames_.store(frames, std::memory_order_relaxed);
    }

    // Moves the position, for a seek or a switch. Only while quiet() (or with
    // no sink running render() at all): render() adds to the position while
    // it plays, and a quiet render() never touches it unless stopped.
    void set_position_frames(std::uint64_t frames) noexcept {
        position_frames_.store(frames, std::memory_order_relaxed);
    }

    // True once render() has seen the latest set_state(), that state isn't
    // Playing, and the fade-out is over: from then on render() only writes
    // silence, so the daemon can stop the sink. Turns false again with the
    // next set_state(), so the daemon starts the sink to play, or to let
    // render() see a Stop and rewind.
    //
    // It compares counts rather than reading a flag, because render() may be
    // halfway through a buffer when the state changes. That buffer still
    // plays the old state, and it can't make quiet() true: it saw the old
    // count, and quiet() only accepts the new one.
    [[nodiscard]] bool quiet() const noexcept {
        return quiet_after_.load(std::memory_order_acquire) ==
               state_changes_.load(std::memory_order_relaxed);
    }

    // Copies what render() has played since the last call (mono, faded,
    // before the volume; see the top) into `out`, oldest first, and returns
    // how many samples. At most out.size(), and at most kTapFrames: the tap
    // keeps no more than that while nobody empties it.
    std::size_t take_played(std::span<float> out) noexcept {
        const auto in = tap_.reserve_read(out.size());
        std::ranges::copy(in.first, out.begin());
        std::ranges::copy(in.second, out.begin() + static_cast<std::ptrdiff_t>(in.first.size()));
        tap_.commit_read(in.frames_reserved);
        return in.frames_reserved;
    }

    // --- Any thread ------------------------------------------------------

    [[nodiscard]] PlaybackState state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint8_t volume() const noexcept {
        return volume_percent_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t sample_rate_hz() const noexcept { return sample_rate_hz_; }
    // How many frames a fade lasts: 480 at 48 kHz.
    [[nodiscard]] std::size_t fade_frames() const noexcept { return fade_frames_; }
    // How full render() fills the ring buffer before playing, and keeps it.
    [[nodiscard]] std::size_t target_frames() const noexcept { return target_frames_; }

    // Where playback is, in frames: played since the last Stop or seek (Pause
    // keeps the place), going round to 0 at the end of a source with a length
    // (or staying at the end, with AtTheEnd::Hold).
    [[nodiscard]] std::uint64_t position_frames() const noexcept {
        const std::uint64_t played = position_frames_.load(std::memory_order_relaxed);
        const std::uint64_t length = length_frames_.load(std::memory_order_relaxed);
        if (length == 0) {
            return played;
        }
        return holds_at_end_.load(std::memory_order_relaxed) ? std::min(played, length)
                                                             : played % length;
    }
    [[nodiscard]] std::uint64_t length_frames() const noexcept {
        return length_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t position_micros() const noexcept {
        return position_frames() * 1'000'000 / sample_rate_hz_;
    }
    // How full render() last found the ring buffer, 0.0 to 1.0.
    [[nodiscard]] float ring_fill() const noexcept {
        return static_cast<float>(fill_frames_.load(std::memory_order_relaxed)) /
               static_cast<float>(kCapacityFrames);
    }
    [[nodiscard]] float drift_ppm() const noexcept {
        return drift_ppm_.load(std::memory_order_relaxed);
    }
    // Buffers render() couldn't fill completely because the ring ran dry.
    [[nodiscard]] std::uint64_t late_buffers() const noexcept {
        return late_buffers_.load(std::memory_order_relaxed);
    }
    // Frames write_planar() threw away because the ring buffer was full.
    [[nodiscard]] std::uint64_t dropped_frames() const noexcept {
        return dropped_frames_.load(std::memory_order_relaxed);
    }

    // The ring buffer's memory, for am::pal::lock_memory().
    [[nodiscard]] std::span<const std::byte> ring_bytes() const noexcept {
        return {reinterpret_cast<const std::byte*>(&ring_), sizeof(ring_)};
    }

    // --- Audio thread ----------------------------------------------------

    // Fills `out` (interleaved stereo) with the next stretch of audio. This
    // is the AudioSink's render callback.
    void render(std::span<float> out) noexcept AM_NONBLOCKING {
        // The count first: whatever count this reads, the state read after it
        // is at least as new (set_state() writes them the other way round).
        const std::uint64_t changes = state_changes_.load(std::memory_order_acquire);
        const PlaybackState state = state_.load(std::memory_order_acquire);
        const bool playing = state == PlaybackState::Playing;
        if (const auto* curve = new_curve_.take()) {
            if (*curve) {
                equalizer_.move_to(**curve);
            } else {
                equalizer_.turn_off();
            }
        }
        if (!playing && fade_ == 0.0f) {
            // Paused or stopped, and done fading out: silence, and throw away
            // what's in the ring buffer (see the top). Playing again fills up
            // afresh. Until the fade-out is done, play on below.
            std::ranges::fill(out, 0.0f);
            sink_to_silence(out);
            last_ = {};
            ring_.commit_read(ring_.available_read_frames());
            resampler_.reset(); // its history is the old audio, not the next
            equalizer_.reset(); // the same
            filling_up_ = true;
            if (state == PlaybackState::Stopped) {
                position_frames_.store(0, std::memory_order_relaxed);
            }
            if (sinking_ == 0.0f) { // or the sink could stop halfway down
                quiet_after_.store(changes, std::memory_order_release); // see quiet()
            }
            return;
        }

        const std::size_t fill = ring_.available_read_frames();
        fill_frames_.store(fill, std::memory_order_relaxed);
        if (filling_up_) {
            if (fill < target_frames_) {
                std::ranges::fill(out, 0.0f); // still filling: silence, nothing consumed
                sink_to_silence(out);
                last_ = {};
                return;
            }
            filling_up_ = false;
        }
        const double ratio = drift_.update(fill);

        // The ring's readable part can be split in two where it wraps; the
        // resampler keeps its place between the two calls.
        auto in = ring_.reserve_read(fill);
        const auto a = resampler_.process(in.first, out, ratio);
        const auto b =
            resampler_.process(in.second, out.subspan(a.frames_produced * kChannels), ratio);
        ring_.commit_read(a.frames_consumed + b.frames_consumed);

        const std::size_t produced = a.frames_produced + b.frames_produced;
        equalizer_.process(out.first(produced * kChannels));
        if (produced * kChannels < out.size()) {
            // Ran dry: pad with silence, count it, and wait for the ring
            // buffer to fill up again before playing on.
            std::ranges::fill(out.subspan(produced * kChannels), 0.0f);
            late_buffers_.fetch_add(1, std::memory_order_relaxed);
            filling_up_ = true;
        }

        // Plain linear volume. A curve that sounds more even (most players
        // use one) can come with the UI's volume slider.
        const float target =
            static_cast<float>(volume_percent_.load(std::memory_order_relaxed)) / 100.0f;

        // The fade moves one step per frame: up towards 1 while playing, down
        // towards 0 while paused or stopped.
        //
        // The gain follows the volume smoothly instead of jumping to it,
        // which would click. Each frame it closes a fixed part of the gap
        // (a one-pole low-pass, time constant kVolumeMillis), so a small
        // change takes as long as a big one. A fixed-speed ramp would finish
        // a 2% change in well under a millisecond, and the run of tiny
        // steps from a dragged slider still sounds like crackling on a pure
        // tone. Once the gap is too small to hear (-80 dB) the gain lands on
        // the volume. While silent there's nothing to hear, so the gain goes
        // straight to the volume. Both channels of a frame get the same gain.
        //
        // The tap gets each frame after the fade and before the gain, in mono.
        auto tap = tap_.reserve_write(out.size() / kChannels); // none if it's full
        std::size_t frame = 0;
        for (std::size_t i = 0; i + 1 < out.size(); i += kChannels) {
            const float gap = target - gain_;
            if (fade_ == 0.0f || std::abs(gap) < 1e-4f) {
                gain_ = target;
            } else {
                gain_ += gap * gain_coeff_;
            }
            fade_ =
                playing ? std::min(1.0f, fade_ + fade_step_) : std::max(0.0f, fade_ - fade_step_);
            const float left = out[i] * fade_;
            const float right = out[i + 1] * fade_;
            if (frame < tap.frames_reserved) {
                const float mono = (left + right) * 0.5f;
                if (frame < tap.first.size()) {
                    tap.first[frame] = mono;
                } else {
                    tap.second[frame - tap.first.size()] = mono;
                }
            }
            ++frame;
            out[i] = left * gain_;
            out[i + 1] = right * gain_;
        }
        tap_.commit_write(tap.frames_reserved);

        // A run-dry just before this one may still be sinking under the sound.
        sink_to_silence(out.first(produced * kChannels));
        if (filling_up_) {
            // Ran dry: sink from the last sample played, which was in the
            // buffer before when this one got none.
            sinking_from_ = produced > 0 ? frame_at(out, produced - 1) : last_;
            sinking_ = 1.0f;
            sink_to_silence(out.subspan(produced * kChannels));
        }
        if (out.size() >= kChannels) {
            last_ = frame_at(out, out.size() / kChannels - 1);
        }
        if (filling_up_) {
            fade_ = 0.0f; // ran dry: fade in again once it's filled up
        }

        position_frames_.fetch_add(produced, std::memory_order_relaxed);
        drift_ppm_.store(static_cast<float>(drift_.ppm()), std::memory_order_relaxed);
    }

  private:
    [[nodiscard]] static DriftController::Config drift_config(std::size_t target_frames) noexcept {
        DriftController::Config config;
        config.target_fill_frames = static_cast<double>(target_frames);
        return config;
    }

    using Frame = std::array<float, kChannels>;

    [[nodiscard]] static Frame frame_at(std::span<const float> samples,
                                        std::size_t frame) noexcept AM_NONBLOCKING {
        return {samples[frame * kChannels], samples[frame * kChannels + 1]};
    }

    // Adds what's left of the last run-dry's sinking to `out` (see the top).
    // Added, not written, as the next sound may already be fading in.
    void sink_to_silence(std::span<float> out) noexcept AM_NONBLOCKING {
        for (std::size_t i = 0; i + 1 < out.size() && sinking_ > 0.0f; i += kChannels) {
            sinking_ = std::max(0.0f, sinking_ - fade_step_);
            out[i] += sinking_from_[0] * sinking_;
            out[i + 1] += sinking_from_[1] * sinking_;
        }
    }

    // Fills the first `frames` frames of `space` with the tone and commits
    // them. `space` must hold at least that many.
    std::size_t write_sine(SineGenerator& sine, const RingBuffer::WriteReservation& space,
                           std::size_t frames) noexcept {
        const std::size_t first = std::min(frames * kChannels, space.first.size());
        sine.fill(space.first.first(first));
        sine.fill(space.second.first(frames * kChannels - first));
        ring_.commit_write(frames);
        return frames;
    }

    RingBuffer ring_;
    std::uint32_t sample_rate_hz_;
    std::size_t fade_frames_;
    std::size_t silence_wait_frames_; // kSilenceWaitMillis in frames
    float fade_step_;                 // 1 / fade_frames_
    float gain_coeff_;                // how much of the gap to the volume the gain closes per frame

    // Written by the reactor thread, read by the audio thread.
    std::atomic<PlaybackState> state_{PlaybackState::Playing};
    std::atomic<std::uint8_t> volume_percent_{100};
    std::atomic<std::uint64_t> state_changes_{1}; // set_state() calls that changed it
    std::atomic<std::uint64_t> length_frames_{0}; // 0: no end
    std::atomic<bool> holds_at_end_{false};       // AtTheEnd::Hold rather than Loop

    // Written by the audio thread, read by the reactor thread: the value of
    // state_changes_ when render() last went quiet (0: not yet). See quiet().
    std::atomic<std::uint64_t> quiet_after_{0};

    // Set once at construction; the producer and the audio thread read it.
    const std::size_t target_frames_;

    // From the reactor thread to the audio thread; no curve means off.
    LatestValue<std::optional<EqualizerCurve>> new_curve_;

    // Only the audio thread touches these.
    DriftController drift_;
    PolyphaseResampler resampler_;
    Equalizer equalizer_;
    bool filling_up_ = true; // waiting for target_frames_ before playing
    float fade_ = 0.0f;      // 0 is silent, 1 is full volume; see render()
    float gain_ = 1.0f;      // the volume as heard, ramping towards volume_percent_
    Frame last_{};           // the last frame render() wrote while playing
    Frame sinking_from_{};   // the last frame before the ring ran dry
    float sinking_ = 0.0f;   // how much of it is left, 1 to 0; see sink_to_silence()

    // Written by the audio thread, read by the reactor thread. Also written
    // by set_position_frames(), while render() leaves it alone.
    std::atomic<std::uint64_t> position_frames_{0};
    std::atomic<std::size_t> fill_frames_{0};
    std::atomic<float> drift_ppm_{0.0f};
    std::atomic<std::uint64_t> late_buffers_{0};

    // Written by the producer, read by the reactor thread.
    std::atomic<std::uint64_t> dropped_frames_{0};

    // render() writes it, take_played() on the reactor thread reads it.
    TapBuffer tap_;

    // The handover between producers; see let_page_write().
    std::atomic<bool> page_may_write_{true};     // written by the reactor thread
    std::atomic<std::uint32_t> page_writers_{0}; // write_planar() calls inside right now
    // Frames of sound write_planar() may still drop waiting for a silent
    // packet (let_page_write_after_silence()); 0 when it isn't waiting.
    std::atomic<std::size_t> silence_wait_left_{0};
};

} // namespace am::audio
