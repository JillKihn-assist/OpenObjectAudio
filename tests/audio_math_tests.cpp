// SPDX-License-Identifier: Apache-2.0
#include "../src/audio_math.hpp"

#include <cmath>
#include <numbers>
#include <stdexcept>

int main() {
    constexpr std::uint8_t digits[]{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    const std::span<const std::uint8_t> data(digits);

    // Non-reflected CRC-16/UMTS and CRC-32/MPEG-2 check bytes in wire order.
    if (ooa::crc16_ansi(data) != 0xe8fe || ooa::crc32_ieee(data, UINT32_MAX) != 0xe7e67603)
        throw std::runtime_error("incorrect MSB-first CRC wire bytes");
    // The TrueHD index uses raw, zero-seeded CRC-32. Test every split since
    // source checksums can cover disjoint ranges read in multiple chunks.
    for (std::size_t i = 0; i <= data.size(); ++i) {
        const auto head = data.first(i), tail = data.subspan(i);
        if (ooa::crc32_ieee_le(tail, ooa::crc32_ieee_le(head)) != 0x2dfd2d88 ||
            ooa::crc32_ieee(tail, ooa::crc32_ieee(head)) != 0x7f89a189 ||
            ooa::crc16_ansi(tail, ooa::crc16_ansi(head)) != 0xe8fe)
            throw std::runtime_error("CRC mismatch after split input");
    }

    // Independently integrate exp(x cos(t))/pi over [0, pi] at the window betas.
    constexpr double pi = std::numbers::pi;
    for (double x : {0., 1., 10.06, 10.5, 4 * pi, 5 * pi, 6 * pi}) {
        double integral{};
        for (int i = 0; i < 128; ++i)
            integral += std::exp(x * std::cos(pi * (i + .5) / 128)) / 128;
        if (!(std::abs(ooa::bessel_i0(x) / integral - 1) < 1e-14))
            throw std::runtime_error("Kaiser window I0 differs from integral");
    }
}
