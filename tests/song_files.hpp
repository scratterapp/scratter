// Makes short songs in memory with FFmpeg's own AAC encoder and MP4 writer. For
// test_song_reader.cpp.
#pragma once

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <span>
#include <vector>

namespace am::test {

using Bytes = std::vector<std::byte>;

[[nodiscard]] inline std::vector<float> tone(std::size_t samples, int rate, double hz) {
    std::vector<float> out(samples);
    for (std::size_t i = 0; i < samples; ++i) {
        const double phase = 2.0 * std::numbers::pi * hz * static_cast<double>(i) / rate;
        out[i] = static_cast<float>(0.5 * std::sin(phase));
    }
    return out;
}

struct SongFile {
    int rate = 44100;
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

// An MP4 file with AAC of `left` and `right`.
[[nodiscard]] inline Bytes make_song(const SongFile& song, std::span<const float> left,
                                     std::span<const float> right) {
    av_log_set_level(AV_LOG_ERROR); // the encoder reports on every song
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    const std::unique_ptr<AVCodecContext, FreeEncoder> encoder(avcodec_alloc_context3(codec));
    encoder->sample_fmt = AV_SAMPLE_FMT_FLTP;
    encoder->sample_rate = song.rate;
    encoder->bit_rate = 256000;
    av_opt_set(encoder.get(), "flags", "+global_header", 0);
    av_channel_layout_default(&encoder->ch_layout, 2);
    REQUIRE(avcodec_open2(encoder.get(), codec, nullptr) == 0);

    AVFormatContext* raw = nullptr;
    REQUIRE(avformat_alloc_output_context2(&raw, nullptr, "mp4", nullptr) >= 0);
    const std::unique_ptr<AVFormatContext, FreeMuxer> muxer(raw);
    AVStream* stream = avformat_new_stream(muxer.get(), nullptr);
    REQUIRE(avcodec_parameters_from_context(stream->codecpar, encoder.get()) >= 0);
    stream->time_base = {1, song.rate};
    REQUIRE(avio_open_dyn_buf(&muxer->pb) == 0);

    REQUIRE(avformat_write_header(muxer.get(), nullptr) >= 0);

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
        std::ranges::copy(right.subspan(at, count), reinterpret_cast<float*>(frame->data[1]));
        REQUIRE(avcodec_send_frame(encoder.get(), frame.get()) == 0);
        write_packets();
    }
    REQUIRE(avcodec_send_frame(encoder.get(), nullptr) == 0);
    write_packets();
    REQUIRE(av_write_trailer(muxer.get()) >= 0);

    std::uint8_t* data = nullptr;
    const int length = avio_close_dyn_buf(muxer->pb, &data);
    muxer->pb = nullptr;
    const auto* begin = reinterpret_cast<const std::byte*>(data);
    Bytes file(begin, begin + length);
    av_free(data);
    return file;
}

} // namespace am::test
