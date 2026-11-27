// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/joc_reconstruction.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ooa {

using JocHuffmanNode = std::array<int, 2>;
using JocHuffmanTree = std::span<const JocHuffmanNode>;

// TS 103 420 V1.2.1 Annex A.1, Tables A.1 through A.6 in order.
struct JocCodebooks {
    JocHuffmanTree coarse_matrix, fine_matrix;
    JocHuffmanTree coarse_vector, fine_vector;
    JocHuffmanTree five_channels, seven_channels;
};

struct JocDecodedObject {
    // §6.3.3.4 signals whether this slot has transmitted parameters.
    bool side_info_present{};
    bool sparse{}; // Coded mode when side_info_present.
    std::size_t band_count{}, quantization_steps{}, data_points{};
    JocSlope slope{};
    std::array<unsigned, 2> offsets{};
    std::vector<std::uint8_t> coefficients; // [point][channel][band].

    // A transmitted row borrows this object's coefficient storage. A missing
    // row retains its slot and returns nullopt.
    [[nodiscard]] std::optional<JocObjectMatrix> matrix() const noexcept;
};

struct JocDecodedFrame {
    unsigned downmix_config{}, channels{}, sequence_count{};
    unsigned clip_gain_x{}, clip_gain_y{}, padding_bits{};
    double clip_gain{};
    // A sequence or topology boundary requires resetting matrix interpolation.
    // A consumer that skips frames also manages its own interpolation continuity.
    bool reset_history{};
    std::vector<JocDecodedObject> objects;
};

enum class JocDecodeError {
    none, invalid_range, truncated, reserved_downmix, invalid_object_count,
    unsupported_extension, invalid_channel_index, invalid_padding
};

struct JocDecodeResult {
    JocDecodeError error{};
    std::size_t consumed_bits{}; // Entire EMDF payload on success, zero on failure.
    // Span-relative first invalid field or first missing bit on failure.
    std::size_t error_bit{};
    JocDecodedFrame frame;
};

// Decoder-worker state. create() validates and copies the caller's codebooks.
// decode() consumes exactly one byte-sized payload at any bit offset.
// Malformed payloads preserve the last successfully decoded sequence state.
class JocDecoder {
public:
    [[nodiscard]] static std::optional<JocDecoder> create(JocCodebooks books);
    [[nodiscard]] JocDecodeResult decode(BitRange payload);
    // Mark the next frame as a new sequence after a seek or discontinuity.
    void reset() noexcept;

private:
    using Trees = std::array<std::vector<JocHuffmanNode>, 6>;
    JocDecoder() = default;
    Trees trees_;
    std::optional<unsigned> last_sequence_;
    unsigned last_downmix_{};
    unsigned last_object_count_{};
};

} // namespace ooa
