#include "daemon/native_player/song_reader.hpp"

extern "C" { // FFmpeg's headers don't say this themselves.
#include <libavformat/avformat.h>
#include <libavutil/encryption_info.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>

namespace am::daemon {
namespace {

// In samples, far past the end of any song. A damaged file can say any time, and sums with it
// would overflow.
constexpr std::int64_t kNoSongIsThisLong = 1'000'000'000'000;

// The name FFmpeg gives the one lock scheme this reads.
constexpr std::uint32_t kCenc = MKBETAG('c', 'e', 'n', 'c');

// The box that says how much of the start to skip.
constexpr std::string_view kEditList = "elst";

[[nodiscard]] constexpr std::uint32_t big_endian(std::span<const std::byte> bytes) {
    std::uint32_t value = 0;
    for (const std::byte byte : bytes) {
        value = (value << 8U) | std::to_integer<std::uint32_t>(byte);
    }
    return value;
}

// Whether every box of an MP4 file is all there. FFmpeg reads a file that was cut short as a
// shorter one.
[[nodiscard]] constexpr bool whole_boxes(std::span<const std::byte> file) {
    while (!file.empty()) {
        if (file.size() < 8) {
            return false;
        }
        const std::size_t size = big_endian(file.first(4));
        if (size < 8 || size > file.size()) {
            return false;
        }
        file = file.subspan(size);
    }
    return true;
}

// A box of eight bytes: its size, and room for its name.
constexpr std::array<std::byte, 8> kEmptyBox{std::byte{0}, std::byte{0}, std::byte{0},
                                             std::byte{8}};
static_assert(big_endian(std::span(kEmptyBox).first(4)) == 8);
static_assert(whole_boxes(kEmptyBox));
static_assert(!whole_boxes(std::span(kEmptyBox).first(7)));

// The file's start and one part, which FFmpeg reads as one file.
struct Source {
    std::span<const std::byte> head;
    std::span<const std::byte> part;
    std::size_t at = 0;

    [[nodiscard]] constexpr std::size_t size() const { return head.size() + part.size(); }

    static int read(void* opaque, std::uint8_t* out, int wanted) {
        auto& source = *static_cast<Source*>(opaque);
        std::span<const std::byte> rest;
        if (source.at < source.head.size()) {
            rest = source.head.subspan(source.at);
        } else if (source.at < source.size()) {
            rest = source.part.subspan(source.at - source.head.size());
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
struct FreeLockInfo {
    void operator()(AVEncryptionInfo* info) const { av_encryption_info_free(info); }
};

// What FFmpeg says unlocks `packet`, or nothing for a packet that isn't locked.
[[nodiscard]] std::expected<std::optional<SampleLock>, SongError> lock_of(const AVPacket& packet) {
    std::size_t size = 0;
    const std::uint8_t* side = av_packet_get_side_data(&packet, AV_PKT_DATA_ENCRYPTION_INFO, &size);
    if (side == nullptr) {
        return std::nullopt;
    }
    const std::unique_ptr<AVEncryptionInfo, FreeLockInfo> info(
        av_encryption_info_get_side_data(side, size));
    SampleLock lock;
    if (!info || info->scheme != kCenc || info->key_id_size != lock.key_id.size() ||
        info->iv_size != lock.iv.size()) {
        return std::unexpected(SongError::Damaged);
    }
    std::memcpy(lock.key_id.data(), info->key_id, lock.key_id.size());
    std::memcpy(lock.iv.data(), info->iv, lock.iv.size());
    for (const AVSubsampleEncryptionInfo& part :
         std::span(info->subsamples, info->subsample_count)) {
        lock.subsamples.push_back({part.bytes_of_clear_data, part.bytes_of_protected_data});
    }
    return lock;
}

} // namespace

std::expected<SongPart, SongError> read_part(std::span<const std::byte> head,
                                             std::span<const std::byte> part) {
    constexpr auto damaged = std::unexpected(SongError::Damaged);
    if (!whole_boxes(head) || !whole_boxes(part)) {
        return damaged;
    }

    Source source{.head = head, .part = part};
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
    // The encoder's silence in a song in parts. With an edit list FFmpeg has already moved the
    // times.
    const bool edit_list = !std::ranges::search(head, std::as_bytes(std::span(kEditList))).empty();
    const std::int64_t silence = !part.empty() && !edit_list ? kAppleEncoderDelay : 0;
    int result = 0;
    while ((result = av_read_frame(file.get(), packet.get())) >= 0) {
        if (packet->stream_index != index) { // a plain file's cover picture
            av_packet_unref(packet.get());
            continue;
        }
        if ((static_cast<unsigned>(packet->flags) & unsigned{AV_PKT_FLAG_CORRUPT}) != 0 ||
            packet->size <= 0 || packet->pts == AV_NOPTS_VALUE) {
            return damaged;
        }
        const std::int64_t time = in_samples(packet->pts);
        std::int64_t length = in_samples(packet->duration);
        if (time < -kNoSongIsThisLong || time > kNoSongIsThisLong || length < 0 ||
            length > kNoSongIsThisLong) {
            return damaged;
        }
        // A plain file says where its sound ends. A part only knows its own length.
        if (part.empty() && stream.duration != AV_NOPTS_VALUE) {
            length = std::clamp(in_samples(stream.duration), time, time + length) - time;
        }
        auto lock = lock_of(*packet);
        if (!lock) {
            return damaged;
        }
        const auto data =
            std::as_bytes(std::span(packet->data, static_cast<std::size_t>(packet->size)));
        out.packets.push_back({.data = {data.begin(), data.end()},
                               .lock = std::move(*lock),
                               .time = time - silence,
                               .length = length});
        av_packet_unref(packet.get());
    }
    if (result != AVERROR_EOF || out.packets.empty()) {
        return damaged;
    }
    return out;
}

} // namespace am::daemon
