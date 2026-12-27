#include "pal/linux/qt_web_view_script.hpp"
#include "pal/win32/web_audio_bridge.hpp"
#include "pal/win32/web_audio_ring.hpp"

#include <cstdio>
#include <string_view>

int main(int argc, char** argv) {
    namespace web_audio = am::pal::web_audio;
    const std::string_view arg = argc > 1 ? std::string_view(argv[1]) : std::string_view{};
    if (arg == "--layout") {
        const int written = std::printf(
            "{\"magic\":%u,\"generation\":%zu,\"channels\":%zu,\"capacity\":%zu,\"rate\":%zu,"
            "\"data\":%zu,\"write\":%zu,\"dropped\":%zu,\"read\":%zu,\"poke\":%zu,"
            "\"headerBytes\":%zu,\"channelCount\":%u,\"capacityFrames\":%u,\"ringBytes\":%zu}\n",
            web_audio::kMagic, web_audio::kGenerationWord, web_audio::kChannelsWord,
            web_audio::kCapacityWord, web_audio::kSampleRateWord, web_audio::kDataOffsetWord,
            web_audio::kWriteWord, web_audio::kDroppedWord, web_audio::kReadWord,
            web_audio::kPokeWord, web_audio::kHeaderBytes, web_audio::kChannels,
            web_audio::kCapacityFrames, web_audio::kRingBytes);
        return written > 0 && std::fflush(stdout) == 0 ? 0 : 1;
    }
    const std::string_view script =
        arg == "--qt" ? am::pal::qt_web_view::kScript : web_audio::kBridgeScript;
    const std::size_t written = std::fwrite(script.data(), 1, script.size(), stdout);
    return written == script.size() && std::fflush(stdout) == 0 ? 0 : 1;
}
