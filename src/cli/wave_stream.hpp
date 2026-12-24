// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wave_input.hpp"
#include "../container/audio_file.hpp"

namespace cli {

inline void describe_wave(ooa::container::AudioTrack &track, const WaveInput &wave) {
    track.sample_rate = track.timescale = wave.sample_rate;
    track.channels = wave.channels;
    track.bit_depth = wave.bits_per_sample;
    if (wave.samples <= INT64_MAX) track.media_duration = wave.samples;
    if (wave.eac3) {
        track.codec = ooa::container::Codec::eac3;
    } else if (wave.tag == 0x2000) {
        track.codec = ooa::container::Codec::ac3;
    } else if (wave.tag == 1 || wave.tag == 3) {
        track.codec_name = ooa::container::pcm_codec_name(wave.bits_per_sample, wave.tag == 3, wave.big_endian);
    }
}

} // namespace cli
