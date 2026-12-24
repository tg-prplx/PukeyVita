// Bink Audio of SoundWave assets (R035, build/code/r035_audio.md): the ABEU header and chunk table of
// a SoundWave, its SEEK chunks in the external bulk data (.ubulk), and the decoder of the packets
// (0x9999 header, 1920 samples per block) to 16-bit PCM. Platform independent.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pv::audio {
struct Pcm {
    int rate=0, channels=0;
    std::vector<std::int16_t> samples;          // interleaved
};
}