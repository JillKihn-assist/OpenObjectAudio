// SPDX-License-Identifier: Apache-2.0
#include "ooa/joc_reconstruction.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa;
using Status = JocReconstructionStatus;
using Complex = std::complex<double>;
constexpr double coarse = 205.0 / 1024.0;
constexpr double fine = 205.0 / 2048.0;
constexpr std::size_t slots = 24;
std::size_t comparisons{};
double max_error{};

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void near(Complex actual, Complex expected, const char* message) {
    ++comparisons;
    const double error = std::abs(actual - expected);
    max_error = std::max(max_error, error);
    require(error <= 1e-12 * std::max(1.0, std::abs(expected)), message);
}

void matrix_and_row_order() {
    constexpr std::size_t channels = 7;
    std::array<std::uint8_t, channels> solo{96, 96, 96, 96, 96, 96, 99};
    std::array<std::uint8_t, channels> mix{46, 48, 53, 48, 48, 47, 48};
    std::array rows{
        JocObjectMatrix{1, 192, 1, JocSlope::smooth, {}, solo},
        JocObjectMatrix{1, 96, 1, JocSlope::smooth, {}, mix}
    };
    std::vector<JocQmfSlot> input(slots * channels);
    for (std::size_t t = 0; t < slots; ++t) {
        for (std::size_t ch = 0; ch < channels; ++ch) {
            for (std::size_t sb = 0; sb < 64; ++sb) {
                input[t * channels + ch][sb] = {
                    static_cast<double>(ch + sb),
                    static_cast<double>((ch + 1) * (t + 1))
                };
            }
        }
    }
    auto reconstruct = [&](bool reverse) {
        JocReconstructor decoder;
        if (reverse) std::swap(rows[0], rows[1]);
        require(decoder.begin_frame(channels, rows, 1.0) == Status::ok, "begin matrix frame");
        std::vector<JocQmfSlot> output(slots * rows.size());
        for (auto& plane : output) plane.fill({100, -200});
        require(decoder.process(input, output) == Status::ok, "process matrix frame");
        return output;
    };
    const auto normal = reconstruct(false);
    const auto swapped = reconstruct(true);
    for (std::size_t t = 0; t < slots; ++t) {
        for (std::size_t sb = 0; sb < 64; ++sb) {
            const double fraction = static_cast<double>(t + 1) / slots;
            const Complex solo_expected = 3.0 * fine * input[t * channels + 6][sb] * fraction;
            const Complex mix_expected = coarse * (-2.0 * input[t * channels][sb] +
                5.0 * input[t * channels + 2][sb] - input[t * channels + 5][sb]) * fraction;
            near(normal[t * 2][sb], solo_expected, "single channel index and time");
            near(normal[t * 2 + 1][sb], mix_expected, "signed object mix overwrites destination");
            near(swapped[t * 2][sb], mix_expected, "swapped mix index");
            near(swapped[t * 2 + 1][sb], solo_expected, "swapped solo index");
        }
    }
}

void parameter_bands() {
    // Widths independently read down each Table 54 column, in QMF subbands.
    const std::array<std::vector<unsigned>, 8> widths{{
        {64}, {3, 11, 50}, {1, 2, 6, 14, 41}, {1, 1, 2, 4, 6, 9, 41},
        {1, 1, 1, 2, 2, 2, 5, 9, 41}, {1, 1, 1, 1, 2, 2, 3, 3, 4, 5, 12, 29},
        {1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 3, 4, 5, 12, 29},
        {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 4, 5, 6, 7, 16}
    }};
    constexpr std::size_t channels = 5;
    std::array<JocObjectMatrix, 8> rows;
    std::array<std::vector<std::uint8_t>, 8> storage;
    for (std::size_t obj = 0; obj < rows.size(); ++obj) {
        const auto bands = widths[obj].size();
        storage[obj].assign(channels * bands, 48);
        for (std::size_t pb = 0; pb < bands; ++pb) {
            storage[obj][3 * bands + pb] = static_cast<std::uint8_t>(49 + pb);
        }
        rows[obj] = {bands, 96, 1, JocSlope::steep, {1, 0}, storage[obj]};
    }
    JocReconstructor decoder;
    require(decoder.begin_frame(channels, rows, 1.0) == Status::ok, "begin multi-resolution frame");
    for (auto& row : storage) std::vector<std::uint8_t>{}.swap(row);
    std::vector<JocQmfSlot> input(slots * channels);
    for (std::size_t t = 0; t < slots; ++t) input[t * channels + 3].fill({2, -3});
    std::vector<JocQmfSlot> output(slots * rows.size());
    require(decoder.process(input, output) == Status::ok, "process multi-resolution frame");
    for (std::size_t obj = 0; obj < rows.size(); ++obj) {
        std::size_t sb = 0;
        for (std::size_t band = 0; band < widths[obj].size(); ++band) {
            const auto value = Complex{2, -3} * (static_cast<double>(band + 1) * coarse);
            for (unsigned k = 0; k < widths[obj][band]; ++k, ++sb) {
                near(output[obj][sb], {}, "steep retains zero at slot zero");
                near(output[rows.size() + obj][sb], value, "parameter group at first active slot");
            }
        }
        require(sb == 64, "reference group widths cover one slot");
    }
}

