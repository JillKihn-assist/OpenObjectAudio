// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <array>
#include <bit>
#include <cmath>
#include <numbers>
#include <span>
#include <string_view>

namespace ooa::mpegh {

// Single-layer first-order ambient HOA. Four fixed transport slots carry
// virtual loudspeaker signals. The reconstructed components are ACN/N3D.
class HoaAmbience {
public:
    static constexpr unsigned channels = 4;

    // Both readers are bounded by the corresponding extension's byte count.
    [[nodiscard]] unsigned default_bytes() const noexcept { return default_bytes_; }
    [[nodiscard]] std::string_view configure(BitReader bits, unsigned profile_level, unsigned default_bytes) try {
        // ISO/IEC 23008-3:2019/Amd.1, Table 188. For this order the
        // escapedValue fields end after their first three bits.
        if (read(bits, 3) != 1) return "unsupported MPEG-H HOA order";
        if (read(bits, 1) || read(bits, 1)) return "unsupported MPEG-H screen-relative or near-field HOA";
        if (read(bits, 3) != 2 || !read(bits, 1)) return "unsupported MPEG-H HOA ambient order or layers";
        read(bits, 4); // Spatial interpolation time and method apply to predominant signals.
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA vector length";
        const auto maximum = read(bits, 3);
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA frame length";
        read(bits, 2); // NumVVecVqElementsBits, ceil(log2(ceil(log2(4 + 1)))) bits.
        if (read(bits, 1)) return "unsupported MPEG-H HOA phase decorrelation";
        // ISO/IEC 23008-9:2023 §5.34.2.16. No directions use scale factors here.
        const auto prediction = read(bits, 2);
        if ((profile_level == 11 && prediction > 1) || (profile_level == 12 && prediction > 2))
            return "invalid MPEG-H HOA prediction count for level";
        read(bits, 4);
        if (read(bits, 2) || read(bits, 2)) return "unsupported MPEG-H HOA subbands";
        padding(bits);
        default_bytes_ = default_bytes;
        max_exp_ = static_cast<int>(maximum);
        exp_bits_ = std::bit_width(maximum + bias);
        reset();
        return {};
    } catch (std::string_view message) {
        return message;
    }

    // Called after the core syntax and the outer AU padding have passed.
    // The first AU after entry/reset is independent, as enforced by FdDecoder.
    void decode(BitReader bits, bool independent) {
        using namespace std::string_view_literals;
        const bool absolute = read(bits, 1);
        if (independent && !absolute) throw "invalid differential MPEG-H HOA entry"sv;
        auto next = gains_;
        for (auto& gain : next) {
            const int previous = absolute ? static_cast<int>(read(bits, exp_bits_)) - bias : gain.last;
            int zeros = 0;
            while (!read(bits, 1)) {
                if (++zeros > 7) throw "unsupported MPEG-H HOA gain change"sv;
            }
            // Unary 1, 01, 001, 0001, ... represent 0, -1, +1, +2, ...
            const int delta = zeros == 0 ? 0 : zeros == 1 ? -1 : zeros - 1;
            const int last = previous - delta;
            if (previous > max_exp_ || last > max_exp_ || last < -bias)
                throw "unsupported MPEG-H HOA gain range"sv;
            const bool immediate = read(bits, 1);
            gain = {immediate ? last : previous, last};
        }
        padding(bits);
        gains_ = next;
    }

    // In-place on one complete 1024-sample interleaved AU, before truncation.
    void synthesize(std::span<float> interleaved) const noexcept {
        constexpr double a = std::numbers::sqrt2;
        constexpr double b = std::numbers::sqrt3;
        for (unsigned i = 0; i < 1024; ++i) {
            auto* out = interleaved.data() + channels * i;
            const double window = 0.75 + 0.25 * std::cos(std::numbers::pi * i / 1023.);
            std::array<double, channels> input;
            for (unsigned ch = 0; ch < channels; ++ch) {
                const auto& g = gains_[ch];
                double value = std::ldexp(static_cast<double>(out[ch]), -g.first);
                if (g.last != g.first) value *= std::pow(window, g.last - g.first);
                input[ch] = value;
            }
            // Tetrahedron: zenith, then sin(elevation)=-1/3 at azimuths
            // 0, +120, -120 degrees. N3D basis [1, sqrt(3) * (y,z,x)].
            const auto [top, front, left, right] = input;
            const auto lower = front + left + right;
            out[0] = static_cast<float>(top + lower);
            out[1] = static_cast<float>(a * (left - right));
            out[2] = static_cast<float>(b * top - lower / b);
            out[3] = static_cast<float>(a / b * (2. * front - left - right));
        }
    }

    void reset() noexcept { gains_ = {}; }

private:
    // Minimum gain exponent is -ceil(log2(1.5 * NumOfHoaCoeffs)).
    static constexpr int bias = 3;
    struct Gain { int first, last; };
    std::array<Gain, channels> gains_{};
    unsigned default_bytes_{}, exp_bits_{};
    int max_exp_{};

    static unsigned read(BitReader& bits, unsigned width) {
        using namespace std::string_view_literals;
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated MPEG-H HOA metadata"sv;
        return static_cast<unsigned>(value);
    }

    static void padding(BitReader& bits) {
        using namespace std::string_view_literals;
        if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
            throw "invalid MPEG-H HOA metadata padding"sv;
    }
};

} // namespace ooa::mpegh
