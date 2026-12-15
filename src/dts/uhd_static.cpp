// SPDX-License-Identifier: Apache-2.0
#include "uhd_static.hpp"

#include <array>
#include <cmath>
#include <string_view>

namespace ooa::dts {
namespace {

using namespace std::string_view_literals;

// ETSI TS 103 491 V1.2.1 §5.2.2.2. Presentation measurements have
// their own grid, spanning -40 to 0 dB in 1, 0.5 and 0.25 dB steps.
double loudness(unsigned code) {
    if (code <= 10) return code - 40.0;
    if (code <= 16) return -30 + 0.5 * (code - 10);
    if (code <= 40) return -27 + 0.25 * (code - 16);
    if (code <= 44) return -21 + 0.5 * (code - 40);
    return code - 63.0;
}

double attack(unsigned code) {
    if (code <= 40) return code / 5.0;
    if (code <= 52) return 8 + 0.5 * (code - 40);
    // §5.2.2.4 prints 9.0 at index 57 between 18 and 20, possibly a typo.
    if (code == 57) return 9.0;
    return code - 38.0;
}

double release(unsigned code) {
    if (code <= 20) return 5 * code;
    if (code <= 40) return 100 + 10 * (code - 20);
    if (code <= 58) return 300 + 25 * (code - 40);
    return 750 + 50 * (code - 58);
}

// §5.2.2.6. Quantize power to single precision before rounding to
// the seven published decimal places. The distinction matters at code 4.
double threshold(unsigned code) {
    double db;
    if (code <= 6) db = code / 2.0;
    else if (code <= 32) db = 3 + 0.25 * (code - 6);
    else if (code <= 53) db = 9.5 + 0.5 * (code - 32);
    else db = 20 + (code - 53);
    const auto power = static_cast<float>(std::pow(10.0, -db / 10));
    return std::round(power * 1e7) / 1e7;
}

// Table 7-15. Decode the mixed-radix word from the upward knee
// (least significant) to the downward null end (most significant).
std::array<double, 7> curve_parameters(unsigned word) {
    constexpr std::array bases{7u, 3u, 4u, 3u, 5u, 3u, 6u};
    std::array<unsigned, bases.size()> indices{};
    for (auto n = bases.size(); n--;) {
        indices[n] = word % bases[n];
        word /= bases[n];
    }
    if (word) throw "invalid_dts_uhd_drc_curve"sv;
    const auto [down, ratio1, ratio2, knee, up, ratio, up_knee] = indices;
    return {down < 2 ? 2.5 * down : 5.0 * (down - 1),
            ratio1 == 2 ? 20.0 : 2.0 * (ratio1 + 1),
            ratio2 == 3 ? 20.0 : 4.0 * ratio2,
            5.0 * knee,
            up ? -2.5 * (1u << (up - 1)) : 0.0,
            2.0 * (1u << ratio),
            -5.0 * (up_knee + 1)};
}

unsigned read(BitReader& bits, unsigned width) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw "short_dts_uhd_static_metadata"sv;
    return static_cast<unsigned>(value);
}

void read_parameters(BitReader& bits, DtsUhdStaticMetadata& out, bool first_only) {
    // Tables 7-8 and 7-9. Nominal packing implies presentation, dialogue,
    // then dialogue-free mix. Extended sets carry a five-bit asset index.
    const auto count = first_only ? 1u : out.measurement_count;
    out.measurements.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        const auto code = read(bits, 6);
        const auto asset = out.nominal ? i + 1 : read(bits, 5);
        out.measurements.push_back({code, asset, read(bits, out.nominal ? 2 : 4), loudness(code)});
    }
    if (first_only) return;
    if (!out.nominal) out.offline = read(bits, 1) != 0;

    // Curve and smoothing declarations are independent for each profile.
    for (auto& profile : out.profiles) {
        if (read(bits, 1)) {
            profile.curve_index = read(bits, 4);
            if (profile.curve_index == 15) {
                profile.curve_code = read(bits, 15);
                profile.curve_parameters = curve_parameters(profile.curve_code);
            }
        }
        if (read(bits, 1)) {
            auto& codes = profile.smoothing_codes.emplace();
            for (auto& code : codes) code = read(bits, 6);
            profile.smoothing_parameters = {attack(codes[0]), 10 * attack(codes[1]),
                                            release(codes[2]), 2 * release(codes[3]),
                                            1 / threshold(codes[4]), threshold(codes[5])};
        }
    }
}

} // namespace

void read_static_parameters(std::span<const std::uint8_t> bytes, DtsUhdStaticMetadata& out, bool first_only) {
    BitReader bits(bytes);
    out.nominal = read(bits, 1) != 0;
    out.measurement_count = out.nominal ? 1 + 2 * read(bits, 1) : 1 + read(bits, 4);
    read_parameters(bits, out, first_only);
}

DtsUhdStaticMetadata read_full_mix_parameters(BitReader& bits) {
    DtsUhdStaticMetadata out{.packet_count = 1, .packets_received = 1, .update = true, .complete = true,
                             .nominal = true, .measurement_count = 1};
    read_parameters(bits, out, false);
    return out;
}

} // namespace ooa::dts
