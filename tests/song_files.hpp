// Makes short songs in memory with FFmpeg's own AAC encoder and MP4 writer, plain or locked with a
// known key, and unlocks them again. For test_song_reader.cpp and test_aac_decoder.cpp.
#pragma once

#include "daemon/native_player/song_reader.hpp"

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/aes_ctr.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::test {

using Bytes = std::vector<std::byte>;

// 00 01 02 ... and 10 11 12 ..., as the writer takes them and as bytes.
inline constexpr const char* kKeyHex = "000102030405060708090a0b0c0d0e0f";
inline constexpr const char* kKeyIdHex = "101112131415161718191a1b1c1d1e1f";

[[nodiscard]] constexpr std::array<std::byte, 16> counting_from(int first) {
    std::array<std::byte, 16> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::byte>(first + static_cast<int>(i));
    }
    return bytes;
}
static_assert(counting_from(0x10).back() == std::byte{0x1f});

// A sweep, so a sample at the wrong place doesn't match its neighbours.
[[nodiscard]] inline std::vector<float> sweep(std::size_t samples, int rate, double from_hz,
                                              double to_hz) {
    std::vector<float> out(samples);
    double phase = 0.0;
    for (std::size_t i = 0; i < samples; ++i) {
        out[i] = static_cast<float>(0.5 * std::sin(phase));
        const double hz =
            from_hz + (to_hz - from_hz) * static_cast<double>(i) / static_cast<double>(samples);
        phase += 2.0 * std::numbers::pi * hz / rate;
    }
    return out;
}

[[nodiscard]] inline std::vector<float> tone(std::size_t samples, int rate, double hz) {
    return sweep(samples, rate, hz, hz);
}

struct SongFile {
    int rate = 44100;
    bool locked = false;
    // Apple's shape: a start, then parts of about a second.
    bool in_parts = false;
    // Whether the file says how long the encoder's silence is. A file in one piece always does.
    bool edit_list = true;
};

