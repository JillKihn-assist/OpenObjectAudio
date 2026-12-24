// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wave_input.hpp"
extern "C" {
#include <libavformat/avformat.h>
}

namespace cli {

inline AVCodecID wave_codec(const WaveInput& wave) {
    if (wave.eac3) return AV_CODEC_ID_EAC3;
    if (wave.tag == 0xfffe) return AV_CODEC_ID_NONE; // Unknown subtype GUID.
    if (wave.tag == 1) {
        // Integer WAVE samples occupy whole bytes, including 20-bit PCM in 3 bytes.
        switch ((wave.bits_per_sample + 7) / 8) {
        case 1: return AV_CODEC_ID_PCM_U8;
        case 2: return wave.big_endian ? AV_CODEC_ID_PCM_S16BE : AV_CODEC_ID_PCM_S16LE;
        case 3: return wave.big_endian ? AV_CODEC_ID_PCM_S24BE : AV_CODEC_ID_PCM_S24LE;
        case 4: return wave.big_endian ? AV_CODEC_ID_PCM_S32BE : AV_CODEC_ID_PCM_S32LE;
        case 8: return wave.big_endian ? AV_CODEC_ID_PCM_S64BE : AV_CODEC_ID_PCM_S64LE;
        default: return AV_CODEC_ID_NONE;
        }
    }
    if (wave.tag == 3) {
        if (wave.bits_per_sample == 32) return wave.big_endian ? AV_CODEC_ID_PCM_F32BE : AV_CODEC_ID_PCM_F32LE;
        if (wave.bits_per_sample == 64) return wave.big_endian ? AV_CODEC_ID_PCM_F64BE : AV_CODEC_ID_PCM_F64LE;
        return AV_CODEC_ID_NONE;
    }
    // Keep the track directory's RIFF codec names, including unplayable tracks.
    const AVCodecTag* tags[] = {avformat_get_riff_audio_tags(), nullptr};
    return av_codec_get_id(tags, wave.tag);
}

inline void describe_wave(AVStream& stream, const WaveInput& wave) {
    auto& codec = *stream.codecpar;
    codec.codec_type = AVMEDIA_TYPE_AUDIO;
    codec.codec_id = wave_codec(wave);
    codec.sample_rate = static_cast<int>(wave.sample_rate);
    codec.ch_layout.nb_channels = wave.channels;
    codec.bits_per_coded_sample = wave.bits_per_sample;
    codec.block_align = wave.block_align;
    stream.time_base = {1, codec.sample_rate};
    if (wave.samples && wave.samples <= INT64_MAX) stream.duration = static_cast<std::int64_t>(wave.samples);
}

} // namespace cli
