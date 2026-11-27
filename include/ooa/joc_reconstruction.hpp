// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ooa {

// TS 103 420 V1.2.1 §5.3 and §7.4: 1536 samples / 64 subbands = 24 QMF slots.
using JocQmfSlot = std::array<std::complex<double>, 64>;
enum class JocSlope { smooth, steep };

struct JocObjectMatrix {
    std::size_t band_count{};
    std::size_t quantization_steps{}; // 96 or 192; Table 51.
    std::size_t data_points{};        // One or two.
    JocSlope slope{};
    std::array<unsigned, 2> offsets{}; // Steep only, decoded joc_offset_ts (1..32).
    // §6.6.2 result, quantization indices in [0, quantization_steps).
    // Contiguous [data point][non-LFE channel][parameter band].
    std::span<const std::uint8_t> coefficients;
};

enum class JocReconstructionStatus {
    ok, invalid_state, invalid_matrix, invalid_buffers, unsupported_clip_gain
};

// Decoder-worker state for one continuous, fixed-topology sequence.
class JocReconstructor {
public:
    static constexpr std::size_t frame_slots = 24;

    // Each resolved row produces one complete object. Tables 47/48 order
    // input L, R, C, Ls, Rs, then Lb, Rb (7.X) or Tfl, Tfr (5.X + 2).
    // The caller routes the separate LFE bypass and resolves downmix configuration.
    // Copies and dequantizes all rows. Allocation may occur on the first frame.
    // The profile accepts a decoded clip_gain of 1.0.
    [[nodiscard]] JocReconstructionStatus begin_frame(std::size_t channels,
        std::span<const JocObjectMatrix> rows, double clip_gain);

    // Input is [chunk slot][channel], output is [chunk slot][object], each
    // slot ordered from QMF subband 0 to 63 (§6.4, §6.6). Input comprises whole
    // contiguous slots. Output needs capacity for all objects of those slots.
    // The written prefix must be disjoint from input. Failure consumes zero slots.
    [[nodiscard]] JocReconstructionStatus process(std::span<const JocQmfSlot> input,
        std::span<JocQmfSlot> output) noexcept;

    // Discard a partial frame and clear all per-subband history at a splice,
    // seek or topology change. Fresh instances start with the same zero history.
    void reset() noexcept;

private:
    using Matrix = std::array<std::array<double, 64>, 7>;
    struct Row {
        std::array<Matrix, 3> matrices{}; // Previous endpoint, then one or two new points.
        std::size_t data_points{};
        JocSlope slope{};
        std::array<unsigned, 2> offsets{};
    };
    std::vector<Row> rows_;
    std::size_t channels_{};
    std::size_t next_slot_{frame_slots};
};

} // namespace ooa