struct FreeEncoder {
    void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
struct FreeFrame {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
struct FreePacket {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
struct FreeMuxer {
    void operator()(AVFormatContext* context) const { avformat_free_context(context); }
};

// An MP4 file with AAC of `left`, and of `right` unless it is empty (mono).
[[nodiscard]] inline Bytes make_song(const SongFile& song, std::span<const float> left,
                                     std::span<const float> right = {}) {
    av_log_set_level(AV_LOG_ERROR); // the encoder reports on every song
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    const std::unique_ptr<AVCodecContext, FreeEncoder> encoder(avcodec_alloc_context3(codec));
    encoder->sample_fmt = AV_SAMPLE_FMT_FLTP;
    encoder->sample_rate = song.rate;
    encoder->bit_rate = 256000;
    av_opt_set(encoder.get(), "flags", "+global_header", 0);
    av_channel_layout_default(&encoder->ch_layout, right.empty() ? 1 : 2);
    // Made-up noise would differ from one decoder to the next.
    av_opt_set_int(encoder->priv_data, "aac_pns", 0, 0);
    // FFmpeg 8's usual one is far off at the start of a song.
    av_opt_set(encoder->priv_data, "aac_coder", "fast", 0);
    REQUIRE(avcodec_open2(encoder.get(), codec, nullptr) == 0);

    AVFormatContext* raw = nullptr;
    REQUIRE(avformat_alloc_output_context2(&raw, nullptr, "mp4", nullptr) >= 0);
    const std::unique_ptr<AVFormatContext, FreeMuxer> muxer(raw);
    AVStream* stream = avformat_new_stream(muxer.get(), nullptr);
    REQUIRE(avcodec_parameters_from_context(stream->codecpar, encoder.get()) >= 0);
    stream->time_base = {1, song.rate};
    REQUIRE(avio_open_dyn_buf(&muxer->pb) == 0);

    AVDictionary* options = nullptr;
    if (song.in_parts) {
        const std::string flags = std::string("+frag_keyframe+default_base_moof") +
                                  (song.edit_list ? "+delay_moov" : "+empty_moov");
        av_dict_set(&options, "movflags", flags.c_str(), 0);
        av_dict_set(&options, "frag_duration", "1000000", 0);
    }
    if (song.locked) {
        av_dict_set(&options, "encryption_scheme", "cenc-aes-ctr", 0);
        av_dict_set(&options, "encryption_key", kKeyHex, 0);
        av_dict_set(&options, "encryption_kid", kKeyIdHex, 0);
    }
    REQUIRE(avformat_write_header(muxer.get(), &options) >= 0);
    av_dict_free(&options);

    const std::unique_ptr<AVFrame, FreeFrame> frame(av_frame_alloc());
    const std::unique_ptr<AVPacket, FreePacket> packet(av_packet_alloc());
    const auto write_packets = [&] {
        while (avcodec_receive_packet(encoder.get(), packet.get()) == 0) {
            av_packet_rescale_ts(packet.get(), {1, song.rate}, stream->time_base);
            packet->stream_index = 0;
            REQUIRE(av_interleaved_write_frame(muxer.get(), packet.get()) == 0);
        }
    };
    const auto size = static_cast<std::size_t>(encoder->frame_size);
    for (std::size_t at = 0; at < left.size(); at += size) {
        av_frame_unref(frame.get());
        frame->format = encoder->sample_fmt;
        frame->sample_rate = song.rate;
        frame->nb_samples = static_cast<int>(std::min(size, left.size() - at));
        frame->pts = static_cast<std::int64_t>(at);
        REQUIRE(av_channel_layout_copy(&frame->ch_layout, &encoder->ch_layout) == 0);
        REQUIRE(av_frame_get_buffer(frame.get(), 0) == 0);
        const auto count = static_cast<std::size_t>(frame->nb_samples);
        std::ranges::copy(left.subspan(at, count), reinterpret_cast<float*>(frame->data[0]));
        if (!right.empty()) {
            std::ranges::copy(right.subspan(at, count), reinterpret_cast<float*>(frame->data[1]));
        }
        REQUIRE(avcodec_send_frame(encoder.get(), frame.get()) == 0);
        write_packets();
    }
    REQUIRE(avcodec_send_frame(encoder.get(), nullptr) == 0);
    write_packets();
    // A file in parts returns the size of its last box.
    REQUIRE(av_write_trailer(muxer.get()) >= 0);

    std::uint8_t* data = nullptr;
    const int length = avio_close_dyn_buf(muxer->pb, &data);
    muxer->pb = nullptr;
    const auto* begin = reinterpret_cast<const std::byte*>(data);
    Bytes file(begin, begin + length);
    av_free(data);
    return file;
}

[[nodiscard]] constexpr std::uint32_t big_endian(std::span<const std::byte> bytes) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value = (value << 8U) | std::to_integer<std::uint32_t>(bytes[i]);
    }
    return value;
}
static_assert(big_endian(counting_from(0)) == 0x00010203);

// Where `name` first stands in `file`.
[[nodiscard]] inline std::size_t find(std::span<const std::byte> file, std::string_view name) {
    const auto found = std::ranges::search(file, std::as_bytes(std::span(name)));
    REQUIRE_FALSE(found.empty());
    return static_cast<std::size_t>(found.begin() - file.begin());
}

struct SplitSong {
    Bytes head;
    std::vector<Bytes> parts;
};

// FFmpeg 8 writes the IVs of all the parts before in front of a part's own. This puts its own
// first, where a reader looks. FFmpeg 9 writes only its own.
inline void put_own_ivs_first(std::span<std::byte> part) {
    constexpr std::string_view kBox = "senc";
    constexpr std::size_t kIv = 8;
    if (std::ranges::search(part, std::as_bytes(std::span(kBox))).empty()) {
        return; // not locked
    }
    const std::size_t samples = big_endian(part.subspan(find(part, "trun") + 8));
    const std::size_t box = find(part, kBox);
    const auto ivs = part.subspan(box + 12, big_endian(part.subspan(box + 8)) * kIv);
    std::ranges::copy(ivs.last(samples * kIv), ivs.begin());
}

// What Apple's playlist points at: the start of the file, then each "moof" with its "mdat".
[[nodiscard]] inline SplitSong split(std::span<const std::byte> file) {
    SplitSong song;
    std::size_t part_at = 0;
    for (std::size_t at = 0; at + 8 <= file.size();) {
        const std::size_t size = big_endian(file.subspan(at));
        REQUIRE(size >= 8);
        const std::string_view kind(reinterpret_cast<const char*>(file.data() + at + 4), 4);
        if (kind == "moof") {
            if (song.head.empty()) {
                song.head.assign(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(at));
            }
            part_at = at;
        } else if (kind == "mdat" && !song.head.empty()) {
            song.parts.emplace_back(file.begin() + static_cast<std::ptrdiff_t>(part_at),
                                    file.begin() + static_cast<std::ptrdiff_t>(at + size));
            put_own_ivs_first(song.parts.back());
        }
        at += size;
    }
    return song;
}

struct FreeCtr {
    void operator()(AVAESCTR* context) const { av_aes_ctr_free(context); }
};

// What Widevine does for a real song.
[[nodiscard]] inline bool unlock(const daemon::SongPacket& sample, std::span<std::byte> clear) {
    constexpr auto key = counting_from(0);
    const std::unique_ptr<AVAESCTR, FreeCtr> ctr(av_aes_ctr_alloc());
    if (!sample.lock || sample.lock->key_id != counting_from(0x10) ||
        !sample.lock->subsamples.empty() || clear.size() != sample.data.size() ||
        av_aes_ctr_init(ctr.get(), reinterpret_cast<const std::uint8_t*>(key.data())) < 0) {
        return false;
    }
    av_aes_ctr_set_full_iv(ctr.get(),
                           reinterpret_cast<const std::uint8_t*>(sample.lock->iv.data()));
    av_aes_ctr_crypt(ctr.get(), reinterpret_cast<std::uint8_t*>(clear.data()),
                     reinterpret_cast<const std::uint8_t*>(sample.data.data()),
                     static_cast<int>(sample.data.size()));
    return true;
}

} // namespace am::test
