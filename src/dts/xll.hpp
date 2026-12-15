// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/dts_hd.hpp>

namespace ooa::dts::xll {

using Bytes = std::span<const std::uint8_t>;

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw std::string_view("truncated_dts_xll_data");
        return static_cast<unsigned>(value);
    }

    void finish(std::string_view error) {
        if (bits.remaining_bits() > 7 || read(static_cast<unsigned>(bits.remaining_bits())))
            throw error;
    }
};

// Tables 7-9 and 8-5.
inline constexpr unsigned rates[]{8000, 16000, 32000, 64000, 128000, 22050, 44100, 88200,
                                  176400, 352800, 12000, 24000, 48000, 96000, 192000, 384000};

// TS 102 114 Table 8-1. The carriers bound the reader to the
// CRC-protected fields between SYNCXLL and the checksum.
inline void read_common(auto& header, DtsXllFrame& xll) {
    xll.version = header.read(4) + 1;
    if (xll.version != 1) return;
    header.read(8); // Header size, already used to locate the CRC.
    xll.byte_count = std::uint64_t{header.read(header.read(5) + 1)} + 1;
    xll.channel_sets = header.read(4) + 1;
    xll.segments = 1U << header.read(4);
    xll.samples_per_segment = 1U << header.read(4);
    xll.segment_size_bits = header.read(5) + 1;
    xll.band_crc = header.read(2);
    xll.scalable_lsb = header.read(1);
    xll.mask_bits = header.read(5) + 1;
    if (xll.scalable_lsb) xll.fixed_lsb_width = header.read(4);
}

struct Predictor {
    unsigned adaptive{}, fixed{};
    std::array<std::int32_t, 15> coefficients{};
};

struct Split {
    unsigned width{}, discarded{}, shift{};
};

struct ChannelSet {
    unsigned channels{}, bits{}, storage_bits{}, allocation_bits{}, max_order{};
    unsigned speaker_mask{}; // Direct speaker feeds in the main XLL stream.
    unsigned residual_mask{}; // Original set order. Each set bit needs the corresponding Core signal.
    bool primary{};
    unsigned lsb_bytes{}; // Per segment, excluding any CRC.
    std::array<Split, 16> split{}; // Original channel order after pairwise reconstruction.
    std::array<unsigned, 16> order{};
    std::array<std::int32_t, 8> pair_gain{};
    std::array<Predictor, 16> predictors{};
    std::array<std::span<std::int32_t>, 16> pcm{}; // Signed source precision, one frame per original channel.
};

// Independent single-band sets without a speaker mapping matrix.
enum class Carrier { height, uhd, hd_objects, bed };
ChannelSet read_set(Bytes& data, const DtsXllFrame& frame, unsigned sample_rate, Carrier carrier);

// One set per HD extension layer, up to two per bed or UHD audio chunk.
// The return value is any remaining payload after the final coded segment.
Bytes decode_segments(Bytes data, const DtsXllFrame& frame, std::span<const ChannelSet> sets,
                      Carrier carrier);

} // namespace ooa::dts::xll
