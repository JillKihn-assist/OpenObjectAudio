// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "windows.hpp"

#include <ooa/bit_reader.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>
#include <string_view>

namespace ooa::aac {

// ISO/IEC 23003-3 §7.8, ISO/IEC 14496-3 §4.6.9. Each filter covers a
// descending range of scale-factor bands in a single transform.
class Tns {
    struct Filter {
        unsigned base, bottom, top, order;
        bool reverse;
        std::array<double, 15> reflection;
    };
    std::array<Filter, 8> filters{}; // Up to three per long AU, or one per short transform.
    unsigned count{};

public:
    enum class Profile { aac_lc, mpegh };

    template<class Read>
    void parse(BitReader& bits, Read read, bool shorts, unsigned total_bands, Profile profile) {
        const unsigned length = shorts ? short_bins : long_bins;
        const unsigned order_bits = shorts ? 3 : profile == Profile::aac_lc ? 5 : 4;
        for (unsigned base = 0; base < long_bins; base += length) {
            const auto number = read(bits, shorts ? 1 : 2);
            if (!number) continue;
            const unsigned resolution = 3 + read(bits, 1);
            unsigned top = total_bands;
            for (unsigned i = 0; i < number; ++i) {
                auto& f = filters[count++];
                f.base = base;
                f.top = top;
                const auto bands = read(bits, shorts ? 4 : 6);
                if (profile == Profile::aac_lc && bands > top)
                    throw std::string_view{"invalid AAC-LC TNS filter length"};
                top -= std::min(top, bands);
                f.bottom = top;
                f.order = read(bits, order_bits);
                if (profile == Profile::aac_lc && f.order > 12)
                    throw std::string_view{"invalid AAC-LC TNS filter order"};
                if (!f.order) continue;
                f.reverse = read(bits, 1);
                // Compression shortens the transmitted signed integer.
                // The inverse quantizer uses the original resolution.
                const unsigned width = resolution - read(bits, 1);
                for (unsigned j = 0; j < f.order; ++j) {
                    int q = static_cast<int>(read(bits, width));
                    if (q >= (1 << (width - 1))) q -= 1 << width;
                    const int divisor = (1 << resolution) + (q < 0 ? 1 : -1);
                    f.reflection[j] = std::sin(std::numbers::pi * q / divisor);
                }
            }
        }
    }

    void apply(std::span<const std::uint16_t> offsets, unsigned limit, Spectrum& spectrum) const {
        for (unsigned i = 0; i < count; ++i) {
            const auto& f = filters[i];
            if (!f.order) continue;
            const unsigned first = f.base + offsets[std::min(f.bottom, limit)];
            const unsigned end = f.base + offsets[std::min(f.top, limit)];
            // All-pole synthesis lattice. Retain the backward errors across
            // bins of this filter only, avoiding a high-order LPC expansion.
            std::array<double, 16> delay{};
            for (unsigned k = first; k < end; ++k) {
                auto& sample = spectrum[f.reverse ? end - 1 - (k - first) : k];
                for (unsigned j = f.order; j > 0; --j) {
                    const double r = f.reflection[j - 1];
                    sample -= r * delay[j - 1];
                    delay[j] = delay[j - 1] + r * sample;
                }
                delay[0] = sample;
            }
        }
    }
};

} // namespace ooa::aac
