// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>

namespace ooa {

// I0(x) = sum (x/2)^(2k) / (k!)^2. Kaiser and KBD windows use |x| <= 6 pi.
inline double bessel_i0(double x) noexcept {
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 100 && term > 1e-18 * sum; ++k) {
        const double t = x / (2.0 * k);
        term *= t * t;
        sum += term;
    }
    return sum;
}

// Rising half of a Kaiser-Bessel derived window. The common I0(pi * alpha)
// divisor cancels. The final endpoint I0(0) = 1 only enters the denominator.
template<std::size_t length, unsigned alpha>
inline const std::array<double, length>& kbd_rise() noexcept {
    static const auto window = [] {
        std::array<double, length> rise;
        constexpr double beta = std::numbers::pi * alpha;
        double sum = 0;
        for (std::size_t i = 0; i < length; ++i) {
            const double x = 2. * static_cast<double>(i) / length - 1;
            sum += bessel_i0(beta * std::sqrt(1 - x * x));
            rise[i] = sum;
        }
        for (auto& weight : rise) weight = std::sqrt(weight / (sum + 1));
        return rise;
    }();
    return window;
}

namespace detail {

// Store the first transmitted byte in the low octet for both bit orders.
// A partial result is the seed for the next span. No final XOR.
template<class T, T polynomial, bool reflected = false>
inline T audio_crc(std::span<const std::uint8_t> bytes, T seed) noexcept {
    static constexpr auto table = [] {
        std::array<T, 256> values{};
        constexpr unsigned bits = 8 * sizeof(T);
        for (std::uint32_t i = 0; i < values.size(); ++i) {
            std::uint32_t r = reflected ? i : i << (bits - 8);
            for (int n = 0; n < 8; ++n) {
                if constexpr (reflected)
                    r = (r >> 1) ^ ((r & 1) ? polynomial : 0u);
                else
                    r = (r << 1) ^ ((r & (1u << (bits - 1))) ? polynomial : 0u);
            }
            if constexpr (reflected) {
                values[i] = static_cast<T>(r);
            } else {
                std::uint32_t reversed{};
                for (unsigned k = 0; k < bits; k += 8)
                    reversed = (reversed << 8) | ((r >> k) & 255);
                values[i] = static_cast<T>(reversed);
            }
        }
        return values;
    }();
    for (const auto byte : bytes)
        seed = static_cast<T>((seed >> 8) ^ table[(seed ^ byte) & 255]);
    return seed;
}

} // namespace detail

inline std::uint16_t crc16_ansi(std::span<const std::uint8_t> bytes, std::uint16_t seed = 0) noexcept {
    return detail::audio_crc<std::uint16_t, 0x8005>(bytes, seed);
}

inline std::uint32_t crc32_ieee(std::span<const std::uint8_t> bytes, std::uint32_t seed = 0) noexcept {
    return detail::audio_crc<std::uint32_t, 0x04c11db7>(bytes, seed);
}

inline std::uint32_t crc32_ieee_le(std::span<const std::uint8_t> bytes, std::uint32_t seed = 0) noexcept {
    return detail::audio_crc<std::uint32_t, 0xedb88320, true>(bytes, seed);
}

} // namespace ooa