void temporal_history_and_chunks() {
    constexpr std::size_t channels = 5;
    constexpr std::size_t objects = 6;
    // Only channel 3 contributes. The first frame transmits three bands in
    // each data point. The next frame transmits one band per point.
    std::array<std::uint8_t, 2 * channels * 3> frame1;
    frame1.fill(48);
    constexpr std::array<int, 3> first{6, 1, -2}, last{-7, 2, 5};
    for (std::size_t b = 0; b < 3; ++b) {
        frame1[3 * 3 + b] = static_cast<std::uint8_t>(48 + first[b]);
        frame1[(channels + 3) * 3 + b] = static_cast<std::uint8_t>(48 + last[b]);
    }
    const std::span<const std::uint8_t> two_points(frame1);
    std::array<JocObjectMatrix, objects> rows{{
        {3, 96, 2, JocSlope::smooth, {}, two_points},
        {3, 96, 2, JocSlope::steep, {3, 13}, two_points},
        {3, 96, 2, JocSlope::steep, {24, 32}, two_points},
        {3, 96, 2, JocSlope::steep, {9, 4}, two_points},
        {3, 96, 2, JocSlope::steep, {7, 7}, two_points},
        {3, 96, 1, JocSlope::steep, {32, 0}, two_points.first(channels * 3)}
    }};
    std::array<std::uint8_t, channels * 2> frame2;
    frame2.fill(96);
    frame2[3] = 116;
    frame2[channels + 3] = 86;

    JocReconstructor whole, split;
    std::vector<JocQmfSlot> input(slots * channels);
    for (std::size_t t = 0; t < slots; ++t) input[t * channels + 3].fill({1, -2});
    auto render = [&](const auto& parameters) {
        require(whole.begin_frame(channels, parameters, 1.0) == Status::ok, "continuous frame");
        require(split.begin_frame(channels, parameters, 1.0) == Status::ok, "chunked frame");
        std::vector<JocQmfSlot> a(slots * objects), b(a.size());
        require(whole.process(input, a) == Status::ok, "whole frame");
        std::size_t offset{};
        for (const std::size_t length : {1, 7, 5, 10, 1}) {
            const auto x = std::span(input).subspan(offset * channels, length * channels);
            auto z = std::span(b).subspan(offset * objects, length * objects);
            require(split.process(x, z) == Status::ok, "frame chunk");
            offset += length;
        }
        require(std::memcmp(a.data(), b.data(), a.size() * sizeof(JocQmfSlot)) == 0,
                "bit-identical chunk output across frames");
        return a;
    };
    const auto a = render(rows);
    std::array<JocObjectMatrix, objects> next;
    next.fill({1, 192, 2, JocSlope::smooth, {}, frame2});
    auto incomplete = next;
    incomplete.back().coefficients = {};
    require(whole.begin_frame(channels, incomplete, 1.0) == Status::invalid_matrix,
            "rejected next frame retains prior endpoints for retry");
    const auto b = render(next);
    for (std::size_t ts = 0; ts < slots; ++ts) {
        const int t = static_cast<int>(ts);
        for (std::size_t sb = 0; sb < 64; ++sb) {
            const std::size_t band = sb < 3 ? 0 : (sb < 14 ? 1 : 2);
            const double p = first[band], q = last[band];
            // Independent piecewise weighted endpoint sums in coarse steps.
            const double smooth = t < 12 ? (t + 1) * p / 12 :
                ((23 - t) * p + (t - 11) * q) / 12;
            const std::array<double, objects> expected{
                smooth, t < 3 ? 0 : (t < 13 ? p : q), 0,
                t < 9 ? 0 : q, t < 7 ? 0 : q, 0
            };
            for (std::size_t obj = 0; obj < objects; ++obj) {
                near(a[ts * objects + obj][sb], Complex{1, -2} * (expected[obj] * coarse),
                     "smooth and transmitted steep offsets");
                const double history = obj == 5 ? p : q;
                const double w = t < 12 ? ((11 - t) * history + (t + 1) * 10) / 12 :
                    ((23 - t) * 10 + (t - 11) * -5) / 12.0;
                near(b[ts * objects + obj][sb], Complex{1, -2} * (w * coarse),
                     "last transmitted point retained per subband across band and quantizer change");
            }
        }
    }
    whole.reset();
    split.reset();
    require(render(rows) == a, "reset restores fresh decoder history");
}

