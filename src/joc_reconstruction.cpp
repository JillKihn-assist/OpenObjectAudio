// SPDX-License-Identifier: Apache-2.0
#include "ooa/joc_reconstruction.hpp"

#include <algorithm>
#include <cmath>
#include <functional>

namespace ooa {
namespace {

// Start subband of each parameter band, TS 103 420 V1.2.1 §6.5, Table 54.
std::span<const int> band_starts(std::size_t count) {
    static constexpr int one[]{0};
    static constexpr int three[]{0, 3, 14};
    static constexpr int five[]{0, 1, 3, 9, 23};
    static constexpr int seven[]{0, 1, 2, 4, 8, 14, 23};
    static constexpr int nine[]{0, 1, 2, 3, 5, 7, 9, 14, 23};
    static constexpr int twelve[]{0, 1, 2, 3, 4, 6, 8, 11, 14, 18, 23, 35};
    static constexpr int fifteen[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 14, 18, 23, 35};
    static constexpr int twenty_three[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
                                       14, 16, 18, 20, 23, 26, 30, 35, 41, 48};
    switch (count) {
        case 1: return one;
        case 3: return three;
        case 5: return five;
        case 7: return seven;
        case 9: return nine;
        case 12: return twelve;
        case 15: return fifteen;
        case 23: return twenty_three;
        default: return {};
    }
}

bool valid_row(const JocObjectMatrix& row, std::size_t channels) {
    if (band_starts(row.band_count).empty() ||
        (row.quantization_steps != 96 && row.quantization_steps != 192) ||
        (row.data_points != 1 && row.data_points != 2) ||
        row.coefficients.size() != row.data_points * channels * row.band_count)
        return false;

    switch (row.slope) {
        case JocSlope::smooth: break;
        case JocSlope::steep:
            for (std::size_t dp = 0; dp < row.data_points; ++dp) {
                if (row.offsets[dp] < 1 || row.offsets[dp] > 32) return false;
            }
            break;
        default: return false;
    }
    return std::ranges::all_of(row.coefficients, [&](auto q) { return q < row.quantization_steps; });
}

struct Interpolation {
    std::size_t from;
    std::size_t to;
    double fraction;
};

Interpolation interpolation(JocSlope slope, std::size_t points,
                            const std::array<unsigned, 2>& offsets, std::size_t ts) noexcept {
    if (slope == JocSlope::steep) {
        // §6.6.5 tests offset[0] before offset[1]. Decoded offsets can reach 32.
        std::size_t point = 0;
        if (ts >= offsets[0]) point = points == 2 && ts >= offsets[1] ? 2 : 1;
        return {point, point, 0.0};
    }
    const std::size_t duration = JocReconstructor::frame_slots / points;
    const std::size_t segment = ts / duration;
    return {segment, segment + 1, static_cast<double>(ts % duration + 1) / duration};
}
} // namespace

JocReconstructionStatus JocReconstructor::begin_frame(std::size_t channels,
        std::span<const JocObjectMatrix> rows, double clip_gain) {
    using Status = JocReconstructionStatus;
    if (next_slot_ != frame_slots) return Status::invalid_state;
    if (clip_gain != 1.0) return Status::unsupported_clip_gain;
    if ((channels != 5 && channels != 7) || rows.empty() || rows.size() > 16)
        return Status::invalid_matrix;
    if (!rows_.empty() && (channels != channels_ || rows.size() != rows_.size()))
        return Status::invalid_state;
    for (const auto& row : rows) {
        if (!valid_row(row, channels)) return Status::invalid_matrix;
    }

    rows_.resize(rows.size());
    for (std::size_t obj = 0; obj < rows.size(); ++obj) {
        auto& state = rows_[obj];
        if (state.data_points > 0) state.matrices[0] = state.matrices[state.data_points];
        const auto& row = rows[obj];
        const auto starts = band_starts(row.band_count);
        const int midpoint = static_cast<int>(row.quantization_steps / 2);
        // §6.6.4: 820/4096 for 96 steps, half this step size for 192.
        const double scale = row.quantization_steps == 96 ? 820.0 / 4096 : 820.0 / 8192;
        for (std::size_t dp = 0; dp < row.data_points; ++dp) {
            for (std::size_t ch = 0; ch < channels; ++ch) {
                const auto q = row.coefficients.subspan((dp * channels + ch) * row.band_count,
                                                         row.band_count);
                auto& weights = state.matrices[dp + 1][ch];
                for (std::size_t pb = 0; pb < starts.size(); ++pb) {
                    const int end = pb + 1 < starts.size() ? starts[pb + 1] : 64;
                    const double weight = (q[pb] - midpoint) * scale;
                    std::fill(weights.begin() + starts[pb], weights.begin() + end, weight);
                }
            }
        }
        state.data_points = row.data_points;
        state.slope = row.slope;
        state.offsets = row.offsets;
    }

    channels_ = channels;
    next_slot_ = 0;
    return Status::ok;
}

JocReconstructionStatus JocReconstructor::process(std::span<const JocQmfSlot> input,
                                                  std::span<JocQmfSlot> output) noexcept {
    using Status = JocReconstructionStatus;
    if (rows_.empty() || next_slot_ == frame_slots) return Status::invalid_state;
    const std::size_t slots = input.size() / channels_;
    if (input.size() % channels_ || slots > frame_slots - next_slot_ ||
        output.size() < slots * rows_.size()) return Status::invalid_buffers;
    if (slots == 0) return Status::ok;
    const std::less<const JocQmfSlot*> before;
    if (before(input.data(), output.data() + slots * rows_.size()) &&
        before(output.data(), input.data() + input.size())) return Status::invalid_buffers;

    for (std::size_t t = 0; t < slots; ++t) {
        for (std::size_t obj = 0; obj < rows_.size(); ++obj) {
            const auto& row = rows_[obj];
            const auto blend = interpolation(row.slope, row.data_points, row.offsets, next_slot_ + t);
            auto& z = output[t * rows_.size() + obj];
            z.fill({});
            for (std::size_t ch = 0; ch < channels_; ++ch) {
                const auto& x = input[t * channels_ + ch];
                const auto& a = row.matrices[blend.from][ch];
                const auto& b = row.matrices[blend.to][ch];
                for (std::size_t sb = 0; sb < z.size(); ++sb) {
                    z[sb] += x[sb] * std::lerp(a[sb], b[sb], blend.fraction);
                }
            }
        }
    }
    next_slot_ += slots;
    return Status::ok;
}

void JocReconstructor::reset() noexcept {
    rows_.clear();
    channels_ = 0;
    next_slot_ = frame_slots;
}

} // namespace ooa
