#include "daemon/native_player/song_reader.hpp"

extern "C" { // FFmpeg's headers don't say this themselves.
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

namespace am::daemon {
namespace {

// The file, which FFmpeg reads from memory.
struct Source {
    std::span<const std::byte> head;
    std::size_t at = 0;

    [[nodiscard]] constexpr std::size_t size() const { return head.size(); }

    static int read(void* opaque, std::uint8_t* out, int wanted) {
        auto& source = *static_cast<Source*>(opaque);
        std::span<const std::byte> rest;
        if (source.at < source.head.size()) {
            rest = source.head.subspan(source.at);
        }
        if (rest.empty()) {
            return AVERROR_EOF;
        }
        const std::size_t count = std::min(rest.size(), static_cast<std::size_t>(wanted));
        std::memcpy(out, rest.data(), count);
        source.at += count;
        return static_cast<int>(count);
    }

    static std::int64_t seek(void* opaque, std::int64_t offset, int whence) {
        auto& source = *static_cast<Source*>(opaque);
        const auto size = static_cast<std::int64_t>(source.size());
        if (whence == AVSEEK_SIZE) {
            return size;
        }
        if (whence == SEEK_CUR) {
            offset += static_cast<std::int64_t>(source.at);
        } else if (whence == SEEK_END) {
            offset += size;
        }
        if (offset < 0) {
            return AVERROR(EINVAL);
        }
        source.at = static_cast<std::size_t>(offset);
        return offset;
    }
};

struct FreeIo {
    void operator()(AVIOContext* io) const {
        av_freep(static_cast<void*>(&io->buffer)); // FFmpeg may have put another one here
        avio_context_free(&io);
    }
};
struct CloseInput {
    void operator()(AVFormatContext* context) const { avformat_close_input(&context); }
};
struct FreePacket {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};

} // namespace

std::expected<SongPart, SongError> read_part(std::span<const std::byte> head) {
    constexpr auto damaged = std::unexpected(SongError::Damaged);
    Source source{.head = head};
    constexpr int kBuffer = 4096;
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(kBuffer));
    const std::unique_ptr<AVIOContext, FreeIo> io(
        avio_alloc_context(buffer, kBuffer, 0, &source, &Source::read, nullptr, &Source::seek));
    if (!io) {
        av_free(buffer);
        return damaged;
    }
    AVFormatContext* raw = avformat_alloc_context();
    if (raw == nullptr) {
        return damaged;
    }
    raw->pb = io.get();
    // It frees `raw` when it fails. Only MP4: other bytes aren't given to other readers.
    if (avformat_open_input(&raw, nullptr, av_find_input_format("mp4"), nullptr) < 0) {
        return damaged;
    }
    const std::unique_ptr<AVFormatContext, CloseInput> file(raw);

    const int index = av_find_best_stream(file.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (index < 0) {
        return damaged;
    }
    const AVStream& stream = *file->streams[index];
    const AVCodecParameters& codec = *stream.codecpar;
    if (codec.codec_id != AV_CODEC_ID_AAC || codec.sample_rate <= 0 || codec.extradata_size <= 0) {
        return damaged;
    }

    SongPart out;
    out.sample_rate_hz = static_cast<std::uint32_t>(codec.sample_rate);
    const auto config =
        std::as_bytes(std::span(codec.extradata, static_cast<std::size_t>(codec.extradata_size)));
    out.config.assign(config.begin(), config.end());
    const AVRational samples{1, codec.sample_rate};
    const auto in_samples = [&](std::int64_t time) {
        return av_rescale_q(time, stream.time_base, samples);
    };

    const std::unique_ptr<AVPacket, FreePacket> packet(av_packet_alloc());
    if (!packet) {
        return damaged;
    }
    int result = 0;
    while ((result = av_read_frame(file.get(), packet.get())) >= 0) {
        if (packet->stream_index != index) { // a plain file's cover picture
            av_packet_unref(packet.get());
            continue;
        }
        if (packet->size <= 0 || packet->pts == AV_NOPTS_VALUE) {
            return damaged;
        }
        const std::int64_t time = in_samples(packet->pts);
        std::int64_t length = in_samples(packet->duration);
        // The file says where its sound ends, which can be before the last packet does.
        if (stream.duration != AV_NOPTS_VALUE) {
            length = std::clamp(in_samples(stream.duration), time, time + length) - time;
        }
        const auto data =
            std::as_bytes(std::span(packet->data, static_cast<std::size_t>(packet->size)));
        out.packets.push_back({.data = {data.begin(), data.end()}, .time = time, .length = length});
        av_packet_unref(packet.get());
    }
    if (result != AVERROR_EOF || out.packets.empty()) {
        return damaged;
    }
    return out;
}

} // namespace am::daemon