void shape_state_and_impulse() {
    constexpr std::size_t channels = 7, objects = 16;
    std::array<std::uint8_t, channels> zero{}, impulse{};
    zero.fill(96);
    impulse.fill(96);
    impulse[6] = 0; // Fine minimum. Every other coefficient is zero after dequantization.
    std::array<JocObjectMatrix, objects> rows;
    rows.fill({1, 192, 1, JocSlope::smooth, {}, zero});
    rows[14].coefficients = impulse;
    std::vector<JocQmfSlot> x(slots * channels), z(slots * objects + 1);
    x[channels * 19 + 6][57] = {2, 5};
    z.back().fill({100, 200});
    JocReconstructor decoder;
    require(decoder.process(x, z) == Status::invalid_state, "unopened frame");
    require(decoder.begin_frame(6, rows, 1.0) == Status::invalid_matrix, "LFE input excluded");
    require(decoder.begin_frame(channels, rows, 1.5) == Status::unsupported_clip_gain,
            "non-unity decoded clip gain reported");
    require(decoder.begin_frame(channels, {}, 1.0) == Status::invalid_matrix, "object count");
    for (unsigned trial = 0; trial < 8; ++trial) {
        auto invalid = rows;
        auto& row = invalid.back();
        std::array<std::uint8_t, channels> bad_q = zero;
        switch (trial) {
            case 0: row.band_count = 2; break;
            case 1: row.quantization_steps = 128; break;
            case 2: row.data_points = 0; break;
            case 3: row.slope = JocSlope::steep; row.offsets[0] = 0; break;
            case 4: row.slope = JocSlope::steep; row.offsets[0] = 33; break;
            case 5: row.coefficients = std::span(zero).first(channels - 1); break;
            case 6: bad_q[4] = 192; row.coefficients = bad_q; break;
            case 7: row.slope = static_cast<JocSlope>(100); break;
        }
        require(decoder.begin_frame(channels, invalid, 1.0) == Status::invalid_matrix,
                "malformed coefficient row");
    }
    require(decoder.begin_frame(channels, rows, 1.0) == Status::ok, "maximum topology");
    require(decoder.begin_frame(channels, rows, 1.0) == Status::invalid_state, "unfinished frame");
    require(decoder.process({}, {}) == Status::ok, "empty chunk");
    require(decoder.process(std::span(x).first(channels - 1), z) == Status::invalid_buffers,
            "incomplete input slot");
    require(decoder.process(x, std::span(z).first(slots * objects - 1)) == Status::invalid_buffers,
            "short destination");
    require(decoder.process(std::span(x).first(channels), std::span(x).subspan(2, objects)) ==
            Status::invalid_buffers, "overlap with written output prefix");
    require(decoder.process(std::span(x).first(channels), std::span(z).first(objects)) ==
            Status::ok, "one slot after rejected chunks");
    require(decoder.process(x, z) == Status::invalid_buffers, "frame overrun");
    require(decoder.process(std::span(x).subspan(channels), std::span(z).subspan(objects)) ==
            Status::ok, "remaining slots after rejection");
    require(z.back()[0] == Complex(100, 200), "oversized output suffix preserved");
    for (std::size_t t = 0; t < slots; ++t) {
        for (std::size_t obj = 0; obj < objects; ++obj) {
            for (std::size_t sb = 0; sb < 64; ++sb) {
                const bool hit = t == 19 && obj == 14 && sb == 57;
                near(z[t * objects + obj][sb], hit ? Complex{2, 5} * (-80 * fine) : Complex{},
                     "isolated complex impulse at one object time and frequency");
            }
        }
    }
    auto smaller = std::span(rows).first(1);
    require(decoder.begin_frame(channels, smaller, 1.0) == Status::invalid_state,
            "reset required for topology change");
    require(decoder.begin_frame(channels, rows, 1.0) == Status::ok, "original topology preserved");
    decoder.reset(); // Abort the open frame.
    require(decoder.begin_frame(channels, smaller, 1.0) == Status::ok, "new topology after reset");
}
} // namespace

int main() {
    try {
        matrix_and_row_order();
        parameter_bands();
        temporal_history_and_chunks();
        shape_state_and_impulse();
        std::cout << "JOC reconstruction: " << comparisons
                  << " complex comparisons, max absolute error " << max_error << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
