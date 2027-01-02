#include "daemon/native_player/aac_decoder.hpp"

extern "C" { // FFmpeg's headers don't say this themselves.
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace am::daemon {
namespace {

// The samples in one AAC packet.
constexpr std::int64_t kPacketSamples = 1024;

constexpr AVRational kMicroseconds{1, 1'000'000};

struct FreeCodec {
    void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
struct FreeFrame {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
struct FreePacket {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
struct FreeResampler {
    void operator()(SwrContext* resampler) const { swr_free(&resampler); }
};

} // namespace

struct AacDecoder::State {
    std::unique_ptr<AVCodecContext, FreeCodec> codec;
    std::unique_ptr<AVFrame, FreeFrame> frame{av_frame_alloc()};
    std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
    // Made from the first sound after a start or a seek, for `channels` channels.
    std::unique_ptr<SwrContext, FreeResampler> resampler;
    std::vector<std::byte> clear; // one unlocked sample, never anywhere else
    Unlock unlock;
    std::int64_t from = 0; // the first sample to give, at the song's rate
    int channels = 0;
    int song_rate_hz = 0;
    int sink_rate_hz = 0;

    // Adds `count` samples from `in` to `out` at the sink's rate. With no `in`, what the
    // resampler still holds.
    [[nodiscard]] bool resample(const std::uint8_t** in, int count, Pcm& out) const {
        const int room = swr_get_out_samples(resampler.get(), count);
        if (room < 0) {
            return false;
        }
        const std::size_t before = out.left.size();
        out.left.resize(before + static_cast<std::size_t>(room));
        out.right.resize(before + static_cast<std::size_t>(room));
        std::array<std::uint8_t*, 2> to{reinterpret_cast<std::uint8_t*>(out.left.data() + before),
                                        reinterpret_cast<std::uint8_t*>(out.right.data() + before)};
        const int made = swr_convert(resampler.get(), to.data(), room, in, count);
        const std::size_t size = before + static_cast<std::size_t>(std::max(made, 0));
        out.left.resize(size);
        out.right.resize(size);
        // A mono song stays mono in the resampler and is copied to both sides, as loud as it is.
        if (channels == 1) {
            std::copy(out.left.begin() + static_cast<std::ptrdiff_t>(before), out.left.end(),
                      out.right.begin() + static_cast<std::ptrdiff_t>(before));
        }
        return made >= 0;
    }

    // Adds the part of the decoded frame that belongs to the song from `from` on.
    [[nodiscard]] bool take(const SongPacket& sample, Pcm& out) {
        const std::int64_t count = frame->nb_samples;
        const std::int64_t begin = std::clamp<std::int64_t>(from - sample.time, 0, count);
        const std::int64_t end = std::clamp<std::int64_t>(sample.length, begin, count);
        if (begin == end) {
            return true;
        }
        const int found = frame->ch_layout.nb_channels;
        std::array<const std::uint8_t*, AV_NUM_DATA_POINTERS> in{};
        // Damage can change the channels in the middle of a song, and the resampler would then
        // read one that isn't there.
        if (frame->format != AV_SAMPLE_FMT_FLTP || frame->sample_rate != song_rate_hz ||
            found < 1 || found > static_cast<int>(in.size()) || (resampler && found != channels)) {
            return false;
        }
        for (int i = 0; i < found; ++i) {
            in[static_cast<std::size_t>(i)] =
                frame->extended_data[i] + static_cast<std::size_t>(begin) * sizeof(float);
        }
        if (!resampler) {
            channels = found;
            AVChannelLayout layout{};
            av_channel_layout_default(&layout, channels == 1 ? 1 : 2);
            SwrContext* raw = nullptr;
            const int made = swr_alloc_set_opts2(&raw, &layout, AV_SAMPLE_FMT_FLTP, sink_rate_hz,
                                                 &frame->ch_layout, AV_SAMPLE_FMT_FLTP,
                                                 song_rate_hz, 0, nullptr);
            resampler.reset(raw);
            if (made < 0 || swr_init(raw) < 0) {
                resampler.reset();
                return false;
            }
        }
        return resample(in.data(), static_cast<int>(end - begin), out);
    }
};

AacDecoder::AacDecoder(std::unique_ptr<State> state) : state_(std::move(state)) {}
AacDecoder::AacDecoder(AacDecoder&&) noexcept = default;
AacDecoder& AacDecoder::operator=(AacDecoder&&) noexcept = default;
AacDecoder::~AacDecoder() = default;

std::expected<AacDecoder, SongError> AacDecoder::create(const SongPart& first,
                                                        std::uint32_t sink_rate_hz, Unlock unlock) {
    constexpr auto damaged = std::unexpected(SongError::Damaged);
    const AVCodec* aac = avcodec_find_decoder(AV_CODEC_ID_AAC);
    auto state = std::make_unique<State>();
    state->codec.reset(avcodec_alloc_context3(aac));
    if (!state->codec || !state->frame || !state->packet) {
        return damaged;
    }
    // FFmpeg frees it with the context, and reads a little past its end.
    state->codec->extradata =
        static_cast<std::uint8_t*>(av_mallocz(first.config.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (state->codec->extradata == nullptr) {
        return damaged;
    }
    std::memcpy(state->codec->extradata, first.config.data(), first.config.size());
    state->codec->extradata_size = static_cast<int>(first.config.size());
    if (avcodec_open2(state->codec.get(), aac, nullptr) < 0) {
        return damaged;
    }
    state->unlock = std::move(unlock);
    state->song_rate_hz = static_cast<int>(first.sample_rate_hz);
    state->sink_rate_hz = static_cast<int>(sink_rate_hz);
    return AacDecoder(std::move(state));
}

std::chrono::microseconds AacDecoder::seek(std::chrono::microseconds position) {
    const AVRational samples{1, state_->song_rate_hz};
    state_->from =
        std::max<std::int64_t>(0, av_rescale_q(position.count(), kMicroseconds, samples));
    avcodec_flush_buffers(state_->codec.get());
    state_->resampler.reset();
    // One packet before, for AAC, and one for the playlist's rounding.
    const std::int64_t early = std::max<std::int64_t>(0, state_->from - 2 * kPacketSamples);
    return std::chrono::microseconds(
        av_rescale_q_rnd(early, samples, kMicroseconds, AV_ROUND_DOWN));
}

std::expected<void, SongError> AacDecoder::decode(const SongPacket& sample, Pcm& out) {
    constexpr auto damaged = std::unexpected(SongError::Damaged);
    State& state = *state_;
    // An empty packet would tell FFmpeg that the song is over.
    if (sample.data.empty()) {
        return damaged;
    }
    state.clear.assign(sample.data.size() + AV_INPUT_BUFFER_PADDING_SIZE, std::byte{0});
    const auto clear = std::span(state.clear).first(sample.data.size());
    if (!sample.lock) {
        std::ranges::copy(sample.data, clear.begin());
    } else if (!state.unlock(sample, clear)) {
        return std::unexpected(SongError::Unlock);
    }
    state.packet->data = reinterpret_cast<std::uint8_t*>(clear.data());
    state.packet->size = static_cast<int>(clear.size());
    if (avcodec_send_packet(state.codec.get(), state.packet.get()) < 0) {
        return damaged;
    }
    int result = 0;
    while ((result = avcodec_receive_frame(state.codec.get(), state.frame.get())) == 0) {
        if (!state.take(sample, out)) {
            return damaged;
        }
    }
    if (result != AVERROR(EAGAIN)) {
        return damaged;
    }
    return {};
}

std::expected<void, SongError> AacDecoder::finish(Pcm& out) {
    if (state_->resampler && !state_->resample(nullptr, 0, out)) {
        return std::unexpected(SongError::Damaged);
    }
    state_->resampler.reset();
    return {};
}

} // namespace am::daemon
