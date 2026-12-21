// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../hoa_basis.hpp"
#include <ooa/bit_reader.hpp>

#include <array>
#include <bit>
#include <cmath>
#include <numbers>
#include <numeric>
#include <span>
#include <string_view>

namespace ooa::mpegh {

// Single-layer ambient HOA. All (order+1)^2 transport slots carry fixed
// virtual loudspeaker signals. The reconstructed components are ACN/N3D.
class HoaAmbience {
public:
    [[nodiscard]] unsigned order() const noexcept { return order_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }

    // Both readers are bounded by the corresponding extension's byte count.
    [[nodiscard]] unsigned default_bytes() const noexcept { return default_bytes_; }
    [[nodiscard]] std::string_view configure(BitReader bits, unsigned profile_level, unsigned default_bytes) try {
        // ISO/IEC 23008-3:2019/Amd.1, Table 188. For orders 1–3 both
        // escapedValue fields end after their first three bits.
        const auto order = read(bits, 3);
        if (order < 1 || order > 3) return "unsupported MPEG-H HOA order";
        const auto count = (order + 1) * (order + 1);
        if (read(bits, 1) || read(bits, 1)) return "unsupported MPEG-H screen-relative or near-field HOA";
        if (read(bits, 3) != order + 1 || !read(bits, 1)) return "unsupported MPEG-H HOA ambient order or layers";
        read(bits, 4); // Spatial interpolation time and method apply to predominant signals.
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA vector length";
        const auto maximum = read(bits, 3);
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA frame length";
        read(bits, ceil_log2(ceil_log2(count + 1))); // NumVVecVqElementsBits
        if (order == 1 && read(bits, 1)) return "unsupported MPEG-H HOA phase decorrelation";
        // ISO/IEC 23008-9:2023 §5.34.2.16. No directions use scale factors here.
        const auto prediction = read(bits, 2);
        if ((profile_level == 11 && prediction > 1) || (profile_level == 12 && prediction > 2))
            return "invalid MPEG-H HOA prediction count for level";
        read(bits, 4);
        if (read(bits, 2) || read(bits, 2)) return "unsupported MPEG-H HOA subbands";
        padding(bits);
        order_ = order;
        channels_ = count;
        matrix_ = projection(order);
        default_bytes_ = default_bytes;
        max_exp_ = static_cast<int>(maximum);
        // The minimum exponent is -ceil(log2(1.5 * count)).
        const auto bias = ceil_log2((3 * count + 1) / 2);
        bias_ = static_cast<int>(bias);
        exp_bits_ = ceil_log2(maximum + bias + 1);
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
        for (auto& gain : std::span(next).first(channels_)) {
            const int previous = absolute ? static_cast<int>(read(bits, exp_bits_)) - bias_ : gain.last;
            int zeros = 0;
            while (!read(bits, 1)) {
                if (++zeros > 7) throw "unsupported MPEG-H HOA gain change"sv;
            }
            // Unary 1, 01, 001, 0001, ... represent 0, -1, +1, +2, ...
            const int delta = zeros == 0 ? 0 : zeros == 1 ? -1 : zeros - 1;
            const int last = previous - delta;
            if (previous > max_exp_ || last > max_exp_ || last < -bias_)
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
            auto* out = interleaved.data() + channels_ * i;
            const double window = 0.75 + 0.25 * std::cos(std::numbers::pi * i / 1023.);
            Row input;
            for (unsigned ch = 0; ch < channels_; ++ch) {
                const auto& g = gains_[ch];
                double value = std::ldexp(static_cast<double>(out[ch]), -g.first);
                if (g.last != g.first) value *= std::pow(window, g.last - g.first);
                input[ch] = value;
            }
            if (order_ > 1) {
                for (unsigned acn = 0; acn < channels_; ++acn)
                    out[acn] = static_cast<float>(std::inner_product(input.begin(), input.begin() + channels_,
                                                                     matrix_[acn].begin(), 0.));
                continue;
            }
            // Tetrahedron: zenith, then sin(elevation)=-1/3 at azimuths
            // 0, +120, -120 degrees. N3D basis [1, sqrt(3) * (y,z,x)].
            const double top = input[0], front = input[1], left = input[2], right = input[3];
            const auto lower = front + left + right;
            out[0] = static_cast<float>(top + lower);
            out[1] = static_cast<float>(a * (left - right));
            out[2] = static_cast<float>(b * top - lower / b);
            out[3] = static_cast<float>(a / b * (2. * front - left - right));
        }
    }

    void reset() noexcept { gains_ = {}; }

private:
    static constexpr unsigned max_channels = 16;
    using Row = std::array<double, max_channels>;
    struct Gain { int first, last; };
    std::array<Gain, max_channels> gains_{};
    std::span<const Row> matrix_;
    unsigned order_{}, channels_{}, default_bytes_{}, exp_bits_{};
    int max_exp_{}, bias_{};

    struct Direction { double azimuth, elevation; };

    // Evaluate each transport direction once, then mix the slots in ACN order.
    template<unsigned order, std::size_t N>
    static std::array<Row, N> make_matrix(const Direction (&directions)[N]) noexcept {
        static_assert(N == (order + 1) * (order + 1));
        std::array<Row, N> matrix{};
        std::array<double, N> scratch;
        for (unsigned ch = 0; ch < N; ++ch) {
            const auto& direction = directions[ch];
            const detail::N3dBasis basis(order, direction.azimuth, direction.elevation, scratch);
            unsigned acn = 0;
            for (int n = 0; n <= static_cast<int>(order); ++n)
                for (int m = -n; m <= n; ++m) matrix[acn++][ch] = basis(static_cast<unsigned>(n), m);
        }
        return matrix;
    }

    // Fliege–Maier nodes in transport order, degrees left and up. Directions
    // recovered from the ambient encoder transform and checked against the
    // 9- and 16-node cubatures (docs/formats/mpegh-main.md). The transform
    // uses the directions alone, without the integration weights.
    static std::span<const Row> projection(unsigned order) noexcept {
        if (order == 1) return {};
        if (order == 2) {
            static const auto second = make_matrix<2>({
                {0., 90.}, {0., -45.279536071},
                {-112.109473043, 20.810250719}, {112.109593254, 20.810247516},
                {-112.109457724, -48.379488099}, {-179.999948462, 0.559082182},
                {112.109577521, -48.379526946}, {39.369293228, 14.044832080},
                {-39.369126273, 14.044902095}
            });
            return second;
        }
        static const auto third = make_matrix<3>({
            {0., 90.}, {0., 41.063778501},
            {64.165956830, -26.423221582}, {-14.486210400, -59.261594235},
            {66.210227805, 28.199531452}, {116.910929442, -9.500334314},
            {-79.135828535, -26.423174203}, {15.509526797, -9.500351501},
            {-126.289796041, 0.109778216}, {131.623727980, 37.454804521},
            {-160.596133470, 37.454804465}, {172.515059222, -11.039711736},
            {123.467745101, -61.825361189}, {-36.399341386, 0.109765942},
            {-81.344563511, 35.341976131}, {-141.411287796, -50.840044538}
        });
        return third;
    }

    static unsigned ceil_log2(unsigned value) noexcept {
        return static_cast<unsigned>(std::bit_width(value - 1));
    }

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
