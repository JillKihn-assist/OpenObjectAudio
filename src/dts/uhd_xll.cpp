// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_xll.hpp>

#include "crc.hpp"
#include "xll.hpp"

#include <algorithm>
#include <array>

namespace ooa {
namespace {
namespace xll = dts::xll;

// TS 103 491 Table 4-2. One XLL frame per FTOC interval, no PBR
// smoothing. The logical size includes the common header and all sets.
DtsXllFrame read_frame(const DtsUhdDirectory& directory) {
    if (directory.audio.empty() || directory.audio.front().id == 0x41 || directory.audio.front().id == 0x42)
        throw std::string_view("missing_dts_uhd_xll_header");
    if (directory.audio.front().id != 0x40)
        throw std::string_view("unsupported_dts_uhd_audio_codec");
    const auto bytes = directory.audio.front().bytes;
    xll::Fields prefix{BitReader(bytes)};
    if (prefix.read(32) != 0x41a29547) throw std::string_view("invalid_dts_uhd_xll_sync");
    prefix.read(4);
    if (prefix.read(8) + 1 != bytes.size() || bytes.size() < 7)
        throw std::string_view("invalid_dts_uhd_xll_header_size");
    if (!dts::valid_crc(bytes.subspan(4))) throw std::string_view("dts_uhd_xll_header_crc");

    DtsXllFrame frame;
    xll::Fields header{BitReader(bytes.subspan(4, bytes.size() - 6))};
    xll::read_common(header, frame);
    if (frame.version != 1 || frame.band_crc || frame.fixed_lsb_width)
        throw std::string_view("unsupported_dts_uhd_xll_frame");
    // §6.4.6 and TS 102 114 §8.3.1. Single-band audio at up to 96 kHz
    // spans at most eight 512-cycle periods with a 2x rate multiplier.
    if (frame.samples_per_segment > (directory.sample_rate <= 48000 ? 256U : 512U) ||
        frame.segments * frame.samples_per_segment != directory.samples || directory.samples > 8192)
        throw std::string_view("invalid_dts_uhd_xll_duration");

    std::uint64_t size = bytes.size();
    unsigned count = 0;
    for (const auto& chunk : std::span(directory.audio).subspan(1)) {
        if (chunk.id != 0x41 && chunk.id != 0x42)
            throw std::string_view("unsupported_dts_uhd_xll_chunk");
        count += chunk.id == 0x41 ? 1 : 2;
        size += chunk.bytes.size();
    }
    if (size != frame.byte_count || count != frame.channel_sets)
        throw std::string_view("invalid_dts_uhd_xll_extent");
    return frame;
}

// §4.4. Each chunk has its own navigation index at the end. For 0x42
// retain TS 102 114 §8.2.6 segment ordering across both sets.
void decode_chunk(const DtsUhdAudioChunk& chunk, const DtsXllFrame& frame, DtsUhdXllResult& result) {
    auto data = chunk.bytes;
    std::array<xll::ChannelSet, 2> headers;
    auto sets = std::span(headers).first(chunk.id == 0x41 ? 1 : 2);
    unsigned channels = 0;
    for (auto& set : sets) {
        set = xll::read_set(data, frame, result.sample_rate, xll::Carrier::uhd);
        channels += set.channels;
    }

    std::vector<std::int32_t> storage(channels * result.frames);
    auto remaining = std::span(storage);
    for (auto& set : sets) {
        for (auto& plane : std::span(set.pcm).first(set.channels)) {
            plane = remaining.first(result.frames);
            remaining = remaining.subspan(result.frames);
        }
    }
    if (!xll::decode_segments(data, frame, sets, xll::Carrier::uhd).empty())
        throw std::string_view("invalid_dts_uhd_xll_chunk_size");

    unsigned channel = 0;
    for (const auto& set : sets) {
        const float scale = 1.0f / static_cast<float>(1U << (set.bits - 1));
        for (const auto plane : std::span(set.pcm).first(set.channels)) {
            auto& signal = result.signals.emplace_back();
            signal.chunk_index = chunk.index;
            signal.channel_index = channel++;
            signal.pcm.resize(result.frames);
            std::transform(plane.begin(), plane.end(), signal.pcm.begin(),
                           [scale](auto sample) { return static_cast<float>(sample) * scale; });
        }
    }
}
} // namespace

DtsUhdXllResult decode_dts_uhd_xll(const DtsUhdDirectory& directory) try {
    const auto frame = read_frame(directory);
    DtsUhdXllResult result;
    result.sample_rate = directory.sample_rate;
    result.frames = directory.samples;
    for (const auto& chunk : std::span(directory.audio).subspan(1))
        decode_chunk(chunk, frame, result);
    return result;
} catch (std::string_view error) {
    return {error};
}

} // namespace ooa
